# Linux 系统调用统一分派与通用系统接口

系统调用是用户空间程序向内核请求服务的受控入口。RISC-V 64 的 `ECALL` 和 LoongArch 64 的 `SYSCALL` 通过 `a7` 与 `$a7` 传递调用号。AArch64 的 `SVC` 通过 `x8` 传递调用号。各架构按本机寄存器布局读取参数，使用 `struct kernel_syscall_request` 调用共用分派器。已接入编号及支持范围见[系统调用覆盖与语义索引](../syscalls.md)。

---

## 一、源码组织与执行管线

| 源码路径 | 核心职责 |
| :--- | :--- |
| `include/kernel/syscall.h`、`kernel/syscall/dispatch.c` | 公共请求/结果契约、高频标量快路径（172～178）与全表主分派器 `dispatch_operation()` |
| `kernel/syscall/{file,mount,memory,process,sched,signal,time,socket,credentials,capability}.c` | 按子系统划分的 Linux ABI 参数导入、校验与业务转发 |
| `kernel/syscall/io_uring.c`、`io_uring_files.c`、`io_uring_zcrx.c` | 共享提交与完成环、资源登记、请求分派及网卡零拷贝接收（`io_uring_setup`、`io_uring_enter`、`io_uring_register`） |
| `kernel/syscall/aio.c` | 原生 Linux 异步输入输出（Asynchronous I/O，AIO：`io_setup` 至 `io_pgetevents`） |
| `kernel/syscall/membarrier.c` | 跨核内存屏障同步（`membarrier(283)`） |
| `kernel/syscall/rseq.c` | 可重启序列（Restartable Sequences，rseq）登记、提交区间检查及用户态返回处理（`rseq(293)`） |
| `kernel/syscall/process_vm.c`、`kernel/syscall/keys.c`、`kernel/seccomp.c`、`kernel/seccomp_notify.c` | 跨进程向量内存读写、内核密钥环（`add_key`/`request_key`/`keyctl`）及 `seccomp` 过滤与用户态通知 |
| `arch/riscv/hwprobe.c` | RISC-V 硬件能力探测（`riscv_hwprobe(258)`） |

### 一次系统调用的完整生命周期

```mermaid
flowchart LR
    Trap["1. 架构陷入入口<br/>切至任务内核栈 · 关中断<br/>提取调用号与 6 个 64 位参数"]
    Filter["2. 前置钩子<br/>COST 窗口记账 · seccomp 过滤<br/>eBPF raw_syscalls:sys_enter"]
    Fast{"3. 编号是否属于<br/>172～178 标量查询？"}
    FastPath["标量快路径直出<br/>getpid/getppid/gettid<br/>getuid/geteuid/getgid/getegid"]
    Table["主分派表 dispatch_operation()<br/>调用对应 syscall_handle_*"]
    Action["4. 按 result.action 收尾<br/>写回返回值 / 切换 EXEC / CLONE / WAIT<br/>触发 sys_exit 跟踪 · 处理信号与自动重启"]

    Trap --> Filter --> Fast
    Fast -- "是" --> FastPath --> Action
    Fast -- "否" --> Table --> Action
```

- **高频标量快路径（编号 172～178）**：`getpid`、`getppid`、`gettid`、`getuid`、`geteuid`、`getgid`、`getegid` 这 7 个极高频无副作用查询在 `kernel_syscall_dispatch()` 中直接读取当前任务身份或不可变凭据指针返回，跳过大型主分派表路由。
- **陷入入口的身份查询**。RISC-V 的 `getpid` 可在陷入入口完成。AArch64 和 LoongArch 共用身份查询快路径，只有调用线程无系统调用过滤、无调试跟踪且系统调用追踪停用时，才直接读取当前进程或线程在其进程号命名空间中的编号。条件不满足时由完整分派器处理，允许调试器改写调用号，并继续执行过滤和追踪。AArch64 先完成异常现场处理，包括可伸缩向量及矩阵扩展规定的系统调用现场转换，再选择分派路径。LoongArch 保留返回前的待交付追踪检查。
- **RISC-V 与 LoongArch 上的文件调用**。以 `openat(dirfd, path, flags, mode)` 为例，四个参数分别指定相对路径的起始目录、路径字符串、打开标志和新文件的权限。RISC-V 从 `a0`～`a3` 取得这些参数，LoongArch 从 `r4`～`r7` 取得。普通构建在确认调用线程没有调试器、系统调用过滤和系统调用追踪时，直接把所需参数交给 `openat`、`close`、`read` 或 `write` 的共同处理函数。其余情况下保留完整的六个参数、用户栈指针和指令地址，供检查或跟踪使用。两条路径共用权限检查、读写记账和返回处理。若阻塞期间有调试器附加或信号到达，内核仍会按原调用号和首个参数处理退出跟踪和系统调用重启。
- **AArch64 上的标量读写**。以 `pread64(fd, buf, count, offset)` 为例，内核从寄存器 `x0` 至 `x3` 取得文件描述符、用户缓冲区地址、字节数和文件偏移。在未启用系统调用过滤、跟踪或成本诊断时，`read`、`write`、`pread64` 和 `pwrite64` 直接将寄存器中的参数交给共同的读写处理函数。启用上述机制后，内核先构造完整的系统调用请求。两条路径共用文件访问检查和读写记账。读写期间可能有调试器附加到线程，因此返回前仍要检查是否需要让调试器观察或修改结果。
- **文件表与地址空间借用**。关闭、定位和同步已有文件描述符时，调用者只借用文件表。关闭操作在文件表锁中确认槽位并直接摘除，随后把取得的文件引用交给锁外清理。查询套接字可读字节数的 `FIONREAD` 与切换非阻塞标志的 `FIONBIO` 一次借用文件表和用户地址空间。创建或复制描述符的入口仍按调用者当前的 `RLIMIT_NOFILE` 准备下一次分配。
- **线程控制与用户返回**。`prctl` 经过系统调用过滤和入口追踪后直接进入线程控制分派。RISC-V 对当前线程的定时器宽限查询和设置提供简化入口，启用过滤或追踪时使用完整系统调用分派。返回用户空间时，调度器先处理退役资源和需要重新调度的任务，再从待处理位判断是否进入信号交付。同步系统调用持续计入内核执行时间，只有中断处理需要保存并恢复前一记账状态。
- **架构解耦的动作返回机制（`enum kernel_syscall_action`）**：分派器不直接操作底层寄存器帧，而是返回明确的动作码指导架构陷入层完成收尾——包括 `RETURN`（普通写回返回值）、`RETURN_FINAL`、`EXIT` / `EXIT_GROUP`（终止线程或进程组）、`EXEC`（装载新地址空间且不推进旧程序计数器）、`CLONE` / `CLONE3`（传递完整寄存器快照构造子任务）、`WAIT4` / `WAITID`、`YIELD` 与 `SIGNAL_RETURN`。
- **三架构系统调用编号覆盖**：RISC-V 64、LoongArch 64 与 AArch64 共用 **285 个**系统调用编号。RISC-V 64 另提供 `163`（`getrlimit`）、`164`（`setrlimit`）、`258`（`riscv_hwprobe`）与 `259`（`riscv_flush_icache`），共 **289 个**；AArch64 另提供 `163`（`getrlimit`）、`164`（`setrlimit`）与 `453`（`map_shadow_stack`），共 **288 个**；LoongArch 64 共 **285 个**（通过 `prlimit64` 查询和修改资源限额）。

---

## 二、原生异步 I/O（AIO）、跨核内存屏障与硬件探测

除分派至调度、内存、文件、网络和 eBPF 子系统的常规接口外，系统调用层还提供以下通用 Linux 接口：

### 2.1 原生异步输入输出（`io_setup` ～ `io_pgetevents`）

`kernel/syscall/aio.c` 实现了 Linux 原生 AIO 接口（编号 `0`～`4` 与 `292`），允许应用程序批量提交非阻塞文件读写和同步请求，并通过用户空间共享完成环收割结果：

- **上下文查找**。地址空间用标识散列索引持有本空间的异步上下文，查找和借用归还使用本空间的保护。系统额度单独计费。`io_cancel` 仅索引可取消的轮询请求，仍保留真实用户控制块地址和原请求归还顺序。
- **地址空间共享完成环**：`io_setup` 在进程地址空间内映射一个共享完成环（`aio_ring`，魔数 `0xa10a10a1`，单上下文上限 `65,536` 事件），并随进程 `munmap`/`mremap`/退出自动管理生命周期；全系统上下文事件上限受 `/proc/sys/fs/aio-max-nr` 与 `aio-nr` 约束。
- **支持的操作与后台执行**：支持 `IOCB_CMD_PREAD`、`PWRITE`、`PREADV`、`PWRITEV`、`FSYNC`、`FDSYNC` 与 `POLL`，并支持通过 `eventfd`（`resfd`）向 `epoll` 推送完成通知。满足扇区对齐且单次不超过 `64 KiB` 的普通文件直接读写交由懒启动的后台工作线程异步推进；其余需要特殊标志或额外页缓存借用的请求沿提交路径安全完成。
- **原子信号掩码等待（`io_pgetevents(292)`）**：等待完成事件期间原子替换临时信号掩码；被信号打断时优先返回已交付的完成事件，若尚无事件且未执行用户信号处理函数，则通过 `NOHAND` 重启机制恢复掩码后自动重试。

### 2.2 共享提交与完成环（`io_uring`）

`io_uring_setup(425)` 创建环文件。应用程序可以通过 `mmap` 取得提交环、完成环和提交条目数组，也可以设置 `IORING_SETUP_NO_MMAP` 并提供已分配的页。提交条目（Submission Queue Entry，SQE）描述一次操作。应用程序写完条目后发布尾索引，内核取得条目时读取尾索引并保存内核快照。内核完成操作后写入完成条目（Completion Queue Entry，CQE），再发布完成环尾索引。两边使用获取和释放内存序核对索引与条目内容的可见性。

- **环文件的寿命。** 应用程序调用 `io_uring_enter(fd, to_submit, min_complete, flags, arg, argsz)`，从环文件 `fd` 对应的提交环中交出至多 `to_submit` 个请求。若其他线程共享这张文件表，它们可能在提交者等候期间关闭 `fd`，再用同一个编号打开别的文件。内核在查表时就取得环文件的独立引用，等调用结束再归还。若提交者独占文件表，则可直接借用槽位中的引用，因为提交给环的 `IORING_OP_CLOSE` 请求不能关闭环文件本身。
- **提交与顺序。** 同一时刻只有一个提交者能推进提交环的头索引。内核按提交顺序取得各项请求所需的文件引用，每次持有完成环锁可以登记至多 16 项的执行顺序。遇到顺序屏障时，内核立即登记此前的请求，后续请求据此判断是否需要等待。
- **立即完成的请求。** 以队首连续的普通空操作 `IORING_OP_NOP` 为例。提交者取得提交资格时，已持有保护完成环的短锁。只要前面没有待交付的溢出记录或尚未完成的顺序屏障，完成环又有足够的空位，就可以直接写入结果并发布尾索引。每写完至多 16 项便释放一次短锁，让后台工作线程也有机会交付结果。若后续请求需要分配内存或访问用户数据，提交者先释放短锁，仍保留提交资格。
- **异步发送本地数据报**。例如，应用调用 `chroot("/sandbox")` 后向 `/run/notify` 发送数据报，工作线程必须从这个应用的根目录查找接收者。否则它可能向隔离目录之外的同名套接字投递。提交带 `IOSQE_ASYNC` 或 `IOSQE_IO_DRAIN` 的 `IORING_OP_SENDMSG` 时，内核保存目标名称和缓冲区列表。目标使用文件路径时还要保留提交者的根目录与当前目录。轮到该请求执行时，工作线程用提交时取得的凭据解析名称，从提交者的地址空间读取正文。请求完成或被取消后，内核释放这些引用。应用在收到完成通知前须保持正文缓冲区有效。
- **提交线程直接完成的读写**。提交线程可以从已驻留的文件页读取数据，也可对指定文件位置的普通缓冲写入尝试原地覆写。写入时要核对文件写权限、长度限制、空间预留、时间戳和缓存页状态。驻留条件不满足、索引节点的写锁被占用，或者文件要求追加、直接写入或同步写入时，内核将请求交给文件工作线程。应用显式设置 `IOSQE_ASYNC` 时，文件请求直接交给工作线程。
- **文件工作线程**。每个环按需创建一个线程，执行普通文件的标量读写、向量读写、固定缓冲区读写和 `fsync`。连续且相互独立的标量写入及显式异步标量读取每组至多 8 项，共享对提交任务、地址空间和默认凭据的引用。每项仍保留各自的文件、偏移和指定的注册凭据。只有向量请求需要额外保存向量快照。工作线程发布结果时，若下一项仍排在最前且可以执行，就直接领取。每组请求完成后，线程先归还文件、地址空间和任务等引用，再把空闲的 8 项标量请求存储交回本环复用。空闲存储最多容纳 32 项，且受提交队列容量限制。完成环满时另有至多 32 条备用完成记录可供复用。最后关闭环时，内核等待工作线程退出，再释放这些存储。
- **相邻的定位读写**。例如应用向同一打开文件连续提交 8 次 64 字节的定位写，文件偏移和用户缓冲区地址都逐次递增 64 字节。只要源、目的各自在一页内且已驻留，提交线程就可以用一次 512 字节的复制完成这 8 项写入，只需查一次缓存页并登记一次脏范围。读操作也可合并。一次最多合并 8 项、共 4 KiB，单核下合并写入的上限为 1 KiB，以限制关中断时间。共享偏移、请求链接、顺序屏障、指定凭据或启用文件访问通知时，内核逐项处理。
- **合并后的结果和取消**。内核按每项的长度分配实际复制的字节，仍将每个请求的编号和结果分别写回完成环。若文件只剩 149 字节，连续四次 64 字节定位读在文件长度不变时依次得到 64、64、21、0。设置 `IOSQE_ASYNC` 的读取由工作线程执行。工作线程在领取相邻请求前检查取消状态，若遇到需要等待的缺页或缓存未命中，会先恢复尚未执行的后续请求的可取消状态，再处理当前请求。
- **驻留页的复制**。工作线程使用提交者的地址空间。在多核内核中，它先取得用户页的可写映射，再锁定文件的缓存索引。请求落在同一文件页和同一目标页内时，最多可以直接复制 4 KiB。若需要处理缺页或共享映射，先释放两层保护，再经普通读取路径处理。提交线程遇到跨两个目标页的小请求时，先取得两页的写入资格再复制，避免第二页缺失导致工作线程重写前缀。单核构建可直接处理最多 8 个读取向量，RISC-V 的上限为 32 个文件页（128 KiB），LoongArch 为 16 页（256 KiB）。RISC-V 多核下整页定位读取支持最多 8 个页对齐的向量、共 32 个文件页。
- **跨页短读与共享偏移**。普通文件缓冲读取指定 `off = -1` 时，读操作使用打开文件描述中的共享偏移。假设从偏移 32 读取 64 字节，目标缓冲区只有前 24 字节可写。默认读取对余下部分重试时遇到地址错误，完成项报告已读的 24 字节，文件偏移仍为 32。若提交者设置 `IOSQE_ASYNC`，工作线程从头执行阻塞读取，直接返回 24 并将文件偏移推进到 56。若短读由文件结束引起，两种方式都将偏移推进到文件末尾。显式指定位置的读取始终保留原共享偏移。
- **等待完成**。应用在 `flags` 中指定 `IORING_ENTER_GETEVENTS` 时，内核按开始等待时的完成环头位置和 `min_complete` 确定目标尾位置。例如，线程等 3 项完成，另一线程取走第 1 项后，原线程仍在第 3 项完成时达到目标。文件工作线程在发布结果时检查最早的等待目标。`poll()` 和注册的 `eventfd` 另行接收通知，首个完成项即可供应用处理。超时操作到期、等待自身的截止时间到达或信号抵达也可使等待提前结束。完成环已满时暂存结果，应用释放槽位后继续交付。
- **顺序与取消。** 带 `IOSQE_IO_DRAIN` 的文件请求要等此前条目结束，后续文件请求在该屏障完成后推进。文件链中，软链接遇到失败或短读写时取消后继，硬链接可在执行失败后继续。按用户数据标识取消仍在排队的文件请求时，内核以 `ECANCELED` 完成该请求。已经开始的操作沿文件系统原有的完成规则执行。关闭环时先收回文件执行线程，再释放它持有的资源。
  提交线程在登记条目顺序时记录该条目是否可能受屏障阻挡。登记后加入的屏障只约束它之后的条目。只有可能受阻的提交需要在分派前再次取得完成环锁，检查原有屏障是否已完成。
- 普通同步条目每次可从完成环预留至多 16 个槽。导入结束、遇到延后执行条目或强制退出时，尚未分配给请求的预留立即归还。操作结束后沿原完成规则发布结果。
- **多次完成。** 一个相对定时器可以重复到期。工作线程每次从本次到期处理时刻起计算下一次截止时间。`IORING_OP_ACCEPT` 和 `IORING_OP_RECV` 的多次完成请求则订阅套接字就绪通知。工作线程每次尝试一次非阻塞操作，若仍有待接纳的连接或可读数据，就把请求放回工作队列尾部。中间结果带 `IORING_CQE_F_MORE`，仍保留请求的取消索引和提交顺序。完成环已满时，内核使用提交时预留的溢出记录保存最后一条结果，并停止再次执行。具体标志及取消方式见[事件接口说明](../syscalls/events.md#io_uring_enter)。
- **套接字请求的寿命。** 内核保留提交时的套接字、凭据和描述符表引用，将请求登记在提交线程的链表中。工作线程在提交者的地址空间内写入数据或对端地址，并在该描述符表安装接纳的连接。提交线程退出、替换程序映像或更换描述符表前要取消这些请求，等工作线程停止访问原地址空间并归还描述符表引用。这样等待中的请求不会通过地址空间的环映射阻止环自身关闭。
- **复制描述符表。** 提交线程调用 `unshare` 或 `close_range` 分离文件描述符表时，内核先暂停该线程的多次接纳请求，等工作线程完成已开始的描述符安装，再复制原表。复制时如果跳过一个只预留了槽位的连接，应用将无法通过随后收到的描述符访问它。若分离失败，工作线程恢复接纳并重新检查等待中的连接。
- **可选缓冲区。** 提交线程按组号在平衡树查找缓冲组。组由第一次提供缓冲区时建立，缓冲区耗尽后保留组身份，后续补充可沿用原组号。提交锁保护组索引和组内的缓冲区序列。多次接收时，工作线程取出组首缓冲区，在锁外执行接收。若其他读者已取走数据，工作线程把缓冲区按原编号和长度放回组首，等待下次就绪通知。关闭环时沿所属组链归还各组。
- **注册与取消。** `io_uring_register(427)` 支持查询操作能力、固定文件、固定缓冲区、事件通知描述符、提交身份和限制规则。固定文件保留已打开文件本身。固定缓冲区提前取得物理页引用并计入锁页额度，修改映射后原注册仍指向同一组页，私有映射派生时为子进程保持写时复制隔离。退出清理归还尚未完成条目的文件、缓冲区与完成记录。
- **操作范围。** 包括普通文件的标量和向量读写、范围同步、部分路径和元数据操作、可用套接字的立即发送和接收，以及配套的定时、取消和就绪通知。设备命令 `IORING_OP_URING_CMD` 可向高速非易失性存储设备（Non-Volatile Memory Express，NVMe）命名空间和控制器提交相应命令，内核检查身份、操作范围及传输缓冲区。固定文件表支持稀疏登记、选择空槽以及从固定槽安装普通文件描述符。
- **专用网络接收。** 应用程序可登记 Intel 82576 的独立接收队列及其缓冲区，使用 `IORING_OP_RECV_ZC` 收取传输控制协议（Transmission Control Protocol，TCP）载荷。网卡直接将载荷写入登记的用户页，完成条目交付偏移和长度。应用回填后，页也要等协议栈归还引用才能重新提交给网卡。队列的地址隔离与配置见[网络模块说明](kernel-network.md)。
- **接口边界。** 提交队列轮询（`IORING_SETUP_SQPOLL`）、直接输入输出完成轮询（`IORING_SETUP_IOPOLL`）和通用阻塞请求的异步执行仍待补齐。异步文件链目前覆盖文件读写及同步。由非文件操作组成的请求链仍使用各操作原有的执行规则。单次套接字发送、接收和接纳在当次没有进展时返回非阻塞结果。`IORING_OP_RECVMSG` 暂不支持多次完成。

### 2.3 安全计算模式的用户态通知（`seccomp`）

安全计算模式（Secure Computing Mode，seccomp）的筛选程序选择 `SECCOMP_RET_USER_NOTIF` 时，安装筛选器时返回的监听描述符负责交付请求。被过滤线程在系统调用分派前等待。监督者通过 `SECCOMP_IOCTL_NOTIF_RECV` 读取原始参数和请求标识，可以检查该标识仍然有效，也可以写回结果、错误或继续执行的请求。继续执行使用目标线程原有的系统调用参数和权限，监督者读取的指针所指内容可能在此期间变化。

`SECCOMP_IOCTL_NOTIF_ADDFD` 为目标线程安装监督者已经打开的文件，支持指定并替换目标描述符、设置关闭时执行标志，以及与成功应答一同发布。目标退出后，旧请求标识不能用于后续目标。最后一个监听描述符关闭时，尚未应答的线程收到 `ENOSYS`。启用 `SECCOMP_FILTER_FLAG_WAIT_KILLABLE_RECV` 时，监督者接收请求后，目标等待只响应致命信号。

### 2.4 跨核内存屏障（`membarrier(283)`）

`membarrier(283)` 让调用者请求其他处理器核执行完整内存屏障。私有模式按当前地址空间的活动核选取目标，由 `rendezvous()` 通过每核邮箱发布请求。调用核等待所有目标核确认本次请求，也处理其他核同时发来的屏障请求。 [私有模式的调用条件与验证](../verification.md#跨核内存屏障)

- `MEMBARRIER_CMD_QUERY` 返回支持的命令位图。全局模式支持 `GLOBAL`、`GLOBAL_EXPEDITED` 和 `REGISTER_GLOBAL_EXPEDITED`。私有模式支持 `PRIVATE_EXPEDITED`、`REGISTER_PRIVATE_EXPEDITED`、`PRIVATE_EXPEDITED_RSEQ` 和 `REGISTER_PRIVATE_EXPEDITED_RSEQ`。`GET_REGISTRATIONS` 返回当前地址空间的登记位图。
- 两种私有加速命令都要求先完成对应登记。缺少登记返回 `EPERM`。只有 `MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ` 接受 `MEMBARRIER_CMD_FLAG_CPU`，由第三个参数选择目标核。`MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE` 及其登记命令当前返回 `EINVAL`。

### 2.5 可重启序列（`rseq(293)`）

用户库可以用可重启序列访问每核数据。线程登记对齐的 32 字节用户态区域，并在进入序列前写入描述符地址。描述符给出序列起点、提交后地址与中止入口。线程切出、迁移或收到信号后，内核在返回用户态前检查原用户态指令地址。如果线程尚未越过提交边界，内核清除活动描述符并将执行位置转到应用的中止入口。递送信号时，信号帧保存修正后的地址。

RISC-V 恢复已登记的线程时，先更新登记区的两个处理器编号字段，紧接着读取活动描述符地址。三个字段位于同一页时，本核共用一次受硬件权限约束的用户内存访问。任一访问触发缺页后，内核从对应字段继续处理。若读取描述符地址时出错，先前已写入的处理器编号无需再次写入。

可执行和可链接格式（Executable and Linkable Format，ELF）的辅助向量通过 `AT_RSEQ_FEATURE_SIZE` 和 `AT_RSEQ_ALIGN` 公布经典接口布局，供 `glibc` 自动登记。共享地址空间的新线程独立登记，普通 `fork` 继承父线程的登记，成功执行 `execve` 或退出时清除登记。应用可用 `MEMBARRIER_CMD_PRIVATE_EXPEDITED_RSEQ` 请求同一地址空间的其他活动线程中止尚未提交的序列，也可限定目标逻辑处理器。

### 2.6 RISC-V 硬件能力探测（`riscv_hwprobe(258)`）

`arch/riscv/hwprobe.c` 为用户态动态库（如 `glibc` 的字符串/向量多版本函数分发 `IFUNC`）提供标准硬件特性查询：
- 返回 OpenSBI 厂商/架构/实现标识（Key `0`～`2`）、基础指令集 `IMA`（Key `3`）、扩展特性位掩码（`F/D`、`C`、`V` 向量、`Zba`/`Zbb`/`Zbs` 位操作与受 `senvcfg` 门控的 `Zicboz` 零块指令，Key `4`）、`Zicboz` 块大小 `64` 字节（Key `6`）、最高用户虚拟地址（Key `7`）与时钟频率（Key `8`）；
- 键 `5`（旧性能字段）和键 `9`（标量非对齐访存性能）返回同一项启动测量结果。每个处理器上线前，在一段可回收的普通内存中分别用非对齐机器字和逐字节指令复制相同数据，比较各自最短用时。按机器字复制更快时报告 `FAST`，否则报告 `SLOW`。若机器字指令的非对齐或访问异常交给 BoarOS，探测从指定的汇编指令区间退出并报告 `UNSUPPORTED`。缺少工作区或有效计时样本时报告 `UNKNOWN`。查询多个处理器时，分类不同时返回 `UNKNOWN`。
- `RISCV_HWPROBE_WHICH_CPUS` 返回满足全部查询条件的逻辑处理器掩码。基础能力和扩展位图按请求的能力位匹配。两个标量性能键 `5` 和 `9` 都要求分类值完全相等，例如请求 `EMULATED` 时只保留报告该分类的处理器。Linux 对旧键 `5` 的筛选使用按位匹配。向量非对齐性能（键 `10`）当前报告 `UNKNOWN`。键 `11`～`16` 按未知查询项处理。
- 启动探测捕获的是内核自己执行的探测指令。普通用户指令触发非对齐异常并交给 BoarOS 时，内核向进程投递 `SIGBUS`，原因码为 `BUS_ADRALN`。

---

## 三、主要系统调用族索引

| 功能域 | 代表性系统调用 | 所属子系统文档 |
| :--- | :--- | :--- |
| **进程、线程与调度** | `clone` / `clone3` / `execve` / `wait4` / `waitid` / `sched_setattr` / `setpriority` / `futex` / `futex_waitv` / `ptrace` / `rseq` | [调度与同步](kernel-scheduler.md) · [映像替换](kernel-exec.md) · [进程跟踪](kernel-ptrace.md) |
| **虚拟内存** | `brk` / `mmap` / `munmap` / `mprotect` / `mremap` / `mlock*` / `madvise` / `msync` / `mincore` / `process_vm_readv/writev` / `userfaultfd` / `memfd_secret` | [虚拟内存管理](kernel-mm.md) · [原生大页](hugepages.md) |
| **文件、路径与挂载** | `openat` / `openat2` / `readv` / `writev` / `sendfile` / `splice` / `copy_file_range` / `fallocate` / `io_uring_*` / `statx` / `cachestat` / `fsopen`～`move_mount` / `pivot_root` / `statmount` / `listmount` | [VFS 与 ext4](vfs-ext4.md) · [文件资源与 I/O](kernel-files.md) |
| **事件、锁与通知** | `epoll_*` / `ppoll` / `pselect6` / `pipe2` / `eventfd2` / `timerfd_*` / `signalfd4` / `inotify_*` / `fanotify_*` / `flock` / `fcntl` | [文件资源与 I/O](kernel-files.md) |
| **网络与套接字** | `socket` / `socketpair` / `bind` / `listen` / `accept4` / `connect` / `sendmsg` / `sendmmsg` / `recvmmsg` / `setsockopt` | [多核网络协议栈](kernel-network.md) · [rtnetlink](network-rtnetlink.md) |
| **信号、时钟与 IPC** | `rt_sigaction` / `rt_sigprocmask` / `rt_sigreturn` / `sigaltstack` / `clock_gettime` / `clock_nanosleep` / `timer_*` / `adjtimex` / SysV & POSIX IPC | [信号](kernel-signal.md) · [时钟与定时器](kernel-time.md) |
| **安全、命名空间与观测** | `setuid*` / `capset` / `add_key` / `request_key` / `keyctl` / `acct` / `prctl` / `seccomp` / `unshare` / `setns` / `bpf` / `perf_event_open` / `membarrier` | [进程与凭据](kernel-scheduler.md) · [BPF 过滤与跟踪](kernel-bpf.md) |

---

<details>
<summary>展开查看：系统调用重启、UTS 命名空间与定向验证入口</summary>

### 关键通用语义约定

- **系统调用自动重启（`ERESTART*`）**：阻塞中的系统调用被可捕获信号打断时，返回内部重启码交由陷入层决策——若信号处理函数设置了 `SA_RESTART` 且操作支持透明重试，自动回退程序计数器重新执行或转入 `restart_syscall(128)` 继续等待剩余超时；否则向用户态返回 `-EINTR`。
- **命名空间与命名空间 FD**：支持 7 类命名空间（挂载 `mnt`、主机名与域名 `uts`、进程间通信 `ipc`、进程号 `pid`、网络 `net`、用户 `user` 与控制组 `cgroup`），可通过 `/proc/<pid>/ns/{mnt,pid,pid_for_children,ipc,uts,net,user,cgroup}` 或进程描述符 `pidfd` 调用 [`setns(fd, nstype)`](../syscalls/mounts.md#setns) 加入目标命名空间。时间命名空间尚未接入。
- **`sync_file_range(84)`**：支持按指定页范围异步发起写回（`WRITE`）及等待区间数据落盘（`WAIT_BEFORE` / `WAIT_AFTER`），仅负责数据范围写回而不替代 `fsync` 的元数据与设备 `FLUSH` 屏障。

### 定向验证入口

- `make test-selected-abi-riscv` 对照定位向量读写、文件锁、映射及套接字参数边界。专用入口见 [Linux 专题对照](differential-abi.md)。
- **新增接口族对照消费者**：`python3 tests/userland/api8.py`、`tests/userland/seccomp.py`、`tests/userland/native_aio.c`。
- **边界与参数错误序专项**：`make test-abi-boundary-riscv`、`make test-abi-boundary-loongarch`。

</details>
