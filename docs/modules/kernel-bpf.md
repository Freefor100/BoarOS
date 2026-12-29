# eBPF 程序执行与事件跟踪

扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）允许用户态程序在经过内核严格静态安全验证后，以沙箱字节码的形式在内核挂接点执行，用于网络包过滤、事件跟踪和设备访问控制。

RISC-V 64、LoongArch 64 与 AArch64 共用程序校验器、每核解释器、数据映射和对象管理。用户可以把过滤器挂到套接字，也可以跟踪系统调用、调度交接和 VirtIO 块设备请求；AArch64 另接入硬件性能监控单元第三版（PMUv3）与硬件断点采样。内核从本身的调试信息生成 BPF 类型格式（BPF Type Format，BTF），供 `bpftool`、`libbpf` 和 `bpftrace` 查询或加载程序。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/bpf/syscall.c`、`objects.c` | `bpf(280)` 系统调用入口、对象引用计数与全局 ID 索引、冻结（Freeze）与权限校验 |
| `kernel/bpf/device.c` | 管理控制组的设备规则，按进程所属控制组选择程序，核对设备类别、设备号及访问方式 |
| `kernel/bpf/verify.c`、`classic.c` | eBPF 路径敏感静态校验器、常量折叠、经典 cBPF DAG 校验与指令翻译 |
| `kernel/bpf/vm.c`、`runtime.c`、`program.c` | 统一 eBPF 字节码解释器、每核预分配无锁执行工作区、辅助函数（Helper）与 `PROG_TEST_RUN` |
| `kernel/bpf/maps.c`、`ringbuf.c`、`perf_ring.c` | 数组、哈希表、队列、栈、调用栈索引与两种共享环形缓冲 |
| `kernel/bpf/btf.c`、`tools/embed-btf.py` | BTF v1 解析、类型环路校验、映射/程序绑定以及内核 ELF 的内嵌 `vmlinux` BTF 管线 |
| `kernel/bpf/trace.c`、`fs/bpffs.c` | `perf_event_open(241)` 跟踪点绑定、软件 CPU 时钟计数器与 `bpffs` 对象持久化挂载 |

---

## 二、安全校验器与每核独立解释器

### 2.1 静态校验器（`kernel/bpf/verify.c`）

所有 eBPF 程序在加载发布前必须通过静态校验器验证，确保字节码绝不会越界读写内核内存、解引用空指针、陷入死循环或泄漏未初始化内核栈数据：

- **寄存器与栈精确追踪**：逐指令跟踪全部 11 个通用寄存器与每帧 **512 字节**（`KERNEL_BPF_STACK_SIZE`）栈帧的初始化位图、标量上下界、指针来源与偏移范围、可空 Map 指针判空检查、上下文访问边界以及 RingBuf 预留句柄的配对提交/丢弃。
- **有界复杂度与调用深度**：支持最多 **16 层**子程序调用帧（`KERNEL_BPF_MAX_FRAMES = 16`，拒绝递归），静态验证指令复杂度上限为 **1,000,000** 条（非特权程序指令数上限 `4,096`）；有界循环必须在加载时证明可终止。
- **只读冻结数组常量推导**：当单元素 `ARRAY` Map 具有 `BPF_F_RDONLY_PROG` 标志且已通过 `BPF_MAP_FREEZE` 冻结（且当前无任何用户态可写映射）时，校验器在加载期直接将其读取结果折叠为精确常量标量，满足现代 `libbpf` 全局只读数据段（`.rodata`）的校验需求。
- **经典 cBPF 兼容（`classic.c`）**：传统套接字过滤程序（最多 `4,096` 条指令）先通过有限前向无环图（DAG）与初始化校验，再通过 `kernel_bpf_classic_convert()` 转换为同一套 eBPF 解释器字节码执行。

### 2.2 每核预分配工作区执行

程序加载校验通过后即完成所有 Map 引用绑定，并为每个处理器核预分配独立的执行工作区（`struct execution`，内含虚拟机寄存器上下文、最多 64 项 RingBuf 预留表与运行区）。运行时在禁止抢占上下文中直接调用 `kernel_bpf_vm_execute()`，不持有对象索引锁或跟踪登记锁，保证多核并发执行互不干扰且低延迟。

---

## 三、数据映射（Map）、共享环形缓冲与 `bpffs`

```mermaid
flowchart LR
    User["用户态工具（bpftool / libbpf / bpftrace）"]
    Syscall["bpf(280) 系统调用 / mmap 映射 / bpffs 路径"]
    Maps["数组、哈希表、队列、栈、共享环形缓冲"]
    Prog["已校验 eBPF 程序（每核独立执行）<br/>通过 Helper 读写 Map 与提交 RingBuf 记录"]
    Hooks["内核挂载点<br/>套接字过滤 · 系统调用 · 调度 · 块设备"]

    User <--> Syscall
    Syscall <--> Maps
    Hooks --> Prog
    Prog <--> Maps
    Maps -. "通过共享页映射读取" .-> User
```

| 类型 | 元素与生命周期 |
| --- | --- |
| `HASH`（1）、`PERCPU_HASH`（5） | 支持原子查询并删除，以及按键批量操作。已被解释器借用的旧值在执行结束后回收。 |
| `ARRAY`（2）、`PERCPU_ARRAY`（6） | 数字索引的固定长度数组。普通 `ARRAY` 支持 `BPF_F_MMAPABLE`。 |
| `PROG_ARRAY`（3） | 用户态用程序文件描述符替换槽位，查询返回程序编号。最后一个文件或固定路径引用关闭后清空槽位，解除程序与映射之间的循环引用。 |
| `PERF_EVENT_ARRAY`（4） | 把事件文件描述符放入按处理器编号索引的槽位，程序用 `bpf_perf_event_output()` 将数据写入对应事件的采样环。 |
| `STACK_TRACE`（7） | 保存程序采集的用户调用地址序列。支持跳帧、按哈希值比较和冲突时复用编号。 |
| `LRU_HASH`（9）、`LRU_PERCPU_HASH`（10） | 增加最近最少使用（Least Recently Used，LRU）淘汰。程序查询更新热度，用户查询与枚举保留原顺序。每核版本的值各核独立，淘汰顺序由同一映射共享。 |
| `QUEUE`（22）、`STACK`（23） | 分别按先进先出和后进先出读取。用户态用 `LOOKUP_ELEM` 查看、用 `LOOKUP_AND_DELETE_ELEM` 取出。满时可用 `BPF_EXIST` 丢弃最早写入的元素，为新元素腾出位置。 |
| `RINGBUF`（27） | 消费者位置、生产者位置及两段连续的虚拟地址映射共享物理页。`bpf_ringbuf_reserve()` 返回当前解释器的临时载荷空间，提交时把载荷复制到共享页，然后发布记录。用户态从映射直接消费。 |

用 `BPF_OBJ_PIN` 将程序、映射、类型信息或挂接对象保存在 `bpffs` 路径，其他进程可用 `BPF_OBJ_GET` 重新打开。路径持有自己的对象引用，删除路径、关闭文件描述符和执行结束分别归还各自的引用。

---

## 四、真实内核 BTF 管线、套接字过滤与系统调用跟踪

### 4.1 由 BoarOS 自身构建自动生成的 BTF

RISC-V、LoongArch 和 AArch64 的根盘内核都嵌入本次构建的类型数据。AArch64 的 `make test-pci-aarch64` 在客户机内对 `/sys/kernel/btf/vmlinux` 计算摘要，并与当前内核构建生成的文件核对。

构建工具从当前内核的调试信息生成类型数据，步骤如下。
1. 编译内核生成带完整 DWARF 调试信息的 ELF；
2. 由离线构建或系统安装的 `pahole` 从本次编译出的 BoarOS 内核 ELF 直接提取生成真实二进制 BTF；
3. `tools/embed-btf.py` 将其嵌入最终内核段 `__boaros_btf_start..__boaros_btf_end`；
4. `sysfs` 挂载登记内核映像中的只读数据，在首次打开 `/sys/kernel/btf/vmlinux` 时准备可共享映射的文件页。运行时类型索引由 BPF 对象接口按需解析。用户可用 `BPF_BTF_LOAD` 加载并校验类型数据，上限 16 MiB。

### 4.2 套接字过滤、跟踪点与线程软件时钟

- **套接字过滤（`BPF_PROG_TYPE_SOCKET_FILTER`）**：支持 `SO_ATTACH_FILTER` / `SO_ATTACH_BPF` / `SO_LOCK_FILTER`（TCP `accept` 自动继承过滤器与锁定状态）。UDP/TCP 在协议状态机变化前执行，直接跨 `pbuf` 链读取报文载荷而无需拼装完整副本；同时支持 `BPF_PROG_TEST_RUN` 离线测试以太网/三层输入。
- **系统调用。** 格式化的 `raw_syscalls:sys_enter` 提供调用号与六个参数，`sys_exit` 提供调用号和返回值。原始跟踪程序用 `BPF_RAW_TRACEPOINT_OPEN` 按 `sys_enter` 或 `sys_exit` 挂接。它读取两个 64 位参数槽，第一个指向当次寄存器快照，第二个在入口为调用号、在出口为返回值。快照只在当次程序执行期间有效。
- **调度。** `sched_wakeup` 在已阻塞任务加入可运行队列时记录任务和目标核。`sched_switch` 在调度器实际交接时记录离开和进入运行的任务。按线程编号和发生时间配对，可以测量唤醒到被调度的时间。
- **块设备。** VirtIO 驱动在发布可用描述符环后记录 `block_rq_issue`，回收设备完成项或复位结束在途请求时记录 `block_rq_complete`。记录包含设备、扇区范围、操作类型与请求代次，完成记录额外包含错误码。两端使用 `event_ns` 和 `request_id` 配对。同一槽位多次复用会产生不同代次。探针开启之前已提交的请求可能只有完成记录，其代次为零。
- **格式化事件挂接。** 跟踪文件系统 `tracefs` 的 `events/<类别>/<事件>/id` 和 `format` 描述事件编号与实际字段。用 `perf_event_open(241)` 打开事件，再用 `PERF_EVENT_IOC_SET_BPF` 或 `BPF_LINK_CREATE` 挂接。持锁路径只记录快照。原核在系统调用返回、任务切换或时钟中断等安全点归还保护并交付记录。分析延迟时读取记录中的 `event_ns`。最后一个调度或块设备事件对象释放后归还暂存页。
- **计数与探针派发。** 纯计数事件在一次取锁内按任务和处理器过滤并更新计数。系统调用纯计数省去参数记录的构造。格式化探针按事件登记顺序一次取得全部程序引用，最多 64 个，使用每核约 1 KiB 的固定工作区。程序在锁外执行。关闭挂接会撤下后续订阅，已经取得的程序引用在本次执行结束后归还。过滤通过后提交仍启用的计数，计数提交与停用、清零和关闭使用同一把锁。RISC-V 的 `getpid()` 短路径在通过安全检查后直接派发入口和出口事件。
- **按需运行统计。** 具备 `CAP_SYS_ADMIN` 的调用者可用 `BPF_ENABLE_STATS` 返回一个统计文件描述符。只要仍有统计对象存活，解释器就累加各核的运行次数和耗时。最后一个对象释放后停止计量，已累计数据可继续从程序信息读取。
- **单线程软件 CPU 时钟计数器**：`perf_event_open(241)` 同时支持 `PERF_TYPE_SOFTWARE` + `PERF_COUNT_SW_CPU_CLOCK`（`cpu = -1`），利用调度器实际运行权交接记录的线程累计调度纳秒数（`kernel_task_scheduled_ns`），支持启停、清零、`PERF_FORMAT_ID` 读取及跨核迁移跟随，线程退出后仍可读出最终累计值。

### 4.3 尾调用与软件采样

- **尾调用。** `bpf_tail_call(ctx, map, index)` 从程序数组借用目标程序。成功后以同一个事件上下文转入目标，原程序结束。空槽和越界继续执行原程序。单次程序调用最多完成 33 次尾调用，每次跳转都归还前一个程序的映射借用。
- **调用栈。** `bpf_get_stackid()` 返回用户调用地址在栈映射中的编号，`bpf_get_stack()` 把地址序列复制到程序指定的缓冲区。栈展开使用采样现场或系统调用陷入时的寄存器，在保留帧指针的程序中继续沿栈帧读取。栈页无法直接访问时保留已取得的地址。内核采样提供发生时的指令地址。
- **软件事件源发现。** `perf` 枚举 `/sys/bus/event_source/devices/`，跟随 `software` 链接并读取 `type` 文件中的事件类型 `1`。工具把 `cpu-clock` 解析为这一类型下的配置值 `0`，再把类型、配置值、采样周期与目标传给 `perf_event_open()`。
- **软件时钟采样。** 向 `perf_event_open()` 提供周期或频率后，可挂接 `BPF_PROG_TYPE_PERF_EVENT` 程序并映射采样环。每条记录可包含指令地址、线程编号、处理器编号、时间和用户调用链。采样环满时累计丢失数量，空间恢复后写入丢失记录。首批范围为单事件，覆盖按核和按线程采样。原版 `bpftrace` 的 `profile:hz` 可消费这些事件。
- **进程与映射记录。** 软件事件可请求 `COMM`、`FORK`、`EXIT` 和 `MMAP`／`MMAP2`，并将记录与指令采样写入同一个环。创建线程时先提交 `FORK`，再允许子线程运行。进程名变更和成功执行新程序会产生 `COMM`。映射记录来自成功的 `mmap()` 和已提交的执行映像，包含地址、长度、文件偏移和路径。`MMAP2` 还包含设备号、索引节点编号、保护位及映射类型。线程编号按事件开启者的进程编号命名空间转换。按线程附着的事件在目标退出或执行不可由其所有者转储的新程序时终止，已有记录与计数可继续读取。`PERF_COUNT_SW_DUMMY` 可单独收集这些记录。当前范围为手动开启的独立事件、索引节点形式的映射标识以及进程和映射变更。
- **使用原版 `perf` 附着单个运行中的进程。** `perf record --no-inherit --no-bpf-event --no-buildid --no-buildid-mmap -e cpu-clock:u -p PID` 采集用户态指令地址，`perf script -F comm,pid,ip,dso` 用进程与映射信息显示进程名、进程编号、指令地址和所属程序文件。映射与线程变更由相应事件掩码控制。只有启用订阅时，相关生产者才取得身份引用并构造记录。

### 4.4 停用路径的验收

普通套接字先判断有无过滤程序，再决定是否构造过滤用报文描述。通用锁释放与恢复抢占只处理锁和调度状态。性能对照使用同源裁去 BPF 专用判断的内核，并保留普通协议、调度与安全过滤机制。对照时关闭所有事件、程序和运行统计，报告系统调用、真实任务切换、网络往返、块读取与挂载各自的耗时和内核态时间。启用状态单独核对每事件的程序执行次数、登记锁操作和丢失数量。

### 4.5 AArch64 硬件性能计数

AArch64 的硬件性能监控单元第三版（Performance Monitoring Unit version 3，PMUv3）支持通过 `perf_event_open` 计量处理器周期 `PERF_COUNT_HW_CPU_CYCLES` 和退休指令 `PERF_COUNT_HW_INSTRUCTIONS`，也支持这两项对应的原始事件编号。事件可以按线程或按处理器打开，可以分别包含或排除用户态及内核态。文件描述符支持启停、清零，以及读取计数、计量时间和事件标识。线程迁移时，旧核先累加已执行片段，新核从自己的硬件计数继续。其他核读取活动计数时，由执行核取样并确认。没有启用的事件时，计数寄存器保持停用。

这两项事件也支持固定周期采样。应用在 `perf_event_open` 中设置 `sample_period` 和 `sample_type`，再用 `mmap` 映射环形缓冲区。周期范围为 4096 至 2³¹−1 个事件。每个线程和每个处理器各可保留一个硬件采样事件，再申请同一目标上的采样事件会返回 `EBUSY`。两个目标的采样可以同时运行。内核给独立计数事件和采样分配不同的计数器。

计数器溢出通过 QEMU `virt` 的处理器私有外设中断（Private Peripheral Interrupt，PPI）23 交付。中断处理程序读取并重装计数器，用被中断的程序计数器填写 `PERF_RECORD_SAMPLE`。采样支持指令地址、线程和进程编号、时间、处理器编号、周期及事件标识。线程迁核前，源核保存已累计的计数和距下次溢出的剩余量，目标核接着计数。周期采样优先使用空闲的专用周期计数器。普通用户态周期计数事件需要占用它时，采样保留当前进度并改用通用计数器。若一次中断跨过多个采样周期，内核只记录这次中断的指令地址，并在 `PERF_FORMAT_LOST` 中报告错过的周期。

应用可以通过 `PERF_SAMPLE_CALLCHAIN` 获取用户调用链。内核先记录采样指令地址，再从中断现场的 `x29` 读取帧记录。帧记录给出上一帧地址和保存的链接寄存器。内核清除返回地址上的指针认证码（Pointer Authentication Code，PAC），遇到不可读或循环的帧指针便结束展开。读取路径不处理用户缺页。应用可用 `sample_max_stack` 限定最多记录的指令地址数，默认和上限均为 127。`exclude_callchain_user` 与 `exclude_callchain_kernel` 分别控制用户和内核上下文的记录。内核上下文目前只记录中断位置。

QEMU 的周期计数来自虚拟时钟。只有在精确 `icount` 配置下，QEMU 才公布并计量退休指令。此时通用计数器的定时器可能在实际溢出前一个事件触发，后续异常才会推进溢出状态。分析退休指令采样时可通过 `PERF_FORMAT_LOST` 检查错过的周期。`make test-aarch64-pmu` 在单核和双核上对照默认模式、关闭性能监控单元以及精确指令计数三种配置，检查用户指令地址、跨核采样、启停和用户调用链。调用链用例核对返回地址、深度、用户上下文过滤，以及不可读页和自环帧记录。事件分组、继承、同时指定线程与处理器、按频率调节采样周期和多帧内核栈展开仍待接入。

### 4.6 AArch64 硬件断点事件

`perf_event_open` 的 `PERF_TYPE_BREAKPOINT` 支持按线程计数或采样用户态指令执行和指定地址的读写。`pid` 指定目标线程，`0` 表示调用线程。设置 `cpu=-1` 让事件随线程迁核。用户程序可从 `/sys/bus/event_source/devices/breakpoint/type` 读取事件类型 `5`。事件可单独启停和清零。线程退出后，已打开的描述符还能读取最终计数。当前覆盖按线程事件，处理器全局事件、内核态断点、事件继承和分组仍待接入。

`perf_event_open` 与 `ptrace` 共用每个线程的执行断点和数据观察点配额。打开事件后，即使暂时停用也保留槽位。槽位用尽时返回 `ENOSPC`，最后一个引用关闭后归还。事件命中时，内核累计计数，临时屏蔽命中的那类比较器，并让原线程以硬件单步执行触发指令。单步完成后重新启用比较器。`ptrace` 可继续报告其自己的断点。处理器迁移或调度切换后，执行核按当前线程的配置加载比较器。

采样可记录命中时的指令地址、进程和线程号、处理器编号和断点配置地址。指定固定周期且请求 `PERF_SAMPLE_PERIOD` 时，与 Linux 一样逐次报告命中，该字段为 `1`。省略该字段时，每累计指定次数才报告一条。`make test-aarch64-perf-breakpoint` 对照 Linux 检查发现入口、计数启停、读写观察、迁核采样、线程退出保留计数、槽位竞争以及 `ptrace` 断点恢复。

---

## 五、控制组的设备访问规则

设备文件的路径由挂载视图决定。同一个字符设备可以在不同目录下各有一个名称。容器运行时要限制容器能使用哪些设备，就要核对设备号和访问方式。例如，父控制组可以允许读取主设备号为 1、次设备号为 3 的字符设备，同时禁止写入它。即使子组内的进程能按文件权限打开该节点，写入方式的打开请求也会因设备规则被拒绝。

管理程序先用 `bpf(BPF_PROG_LOAD, &attr, sizeof(attr))` 加载 `BPF_PROG_TYPE_CGROUP_DEVICE` 程序。加载时，内核检查程序管理能力 `CAP_BPF` 和网络管理能力 `CAP_NET_ADMIN`，系统管理能力 `CAP_SYS_ADMIN` 可满足这两项检查。程序能读取三个 32 位字段。第一个字段的低 16 位表示块设备或字符设备，高 16 位表示创建节点、读取和写入的组合。另两个字段分别是主、次设备号。校验器要求程序只能返回 0（拒绝）或 1（允许）。

下面的调用把已加载的程序挂到一个控制组。调用者持有控制组目录的文件描述符 `group_fd` 以及程序的文件描述符 `prog_fd`。

```c
union bpf_attr rule = {
    .target_fd = group_fd,
    .attach_bpf_fd = prog_fd,
    .attach_type = BPF_CGROUP_DEVICE,
    .attach_flags = BPF_F_ALLOW_MULTI,
};
long result = syscall(SYS_bpf, BPF_PROG_ATTACH, &rule, sizeof(rule));
```

`BPF_F_ALLOW_MULTI` 允许在同一组登记多个程序，子组还要遵守上层的这类规则。每个程序都必须同意，进程才能执行本次操作。单个程序若设置 `BPF_F_ALLOW_OVERRIDE`，子组可以另设规则取代它。未设置这两个标志时，上级的单一规则会阻止下级新增规则。管理者用 `BPF_PROG_QUERY` 查看本组规则，指定 `BPF_F_QUERY_EFFECTIVE` 时可以查看继承后实际执行的程序。替换多程序列表中的一项时，用 `BPF_F_REPLACE` 和 `replace_bpf_fd` 指定旧程序。管理操作需要 `CAP_NET_ADMIN` 或 `CAP_SYS_ADMIN`。

内核在打开设备、检查访问权限和创建设备节点时执行适用的程序。拒绝请求时返回 `EPERM`（没有执行该操作的权限）。仅取得路径引用的 `O_PATH` 打开不访问设备。规则更新也不会撤销进程已经打开的文件。程序挂接后由控制组持有，关闭加载时得到的文件描述符仍然保留规则。显式解绑使用 `BPF_PROG_DETACH`。删除控制组时，内核会撤下剩余规则。

查询和权限检查先固定当前组及各级祖先中适用的程序列表，再离开保护成员关系的临界区。并发替换一次发布完整的新列表，已经开始检查的线程可以继续使用旧列表，最后一个使用者归还引用时释放旧程序。系统没有设备规则时，设备访问只检查是否存在挂接，普通文件读写和调度路径无需查找控制组程序。

<details>
<summary>展开查看：权限控制、支持范围边界与定向验证入口</summary>

### 权限、辅助函数与当前边界

| 项目 | 当前实现规则 |
| :--- | :--- |
| **特权与开关** | 加载特权程序与 Map 检查 `CAP_BPF`，跟踪检查 `CAP_PERFMON`（同时兼容 `CAP_SYS_ADMIN`）；`/proc/sys/kernel/unprivileged_bpf_disabled` 默认值 `2`，特权用户可在 `0`/`2` 间切换，置 `1` 后不可逆关闭。 |
| **支持的程序类型** | `SOCKET_FILTER`、`CGROUP_DEVICE`、`TRACEPOINT`、`RAW_TRACEPOINT`、`PERF_EVENT`（AArch64 已支持 PMUv3 硬件计数/采样与硬件断点事件），以及供工具能力探测使用的 `KPROBE` 加载。后续包括三架构即时编译（Just-In-Time compilation，JIT）、RISC-V/LoongArch 硬件采样与动态探针。 |
| **内置 Helper 集合** | 映射查找、更新、删除及队列／栈操作，单调／启动时间、PID/TID、UID/GID、`comm`、当前 CPU、跨片段报文读取、无缺页内存探测（`nofault`，不触发磁盘 I/O）以及 RingBuf 预留/提交/丢弃/输出/查询。 |

### 定向验证入口

- **宿主校验器、Map、BTF 与执行器验证**：`make test-bpf-host`、`tests/host/bpf-btf.sh`（可直接检验真实生成的 `vmlinux.btf` 及损坏反例）。
- **原版上游工具链验证（`bpftool` / `libbpf` / `bpftrace`）**：
  ```sh
  python3 tests/workloads/bpf/build.py --help
  python3 tests/workloads/bpf/linux.py --help
  ```
- **内核 BTF 离线工具链**：默认由 `tools/build-pahole.py` 静态链接 `libdw`/`libelf`/`libbpf` 构建并缓存于 `build/tools/pahole/`；已有系统 `pahole` 时可传 `PAHOLE=pahole`。

</details>
