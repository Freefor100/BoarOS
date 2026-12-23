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

**BoarOS** 是一个从启动代码写起的 64 位宏内核（Monolithic Kernel），支持 RISC-V 64、LoongArch 64 与 AArch64。内核主体用 C 编写，处理器启动、异常入口和上下文切换等部分使用汇编。三个架构共用任务调度、虚拟内存、虚拟文件系统（Virtual File System，VFS）、网络协议栈和系统调用实现。

BoarOS 以 Linux 应用二进制接口（Application Binary Interface，ABI）为兼容目标。在系统模拟器（Quick Emulator，QEMU）的 `virt` 平台上，内核支持单核和对称多处理（Symmetric Multiprocessing，SMP），最多可启用八个处理器核。应用可以使用 GNU C 库（GNU C Library，glibc）或 musl，既有静态链接程序，也有动态链接程序。

- **面向架构与设计评审**：可从[系统总体架构与核心设计](docs/design.md)、[系统调用覆盖与语义索引](docs/syscalls.md)和[性能工程与关键优化](docs/performance.md)依次阅读。
- **面向快速体验与编译**：可直接跳转[快速上手](#快速上手)，执行 `make shell-riscv`、`make shell-loongarch` 或 `make shell-aarch64` 一键编译并进入交互式命令行。
- **面向开发与排障**：可查阅[工具链与开发环境指南](docs/toolchain.md)、[参与开发与贡献指南](CONTRIBUTING.md)与[性能优化与开发待办](docs/Todo.md)。

---

## 开发原则

1. **让上层代码共用一套接口。** RISC-V 和 AArch64 的基础页是 4 KiB，LoongArch 的基础页是 16 KiB。三者安装页表项、使旧地址转换失效的方式各有不同。构建时，链接器为 [`include/arch/`](include/arch/) 中的接口选择对应实现。文件映射、访问权限和写时复制等规则由上层内存管理代码统一处理。
2. **从程序能观察到的结果验证接口。** 例如，程序通过 `syscall(SYS_brk, 0)` 查询堆顶。一次越界的扩展请求应返回原地址，再次查询时堆顶仍在原处。验证写入时也要同时核对返回的字节数、实际内容和文件偏移。详见[接口行为与验证](docs/verification.md)。
3. **在应用中查找跨模块问题。** Redis 保存快照时，父进程还在修改数据。内核要让子进程继续读取创建快照时的内容，处理后台文件写回，并在子进程退出后归还共享页。这样的负载能同时检验写时复制、存储和调度之间的配合。[性能测量与实例](docs/performance.md)

---

## 源码与开发规模

以 `main` 的 `3ed3ba1a` 为统计点，Git 历史共 2,017 次提交。按标题分类，其中 `feat` 311 次、`fix` 273 次、`perf` 651 次、`test` 129 次。下表统计十个目录内由 Git 跟踪的 `.c`、`.h`、`.S` 和 `.inc` 文件，包含由内存管理模块编入的[交换区实现](mm/swap.inc)。行数包含注释和空行，公共源码只计一次。

| 源码目录 | 文件数 | 物理行数 | 核心职责 |
| :--- | ---: | ---: | :--- |
| `arch/`、`platform/`、`drivers/` | 104 | 31,708 | 三架构引导、异常处理、页表、中断路由、存储与网络设备驱动 |
| `kernel/` | 117 | 65,914 | 系统调用、物理页分配、调度与同步、信号、时钟、控制组和跟踪 |
| `mm/` | 12 | 20,329 | 地址空间、并发缺页、写时复制、大页与页面交换 |
| `fs/` | 72 | 66,950 | 虚拟文件系统、文件对象、页缓存、挂载与各文件系统后端 |
| `net/` | 14 | 16,532 | 套接字、连接分配、路由、回环通信与网络命名空间 |
| `include/`、`lib/`、`vdso/` | 219 | 17,750 | 公共接口、基础函数和内核映射到用户空间的共享代码 |
| **内核主体合计** | **538** | **219,183** | **三架构共用同一套核心代码树** |

第三方组件和测试代码单独统计。`third_party/lwip` 和 `third_party/lwext4` 有 258 个同类文件。我们在上游代码中改进了报文正文的共享、连接间的并发处理、ext4 延迟分配与分组日志提交。来源和许可见[第三方组件](docs/third-party.md)。

`tests/` 中有 970 个 C 源文件、头文件、汇编文件、Python 和 Shell 脚本，用来验证宿主机上的并发行为与故障处理、三架构客机运行和 Linux 接口兼容性。[文档中心](docs/README.md)收录十篇系统调用分卷、52 篇子系统手册和六篇专题分析。

可以在仓库根目录执行以下命令复核内核源码规模：

```sh
git ls-files arch drivers fs include kernel lib mm net platform vdso \
  | grep -E '\.(c|h|S|inc)$' | xargs wc -l
```

---

## 内核总体架构与核心子系统

![BoarOS 三架构内核总体架构图](assets/kernel-architecture.svg)

系统调用、缺页和外部设备中断都会让处理器执行内核代码。系统调用由程序主动发起，缺页发生在处理器检查地址转换和访问权限时，设备中断则可能在其他线程或内核本身执行时到达。架构入口保存现场，公共子系统处理请求并决定何时恢复执行。

### 从一个数据库写操作理解内核协同

假设应用要在已有的数据库日志文件末尾追加一条记录，并等到这条记录持久化。下面以启用日志的 ext4 和普通缓冲写入为例。

| 应用发起的操作 | 内核完成的关键工作 | 技术细节 |
| :--- | :--- | :--- |
| `openat(dirfd, "log", O_CREAT \| O_WRONLY \| O_APPEND, 0600)` | 从 `dirfd` 所指的目录查找文件。`O_CREAT` 允许文件不存在时创建，`0600` 请求仅所有者可读写。`O_WRONLY` 表示只写打开，`O_APPEND` 使每次写入都从当时的文件末尾开始。 | [路径解析与创建](docs/modules/vfs-ext4.md) |
| `write(fd, buf, len)` | 内核检查用户缓冲区，为新增数据预留空间并更新页缓存。调用可能只写入部分数据，应用需要根据返回的字节数继续写入剩余部分。 | [文件读写](docs/modules/kernel-files.md) |
| `fsync(fd)` | 内核写回相关脏页，等待目标日志事务提交和必要的设备缓存刷新。应用检查同步返回值，才能发现此前缓冲写入后发生的写回错误。 | [文件同步与持久化](docs/verification.md#文件同步与持久化) |

### 核心机制设计摘要

| 核心设计问题 | BoarOS 的工程实现 | 深入阅读 |
| :--- | :--- | :--- |
| **线程阻塞后，谁决定它何时继续执行？** | 唤醒者将线程放入目标核的就绪队列。调度器根据调度策略、线程允许运行的核和已用处理器时间选择下一个线程。旧核完成切栈后才交还执行权。 | [调度与同步](docs/modules/kernel-scheduler.md) |
| **为什么撤销映射后还要等其他核？** | 不同核可能缓存了同一地址的旧映射。内核收集待回收的物理页，等有关处理器核确认旧地址转换失效后再批量归还。 | [内存管理](docs/modules/kernel-mm.md) |
| **内存不足时，进程的数据如何保留？** | 控制组触及内存上限时，内核先尝试回收文件缓存。若仍有缺口且已启用交换区，内核可将匿名页写到磁盘。父子进程可以共用私有页的换出快照，写入时各自保留修改。共享段换入后，各进程仍能看到彼此的写入。 | [交换缓存与预读](docs/modules/kernel-mm.md#交换缓存和换入预读) · [共享内存](docs/modules/sysv-shm.md) |
| **删除文件名后，打开的文件还能读吗？** | 已经打开的文件和现有映射仍可按原权限访问。对于刚写完就删除的小文件，若已没有外部使用者且事务空间足够，文件系统可以在同一事务中删除文件名并回收存储。 | [虚拟文件系统与 ext4](docs/modules/vfs-ext4.md) |
| **回环通信省去了哪些工作？** | 本机通信省去网卡收发。传输控制协议（Transmission Control Protocol，TCP）仍处理握手、确认、重传、接收窗口和关闭。用户数据报协议（User Datagram Protocol，UDP）保留每条消息的边界和队列限额。 | [网络协议栈](docs/modules/kernel-network.md) |
| **如何观察内核行为？** | 开发者可以用扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）跟踪系统调用、调度和块请求。启用 `COST_DIAGNOSTICS` 的构建还可以分别统计执行、锁等待和排队成本。 | [事件跟踪](docs/modules/kernel-bpf.md) · [成本观测](docs/modules/kernel-cost.md) |
| **怎样隔离多个进程组使用的资源？** | 命名空间分别隔离主机名、进程号、进程间通信、网络、挂载、用户身份与控制组视图。控制组第二版（Control Groups version 2，cgroup v2）可限制任务数、处理器时间和驻留内存。 | [系统调用索引](docs/syscalls.md) |

---

## 三架构平台与接口覆盖对比

| 维度 | [RISC-V 64](docs/modules/riscv-boot.md) | [LoongArch 64](docs/modules/loongarch-boot.md) | [AArch64](docs/modules/aarch64-platform.md) |
| :--- | :--- | :--- | :--- |
| **引导与特权级** | OpenSBI 固件引导，内核运行于监管者模式（S-Mode） | 模拟器直接引导，内核运行于特权级 0（PLV0） | 支持 EL2（`virtualization=on`）降入 EL1 或直接 EL1 启动 |
| **基页 / 原生大页** | 4 KiB / 2 MiB | 16 KiB / 32 MiB | 4 KiB / 2 MiB |
| **地址转换与失效** | Sv39 三级页表，跨核 TLB 失效经 SBI `RFENCE` | 三级页表，软件 TLB 重填，跨核通过 IPI 同步 | 39 位虚拟地址，硬件广播失效（`TLBI ...IS`） |
| **中断与设备隔离** | PLIC / AIA（IMSIC MSI-X），MMIO / PCIe VirtIO & NVMe | ExtIOI（传统引脚 + MSI），PCIe VirtIO & NVMe | GICv2 / GICv3 + ITS（MSI-X），SMMUv3 DMA 隔离 |
| **架构特有能力举例** | 向量寄存器切换、`riscv_hwprobe()`、硬件直接访问用户内存 | 128 位与 256 位向量寄存器现场切换 | 内存标记、指针认证、受保护控制栈、可伸缩向量与矩阵扩展 |
| **系统调用编号（已接入 / 部分支持 / 旧入口）** | **291**（226 / 64 / 1） | **287**（224 / 62 / 1） | **290**（228 / 62 / 0） |

表中合计按编号去重，包含部分支持和保留的旧入口。三个架构共同接入 287 个编号。各架构的额外入口、允许的参数组合与错误码见[系统调用覆盖与语义索引](docs/syscalls.md)及十篇分卷。

---

## 真实应用与验证范围

- **用户态检查。** [229 项清单](tests/userland/inventory/)包括 10 项 BusyBox 检查、107 项静态链接和 110 项动态链接的 musl `libc-test`，以及两个上游批量脚本。执行器让 BoarOS 和 Linux 使用同一架构的相同程序和初始磁盘，比较退出状态和输出。各架构核数、内存与启动配置见[验证指南](docs/verification.md)。
- **客机内编译。** RISC-V 64 与 AArch64 上的离线 C 工具链可以构建并运行 Lua 5.4.3。RISC-V 64 与 LoongArch 64 还完成了 Ninja 驱动的 zlib 全量和增量构建，并在八核客机内从 Linux 源码生成了内核文件 `vmlinux`。
- **应用与网络服务。** RISC-V 64 与 LoongArch 64 上运行过 Git、SQLite、DuckDB、RocksDB、PostgreSQL、Redis 和 NGINX。多进程读取同一数据库、向多个订阅者分发消息、代理大量短连接，分别用内存映射数据库（Lightning Memory-Mapped Database Manager，LMDB）、NATS 和 HAProxy 验证。[各场景检查的结果](docs/verification.md#真实应用验证了哪些操作) · [固定工作量下的多核对照](docs/performance.md#61-固定工作量下的多核对照)
- **跟踪与调试。** `strace` 可以显示程序发出的系统调用，`bpftool` 和 `bpftrace` 用来观察内核事件。[工具验证范围](docs/verification.md#24-用户程序客机内编译和跟踪工具)

---

## 快速上手

### 方式一：一键编译并启动交互式命令行

在 Linux 宿主机按[工具链与开发环境指南](docs/toolchain.md)备妥交叉编译器、QEMU 与制盘工具后，按目标架构执行以下命令即可自动编译内核、生成 Alpine BusyBox ext4 根盘并启动客机交互 Shell：

```sh
# 1. RISC-V 64 交互式命令行
make shell-riscv

# 2. LoongArch 64 交互式命令行
make shell-loongarch QEMU_LOONGARCH64=qemu-system-loongarch64

# 3. AArch64 交互式命令行（单核日常启动 / 四核多核调度验证）
make shell-aarch64
make AARCH64_CPUS=4 shell-aarch64
```

> [!TIP]
> - 首次构建根盘会自动拉取固定版本的 Alpine 静态 BusyBox 并生成 `build/rootfs/<arch>.img`，后续启动自动复用盘内数据。
> - 构建系统默认从仓库附带的源码离线编译 `pahole`，把工具缓存到 `build/tools/pahole/`。它从内核调试信息生成类型信息。若宿主机已安装该工具，可直接运行 `make shell-riscv PAHOLE=pahole`。
> - 启动提示 `Please press Enter to activate this console.` 后按回车进入 `/ #`，可执行 `uname -a`、`cat /proc/cpuinfo`、`zcat /proc/config.gz`、`ps` 等命令；输入 `poweroff -f` 安全卸载磁盘并关机。

#### 进入命令行后，怎样查看设备和进程？

内核先识别根盘并挂载 ext4，再运行盘上的 `/init`。BusyBox 读取 `/etc/inittab`，在启动串口命令行前依次挂载以下三个文件系统。

| 挂载点 | 内容来源 | 在客机中查看 |
| --- | --- | --- |
| `/dev`（devtmpfs） | 内核已登记的设备节点。默认根盘对应 `/dev/vda`，串口对应 `/dev/ttyS0`。 | `ls -l /dev` |
| `/sys`（sysfs） | 内核维护的设备属性。例如，根盘的逻辑块大小以字节为单位。 | `cat /sys/block/vda/queue/logical_block_size` |
| `/proc`（procfs） | 进程与系统的运行状态。例如，当前进程能看到哪些挂载。 | `cat /proc/self/mountinfo` |

制盘时这三个目录都是空的。启动时，内核根据登记的设备生成节点，因此单独添加一块受支持的磁盘，无须重新制盘。通过 `/` 可以访问根盘上的文件，`/dev/vda` 则是整块磁盘的设备文件。

已有根盘会沿用盘内的启动配置。要保留旧盘并试用新版环境，可指定一个新目录，例如 `make shell-riscv ROOTFS_DIR=build/rootfs-new`。后续使用同一目录即可继续使用这块盘。

### 方式二：在 Docker 容器中构建与启动

仓库根目录的 [Dockerfile](Dockerfile) 预装了 **RISC-V 64 与 LoongArch 64** 交叉工具链、QEMU 与 `pahole`（AArch64 环境配置见[工具链指南](docs/toolchain.md#四aarch64-开发环境配置)）：

```sh
# 1. 构建开发镜像
docker build --platform linux/amd64 -t boaros-dev .

# 2. 挂载仓库并启动交互式命令行（LoongArch 可改用 shell-loongarch QEMU_LOONGARCH64=qemu-system-loongarch64）
docker run --rm -it --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/workspace" \
  boaros-dev make -j4 shell-riscv PAHOLE=pahole
```

### 方式三：仅编译内核或手动指定虚拟机参数

| 架构 | 编译期常用配置（`make` 参数） | 运行期常用 QEMU 参数 |
| :--- | :--- | :--- |
| **RISC-V 64** | `make`（产物 `kernel-rv`）<br/>多核与诊断：`SMP=1 SMP_CPUS=4 USER_SMP=1`、`LOCK_DEBUG=1`、`COST_DIAGNOSTICS=1` | `QEMU_MEMORY=1G`、`QEMU_RISCV_FIRMWARE=default`（其余选型见[参数选型指南](docs/toolchain.md#五构建配置与-qemu-启动参数选型指南)） |
| **LoongArch 64** | `make kernel-la`（产物 `kernel-la`）<br/>多核与诊断：`LA_SMP=1 LA_SMP_CPUS=4`、`LOCK_DEBUG=1`、`COST_DIAGNOSTICS=1` | `QEMU_MEMORY=1G`、`QEMU_LOONGARCH64=...` |
| **AArch64** | `make kernel-aarch64`（产物 `build/aarch64/Image`）<br/>`AARCH64_CPUS=1\|2\|4\|8`（多核默认开启用户态调度） | 默认 Cortex-A57、GICv2、1 GiB 内存与单队列根盘；可选 GICv3+ITS、SMMUv3、EL2 与 MTE（见[AArch64 配置](docs/toolchain.md#42-按验证目标启动)） |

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

**AArch64（多核验证将 `AARCH64_CPUS` 与 `-smp` 同步改为 `4`，其余参数见[AArch64 启动指南](docs/toolchain.md#42-按验证目标启动)）：**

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

</details>

---

## 仓库目录结构与文档导航

| 阅读层次 | 源码目录入口 |
| :--- | :--- |
| 处理器如何接管引导、响应中断与切换现场 | [架构入口](arch/) · [平台与中断路由](platform/) · [外设驱动](drivers/) |
| 系统调用如何分派、任务如何调度与事件跟踪 | [系统调用](kernel/syscall/) · [调度与同步](kernel/sched/) · [程序跟踪](kernel/bpf/) |
| 地址空间、统一页缓存、文件系统与网络协议 | [内存管理](mm/) · [文件与存储](fs/) · [网络协议栈](net/) |
| 公共契约、基础函数与用户态映射共享代码 | [公共头文件](include/) · [基础函数](lib/) · [vDSO](vdso/) |
| 构建配置、制盘工具、测试框架与第三方源码 | [默认配置](config/) · [开发工具](tools/) · [测试体系](tests/) · [第三方源码](third_party/) |

| 核心文档 | 说明 |
| :--- | :--- |
| **[系统总体架构与核心设计](docs/design.md)** | 架构分工、加锁顺序、跨核回收与存储持久化 |
| **[系统调用覆盖与语义索引](docs/syscalls.md)** | 按架构查编号、函数原型、支持的标志和错误码 |
| **[性能工程与关键优化](docs/performance.md)** | 从应用耗时定位内核开销，比较改动对吞吐、延迟与处理器时间的影响 |
| **[接口行为与验证](docs/verification.md)** | 宿主故障注入、三架构客机、Linux 专题对照与 229 项用户态检查 |
| **[完整文档中心](docs/README.md)** | 52 篇子系统手册、10 篇系统调用分卷与 6 篇机制专题剖析的分类索引 |
| **[工具链与开发环境指南](docs/toolchain.md)** | 三架构工具链、QEMU 启动参数选型、离线 `pahole` 与 Docker 构建 |
| **[性能优化与开发待办](docs/Todo.md)** | 后续待优路径、尚未接入的 Linux 特性清单与真实硬件板级移植计划 |
| **[第三方来源与许可](docs/third-party.md)** | 仓库分发组件（`lwIP`、`lwext4`、BLAKE2s、ChaCha20、`pahole`）及验证软件来源 |
| **[参与开发与贡献指南](CONTRIBUTING.md)** | 编码规范、回归测试约定、文档术语规则与 Git 提交格式 |
