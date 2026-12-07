# BoarOS 文档中心

本页面汇总 BoarOS 的全部架构设计文档、系统调用手册、性能优化专题、验证体系说明与 50+ 篇子系统技术手册。文档按阅读深度分为**推荐阅读路线**、**核心支柱文档**、**子系统技术手册**与**专题剖析与实验工具**四个层次。

---

## 推荐阅读路线

- **通用内核与快速启动**见 [main 分支说明](https://github.com/Freefor100/BoarOS/tree/main)。
- **官方评测**见[分支主页](../README.md)、[评测环境适配](modules/oscomp-compat.md)与[测例问题](learning/oscomp-test-issues.md)。
- **核心设计与工程主线（推荐按序阅读）**：
  1. [系统总体架构与核心设计](design.md) — 三架构构建期静态绑定、多核与中断分工、两级分层锁序、安全回收与存储持久化边界
  2. [系统调用覆盖与语义索引](syscalls.md) — 查阅三架构 289 / 288 / 285 个系统调用的编号、C 原型、宏含义与错误码
  3. [性能工程与关键优化](performance.md) — 内置成本归因方法、核心数据路径优化与数据库/网络/文件系统的 Linux 对照案例
  4. [接口行为与验证](verification.md) — 从跨核内存屏障、用户态缺页和文件同步看接口语义保证与四层验证闭环
- **环境搭建与参与开发**：阅读[工具链与开发环境指南](toolchain.md)与[参与开发与贡献指南](../CONTRIBUTING.md)。

---

## 核心支柱文档

| 文档 | 核心主题 |
| :--- | :--- |
| **[评测分支主页](../README.md)** | 双架构交付、评测镜像与本地运行入口 |
| **[系统总体架构与核心设计](design.md)** | 三架构构建期绑定、多核执行与 MSI-X 中断分工、Rank 1～64 两级锁序、对象生命周期与页缓存持久化 |
| **[系统调用覆盖与语义索引](syscalls.md)** | 按分类、名称与调用号索引三架构全部已接入系统调用及十篇分卷语义说明 |
| **[性能工程与关键优化](performance.md)** | 内置成本归因框架、调度/内存/存储/网络核心数据路径优化与真实负载对照 |
| **[接口行为与验证](verification.md)** | 代表性接口的权限、执行与错误处理，宿主故障注入、三架构客机、Linux 差分对照与 229 项真实程序验证 |
| **[工具链与开发环境指南](toolchain.md)** | RISC-V 64 / LoongArch 64 / AArch64 交叉工具链、QEMU 配置、离线 `pahole` 与 Docker 开发镜像 |
| **[演进路线与待完成项](goals.md)** | 多核并发深化方向、尚未实现的 Linux 功能缺口、AArch64 待推进项与实板移植计划 |
| **[第三方来源与许可](third-party.md)** | 随仓库分发的开源组件、验证用上游程序与规范参考资料 |

---

## 子系统技术手册

### 1. 三架构引导、硬件抽象与外设驱动
- **[RISC-V 64 引导机制](modules/riscv-boot.md)**：OpenSBI 固件接管、早期 Sv39 页表建立与高半区内核跳转。
- **[RISC-V 64 根盘启动](modules/riscv-root-boot.md)**：VirtIO 块设备探测、ext4 根文件系统挂载与首个用户进程引导。
- **[RISC-V 64 多核对称多处理（Symmetric Multiprocessing，SMP）执行](modules/riscv-smp.md)**：从核唤醒（OpenSBI HSM）、核间中断（Inter-Processor Interrupt，IPI）、跨核执行边界与压力组合验证。
- **[RISC-V 64 硬件定时器](modules/riscv-timer.md)**：每核架构计时器编程、SBI 期限设置与事件缓存复用。
- **[LoongArch 64 启动与多核](modules/loongarch-boot.md)**：LA464 16 KiB 页表、PCIe 枚举、从核 IOCSR 邮箱引导与根盘启动。
- **[AArch64 平台架构、内存管理、中断与设备隔离](modules/aarch64-platform.md)**：EL1/EL2 引导、39 位分页与地址空间标识符（ASID）、GICv2/GICv3 与 ITS 分核 MSI-X、SMMUv3 DMA 隔离、PL011/PL031 及 1～8 核 SMP。
- **[AArch64 处理器安全与计算扩展](modules/aarch64-extensions.md)**：TBI 带标签地址、内存标记扩展（MTE）、指针认证（PAuth）、分支目标识别（BTI）、受保护控制栈（GCS）、SVE2.1 / SME2.1、FP8、MOPS、PMUv3 与硬件调试。
- **[扁平设备树（Flattened Device Tree，DTB）与物理内存探测](modules/dtb-memory.md)**：设备树只读解析、可用物理内存区间与保留区处理。
- **[全局唯一标识分区表（GUID Partition Table，GPT）解析](modules/gpt.md)**：磁盘分区表校验、分区偏移与块设备分区视图映射。
- **[共用 VirtIO 传输层与分裂队列框架](modules/virtio-framework.md)**：分裂虚拟队列（Split Virtqueue）、内存映射输入输出（Memory-Mapped I/O，MMIO）与外设组件互连（PCI）传输抽象。
- **[VirtIO 块设备与通用块层](modules/virtio-block.md)**：三架构单/多队列块请求提交、扇区读写、范围清零、`FLUSH` 持久化屏障、回环设备（`loop`）与 SMMUv3 适配。
- **[NVMe PCIe 存储与三架构 MSI-X 中断路由](modules/nvme-pci.md)**：三架构 PCIe 枚举与分核 MSI-X（RISC-V AIA/IMSIC、LoongArch ExtIOI、AArch64 GICv3 ITS）、NVMe 多队列提交完成优化、超时复位与 `io_uring` 直通命令。
- **[VirtIO 网卡与以太网数据路径](modules/virtio-net.md)**：收发双环管理、描述符批量发布、中断收敛与链路配置。
- **[VirtIO 硬件随机数驱动](modules/virtio-rng.md)**：硬件熵源接入与内核随机池补熵机制。
- **[通用 NS16550 串口传输与终端接入](modules/riscv-uart-tty.md)**：RISC-V / LoongArch 串口中断驱动与双源公平控制台收发。

### 2. 异常陷入、系统调用、安全过滤与可观测性
- **[RISC-V 陷入与异常分发](modules/riscv-trap.md)**：用户态与内核态陷入切换、寄存器现场保存恢复与异常分流。
- **[RISC-V 浮点与向量上下文](modules/riscv-fpu.md)**：F/D 双精度浮点延迟切换、RVV 向量扩展与信号浮点上下文。
- **[LoongArch 浮点与 SIMD 向量](modules/loongarch-fpu.md)**：LA464 浮点及 LSX / LASX 向量指令集状态切换。
- **[Linux 系统调用统一分派与通用接口](modules/kernel-syscall.md)**：三架构系统调用分发、高频标量快路径、原生异步 I/O（AIO）、`io_uring` 共享环与零拷贝接收、`seccomp` 用户态通知、`membarrier`、`rseq` 与 `riscv_hwprobe`。
- **[用户内存安全访问（uaccess）](modules/kernel-uaccess.md)**：内核读写用户指针的安全边界、直接拷贝异常表恢复与跨地址空间页固定借用。
- **[eBPF 网络过滤、事件跟踪与硬件性能计数](modules/kernel-bpf.md)**：三架构共用校验器与解释器、Map / RingBuf / bpffs、自生成 BPF 类型格式（BTF）、`raw_syscalls` 跟踪与 AArch64 PMUv3 / 硬件断点采样。
- **[内核成本观测模块（COST_DIAGNOSTICS）](modules/kernel-cost.md)**：内置性能归因窗口控制、指标定义、调用链分析与直方图快照。
- **[内核日志系统](modules/kernel-log.md)**：`printk` 格式化输出、环形日志缓冲区与 `dmesg` 读取接口。

### 3. 内存管理体系（Virtual Memory Management，VMM）
- **[物理页帧伙伴分配器（Buddy Allocator）](modules/physical-pages.md)**：多阶连续物理页管理、合并拆分与内存压力回收钩子。
- **[内核细粒度堆分配器（Slab）](modules/kernel-heap.md)**：小对象档位缓存池、批量槽分配与对齐保障。
- **[RISC-V Sv39 三级分页映射](modules/riscv-sv39.md)**：三级页表结构、页表项权限编码与跨核转换后备缓冲器（TLB）失效栅障。
- **[虚拟内存管理（VMM）](modules/kernel-mm.md)**：三层并发协议（`range_claim`）、按需调页、写时复制、批量页表发布、透明大页、cgroup v2 驻留内存计费、用户态缺页（`userfaultfd`）与秘密内存（`memfd_secret`）。
- **[虚拟内存区域（Virtual Memory Area，VMA）管理](modules/kernel-vma.md)**：有序地址区间维护、二分查找、`mmap`/`munmap`/`mprotect` 两阶段拆分与合并。
- **[原生大页与复合页（Hugepages）](modules/hugepages.md)**：RISC-V / AArch64 2 MiB 与 LoongArch 32 MiB 大页映射、`hugetlbfs`、预留配额池与写时复制语义。

### 4. 进程模型、调度、同步、控制组与终端
- **[进程模型、SMP 调度、同步原语与 cgroup v2](modules/kernel-scheduler.md)**：每核就绪队列、公平/实时/截止期限调度与带宽限流、等待令牌、可睡眠锁、Futex / futex2 / 优先级继承、凭据与密钥环、进程记账及控制组第二版（`pids` / `cpu`）。
- **[程序装载与映像替换（execve）](modules/kernel-exec.md)**：新地址空间构造、原子提交切换与旧资源清理。
- **[用户态 ELF 解析与装载](modules/user-elf.md)**：静态与动态 ELF 程序头解析、解释器加载、地址空间随机化与辅助向量构造。
- **[POSIX 信号处理](modules/kernel-signal.md)**：经典与实时信号投递、信号掩码、专用信号栈、vDSO 蹦床返回与系统调用自动重启。
- **[进程调试跟踪（ptrace）](modules/kernel-ptrace.md)**：被跟踪进程停驻与恢复、系统调用/信号拦截、三架构寄存器集、AArch64 指令单步与硬件断点/观察点。
- **[进程标识符（PID）命名空间](modules/pid-namespace.md)**：层级进程标识映射、命名空间初始化进程、可见性隔离及命名空间文件系统（`nsfs`）。
- **[时钟与高精度定时器](modules/kernel-time.md)**：单调/实时/粗粒度时钟源、`nanosleep`、POSIX 定时器与 `timerfd`。
- **[资源记账与限额（rlimit / rusage）](modules/kernel-accounting.md)**：进程/线程 CPU 与 I/O 统计、资源使用上限控制。
- **[终端（TTY）与作业控制](modules/kernel-tty.md)**：会话管理、前台进程组、伪终端（PTY）、`termios2` 与行规程处理。

### 5. 虚拟文件系统（VFS）与存储子系统
- **[文件描述符、打开文件对象与通用 I/O](modules/kernel-files.md)**：进程文件描述符（FD）表、打开文件描述（OFD）、管道、`epoll`/`poll`、`inotify`/`fanotify`、文件租约与记录锁。
- **[VFS、ext4 文件系统与 OverlayFS](modules/vfs-ext4.md)**：五层对象模型、目录项与统一页缓存、多核目录读写锁、JBD2 事务日志、延迟分配、直接 I/O、POSIX 访问控制列表（ACL）、文件句柄与可写叠加文件系统。
- **[FAT32 / VFAT 文件系统](modules/fat32.md)**：簇链管理、长文件名编码与外部磁盘镜像兼容。
- **[内存文件系统（tmpfs）](modules/tmpfs.md)**：基于物理内存的临时文件存储、空间配额与稀疏空洞语义。
- **[进程状态文件系统（procfs）](modules/procfs.md)**：`/proc` 动态进程快照、内存映射视图、`/proc/config.gz`、`/proc/sys` 控制参数与命名空间句柄。

### 6. 网络协议栈与进程间通信（Inter-Process Communication，IPC）
- **[多核网络协议栈与套接字](modules/kernel-network.md)**：lwIP 深度集成、多核 TCP 连接分片、ACK 合并、路由快照、IPv4/IPv6 双栈、组播、网络命名空间/veth、`AF_UNIX`、`TPACKET_V3` 与 Intel 82576（`igb`）零拷贝接收。
- **[网络路由与配置接口（rtnetlink）](modules/network-rtnetlink.md)**：`AF_NETLINK` 协议套接字、接口/地址/路由查询及运行时 `veth`/地址/路由管理。
- **[IPC 命名空间](modules/ipc-namespace.md)**：System V 与 POSIX 进程间通信对象的命名空间隔离与生命周期。
- **[System V 共享内存（shm）](modules/sysv-shm.md)**：跨进程共享内存段、内存锁定配额与大页支持。
- **[System V 信号量（sem）](modules/sysv-sem.md)**：信号量集合原子操作、阻塞等待与进程异常退出自动撤销（`SEM_UNDO`）。
- **[System V 消息队列（msg）](modules/sysv-msg.md)**：按类型筛选的内核消息队列、阻塞收发与容量限制。
- **[POSIX 消息队列（mqueue）](modules/posix-mqueue.md)**：按优先级投递的消息队列、文件描述符统一接口与异步通知。

---

## 专题剖析、验证与实验工具

- **[Linux 三架构 ABI 差分验证](modules/differential-abi.md)**：在固定版本 Linux 和 BoarOS 上运行同一专题程序，逐条比较返回值、错误码和对象状态。
- **[用户程序构建与离线自编译环境](modules/program-environment.md)**：完整上游应用（BusyBox、musl/glibc、Alpine 离线编译器、Lua 5.4.3）的构建与核验流程。
- **[epoll 对象与事件通知机制](learning/epoll-subsystem.md)**：监听对象登记身份、环形嵌套图检查与事件通知关系。
- **[epoll 事件交付与并发取消](learning/epoll-delivery.md)**：用户空间结果拷贝提交、并发扫描与对象生命周期协调。
- **[文件时间戳语义](learning/file-timestamps.md)**：`atime`/`mtime`/`ctime` 更新规则、`relatime` 策略与错误边界。
- **[proc 控制文件读写契约](learning/proc-controls.md)**：短读、文件定位（`seek`）、分散拷贝故障与参数原子提交。
- **[内核随机数与可信熵](learning/random-source.md)**：可信硬件熵注入、BLAKE2s 混种、ChaCha20 生成与字符设备协议。
- **[处理器时间记账的测量方法](learning/cpu-accounting-cost.md)**：固定工作量下的定时器检查、信号投递与处理器时间记账测量方法。
