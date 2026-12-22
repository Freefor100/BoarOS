# BoarOS 接口行为与验证

应用收到系统调用的返回值后，还能检查文件里有哪些数据、哪个线程被唤醒、其他核能否继续访问旧映射。我们用同一程序在 BoarOS 和参考 Linux 上对照这些结果。对难以重复的并发和设备错误，再在宿主机控制操作顺序，观察失败后保留了哪些状态、哪些资源已经归还。

> 下文的通用开发测试命令以 [`main` 分支](https://github.com/Freefor100/BoarOS/tree/main)为准，AArch64 构建与测试也在该分支运行。`oscomp-compat` 上的双架构交付和本地评测命令见[比赛评测环境与启动流程](modules/oscomp-compat.md)。

---

## 代表性系统调用的执行与验证

### 跨核内存屏障

`membarrier` 用来协调多个处理器核的内存访问顺序。普通用户程序先调用 `syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0)` 为当前地址空间登记。需要同步时，再调用 `syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0)`。第二个参数选择操作，后两个参数是标志和目标核编号。这里请求同步共享当前地址空间的线程，无需指定单个核，两项都填零。未登记就请求该屏障，内核返回 `-EPERM`。无效命令或标志组合返回 `-EINVAL`。[参数检查](../kernel/syscall/membarrier.c)

调用核先执行本地屏障，再遍历当前地址空间的活动处理器核掩码选取远端目标，发布带单调代次的请求并发送核间中断（Inter-Processor Interrupt，IPI）。远端核执行屏障后立即确认该代次；调用核在等待所有目标核确认的同时也会响应其他核发来的屏障请求，从而防止双核互相请求屏障时发生死锁。单核环境下直接执行本地屏障即可完成；跨核取指同步命令 `MEMBARRIER_CMD_PRIVATE_EXPEDITED_SYNC_CORE` 当前返回 `-EINVAL`。 [跨核请求与确认](../kernel/syscall/membarrier.c) · [支持的命令](modules/kernel-syscall.md#24-跨核内存屏障membarrier283)

[定向验证程序](../tests/workloads/resource/linux_abi_wave1.c) 系统核对未登记调用、非法参数、重复登记及 `fork` 子进程继承语义；在至少双核环境下，将两个线程固定到不同处理器核，一核持续触发屏障的同时另一核并发发起全局与私有屏障，要求双方均成功返回且对端确认计数实际推进。[客机差分执行器](../tests/userland/linux-abi-wave1.py) 使用同一份 ELF 在 BoarOS 与参考 Linux 上执行双核对照。

### 用户态缺页处理

`userfaultfd(282)` 允许用户态监视线程接管指定虚拟地址区间的缺页事件。普通用户可通过 `UFFD_USER_MODE_ONLY` 仅接收用户态访存触发的缺页，省略该标志时内核校验 `CAP_SYS_PTRACE` 能力（缺失则返回 `-EPERM`）。应用通过 `UFFDIO_API` 完成能力协商后，使用 `UFFDIO_REGISTER` 登记按基页对齐的可写私有匿名映射区间（支持 `UFFDIO_REGISTER_MODE_MISSING`，其余模式返回 `-EINVAL`）。 [描述符创建与控制命令](../mm/userfaultfd.c) · [内存区域登记](../mm/vma.c)

工作线程访问尚未装入物理页的虚拟地址时，内核构造并记录包含故障地址与访问类型的缺页事件，在**释放地址空间锁之后**挂起该工作线程；同一页面的多个并发访问者共享同一事件通知。监视线程通过 `poll()` 等待事件就绪并用 `read()` 读取（非阻塞模式下无事件时返回 `-EAGAIN`），随后利用 `UFFDIO_COPY` 拷贝页面数据或利用 `UFFDIO_ZEROPAGE` 映射零页。内核在真正写入页表前二次重查登记状态与映射代次：若数据准备期间同一区间发生重登记，则返回 `-EAGAIN` 防止错位填页。监视线程可借助 `DONTWAKE` 标志批量填页后显式调用 `UFFDIO_WAKE` 唤醒等待者；解除登记或关闭最后一个文件描述符时，阻塞线程将被唤醒并重新检验映射。页写保护通知（WP）、次要缺页通知（MINOR）及向下扩展栈的登记尚待后续支持。 [内存管理实现](../mm/mm.c) · [缺页登记与生命周期](modules/kernel-mm.md)

[定向验证程序](../tests/workloads/resource/userfaultfd.c) 全面校验缺页地址精确度、多线程并发缺页唤醒、零页写入隔离性、解除登记/关闭描述符唤醒以及子进程通过继承的 `uffd` 跨越地址空间为父进程填页等场景，并经 [客机差分执行器](../tests/userland/linux-abi-wave1.py)（`--expect 'UFFD PASS'`）在启用 `CONFIG_USERFAULTFD` 的参考 Linux 上逐项核对。

### 文件同步与持久化

`write(fd, buf, len)` 成功时返回内核已接收的字节数。对普通文件的缓冲写入，返回时数据可能仍在页缓存中。`O_DIRECT` 改变数据经过缓存的方式，`O_SYNC` 则要求写入返回前完成相应同步。管道、套接字也能用 `write()`，它们的返回值说明本次接收了多少数据，无法据此判断对端是否已经读到。

对普通文件，`fsync(fd)` 请求同步文件数据和相关元数据，`fdatasync(fd)` 只要求同步数据及取回数据所必需的元数据。内核持有原打开文件对象的引用。即使另一线程关闭并复用这个描述符，正在执行的同步仍作用于原文件。只读打开的普通文件也能请求同步。无效描述符或仅供路径操作的 `O_PATH` 描述符返回 `-EBADF`，管道返回 `-EINVAL`。[文件同步入口](../fs/files/io.c) · [描述符检查](../fs/files/table.c) · [客机断言](../tests/userland/sync.h)

启用日志的 ext4 先写回相关脏页，再等待目标事务持久化。提交记录之前，内核先把该事务依赖的数据写入设备，并按设备的缓存模式等待必要的刷新完成。同步期间产生的新脏页可以留给后续写回。若写回、日志提交或设备刷新失败，调用者会收到相应错误，例如 `EIO` 表示输入输出失败。[写回与同步](../fs/vfs.c) · [事务等待](../fs/ext4_backend.c)

- **并发修改与错误传播。** `make test-page-cache-concurrency-host` 在设备返回完成通知前暂停一次刷新。[并发测试](../tests/host/page_cache_concurrency.c)在此期间写入新数据，再让旧版本的同步完成，检查新数据是否仍被标记为待写回。另一次测试让刷新返回输入输出错误，检查多个等待者是否都收到 `-EIO` 并离开等待队列。
- **断电崩溃一致性恢复**：`make test-lwext4-recovery-host` 在[日志事务的关键写入与刷新位置模拟掉电](../tests/host/lwext4-recovery.sh)，重新挂载镜像重放日志后检查新文件与目录要么原子共存且数据完整、要么同时不存在，并通过 `e2fsck -fn` 校验文件系统结构一致性。

---

## 一、四种验证方法

| 验证层级 | 核心技术手段 | 主要捕获的问题类型 |
| :--- | :--- | :--- |
| **1. 宿主机并发与故障注入** | 将被测内核代码链接进宿主测试程序，控制分配失败、设备返回错误和线程交错的时机 | 失败时引用未归还、旧数据丢失、等待通知遗失 |
| **2. 架构与多核验证** | 用系统模拟器（Quick Emulator，QEMU）启动三种架构的内核，按各自的页大小、中断控制器与处理器扩展检查 | 异常现场恢复、跨核地址转换失效、设备访问隔离 |
| **3. 与 Linux 对照** | 两套内核运行同一架构的相同程序，使用相同的初始磁盘 | 返回值宽度、错误码顺序、部分写入和信号返回行为 |
| **4. 用户程序与真实负载** | 执行 229 项用户态清单，在客机内编译软件，再运行跟踪工具和数据库 | 运行库初始化、并发缺页、写回与后台任务互相等待 |

---

## 二、各验证层级详解

### 2.1 宿主机并发交错与精确故障注入（`tests/host/`）

把缺页、锁、页缓存或文件系统事务代码直接链接到宿主测试程序后，就能安排某个线程在指定位置暂停。例如，先让写回线程选定旧数据，再允许另一线程写入同一页，就能检查旧请求完成时是否误清除了新数据的脏标记。

- **故障注入。** 在页分配、块设备读写或用户内存复制等指定位置返回错误。核对返回值、已完成的字节数、旧数据与资源引用，检查失败后的对象能否继续使用。
- **确定性并发交错**：利用宿主机多线程与显式握手屏障，稳定覆盖 `futex` 并发重排、共享映射并发打洞（`MADV_REMOVE`）、ext4 多目录并发创建与单方事务中止、锁序审计（开启 `LOCK_DEBUG=1`）以及四组“单核/多核 × 锁调试开关”组合矩阵。

### 2.2 三架构客机与多核组合压力验证

宿主测试可以控制并发次序。要检查处理器实际执行的页表操作、异常返回和设备中断，还需要在对应架构的 QEMU `virt` 客机上运行内核。

- **三架构基础与外设验证**：分别覆盖 RISC-V 64 / AArch64（4 KiB 基页、2 MiB 大页）与 LoongArch 64（16 KiB 基页、32 MiB 大页）的异常恢复、写时复制、浮点与向量寄存器现场切换，以及 PCI、内存映射输入输出（Memory-Mapped I/O，MMIO）和 MSI-X 中断路由。
- **AArch64 平台专项验证**：`make test-aarch64-boot` 覆盖从异常级别（Exception Level，EL）1 与 EL2（`virtualization=on`）引导，分别校验 512 MiB 与 1 GiB 内存配置；`make test-aarch64-smmuv3` 验证 SMMUv3 的 DMA 地址隔离与页表回收；`make test-aarch64-sme-context` 对照 Linux 检验可伸缩矩阵扩展（Scalable Matrix Extension，SME）寄存器现场、信号及 `ptrace` 调试接口（详见 [AArch64 平台手册](modules/aarch64-platform.md) 与 [扩展手册](modules/aarch64-extensions.md)）。
- **1～8 核 SMP 组合压测**：`tests/smp/` 在 1～8 核与 512 MiB / 1 GiB 内存组合下验证从核启停、每核就绪队列、实时与公平负载均衡、跨核 TLB 失效与页退休，并运行并发共享内存回收、管道/`futex` 取消及 SQLite 日志/WAL 恢复等组合压力测试。`make test-user-smp-composition-aarch64` 在 1、2、4、8 核上对 BoarOS 与参考 Linux 运行同一组合程序，比对并发缺页、跨核降权、进程时钟与 SQLite 重启一致性。

### 2.3 同程序 Linux 专题差分（`tests/diff-abi/`）

每个专题配备独立的验证程序与结构化结果清单。执行器从同一初始磁盘模板分别为 BoarOS 与参考 Linux 复制运行盘，执行同一份静态或动态编译的可执行文件，自动提取返回值、错误码、输出文本与关机后的磁盘文件状态进行逐项对比。例如 `make test-selected-abi-riscv` 专项核对跨页无效缓冲区下的部分向量写入前缀，`make test-sigreturn-boundary-riscv` 核对信号处理函数返回时的寄存器与掩码恢复边界（详见[专题对照指南](modules/differential-abi.md)）。

### 2.4 用户程序、客机内编译和跟踪工具

1. **229 项标准用户态检查清单（`tests/userland/inventory/`）**：
   - 包含 10 项 BusyBox 基础命令测试、107 项静态链接和 110 项动态链接的 musl `libc-test`，以及 2 个未经修改的上游 `libc-test` 批量运行脚本。每项以同一份 ELF 和相同初始磁盘在 BoarOS 与固定版本参考 Linux 上对照执行，严格比对退出状态、标准输出与标准错误。
   - 在 `main` 中，`make inventory-userland-aarch64` 默认使用 Cortex-A57、第三版通用中断控制器（Generic Interrupt Controller version 3，GICv3）、单核和 512 MiB 内存。`make test-user-smp-programs-aarch64` 默认使用 2、4、8 核，各为 512 MiB，从异常级别 1（Exception Level 1，EL1）启动。若要用 1 GiB 内存从异常级别 2（EL2）启动，可执行 `make test-user-smp-programs-aarch64 AARCH64_INVENTORY_ARGS='--memory 1G'`。执行器检查实际核数、各核运行用户线程的记录和关机时的资源回收。[运行配置](../tests/userland/inventory/run.py)
2. **客机内离线 C 编译（`make test-offline-c-riscv` 和 `make test-offline-c-aarch64`）**
   - 两套内核都在客机中使用 Alpine 的原生 C 工具链，完成预处理、编译、汇编、链接并运行 Lua 5.4.3。宿主机核对各阶段退出码、产物摘要和运行输出，并检查运行盘的一致性。临时文件系统上的构建使用单独的 `test-offline-c-tmpfs-riscv` 和 `test-offline-c-tmpfs-aarch64` 目标。
3. **未修改上游观测与调试工具**：
   - **原生 eBPF 工具链**：运行未经修改的 `bpftool`、`libbpf` 示例程序与 `bpftrace`，直接读取 BoarOS 内核通过 `pahole` 自生成的 `/sys/kernel/btf/vmlinux` 类型布局，并挂载套接字过滤与 `raw_syscalls` 系统调用跟踪点。
   - **进程调试与访问控制**：使用原生 **`strace 7.3`** 验证三架构 `ptrace` 系统调用拦截与寄存器集读写；使用真实 **`libacl`** 与 Linux 测试项目（Linux Test Project，LTP）`acl1` 验证扩展属性与访问控制列表继承及重启持久化。

### 真实应用验证了哪些操作

下面的场景均在 RISC-V 64 和 LoongArch 64 客机中完成。每一行给出实际执行的工作和判定完成的依据。不同应用使用各自的输入与配置。

| 应用与工作负载 | 如何判断完成 |
| --- | --- |
| Ninja 驱动 zlib 构建 | 在客机内完成编译、归档和链接。分别修改一个源文件和一个公共头文件，核对触发重建的步骤。每次生成新程序后运行上游示例，检查压缩和解压结果。 |
| Linux 内核原生构建 | 在八核客机中执行 `make defconfig` 生成默认配置，再用 `make -s -j8 AR=/usr/bin/ar vmlinux` 并行编译和链接内核。检查退出状态和产物长度，用 `readelf -h vmlinux` 核对产物的目标架构。 |
| 内存映射数据库（Lightning Memory-Mapped Database Manager，LMDB） | 四个进程以只读方式打开同一数据库并按键查询。另用游标遍历 40,960 条记录，逐条检查值的长度、开头的键和末字节。 |
| NATS 消息服务 | 客户端向同一主题连续发布带序号的消息。逐个核对订阅者收到的内容和顺序。另让一个订阅者暂停读取，恢复后核对积压消息。 |
| HAProxy 反向代理 | 宿主上的客户端通过虚拟网卡访问客机代理，由代理连接宿主上的上游服务。核对响应状态、长度、正文以及上游实际接收的请求数。短连接场景还要求每个请求都建立一条新的上游连接。 |

[性能对照](performance.md#六真实应用的性能对照)给出了测量版本、并发度和完成条件。一个应用的不同操作可能受不同机制限制。例如数据库按键查询主要访问少量页面，顺序遍历时还会连续触发文件装页和页表更新。

---

## 三、常用验证入口速查

| 验证层级 | 典型命令入口 | 验证内容 |
| :--- | :--- | :--- |
| **宿主并发与故障注入** | `make test-sync-host` / `make test-wait-host` / `make test-mm-pin-host` / `make test-ext4-backend-parallel-host` / `make test-bpf-host` | 锁序与并发交错、页固定借用、多核目录并行、eBPF 校验与 BTF 解析 |
| **三架构基础与驱动** | `make test-riscv` / `make test-loongarch` / `make test-aarch64-boot` / `make test-aarch64-shell` | RISC-V 64、LoongArch 64 与 AArch64 核心子系统与驱动回归 |
| **多核 SMP 验证** | `make test-user-smp-riscv` / `make test-user-smp-composition-riscv` / `make test-user-smp-composition-aarch64` | 真实用户态多核调度、跨核 TLB、并发缺页与多子系统组合压力 |
| **内核栈帧预算** | `make test-stack-usage` / `make test-stack-usage-la` / `make test-stack-usage-aarch64` | 核对编译器生成的单函数栈占用（AArch64 按 8 核生产内核实际栈、异常帧与保留空间校验） |
| **Linux 专题对照** | `make test-selected-abi-riscv` | 定位向量读写、映射、套接字及其它边界语义 |
| **用户程序与离线编译** | `make test-offline-c-riscv` / `make test-offline-c-aarch64` / `make inventory-userland-aarch64` | 在客机内编译 C 程序，运行用户态清单并比较结果 |

更多测试目录组织方式见 [测试目录说明](../tests/README.md)；各模块的定向测试入口收束在对应子系统文档末尾。
