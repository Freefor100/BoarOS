# BoarOS

<p align="center">
  <img src="assets/boaros_header.png" alt="BoarOS 吉祥物与字标" width="100%">
</p>

<p align="center">
  <a href="docs/modules/riscv-boot.md"><img src="https://img.shields.io/badge/RISC--V-64--bit%20Sv39-0369A1?style=for-the-badge&logo=riscv&logoColor=white" alt="RISC-V 64"></a>
  <a href="docs/modules/loongarch-boot.md"><img src="https://img.shields.io/badge/LoongArch-64--bit%20LA464-9F1239?style=for-the-badge" alt="LoongArch 64"></a>
  <a href="docs/design.md"><img src="https://img.shields.io/badge/Kernel-Monolithic-059669?style=for-the-badge" alt="Monolithic Kernel"></a>
  <a href="docs/syscalls.md"><img src="https://img.shields.io/badge/Compatibility-Linux%20ABI-D97706?style=for-the-badge&logo=linux&logoColor=white" alt="Linux ABI Compatible"></a>
  <a href="docs/modules/riscv-smp.md"><img src="https://img.shields.io/badge/SMP-1~8%20Cores-6D28D9?style=for-the-badge" alt="SMP 1~8 Cores"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0-475569?style=for-the-badge" alt="License"></a>
</p>

---

## 项目简介

**BoarOS** 是一个面向 **RISC-V 64** 和 **LoongArch 64** 的宏内核操作系统。调度、虚拟内存、文件系统和网络协议栈都在内核空间中运行。BoarOS 以兼容 Linux 应用二进制接口（Application Binary Interface，ABI）为目标，使应用可以按 Linux 规定的系统调用编号、参数布局和返回规则访问内核。内核主体用 GNU C11 编写，启动、异常入口和上下文切换等架构相关代码使用汇编。核心代码约 **14.6 万行**。

BoarOS 在 QEMU `virt` 虚拟平台上支持 **1～8 核对称多处理（Symmetric Multiprocessing，SMP）**，接入 **289 个（RISC-V）／285 个（LoongArch）** 系统调用编号。编号、参数和支持范围见[系统调用覆盖与语义索引](docs/syscalls.md)。客体机可执行基于 `musl` 或 `glibc` 的静态与动态链接程序，验证程序包括 **BusyBox、Lua、`strace`、原版 `bpftool` 和 `bpftrace`**。C 工具链可在客体机内离线完成预处理、编译、汇编、链接和执行。

两种架构均已运行 **Git、SQLite、DuckDB、RocksDB、PostgreSQL 和 NGINX**。验证场景包括 Git 工作树扫描、数据库事务与检查点、磁盘临时文件排序、后台文件归并和反向代理。 [真实应用验证与性能对照](docs/performance.md#六真实应用的性能对照)

AArch64 在 QEMU `virt` 上可从 VirtIO ext4 根盘启动原版静态和动态 BusyBox，支持串口命令、读取 `/proc`、写入根盘和关机，也已接入 VirtIO 网卡与随机数设备。2、4、8 核配置可跨核运行用户线程并设置处理器亲和性。musl 和 glibc 的动态程序均通过跨核线程、动态库线程局部存储和进程映像替换验证。各项验证范围见[虚拟平台移植进度](docs/goals.md#aarch64-qemu-virt)。

接口兼容性体现在应用能观察到的结果。例如，`brk()` 读取或调整堆的末端地址，返回完整的 64 位地址。默认的 `getrandom()` 等待内核收集足够的可信随机材料，再由密码学生成器提供随机字节。对于同一台机器上的传输控制协议（Transmission Control Protocol，TCP）通信，两端仍由协议栈维护连接和可靠字节流，内核可以直接交付报文，省去网卡收发。 [系统调用、随机数与本机通信](docs/design.md#六linux-abi-兼容性与边界约定)

性能分析从应用负载中选取具体阶段，例如数据库最终同步或代理完成大响应。用短程序拆分其中的调用、复制和等待，再回到原应用核对吞吐与延迟。 [性能测量方法](docs/performance.md#一性能测量与成本归因)

> [!NOTE]
> **推荐阅读路线**
> - 了解内核全局架构与多核并发模型：[系统总体架构设计](docs/design.md)
> - 了解性能瓶颈归因方法与核心数据路径优化：[性能工程与关键优化](docs/performance.md)
> - 按名称或编号查阅[系统调用覆盖与语义索引](docs/syscalls.md)。代表性接口的行为检查见[接口行为与验证](docs/verification.md)。
> - 全国大学生计算机系统能力大赛（OSComp）的评测构建与赛题适配见 `oscomp-compat` 分支。VisionFive 2 和龙芯 2K1000LA 的移植计划见[演进路线](docs/goals.md)。

---

## 核心设计要点

| 领域 | 内核设计 |
| :--- | :--- |
| **架构接口** | `arch/` 与 `platform/` 封装两种架构的页表、异常与设备访问。构建时静态绑定接口，调度、虚拟内存、文件系统、网络和扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）共用同一套源码。 |
| **多核并发** | 每核维护自己的就绪队列，也就是可以运行、正在等候调度的任务。共享地址空间中不相交的区间可以并发处理，ext4 按目录协调部分操作。TCP 连接按源地址、源端口、目的地址和目的端口分配给处理器核。 |
| **性能观测** | 启用 `COST_DIAGNOSTICS` 可分别观察执行时间、锁等待、请求排队、设备等待和唤醒后等候运行的时间。用这些指标可以追查批量发布页表项、合并确认报文（Acknowledgment，ACK）、批量提交设备请求等操作的成本。 |
| **Linux 接口与 eBPF** | 支持可写叠加文件系统（OverlayFS）、文件访问通知（`fanotify`）、挂载命名空间、原生大页及共享内存报文接收环（`TPACKET_V3`）。eBPF 允许用户程序将经过校验的小段代码交给内核执行，用于过滤报文和观察系统事件。内核从调试信息生成 BPF 类型格式（BPF Type Format，BTF），供 `bpftool`、`libbpf` 与 `bpftrace` 使用。 |
| **验证范围** | 宿主测试覆盖并发与故障注入。专题测试用同一个程序对照 Linux 的返回值、输出数据和可观察状态。客体测试覆盖 229 个用户程序和离线编译，并使用上游工具验证接口行为。 |

### 三个系统调用实例

| 接口 | 应用得到的保证 | 验证检查的结果 |
| :--- | :--- | :--- |
| [`membarrier()`](docs/verification.md#跨核内存屏障) | 私有加速模式按地址空间登记。调用成功时，选中的处理器核已经执行内存屏障。 | 未登记的调用被拒绝。两个线程在不同核上并发发起屏障，检查双方均能继续执行。 |
| [`userfaultfd()`](docs/verification.md#用户态缺页处理) | 应用可以接收已登记的私有匿名映射上的缺页通知，由处理线程填入页面后恢复访问。 | 检查实际缺页地址和恢复后读到的字节，也检查另一个进程能否通过继承的描述符给原地址空间填页。 |
| [`fsync()` / `fdatasync()`](docs/verification.md#文件同步与持久化) | 在启用日志的 ext4 上，调用等待本次同步要求的数据与元数据达到持久化目标。 | 暂停设备缓存刷新时调用保持等待，刷新失败时返回错误。恢复测试重新挂载磁盘镜像并核对内容。 |

---

## 内核总体架构

下图展示了用户空间、架构入口、内核子系统、设备驱动与硬件平台。系统调用由用户程序执行专用指令触发，缺页异常由处理器执行取指或访存时触发，设备中断由平台中断控制器送到 0 号核。三条路径都由对应架构接收，再按原因分别交给系统调用分派器、虚拟内存管理子系统或设备驱动。

![BoarOS 内核总体架构。系统调用和缺页异常经双架构陷入入口分流，平台设备中断经 0 号核分派至驱动。](assets/kernel-architecture.svg)

---

## 核心子系统概览

### 1. 双架构抽象与平台适配
- **RISC-V 64（RV64GC / Sv39）**：运行在监控模式（S-Mode），由 OpenSBI 固件提供定时器编程、从核启动（HSM）与远程页表缓存刷新（RFENCE）服务；采用 4 KiB 基页与 2 MiB 原生大页，支持双精度浮点（F/D）及向量扩展（RVV）上下文切换；通过扁平设备树（Flattened Device Tree，DTB）发现外设，VirtIO 使用内存映射输入输出（Memory-Mapped I/O，MMIO）传输。
- **LoongArch 64（LA464）**：运行在内核特权级（PLV0），采用 16 KiB 基页与 32 MiB 原生大页，提供软件转换后备缓冲器（Translation Lookaside Buffer，TLB）重填与核间中断（Inter-Processor Interrupt，IPI）同步；支持浮点及 LSX/LASX 向量扩展；通过 PCI/PCIe 总线枚举设备，VirtIO 使用现代 PCI 传输。
- **用户态时钟查询与信号返回**。内核把一小段程序映射到用户地址空间，形成虚拟动态共享对象（Virtual Dynamic Shared Object，vDSO）。常见的时钟查询可以直接在用户态完成。信号处理函数结束时，也可以通过这段程序请求内核恢复被打断的执行现场。

### 2. 任务调度、多核 SMP 与同步原语
- **每核独立就绪队列**：每个处理器核独立维护自己的就绪队列。普通任务（`SCHED_OTHER` / `SCHED_BATCH` / `SCHED_IDLE`）按虚拟运行时间组织在平衡树中保证公平调度，并结合亲和性子树位图实现快速跨核窃取；实时任务（`SCHED_FIFO` / `SCHED_RR`）按 1～99 优先级分桶实现常数时间选取，并支持全局实时带宽限流，防止实时任务饿死普通任务。
- **等待与同步**。没有竞争时，线程库可以用用户态原子指令取得互斥锁。需要睡眠时，快速用户空间互斥锁（Fast Userspace Mutex，Futex）接口让线程进入内核登记等待。每次等待有自己的编号，数据先到达时，唤醒方可以通知线程直接继续。Futex 还支持队列重排、多地址等待（`futex_waitv`）和优先级继承（Priority Inheritance，PI）。
- **进程与信号**。支持进程和线程创建（`fork` / `vfork` / `clone` / `clone3`）、凭据与能力集（Capabilities）、进程编号、进程间通信、主机名与域名、挂载这四类命名空间，以及标准与实时信号、专用信号栈和进程追踪（`ptrace`）。

### 3. 现代虚拟内存管理（VMM）
- **两级内存分配**：底层使用页级伙伴分配器（Buddy Allocator）管理连续物理页帧，支持多阶大页分配；上层使用细粒度对象分配器（Slab）管理内核小对象，降低碎片与锁争用。
- **分层并发与区间认领**。地址空间操作使用外层读写锁和内层虚拟内存区域（Virtual Memory Area，VMA）锁。区间认领机制（`range_claim`）允许互不重叠的匿名映射、缺页和解除映射在不同核上并发执行。
- **按需调页、写时复制与原生大页**。程序代码段与文件映射按需装页。`fork` 后父子进程共享写保护的私有页，首次写入时通过写时复制（Copy-on-Write，CoW）建立私有副本。支持 2 MiB（RISC-V）和 32 MiB（LoongArch）原生大页，以及批量发布页表项、内存锁定（`mlock`）和内存使用建议（`madvise`）。
- **大页文件**。应用可挂载 `hugetlbfs` 创建命名文件，也可用 `memfd_create(MFD_HUGETLB)` 创建匿名文件。两种文件都支持映射，共用架构的原生大页池。 [大页文件与预留](docs/modules/hugepages.md)
- **安全的跨核 TLB 一致性与用户内存访问**：解除映射或降权时，内核先确认所有可能缓存了旧地址映射的处理器核完成 TLB 失效，再延迟回收退役物理页与页表。RISC-V 在本核用户拷贝中直接访问用户虚拟地址并借助异常表精准恢复，省去逐页查软件页表的固定开销。
- **秘密内存**：`memfd_secret` 为进程提供按需分配的共享内存。秘密页从内核直接映射中逐页撤除，最后释放时清零并归还。

### 4. 虚拟文件系统（VFS）与存储持久化
- **清晰的对象分层**：VFS 严格分离目录项（dentry，负责路径名称）、索引节点（inode，负责文件元数据与数据本体）以及打开文件描述（Open File Description，OFD，负责读写偏移与打开状态）。因此文件被重命名或删除后，已打开的描述符仍可正常读写；通过 `dup` 或 `fork` 继承的描述符共享同一读写偏移。
- **ext4 并发与持久化**。文件读写和内存映射共用页缓存（Page Cache）。启用日志的 ext4 在写入文件空洞时先预留空间与元数据额度，写回再分配物理块。不同目录可以并发处理，日志提交和检查点线程按挂载与在线核数分配执行核。显式同步（`fsync`）等待对应事务及块设备缓存刷新（`FLUSH`）完成。
- **文件系统与挂载接口**。支持挂载 **ext4、ext3、ext2、OverlayFS、FAT32/VFAT、内存文件系统（tmpfs）、进程信息文件系统（procfs）、系统属性文件系统（sysfs）、伪终端（devpts）、跟踪文件系统（tracefs）与 BPF 文件系统（bpffs）**。OverlayFS 将多个有序下层目录与可写上层合成一个视图，可写上层支持 ext2、ext3、ext4 和 tmpfs。挂载命名空间允许不同进程看到不同的挂载树。支持访问控制列表（Access Control List，ACL）、扩展属性（xattr）、按句柄打开文件（`name_to_handle_at`／`open_by_handle_at`）及文件访问通知（`fanotify`）。应用可用 `fsopen`／`fsconfig`／`fsmount` 创建挂载，也可用 `statmount`／`listmount` 查询挂载。
- **共享输入输出环**。应用可用 `io_uring` 批量提交请求并收取结果。普通文件的读写和同步可以异步执行，轮询和定时器独立推进。应用可预先登记文件和缓冲区。高速非易失性存储设备（Non-Volatile Memory Express，NVMe）可通过该接口接收设备命令。 [系统调用模块说明](docs/modules/kernel-syscall.md)

### 5. 多核网络协议栈、eBPF 与可观测性
- **双栈协议与多核 TCP 分片**。基于 lwIP 支持 IPv4 和 IPv6 的 TCP、用户数据报协议（User Datagram Protocol，UDP）、无状态地址自动配置（Stateless Address Autoconfiguration，SLAAC）、组播（IGMPv2 / MLDv1）以及原始 ICMP 套接字。已建立的 TCP 连接由归属核推进，用户数据复制与阻塞等待留在调用核。数据路径可以合并相邻的纯确认报文、复用 IPv4 直连路由信息，并向回环对端直接交付报文。
- **套接字与共享报文环**。本地域套接字（`AF_UNIX`）支持传递文件描述符与进程凭据。链路层套接字（`AF_PACKET`）可将报文复制到共享内存接收环（`TPACKET_V3`），抓包程序映射该环后可直接读取整块报文，省去逐包接收系统调用和从环到用户缓冲区的复制。运行时网络配置使用 `rtnetlink`。
- **原生 eBPF 与内置性能归因**。双架构共用静态校验器和每核解释器，支持数组、哈希表、队列、栈与环形缓冲区。程序可以过滤套接字报文，观察系统调用及调度交接，也可以按请求代次配对 VirtIO 块设备的提交和完成。原版 `perf` 可以用软件时钟采样线程，并根据进程和文件映射记录把指令地址关联到程序文件。构建时由 `pahole` 从内核调试信息生成 BTF，运行时通过 `/sys/kernel/btf/vmlinux` 提供。启用 `COST_DIAGNOSTICS` 的诊断构建通过 `/proc/boaros_cost` 提供内核阶段计时。详见 [eBPF 程序执行与事件跟踪](docs/modules/kernel-bpf.md)。

---

## 双平台特性对比

| 特性维度 | RISC-V 64 平台 | LoongArch 64 平台 |
| :--- | :--- | :--- |
| **处理器架构** | RV64GC（Sv39） | LoongArch 64（LA464） |
| **内核特权级** | S-Mode（监管者模式） | PLV0（核心特权级） |
| **引导方式** | OpenSBI 固件引导 | QEMU `-kernel` 直接引导 |
| **页表与页大小** | 3 级页表 · 4 KiB 基页 / 2 MiB 大页 | 3 级页表 · 16 KiB 基页 / 32 MiB 大页 |
| **多核 SMP 支持** | 1～8 核（OpenSBI HSM + RFENCE） | 1～8 核（IOCSR 邮箱 + 核间中断） |
| **外设发现与总线** | 扁平设备树（DTB）· VirtIO-MMIO | PCI / PCIe 总线枚举 · VirtIO-PCI |
| **浮点与向量扩展** | RV64D 双精度浮点 + RVV 向量上下文 | LA464 浮点 + LSX / LASX 向量上下文 |
| **硬件时钟源** | 架构恒频计数器（SBI 编程定时器） | 片上恒频时钟 + 硬件实时时钟（RTC） |
| **验证环境** | QEMU `virt` + OpenSBI（实板待适配） | QEMU `virt` + LA464（实板待适配） |

---

## 快速上手

### 编译并启动交互式命令行

在 Linux 宿主上准备好交叉编译器与 QEMU 后（环境安装见 [工具链与环境指南](docs/toolchain.md)），一条命令即可完成内核编译、根文件系统镜像制作与虚拟机启动：

```sh
# 编译并启动 RISC-V 64 交互式 Shell
make shell-riscv

# 编译并启动 LoongArch 64 交互式 Shell
make shell-loongarch QEMU_LOONGARCH64=qemu-system-loongarch64

# 编译并启动 AArch64 单核交互式 Shell
make shell-aarch64

# 启动四核 AArch64 交互式 Shell
make AARCH64_CPUS=4 shell-aarch64
```

> **提示**
> - 首次制作根盘时会自动下载静态 BusyBox 并用 `e2fsprogs` 生成 ext4 镜像，缓存在 `build/rootfs/` 中，后续启动直接复用盘内数据。
> - 内核构建默认离线编译仓库附带的 `pahole`（缓存于 `build/tools/pahole/`）以生成内核 BTF；若宿主机已安装 `pahole`，可追加 `PAHOLE=pahole` 直接调用系统版本。
> - 新制作的根盘启动时会把进程信息文件系统挂载到 `/proc`。看到 `Please press Enter to activate this console.` 后按回车进入 `/ #`，可执行 `ls /`、`ps`、`uname -a` 等命令，输入 `poweroff -f` 安全关机。

### 构建选项与虚拟机参数

[`config/default.mk`](config/default.mk) 集中列出常用默认值，按架构分段。三个架构默认构建单核内核。一次构建可在 `make` 命令行覆盖默认值。

| 架构 | 构建支持四核的内核 |
| :--- | :--- |
| RISC-V 64 | `make SMP=1 SMP_CPUS=4 USER_SMP=1` |
| LoongArch 64 | `make LA_SMP=1 LA_SMP_CPUS=4 kernel-la` |
| AArch64 | `make AARCH64_CPUS=4 kernel-aarch64` |

构建选项确定镜像支持的处理器数量上限，QEMU 的 `-smp` 决定虚拟机创建几颗处理器。`shell-aarch64` 使用 `AARCH64_CPUS` 同时选择内核容量和 `-smp` 的值。RISC-V 和 LoongArch 手动启动多核镜像的命令见下文。

`QEMU_MEMORY` 控制虚拟机内存容量。AArch64 的 `AARCH64_CPU`、`AARCH64_GIC_VERSION`、`AARCH64_MTE` 和 `AARCH64_IOMMU` 分别选择 QEMU 呈现的处理器型号、通用中断控制器（Generic Interrupt Controller，GIC）版本、内存标记扩展（Memory Tagging Extension，MTE）和输入输出内存管理单元（Input–Output Memory Management Unit，IOMMU）。进入系统后，`zcat /proc/config.gz` 可查看当前内核的构建选项，`cat /proc/cpuinfo` 可查看在线处理器。更多字段见 [进程文件系统](docs/modules/procfs.md)。

### 在 Docker 容器中构建与启动

仓库中的 [Dockerfile](Dockerfile) 用于构建开发镜像，镜像包含双架构交叉工具链、QEMU 与 `pahole`。

```sh
# 1. 构建开发镜像
docker build --platform linux/amd64 -t boaros-dev .

# 2. 挂载仓库目录并启动 RISC-V 交互式 Shell（启动 LoongArch 将 shell-riscv 换为 shell-loongarch）
docker run --rm -it --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/workspace" \
  boaros-dev make -j4 shell-riscv
```

### 方式三：仅编译内核或手动指定虚拟机参数

```sh
make            # 编译 RISC-V 64 内核 -> kernel-rv
make kernel-la  # 编译 LoongArch 64 内核 -> kernel-la
```

<details>
<summary>展开查看：手动指定工具链路径、构建多核内核与完整 QEMU 启动命令</summary>

在仓库根目录执行以下任一组命令。对象文件、内核与根盘保存到各架构的 `build/manual-*` 目录。

**RISC-V 64（单核默认；多核构建可追加 `SMP=1 USER_SMP=1 SMP_CPUS=4` 并同步调整 `-smp 4`）：**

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

**LoongArch 64（单核默认；多核构建可追加 `LA_SMP=1 LA_SMP_CPUS=4` 并同步调整 `-smp 4`）：**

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

</details>

---

## 仓库目录结构

```text
BoarOS/
├── arch/            # 体系结构相关实现（启动汇编、陷入入口、上下文切换、MMU、向量现场）
│   ├── riscv/       # RISC-V 64 平台（Sv39、OpenSBI、PLIC、VirtIO-MMIO、直接用户拷贝）
│   └── loongarch/   # LoongArch 64 平台（16 KiB 三级页表、软件 TLB 重填、IPI、LSX/LASX）
├── kernel/          # 内核公共核心（启动、调度器、系统调用、BPF、信号、时钟、IPC、页帧分配）
│   ├── sched/       # SMP 抢占式调度器、每核就绪队列、分层锁、等待原语与 Futex
│   ├── syscall/     # Linux 系统调用统一分发与各接口族处理
│   └── bpf/         # eBPF/cBPF 校验器、解释器、Map、BTF 与 tracepoint 跟踪
├── mm/              # 虚拟地址空间、VMA、区间并发协调、缺页处理、原生大页与内核 Slab 堆
├── fs/              # 虚拟文件系统（VFS、页缓存、ext4/ext3/ext2、OverlayFS、FAT32、tmpfs、procfs 等）
├── net/             # 网络子系统（多核 TCP 分片、Socket 端点、TPACKET_V3、rtnetlink、lwIP 适配）
├── drivers/         # 外设与总线驱动（VirtIO 块设备 / 网卡 / RNG、PCI 总线、16550A 串口）
├── platform/        # 平台级硬件初始化与中断路由（RISC-V virt、LoongArch virt）
├── vdso/            # 内嵌用户态虚拟动态共享对象（时钟快路径与信号返回蹦床）
├── include/         # 内核公共头文件、架构抽象契约与 Linux UAPI 兼容定义
├── lib/             # 独立内核基础库函数
├── third_party/     # 第三方开源组件源码（lwext4、lwIP、离线 pahole/elfutils 归档）
├── tests/           # 宿主并发、双架构启动、Linux 专题对照与性能实验
├── tools/           # 根盘制作、BTF 嵌入、工具链构建脚本
└── docs/            # 系统架构设计、性能优化、验证体系与全子系统技术手册
```

---

## 文档导航

| 文档 | 核心内容 |
| :--- | :--- |
| **[系统总体架构设计](docs/design.md)** | 双架构解耦设计、两级分层锁序模型、多核执行分工、对象生命周期与持久化契约 |
| **[性能工程与关键优化](docs/performance.md)** | 内核成本归因、数据路径设计，以及数据库、文件读写和网络的 Linux 对照案例 |
| **[正确性保证与验证体系](docs/verification.md)** | 宿主故障注入、双架构客机验证、Linux 专题对照与真实应用运行 |
| **[完整文档中心](docs/README.md)** | 全仓库 60+ 篇子系统技术手册、机制专题与参考文档的分类索引 |
| **[工具链与环境指南](docs/toolchain.md)** | RISC-V / LoongArch 交叉编译环境、QEMU 模拟器与 Docker 镜像配置 |
| **[演进路线与待完成项](docs/goals.md)** | 当前边界说明、多核扩展规划、功能缺口与实板移植路线 |
| **[第三方来源与许可](docs/third-party.md)** | 随仓库分发的组件、用于验证的应用和开发参考资料 |
| **[参与贡献指南](CONTRIBUTING.md)** | 编码风格、测试规范、文档约定与 Git 提交格式 |
