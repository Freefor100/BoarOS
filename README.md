# BoarOS

<p align="center">
  <img src="assets/boaros_header.png" alt="BoarOS 吉祥物与字标" width="100%">
</p>

<p align="center">
  <a href="docs/modules/riscv-boot.md"><img src="https://img.shields.io/badge/RISC--V-64--bit%20Sv39-0369A1?style=for-the-badge&logo=riscv&logoColor=white" alt="RISC-V 64"></a>
  <a href="docs/modules/loongarch-boot.md"><img src="https://img.shields.io/badge/LoongArch-64--bit%20LA464-9F1239?style=for-the-badge" alt="LoongArch 64"></a>
  <a href="docs/modules/aarch64-platform.md"><img src="https://img.shields.io/badge/AArch64-64--bit%20EL1-047857?style=for-the-badge&logo=arm&logoColor=white" alt="AArch64"></a>
  <a href="docs/design.md"><img src="https://img.shields.io/badge/Kernel-Monolithic-059669?style=for-the-badge" alt="Monolithic Kernel"></a>
  <a href="docs/syscalls.md"><img src="https://img.shields.io/badge/Compatibility-Linux%20ABI-D97706?style=for-the-badge&logo=linux&logoColor=white" alt="Linux ABI Compatible"></a>
  <a href="docs/modules/riscv-smp.md"><img src="https://img.shields.io/badge/SMP-1~8%20Cores-6D28D9?style=for-the-badge" alt="SMP 1~8 Cores"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0-475569?style=for-the-badge" alt="License"></a>
</p>

---

## 项目简介

**BoarOS** 是一个面向 **RISC-V 64**、**LoongArch 64** 与 **AArch64** 的宏内核（Monolithic Kernel）操作系统。任务调度、虚拟内存、虚拟文件系统（Virtual File System，VFS）、网络协议栈与设备驱动均运行在内核态，通过**构建期静态绑定**共用同一套公共内核源码。内核主体使用 GNU C11 编写，启动、异常陷入与上下文切换等架构边界使用汇编，核心代码共 **528 个文件、约 20.2 万行**（不含第三方库与测试代码情况下，而且第三方库lwext4和lwIP也经过深度重构）。

BoarOS 以兼容 **Linux 应用二进制接口（Application Binary Interface，ABI）** 为目标之一——也就是说，未经重新编译的 Linux 用户态程序可以按 Linux 规定的系统调用号、寄存器参数布局、结构体格式与错误码规则直接运行在 BoarOS 上。当前在 QEMU `virt` 平台上支持 **1～8 核对称多处理（Symmetric Multiprocessing，SMP）**，在三个架构上分别接入 **289 个（RISC-V 64）／288 个（AArch64）／285 个（LoongArch 64）** 系统调用编号（详表与参数语义见[系统调用覆盖与语义索引](docs/syscalls.md)）。

### 真实软件生态与跨架构验证

- **标准运行库与工具生态**：三架构均支持运行基于 `musl` 或 `glibc` 的静态与动态链接可执行与可链接格式（Executable and Linkable Format，ELF）程序，已验证原版 **BusyBox、Lua、`strace`、原版 `bpftool` 与 `bpftrace`**；在 RISC-V 64 与 AArch64 客体机内已跑通离线原生 C 工具链（预处理、编译、汇编、链接、执行与完整构建 Lua 5.4.3）。
- **数据库与服务应用**：RISC-V 64 与 LoongArch 64 已运行 **Git、SQLite、DuckDB、RocksDB、PostgreSQL 与 NGINX**，覆盖工作树扫描、数据库事务与检查点、磁盘临时文件排序、后台文件归并和反向代理（见[真实应用的性能对照](docs/performance.md#六真实应用的性能对照)）；AArch64 已在 1～8 核上完成 229 项真实程序清单、动态 `musl`/`glibc` 跨核线程、SQLite 写前日志（Write-Ahead Logging，WAL）恢复、PCIe 设备多队列中断与系统内存管理单元第三版（System Memory Management Unit version 3，SMMUv3）隔离验证（见[AArch64 平台与中断](docs/modules/aarch64-platform.md)）。
- **内核syscall接口背后行为/承诺 对齐 Linux语义**：例如：
  - `brk()` 用于查询或调整进程堆顶地址，内核原始接口返回完整 64 位地址，扩展失败时返回原地址而非伪造新址；
  - 默认 `getrandom()` 会等到内核从硬件随机数设备或特权接口收集满 256 位可信熵后再输出随机字节；
  - 本机回环（目标ip是127.0.0.1:xxxx） 的 传输控制协议（Transmission Control Protocol，TCP）仍完整经过协议栈维护连接、确认（ACK）与重传、序号与窗口，同时可复用只读载荷引用、绕过虚拟网卡收发。

> [!NOTE]
> **面向读者与评审的推荐阅读路线**
> 1. **看整体架构**：[系统总体架构与核心设计](docs/design.md) — 三架构统一抽象、多核执行分工、两级分层锁序、安全回收与存储持久化边界。
> 2. **看接口语义**：[系统调用覆盖与语义索引](docs/syscalls.md) — 按分类查三架构系统调用号、C 原型、宏常量含义与错误码约定。
> 3. **看性能工程**：[性能工程与关键优化](docs/performance.md) — 从真实应用阶段出发的成本归因方法、核心数据路径优化与 Linux 对照数据。
> 4. **看验证体系**：[接口行为与验证](docs/verification.md) — 宿主并发故障注入、三架构客机测试、Linux 同程序差分对照与 229 项真实程序清单。
> 5. **看比赛交付**：全国大学生计算机系统能力大赛（OSComp）的双盘评测构建与赛题分析位于 `oscomp-compat` 分支；硬件开发板移植计划见[演进路线与待完成项](docs/goals.md)。

---

## 核心设计要点

| 领域 | 解决的问题与核心设计 |
| :--- | :--- |
| **三架构静态抽象** | RISC-V 64（4 KiB 页）、LoongArch 64（16 KiB 页）与 AArch64（4 KiB 页）在页表、中断控制器与总线机制上差异很大。BoarOS 通过 `include/arch/` 定义编译期契约，在链接阶段绑定具体实现，公共子系统零虚表开销共用同一套源码。 |
| **多核并发与锁序** | 就绪队列由各处理器核分别维护，互不重叠的地址区间可以并行处理缺页，ext4 可按目录并行处理操作，已建立的 TCP 连接由各自的归属核推进。需要同时保护多个对象时，内核按锁等级和同级对象顺序加锁，避免两个调用各持一把锁等待对方。RISC-V 和 LoongArch 可用 `LOCK_DEBUG=1` 检查原始锁的加锁顺序。 |
| **现代存储与网络 I/O** | 除 VirtIO 块/网卡/随机数设备外，三架构均接入原生高速外围组件互连（Peripheral Component Interconnect Express，PCIe）上的非易失性存储器高速接口（Non-Volatile Memory Express，NVMe）多队列存储与 Intel 82576（`igb`）网卡，支持扩展消息信号中断（Extended Message Signaled Interrupt，MSI-X）分核直达与 `io_uring` 异步输入输出环。 |
| **Linux 生态与可观测性** | 完整实现 7 类命名空间与控制组第二版（cgroup v2）资源限额，支持可写叠加文件系统（OverlayFS）、文件访问监控（`fanotify` / `inotify`）、原生大页与透明大页、共享收包环（`TPACKET_V3`）及扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）；内核从自身调试信息自动生成 BPF 类型格式（BPF Type Format，BTF）供 `bpftool` 与 `bpftrace` 直接读取，诊断构建提供 `/proc/boaros_cost` 拆解执行与等待耗时。 |
| **多层次验证闭环** | 宿主机单元测试直接编译生产内核代码并注入确定性并发交错与内存/磁盘故障；Linux 差分测试在 BoarOS 与固定版本 Linux 上运行完全相同的二进制和磁盘镜像，逐条比对返回值、输出数据与关机后的磁盘一致性。 |

### 从三个典型接口看 BoarOS 的语义保证

不熟悉 Linux 进阶系统调用的读者，可以从下面三个代表性接口快速了解 BoarOS 对并发、缺页和断电持久化的处理方式（详细实现与断言见[接口行为与验证](docs/verification.md)）：

| 系统调用 | 它解决什么问题 | BoarOS 给应用的保证与验证结果 |
| :--- | :--- | :--- |
| [`membarrier()`](docs/verification.md#跨核内存屏障)<br>（跨核内存屏障） | 多核无锁数据结构中，读端希望省去每次读取时的昂贵内存屏障，改由写端在更新状态前要求所有相关处理器核统一执行一次内存屏障。 | 私有加速模式要求先为当前地址空间登记，否则返回 `EPERM`（权限/前提不足）；调用成功返回时，目标核已实际执行内存屏障并回复确认。双核并发双向发起屏障不会互相死锁。 |
| [`userfaultfd()`](docs/verification.md#用户态缺页处理)<br>（用户态缺页处理） | 虚拟机热迁移或按需解压等场景中，应用希望自己决定“缺页时填入什么内容”，而不是由内核直接填零页。 | 应用登记私有匿名区间后，工作线程触碰未装入页面时暂停，监视线程通过 `poll()` / `read()` 收到缺页地址，再用 `UFFDIO_COPY` 或 `UFFDIO_ZEROPAGE` 填入内容并唤醒等待者；支持跨进程继承描述符为原地址空间填页。 |
| [`fsync()` / `fdatasync()`](docs/verification.md#文件同步与持久化)<br>（文件落盘同步） | 普通 `write()` 返回仅表示数据进入内存页缓存，断电仍可能丢失；数据库提交事务时必须确认数据和必要元数据真正落到持久存储。 | 在启用日志的 ext4 上，调用会推动对应脏页写回、等待目标日志事务提交完成并等待块设备完成缓存刷新（`FLUSH`）；宿主故障注入测试验证暂停刷新时调用保持阻塞、刷新失败时返回 `EIO`、模拟断电后重放日志文件系统一致。 |

---

## 内核总体架构

下图展示 BoarOS 从用户空间到三架构陷入入口、共用内核子系统、设备驱动与硬件平台的完整分层：

- **系统调用**由用户程序执行专用陷入指令（RISC-V `ECALL`、LoongArch `SYSCALL`、AArch64 `SVC`）触发，经参数提取与安全过滤后进入公共分派器；
- **缺页异常**由处理器取指或访存触发，交由虚拟内存管理子系统完成按需装页、写时复制或用户态缺页通知；
- **硬件中断**分为两类：本地定时器与核间中断（Inter-Processor Interrupt，IPI）由各自目标核接收；外设传统引脚中断送往 0 号核，而支持 MSI-X 的现代 PCIe 设备（NVMe、VirtIO-PCI 多队列、`igb` 网卡）可直接将队列完成中断投递到指定处理器核。

![BoarOS 三架构内核总体架构图](assets/kernel-architecture.svg)

---

## 核心子系统概览

### 1. 三架构抽象与平台适配
- **RISC-V 64（RV64GC / Sv39）**：运行在监管者模式（Supervisor Mode，S-Mode），由 OpenSBI 固件提供定时器编程、从核启动（Hart State Management，HSM）与远程地址转换缓存刷新（Remote Fence，RFENCE）；采用 4 KiB 基页与 2 MiB 原生大页，支持 F/D 双精度浮点与向量扩展（RISC-V Vector，RVV）现场切换；支持扁平设备树（Flattened Device Tree，DTB）上的 VirtIO 内存映射输入输出（Memory-Mapped I/O，MMIO）设备以及 PCIe 上的 NVMe / `igb` 设备，支持平台级中断控制器（Platform-Level Interrupt Controller，PLIC）与高级中断架构（Advanced Interrupt Architecture，AIA）分核 MSI-X。
- **LoongArch 64（LA464）**：运行在核心特权级（Privilege Level 0，PLV0），采用 16 KiB 基页与 32 MiB 原生大页，提供软件转换后备缓冲器（Translation Lookaside Buffer，TLB）重填与核间中断同步；支持浮点及 LSX / LASX 向量上下文切换；通过 PCIe 枚举现代 VirtIO-PCI、NVMe 与 `igb` 设备，支持扩展输入输出中断控制器（Extended I/O Interrupt Controller，ExtIOI）引脚中断与分核 MSI-X。
- **AArch64（Armv8-A / Cortex-A57 · `max`）**：支持从异常级别（Exception Level，EL）2 降级或直接从 EL1 进入，采用 39 位虚拟地址、4 KiB 基页与 2 MiB 原生大页及硬件广播 TLB 失效；支持第二/三版通用中断控制器（GICv2 / GICv3）、中断转换服务（Interrupt Translation Service，ITS）分核 MSI-X 与 SMMUv3 第二阶段直接内存访问（Direct Memory Access，DMA）隔离；接入 PL011 串口、PL031 实时时钟、VirtIO-MMIO/PCI、NVMe 与 `igb` 网卡，并支持内存标记扩展（Memory Tagging Extension，MTE）、指针认证（Pointer Authentication，PAuth）、分支目标识别（Branch Target Identification，BTI）、可伸缩向量/矩阵扩展（SVE2.1 / SME2.1）、受保护控制栈（Guarded Control Stack，GCS）与性能监控单元第三版（Performance Monitoring Unit version 3，PMUv3）。
- **用户态虚拟动态共享对象（Virtual Dynamic Shared Object，vDSO）**：三架构均向每个用户进程映射一段只读共享代码与时钟数据页，使 `clock_gettime()` 等高频时钟查询无需陷入内核即可完成，同时为信号处理函数提供安全的 `rt_sigreturn` 返回跳板。

### 2. 任务调度、多核 SMP、命名空间与同步原语
- **多策略每核就绪队列**：每颗核维护独立就绪队列。普通任务（`SCHED_OTHER` / `SCHED_BATCH` / `SCHED_IDLE`）按虚拟运行时间组织在阿德尔松-韦利斯和兰迪斯平衡树（Adelson-Velsky and Landis Tree，AVL 树）中，并用亲和性子树位图实现 O(log N) 跨核窃取；实时任务（`SCHED_FIFO` / `SCHED_RR`）按 1～99 优先级分桶并支持全局实时带宽限流；同时支持截止期限调度（`SCHED_DEADLINE`）。
- **无锁快路径等待与 Futex**：等待原语使用原子代次令牌避免唤醒前休眠竞态；快速用户空间互斥锁（Fast Userspace Mutex，Futex）让无竞争锁留在用户态，竞争时支持多地址等待（`futex_waitv`）、队列重排、健壮锁退出清理、优先级继承（Priority Inheritance，PI）以及新版 `futex2`（`futex_wake` / `futex_wait` / `futex_requeue`）。
- **容器隔离与安全边界**：完整实现 **7 类命名空间**（挂载 `mnt`、主机名与域名 `uts`、进程间通信 `ipc`、进程号 `pid`、网络 `net`、用户 `user`、控制组 `cgroup`），支持 `clone` / `clone3` / `unshare` / `setns` 与 `nsfs` 绑定挂载；支持控制组第二版（`pids`、`cpu`、`memory` 祖先限额）、凭据与能力集（Capabilities）、安全计算模式（Secure Computing Mode，seccomp）及用户态通知、标准/实时信号、核心转储与进程调试跟踪（`ptrace`）。

### 3. 现代虚拟内存管理（Virtual Memory Management，VMM）
- **两级物理与内核堆分配**：底层伙伴分配器（Buddy Allocator）管理连续物理页帧与多阶大页，上层对象分配器（Slab）按尺寸分档管理内核小对象。
- **三层并发与区间认领（`range_claim`）**：地址空间通过外层操作读写锁、活动地址区间登记与虚拟内存区域（Virtual Memory Area，VMA）读写锁协作，使多线程在不重叠地址区间上的匿名映射、缺页与解除映射可以真正并发推进。
- **按需调页、写时复制、大页与特殊内存**：支持代码段与文件映射按需装页与 64 KiB 窗口批量预装、`fork` 后私有页写时复制（Copy-on-Write，CoW）、原生大页（`MAP_HUGETLB`、`hugetlbfs`、`memfd_create(MFD_HUGETLB)`）与匿名透明大页（`MADV_HUGEPAGE` / `MADV_COLLAPSE`）、内存锁定（`mlock`）、用户态缺页处理（`userfaultfd`），以及从内核直映撤除的秘密内存（`memfd_secret`）。
- **跨核 TLB 一致性与直接用户拷贝**：解除映射或降权时先将退役页记入退休批次，待相关核完成 TLB 失效后再批量释放；RISC-V 与 AArch64 在本核用户拷贝中借助异常表直接访问用户虚拟地址，省去逐页查软件页表的开销。

### 4. 虚拟文件系统（VFS）与存储持久化
- **清晰的对象分层**：严格分离目录项（dentry，路径名称）、索引节点（inode，元数据与文件本体）、挂载视图（mount，只读/禁止执行等挂载属性）与打开文件描述（Open File Description，OFD，共享偏移与打开状态），保证文件删除后已打开句柄仍可读写、`dup` / `fork` 继承的描述符共享位置。
- **16 种文件系统与现代挂载接口**：支持挂载 **ext4、ext3、ext2、OverlayFS、FAT32/VFAT、tmpfs、devtmpfs、procfs、sysfs、devpts、tracefs、bpffs、cgroup2、mqueue、hugetlbfs**，以及用于命名空间持久化的内部 **`nsfs`**。支持可写叠加文件系统（OverlayFS）、POSIX 访问控制列表（Access Control List，ACL）、扩展属性（xattr）、文件句柄重打开（`name_to_handle_at` / `open_by_handle_at`）、文件访问监控（`fanotify` / `inotify`），以及 Linux 新版挂载接口（`fsopen` / `fsconfig` / `fsmount` / `statmount` / `listmount`）。
- **ext4 并发、日志持久化与异步 I/O**：文件缓冲读写与 `mmap` 共用页缓存；启用日志的 ext4 在空洞写入前预留数据块与区段树元数据空间，写回时按连续区段分配并支持多核目录级读写锁；支持原生 Linux 异步输入输出（Asynchronous I/O，AIO）与共享提交/完成环 **`io_uring`**（支持 51 种操作码、固定文件/缓冲区与 NVMe 设备直通命令）。

### 5. 多核网络协议栈、eBPF 与可观测性
- **双栈协议与多核 TCP 分片**：基于 `lwIP` 支持 IPv4 与 IPv6 的 TCP、用户数据报协议（User Datagram Protocol，UDP）、无状态地址自动配置（Stateless Address Autoconfiguration，SLAAC）、组播（IGMPv2 / MLDv1）与原始 ICMP / IGMP 套接字。已建立的 TCP 连接按四元组分片至归属核，用户拷贝与阻塞留在调用核；支持批量取包、纯确认报文（Acknowledgment，ACK）合并、IPv4 直连路由快照与本机回环零复制直交。
- **扩展套接字、零拷贝接收与网络隔离**：支持本地域套接字（`AF_UNIX`，可传递文件描述符与进程凭据）、链路层共享收包环（`AF_PACKET` + `TPACKET_V3`）、网络命名空间与虚拟以太网对（Virtual Ethernet Pair，veth）、`rtnetlink` 运行时配置，以及 Intel 82576（`igb`）配合 `io_uring` 的 TCP 零拷贝接收（`IORING_OP_RECV_ZC`）。
- **原生 eBPF、BTF 与性能归因**：三架构共用静态校验器与每核解释器，支持多种 Map 与环形缓冲区（RingBuf），可挂载套接字过滤与系统调用/调度/块设备跟踪点；构建时用 `pahole` 从内核调试信息生成 `/sys/kernel/btf/vmlinux` 供 `bpftool` / `bpftrace` 使用；支持 `perf_event_open`（含 AArch64 PMUv3 硬件计数与断点采样）及诊断构建的 `/proc/boaros_cost` 细粒度阶段计时。

---

## 三架构平台特性对比

| 特性维度 | RISC-V 64 | LoongArch 64 | AArch64 |
| :--- | :--- | :--- | :--- |
| **处理器架构与特权级** | RV64GC（Sv39）· S-Mode | LoongArch 64（LA464）· PLV0 | Armv8-A（Cortex-A57 / `max`）· EL1（兼容 EL2 启动） |
| **引导方式** | OpenSBI 固件引导 | QEMU `-kernel` 直接引导 | QEMU `-kernel` + 设备树引导 |
| **页表与页大小** | 3 级页表 · 4 KiB 基页 / 2 MiB 大页 | 3 级页表 · 16 KiB 基页 / 32 MiB 大页 | 3 级页表（39 位 VA）· 4 KiB 基页 / 2 MiB 大页 |
| **多核 SMP 与 TLB 同步** | 1～8 核 · OpenSBI HSM + RFENCE | 1～8 核 · IOCSR 邮箱 + 软件 TLB 重填 + IPI | 1～8 核 · PSCI `CPU_ON` + 硬件广播 `TLBI ...IS` |
| **外设总线与设备** | DTB VirtIO-MMIO + PCIe（NVMe / `igb`） | PCIe（现代 VirtIO-PCI / NVMe / `igb`） | DTB VirtIO-MMIO + PCIe（VirtIO / NVMe / `igb`） |
| **中断控制器与 MSI-X** | PLIC 引脚中断 · AIA（APLIC/IMSIC）分核 MSI-X | ExtIOI 引脚中断 · 分核 MSI-X（至多 4 核） | GICv2 / GICv3 · ITS 分核 MSI-X |
| **DMA 隔离与串口/时钟** | NS16550A 串口 · 架构计时器 + Goldfish RTC | NS16550A 串口 · 片上恒频时钟 + 硬件 RTC | **SMMUv3** 设备页表隔离 · PL011 串口 · PL031 RTC |
| **扩展指令与硬件特性** | F/D 浮点 · RVV 向量 · `riscv_hwprobe` | FPU · LSX / LASX 向量 | 浮点/SIMD · MTE · PAuth · BTI · SVE2.1 · SME2.1 · FP8 · MOPS · GCS · PMUv3 |
| **系统调用与验证环境** | 289 个 · QEMU `virt`（实板待适配） | 285 个 · QEMU `virt`（实板待适配） | 288 个 · QEMU `virt`（EL1 / EL2） |

---

## 快速上手

### 方式一：一键编译并启动交互式命令行

在 Linux 宿主机安装好目标架构交叉编译器与 QEMU 后（详细依赖与安装步骤见[工具链与开发环境指南](docs/toolchain.md)），一条命令即可完成内核编译、ext4 根盘制作与虚拟机启动：

```sh
# 1. RISC-V 64 交互式 Shell
make shell-riscv

# 2. LoongArch 64 交互式 Shell
make shell-loongarch QEMU_LOONGARCH64=qemu-system-loongarch64

# 3. AArch64 日常启动。验证多核调度时使用四核
make shell-aarch64
make AARCH64_CPUS=4 shell-aarch64
```

> [!TIP]
> - 首次构建根盘会自动拉取固定版本的 Alpine 静态 BusyBox 并生成 `build/rootfs/<arch>.img`，后续启动自动复用盘内数据。
> - 默认离线编译仓库附带的 `pahole`（缓存于 `build/tools/pahole/`）以生成内核 BTF；若宿主机已安装 `pahole`，可追加 `PAHOLE=pahole` 跳过编译。
> - 启动后看到 `Please press Enter to activate this console.` 按回车进入 `/ #`，可执行 `uname -a`、`cat /proc/cpuinfo`、`zcat /proc/config.gz`、`ps` 等命令，输入 `poweroff -f` 安全卸载磁盘并关机。

### 常用构建选项与虚拟机参数

BoarOS 将配置明确拆分为**编译期内核配置**与**运行期 QEMU 启动参数**两层，常用默认值集中在 [`config/default.mk`](config/default.mk)（三架构默认均构建单核内核），可在 `make` 命令行按需覆盖：

| 架构 | 编译期内核配置（决定镜像能力与核数上限） | 运行期 QEMU 参数（决定虚拟机呈现的硬件） |
| :--- | :--- | :--- |
| **RISC-V 64** | `SMP=1 SMP_CPUS=4 USER_SMP=1`（4 核用户态 SMP）<br>`LOCK_DEBUG=1`、`COST_DIAGNOSTICS=1` | `QEMU_MEMORY=1G`、`QEMU_RISCV_FIRMWARE=default`<br>（高级特性见[工具链与参数选型指南](docs/toolchain.md#五构建配置与-qemu-启动参数选型指南)） |
| **LoongArch 64** | `LA_SMP=1 LA_SMP_CPUS=4`（4 核用户态 SMP）<br>`LOCK_DEBUG=1`、`COST_DIAGNOSTICS=1` | `QEMU_MEMORY=1G`、`QEMU_LOONGARCH64=...` |
| **AArch64** | `AARCH64_CPUS=1\|2\|4\|8`（多核默认启用用户态 SMP） | 日常用 Cortex-A57、GICv2、1 GiB、单队列 MMIO 根盘。[按验证目标选择启动配置](docs/toolchain.md#42-按验证目标启动) |

> [!NOTE]
> **核数上限与 QEMU `-smp` 的配合关系**：编译期选项决定内核镜像最多支持几颗处理器（进入系统后可用 `zcat /proc/config.gz` 查看 `CONFIG_SMP` / `CONFIG_NR_CPUS`），QEMU 的 `-smp` 决定虚拟机实际创建几颗处理器（可用 `cat /proc/cpuinfo` 查看在线核）。`make shell-aarch64` 由 `AARCH64_CPUS` 同时联动内核容量与 `-smp`；而 `make shell-riscv` 与 `make shell-loongarch` 固定以 `-smp 1` 启动，多核启动请参考下方“方式三”或[构建与 QEMU 选型指南](docs/toolchain.md#五构建配置与-qemu-启动参数选型指南)。

### 方式二：在 Docker 容器中构建与启动

仓库根目录的 [Dockerfile](Dockerfile) 预装了 **RISC-V 64 与 LoongArch 64** 交叉工具链、QEMU 与 `pahole`（AArch64 环境搭建见[工具链指南](docs/toolchain.md#四aarch64-开发环境配置)）：

```sh
# 1. 构建开发镜像
docker build --platform linux/amd64 -t boaros-dev .

# 2. 挂载仓库并启动交互式 Shell（将 shell-riscv 换为 shell-loongarch 可启动龙芯平台）
docker run --rm -it --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/workspace" \
  boaros-dev make -j4 shell-riscv
```

### 方式三：仅编译内核或手动指定虚拟机参数

```sh
make                 # 编译 RISC-V 64 内核 -> kernel-rv
make kernel-la       # 编译 LoongArch 64 内核 -> kernel-la
make kernel-aarch64  # 编译 AArch64 内核 -> build/aarch64/Image
```

<details>
<summary>展开查看：手动指定工具链路径、多核构建与完整 QEMU 启动命令</summary>

在仓库根目录执行以下任一组命令，中间产物与根盘保存在对应的 `build/manual-*` 目录中。

**RISC-V 64（多核可追加 `SMP=1 USER_SMP=1 SMP_CPUS=4` 并同步调整 `-smp 4`）：**

```sh
cross=riscv64-elf-
rv_ld=riscv64-linux-gnu-ld
qemu=qemu-system-riscv64
out="$PWD/build/manual-riscv"

make -j"$(nproc)" CROSS_COMPILE="$cross" RV_VDSO_LD="$rv_ld" \
  INIT_CONFIG=config/init.json BUILD_DIR="$out/obj" KERNEL_RV="$out/kernel-rv" "$out/kernel-rv"
python3 -B tools/mkrootfs.py riscv64 "$out/root.img"

"$qemu" -machine virt -bios default -kernel "$out/kernel-rv" \
  -m 1G -smp 1 -nographic -no-reboot -nic none \
  -drive "file=$out/root.img,format=raw,if=none,id=root" \
  -device virtio-blk-device,drive=root
```

**LoongArch 64（多核可追加 `LA_SMP=1 LA_SMP_CPUS=4` 并同步调整 `-smp 4`）：**

```sh
cross=loongarch64-unknown-linux-gnu-
qemu=qemu-system-loongarch64
out="$PWD/build/manual-loongarch"

make -j"$(nproc)" LA_CROSS_COMPILE="$cross" \
  INIT_CONFIG=config/init.json LA_BUILD="$out/obj" KERNEL_LA="$out/kernel-la" "$out/kernel-la"
python3 -B tools/mkrootfs.py loongarch64 "$out/root.img"

"$qemu" -machine virt -cpu la464 -kernel "$out/kernel-la" \
  -m 1G -smp 1 -nographic -no-reboot -nic none \
  -drive "file=$out/root.img,format=raw,if=none,id=root" \
  -device virtio-blk-pci,drive=root,disable-legacy=on
```

**AArch64（与 `make shell-aarch64` 相同的基础配置）**

```sh
out="$PWD/build/manual-aarch64"

make -j"$(nproc)" AARCH64_CROSS_COMPILE=aarch64-linux-gnu- \
  AARCH64_CPUS=1 AARCH64_BUILD="$out/obj" kernel-aarch64
python3 -B tools/mkrootfs.py aarch64 "$out/root.img"

qemu-system-aarch64 -machine virt,gic-version=2,mte=off,iommu=none -cpu cortex-a57 \
  -kernel "$out/obj/Image" -m 1G -smp 1 -nographic -no-reboot \
  -global virtio-mmio.force-legacy=off \
  -drive "file=$out/root.img,format=raw,if=none,id=root" \
  -device virtio-blk-device,drive=root,num-queues=1 \
  -netdev user,id=net,net=10.77.0.0/24,host=10.77.0.1 -device virtio-net-device,netdev=net \
  -object rng-random,id=entropy,filename=/dev/urandom -device virtio-rng-device,rng=entropy
```

验证多核调度时，将构建参数改为 `AARCH64_CPUS=4`，并将 QEMU 参数改为 `-smp 4`。根盘仍使用一条请求队列，完成中断由启动核处理。验证分核中断、设备隔离或处理器扩展时，按目标选择配置。 [AArch64 启动指南](docs/toolchain.md#42-按验证目标启动)

</details>

---

## 仓库目录结构

```text
BoarOS/
├── arch/            # 三架构底层实现（启动汇编、陷入入口、上下文切换、MMU、向量与安全扩展）
│   ├── riscv/       # RISC-V 64（Sv39、OpenSBI、PLIC/AIA、VirtIO-MMIO、直接用户拷贝、RVV）
│   ├── loongarch/   # LoongArch 64（16 KiB 三级页表、软件 TLB 重填、IPI、LSX/LASX）
│   └── aarch64/     # AArch64（EL1/EL2、39 位页表、MTE/PAuth/BTI/SVE/SME/GCS/PMU/hwdebug）
├── platform/        # 平台硬件初始化与中断/IOMMU 路由（GICv2/v3/ITS、SMMUv3、三架构 PCIe）
├── kernel/          # 内核公共核心（启动、调度器、系统调用、BPF、信号、时钟、命名空间、页帧分配）
│   ├── sched/       # SMP 多策略调度器、每核就绪队列、分层锁、Futex、cgroup v2、核心转储
│   ├── syscall/     # Linux 系统调用统一分发、io_uring/zcrx、AIO、rseq、membarrier、keys
│   └── bpf/         # eBPF/cBPF 校验器、每核解释器、Map/RingBuf、BTF 与 perf/tracepoint
├── mm/              # 虚拟地址空间、VMA、range_claim 并发、缺页、大页、userfaultfd、secretmem、Slab
├── fs/              # VFS、统一页缓存、ext4/3/2、OverlayFS、FAT32、tmpfs、procfs、sysfs、cgroup2、loop
├── net/             # 多核 TCP 分片、Socket 端点、AF_UNIX、TPACKET_V3、网络命名空间、rtnetlink、lwIP 适配
├── drivers/         # 外设驱动（VirtIO 块/网卡/RNG、NVMe PCIe、Intel 82576 igb、16550A 串口）
├── vdso/            # 内嵌用户态 vDSO（时钟快路径与信号返回蹦床）
├── include/         # 内核公共头文件、架构静态抽象契约（include/arch/）与 Linux UAPI 定义
├── config/          # 集中构建默认配置（default.mk）与默认首个用户进程启动配置（init.json）
├── lib/             # 独立内核基础库函数
├── third_party/     # 第三方开源组件源码（lwext4、lwIP、离线 pahole/elfutils 归档）
├── tests/           # 宿主并发与故障注入、三架构客机测试、Linux 专题差分对照与真实程序清单
├── tools/           # 根盘制作、BTF 嵌入、配置生成、离线 pahole 与 strace 构建脚本
└── docs/            # 架构设计、性能优化、验证体系、系统调用索引与 70+ 篇子系统手册
```

---

## 文档导航

| 文档 | 核心内容 |
| :--- | :--- |
| **[系统总体架构与核心设计](docs/design.md)** | 三架构构建期静态抽象、多核执行与 MSI-X 中断分工、两级锁序模型、跨核安全回收与持久化边界 |
| **[系统调用覆盖与语义索引](docs/syscalls.md)** | 三架构 289 / 288 / 285 个系统调用的编号、C 原型、宏常量含义、支持边界与错误码 |
| **[性能工程与关键优化](docs/performance.md)** | 内置成本归因方法、核心数据路径优化，以及数据库、文件系统与网络的 Linux 对照案例 |
| **[接口行为与验证](docs/verification.md)** | 代表性接口的语义保证、宿主故障注入、三架构客机测试、Linux 差分对照与 229 项真实程序验证 |
| **[完整文档中心](docs/README.md)** | 全仓库 70+ 篇子系统技术手册、机制专题与验证工具的分类索引 |
| **[工具链与开发环境指南](docs/toolchain.md)** | RISC-V 64 / LoongArch 64 / AArch64 交叉工具链、QEMU 配置、离线 `pahole` 与 Docker 开发镜像 |
| **[演进路线与待完成项](docs/goals.md)** | 多核并发深化方向、Linux 特性边界缺口与实板移植计划（VisionFive 2 / 龙芯 2K1000LA） |
| **[第三方来源与许可](docs/third-party.md)** | 随仓库分发的组件、用于验证的上游应用及开发参考资料清单 |
| **[参与开发与贡献指南](CONTRIBUTING.md)** | 编码风格、测试约定、文档规范与 Git 提交格式 |
