# BoarOS 工具链与开发环境指南

本文介绍在 Linux 宿主机或 Docker 容器中搭建 BoarOS 构建与运行环境的方法，覆盖 **RISC-V 64**、**LoongArch 64** 与 **AArch64** 三个目标架构，并说明内核类型信息生成工具 `pahole` 的离线构建与常用开发调试命令。

---

## 一、环境依赖概览

构建内核需要 **GNU Make**、目标架构的 **交叉 GCC 工具链**、**Python 3** 与 **Git**；运行虚拟机需要对应架构的 **QEMU 系统模拟器**；首次自动生成交互式 ext4 根文件系统镜像还需要 `curl` 与 `e2fsprogs`（调用 `mkfs.ext4` 与 `debugfs`）。

| 目标架构 | 推荐交叉编译器 | QEMU 模拟器 | 内核编译模式与默认产物 |
| :--- | :--- | :--- | :--- |
| **RISC-V 64** | `riscv64-unknown-elf-gcc` 或 `riscv64-elf-gcc` | `qemu-system-riscv64` | GNU C11 · 独立运行环境（freestanding）· `kernel-rv` |
| **LoongArch 64** | `loongarch64-unknown-linux-gnu-gcc` | `qemu-system-loongarch64` | GNU C11 · 独立运行环境 · LP64S · `kernel-la` |
| **AArch64** | `aarch64-linux-gnu-gcc` | `qemu-system-aarch64` | GNU C11 · 独立运行环境 · `build/aarch64/Image` |

各构建工具、参考实现与验证程序的上游来源和校验摘要集中记录在[第三方来源与许可](third-party.md)与 [`references/sources.tsv`](../references/sources.tsv)。

### 内核类型信息工具（`pahole`）的离线构建

编译三个架构的生产内核镜像时，构建系统都会调用 `pahole`，从内核的调试信息（Debugging With Attributed Record Formats，DWARF）直接提取 **BPF 类型格式（BPF Type Format，BTF）** 并嵌入内核镜像（运行时暴露于 `/sys/kernel/btf/vmlinux`），供 `bpftool`、`libbpf` 与 `bpftrace` 使用。

- **默认离线构建**：执行 `make`、`make kernel-la` 或 `make kernel-aarch64` 时，构建脚本（`tools/build-pahole.py`）会自动使用宿主机 C 编译器从 `third_party/sources/` 离线构建 `pahole`，并缓存至 `build/tools/pahole/`（详见[eBPF 与跟踪手册](modules/kernel-bpf.md)）。宿主机需安装 C 编译器、`binutils`、`CMake`、`pkg-config`、`patch` 以及包含静态库 `libz.a`、`libdl.a` 的开发包。
- **复用系统已安装版本**：若宿主机已安装 `pahole`，只需在 `make` 命令行追加 `PAHOLE=pahole` 即可跳过本地构建。

---

## 二、RISC-V 64 开发环境配置

通过发行版软件源或预编译包安装交叉 GCC、`binutils` 与 `qemu-system-riscv64` 并加入 `PATH`。构建系统默认优先探测 `riscv64-unknown-elf-`，其次探测 `riscv64-elf-`，也可显式覆盖：

```sh
make CROSS_COMPILE=riscv64-elf-
make shell-riscv QEMU_RISCV64=qemu-system-riscv64
```

- **指令集子扩展自适应**：构建脚本自动探测工具链是否支持显式子扩展名 `rv64imac_zicsr_zifencei`，兼容不同版本的 GCC 与汇编器。
- **用户态虚拟动态共享对象（Virtual Dynamic Shared Object，vDSO）链接器**：内嵌的 vDSO 是一个用户态共享 ELF 文件，链接时需要 `riscv64-linux-gnu-ld` 或 `riscv64-linux-musl-ld`（可通过 `RV_VDSO_LD=/path/to/ld` 显式指定）。
- **多核与诊断开关**：默认配置位于 [`config/default.mk`](../config/default.mk)，可用 `SMP=1 SMP_CPUS=4 USER_SMP=1` 构建 4 核对称多处理（Symmetric Multiprocessing，SMP）内核，用 `LOCK_DEBUG=1` 开启锁序审计，用 `COST_DIAGNOSTICS=1` 开启阶段耗时统计。

---

## 三、LoongArch 64 开发环境配置

### 3.1 交叉编译器

安装龙芯交叉工具链并加入 `PATH`（构建脚本自动识别 `loongarch64-unknown-linux-gnu-` 或 `loongarch64-linux-gnu-`）：

```sh
make kernel-la LA_CROSS_COMPILE=loongarch64-unknown-linux-gnu-
make LA_SMP=1 LA_SMP_CPUS=4 kernel-la
```

内核态采用纯整数调用约定（关闭自动向量化与内核态向量指令生成），用户态的浮点及 LSX / LASX 向量寄存器现场由内核按需保存和恢复。

### 3.2 QEMU 模拟器与硬件实时时钟（Real-Time Clock，RTC）补丁

常规交互式启动可直接使用发行版自带的 `qemu-system-loongarch64`。若需运行覆盖 LoongArch 硬件 RTC 模型的专项测试，可执行以下命令基于仓库固定源码与补丁构建配套模拟器：

```sh
make prepare-la-tools
# 产物位于 build/qemu-la-rtc/qemu-system-loongarch64
```

之后通过 `QEMU_LOONGARCH64=build/qemu-la-rtc/qemu-system-loongarch64` 指定使用该模拟器。

### 3.3 LoongArch 静态用户态工具链（可选）

如需本地编译运行面向 16 KiB 页对齐的 LoongArch 静态用户态测试程序与 BusyBox，可执行：

```sh
make prepare-la-userland
```

该入口从固定源码归档构建 LP64S 用户态 GCC、`musl` 与 BusyBox 并缓存至 `build/loongarch/`（首次编译 GCC 需宿主机 C++ 编译器及 GMP、MPFR、MPC 开发库）。

---

## 四、AArch64 开发环境配置

安装 `aarch64-linux-gnu-gcc`、`binutils` 与 `qemu-system-aarch64` 并加入 `PATH`。构建脚本默认使用 `aarch64-linux-gnu-` 工具链前缀，可用 `AARCH64_CROSS_COMPILE` 覆盖。

### 4.1 日常启动与早期引导

日常开发从 `make shell-aarch64` 开始。它用 Cortex-A57、第二版通用中断控制器（Generic Interrupt Controller version 2，GICv2）、一个虚拟核和 1 GiB 内存直接启动内核，通过单队列 VirtIO 内存映射输入输出（Memory-Mapped I/O，MMIO）根盘进入交互命令行。这个组合覆盖串口、定时器、根盘和用户程序的启动路径，便于定位基础问题。检查多核调度时只将核数改为 4。

```sh
make shell-aarch64
make AARCH64_CPUS=4 shell-aarch64
```

如果启动卡在挂载根盘之前，可以用 `make run-aarch64` 单独检查早期引导和定时器。这个入口不挂根盘。只构建镜像时用 `make kernel-aarch64`，默认输出到 `build/aarch64/Image`，四核镜像默认输出到 `build/aarch64-smp4/Image`。

### 4.2 按验证目标启动

| 验证目标 | 入口 | 配置依据 |
| :--- | :--- | :--- |
| GICv3 和多核调度 | `make test-aarch64-gicv3` | 用第三版通用中断控制器（GICv3）检查定时器、核间中断和多核调度。交互检查用 `make AARCH64_CPUS=4 AARCH64_GIC_VERSION=3 shell-aarch64`，此时 MMIO 根盘的完成中断仍由启动核处理。 |
| PCI VirtIO 分核中断 | `make test-aarch64-virtio-msix` | 用 GICv3 的中断转换服务（Interrupt Translation Service，ITS）投递扩展消息信号中断（Message Signaled Interrupts Extended，MSI-X）。手动对照时固定同一个 PCI VirtIO 磁盘，分别提供 1 条和 4 条请求队列。 |
| PCIe 设备隔离 | `make test-aarch64-smmuv3` | 为 PCIe 设备开启系统内存管理单元第三版（System Memory Management Unit version 3，SMMUv3），检查直接内存访问（Direct Memory Access，DMA）的隔离、设备读写和回收。手动定位隔离开销时固定磁盘、核数、队列数和中断配置。 |
| 异常级别引导 | `make test-aarch64-boot` | 检查从异常级别（Exception Level，EL）1 进入，以及从 EL2 进入后降到 EL1。手动比较入口时固定内存大小，只改变机型选项 `virtualization=on/off`。 |
| Arm 处理器扩展 | 对应的[处理器扩展验证入口](modules/aarch64-extensions.md) | 使用支持待测扩展的处理器模型。内存标记扩展（Memory Tagging Extension，MTE）用 `make test-aarch64-mte`。手动启用时同时选 `AARCH64_CPU=max AARCH64_MTE=on`。 |

对于 BoarOS 与 Linux 的性能对照，固定 QEMU 版本、处理器模型、内存、虚拟核数、磁盘类型、队列数和中断配置。定位某条路径时每次只改该路径依赖的选项。单独改处理器模型可能改变客体可用指令和执行路径。`max` 的能力随 QEMU 版本及机型选项变化，适合验证扩展。 [QEMU virt 处理器与机型选项](https://www.qemu.org/docs/master/system/arm/virt.html)

### 4.3 手动启动时怎样设置参数

从[手动启动示例](../README.md#方式三仅编译内核或手动指定虚拟机参数)出发。日常启动的编译和机型默认值分别见 [`config/default.mk`](../config/default.mk) 和 [`arch/aarch64/build.mk`](../arch/aarch64/build.mk)。

| 参数 | 由谁使用 | 怎样设置 |
| :--- | :--- | :--- |
| `AARCH64_CPUS`、`-smp`、`-m` | 构建系统、QEMU | `AARCH64_CPUS` 决定内核的核数上限（1、2、4 或 8），多核构建默认启用用户态多核调度。`-smp` 决定客体实际核数，不得超过镜像上限。`-m` 决定客体内存大小，可独立调整。`shell-aarch64` 同时用 `AARCH64_CPUS` 设置内核上限和 `-smp`。 |
| `-machine virt`、`-kernel`、`-cpu` | QEMU | `virt` 指定虚拟平台，`-kernel` 直接装入 BoarOS 的 `Image`，`-cpu` 指定客体处理器模型。日常用 `-cpu cortex-a57`。Make 对应的处理器变量是 `AARCH64_CPU`，QEMU 可执行文件由 `QEMU_AARCH64` 指定。 |
| `gic-version`、`virtualization`、`mte` | QEMU 的 `-machine` | 日常用 `gic-version=2`。检查 GICv3 或 PCIe 分核中断时选 `gic-version=3`。`virtualization=on` 暴露 EL2，适用于验证内核的 EL2 进入路径。`mte=on` 为支持 MTE 的虚拟处理器提供带标签的内存。 |
| `-drive`、`-device` | QEMU | `-drive ...,if=none,id=root` 将镜像登记为后端。由 `-device ...,drive=root` 决定客体看到的是 MMIO 磁盘还是 PCIe 磁盘。MMIO 用 `virtio-blk-device` 并设置 `-global virtio-mmio.force-legacy=off`。PCIe 用 `virtio-blk-pci,disable-legacy=on`，由设备参数选择现代 VirtIO 接口。 |
| `num-queues`、`vectors` | QEMU 的 `-device` | 基线固定 `num-queues=1`。四核分队列对照用 `num-queues=4`，BoarOS 使用设备队列数、在线核数和 8 三者中的最小值。四条 PCI VirtIO 队列独立投递时需要 4 个数据向量和 1 个配置向量。QEMU 通常按队列数加一提供向量，也可用 `vectors=5` 显式固定。 |
| `iommu=smmuv3`、`iommu_platform=on` | 分别由 QEMU 的 `-machine` 和 `-device` 使用 | 先用现有 PCIe 设备配置跑通无隔离路径。启用隔离时，机型选项创建 SMMUv3，VirtIO-PCI 设备选项声明它能使用经转换的 DMA 地址。只在 `shell-aarch64` 上设置 `AARCH64_IOMMU=smmuv3` 时，默认 MMIO 根盘仍走原有 DMA 路径。 |

手动检查 PCIe 根盘时，保留示例中的 `-drive`，将机型改为 `-machine virt,gic-version=3,mte=off,iommu=none`，将根盘设备改为 `-device virtio-blk-pci,drive=root,disable-legacy=on,num-queues=1`。验证四队列时用四核镜像并设置 `-smp 4`，将 `num-queues` 改为 `4`。单独检查分核中断的作用时，两组都保持四队列，分别使用 ITS 和在 `-machine` 中加 `msi=off` 的传统引脚中断配置。

> [!NOTE]
> `LOCK_DEBUG` 与 `COST_DIAGNOSTICS` 目前仅接入 RISC-V 64 与 LoongArch 64 构建；AArch64 生产内核默认启用内核返回地址指针认证（`-mbranch-protection=pac-ret`）并嵌入 BTF 信息。

---

## 五、构建配置与 QEMU 启动参数选型指南

BoarOS 把运行一套虚拟机的配置明确分成**三层**，互不混淆：

1. **编译期内核配置（决定内核镜像编入了什么功能与核数上限）**：默认值集中在 [`config/default.mk`](../config/default.mk) 与 [`Makefile`](../Makefile)，可在 `make` 命令行覆盖，构建产物中以 `CONFIG_*` 导出至客机 `/proc/config.gz`（可用 `zcat /proc/config.gz` 核对，详见[进程文件系统](modules/procfs.md#11-procconfiggz-与构建配置导出)）。
2. **QEMU 启动参数（决定虚拟机实际提供的硬件拓扑、外设与中断控制器）**：通过 `-machine`、`-cpu`、`-smp`、`-m`、`-device` 传递，客机启动后由设备树或 PCIe 枚举动态发现（在线核与内存可通过 `/proc/cpuinfo`、`/proc/meminfo` 核对）。
3. **内核启动命令行（`-append`）**：同一份内核镜像在启动时按需切换运行策略（如开启 NVMe 多队列）。

### 5.1 编译期构建变量总览（`config/default.mk` / `Makefile`）

| 变量名 | 默认值 | 适用架构与作用 |
| :--- | :--- | :--- |
| `SMP` / `SMP_CPUS` / `USER_SMP` | `0` / `2` / `0` | RISC-V 64 多核开关、核数上限（仅允许 `2`、`4`、`8`，`SMP=0` 时固定单核）与用户态 SMP 调度开关；4 核用户态多核传 `SMP=1 SMP_CPUS=4 USER_SMP=1`。 |
| `LA_SMP` / `LA_SMP_CPUS` | `0` / `2` | LoongArch 64 多核开关与核数上限（仅允许 `2`、`4`、`8`，`LA_SMP=0` 时固定单核）；开启 `LA_SMP=1` 时自动启用用户态多核调度。 |
| `AARCH64_CPUS` / `AARCH64_USER_SMP` | `1` / 自动联动 | AArch64 核数上限（仅允许 `1`、`2`、`4`、`8`）；大于 `1` 时自动置 `AARCH64_USER_SMP=1`。 |
| `LOCK_DEBUG` / `COST_DIAGNOSTICS` | `0` / `0` | RISC-V 64 与 LoongArch 64 诊断开关：分别启用两级锁序实时审计与 `/proc/boaros_cost` 细粒度阶段计时（正式测性能须关闭）。 |
| `NET_IPV4` / `NET_NETMASK` | `0x0a4d0002` / `0xffffff00` | 网卡默认静态 IPv4 地址与子网掩码（默认 `10.77.0.2/24`）。 |
| `INIT_CONFIG` | `config/init.json` | 首个用户进程（PID 1）启动命令、参数与环境变量配置。 |
| `LOOPBACK_TCP_MSS` | `16384` | 本机回环 TCP 默认最大报文段长度（可传 `8192` 缩减固定满长槽内存占用）。 |
| `ROOTFS_DIR` / `PAHOLE` | `build/rootfs` / 离线构建 | 交互根盘缓存目录；传 `PAHOLE=pahole` 可直接复用宿主机已安装的 `pahole`。 |

### 5.2 QEMU 启动参数与硬件特性选型

- **核数与内存搭配**：`QEMU_MEMORY`（默认 `1G`）控制 `-m`；QEMU 的 `-smp` 不应超过内核镜像编译时设定的核数上限。`make shell-aarch64` 会把 `AARCH64_CPUS` 同时传给内核编译与 QEMU `-smp`；而 `make shell-riscv` / `make shell-loongarch` 固定传 `-smp 1`，启动多核 RISC-V / LoongArch 请用手动 QEMU 命令（见[项目主页方式三](../README.md#方式三仅编译内核或手动指定虚拟机参数)）。
- **三架构默认 `shell-*` 外设差异**：`make shell-riscv` 与 `make shell-loongarch` 默认带 `-nic none` 且不挂随机数设备；`make shell-aarch64` 默认额外挂载用户网络（`10.77.0.0/24`，宿主侧 `10.77.0.1`）与 `virtio-rng-device`。

| 目标场景 | 推荐 QEMU 参数组合 | 配套说明 |
| :--- | :--- | :--- |
| **RISC-V 基础启动 / 交互** | `-machine virt -bios default`（`QEMU_RISCV_FIRMWARE`）<br>`-device virtio-blk-device,drive=root` | PLIC 引脚中断 + VirtIO-MMIO 根盘。 |
| **RISC-V 分核 MSI-X（NVMe / `igb`）** | `-machine virt,aia=aplic-imsic` | 启用高级中断架构（AIA），设备 MSI-X 直达目标核 IMSIC 文件（见[NVMe 与三架构 MSI-X](modules/nvme-pci.md)）。 |
| **LoongArch 基础启动 / 交互** | `-machine virt -cpu la464`<br>`-device virtio-blk-pci,drive=root,disable-legacy=on` | 现代 VirtIO-PCI（必须 `disable-legacy=on`）；ExtIOI 支持前 4 核 MSI-X。 |
| **VirtIO 块设备多队列** | `-device virtio-blk-pci,...,num-queues=4` | 队列数取设备提供的队列数、在线核数和 8 三者中的最小值。PCI VirtIO 块设备每条队列需要 1 个数据向量，另需 1 个配置向量，才能使用独立队列中断。 |
| **NVMe 多队列模式** | `-append 'boaros.nvme_multiqueue=1'` | 默认每台 NVMe 控制器建 1 对数据队列；加入该启动参数后按核数、配额与 MSI-X 向量建立最多 8 对数据队列。 |

AArch64 的处理器、引导级别、中断与设备隔离配置见[按验证目标选择入口](#42-按验证目标启动)。

---

## 六、使用 Docker 零配置构建（RISC-V / LoongArch）

仓库根目录的 [Dockerfile](../Dockerfile) 预装了 **RISC-V 64 与 LoongArch 64** 交叉编译器、QEMU 与 `pahole`（基于 x86-64 Arch Linux Archive 快照与龙芯 GCC 15.1.0 工具链；AArch64 请在宿主机安装 `aarch64-linux-gnu-gcc` 与 `qemu-system-aarch64`）：

```sh
# 1. 构建开发镜像
docker build --platform linux/amd64 -t boaros-dev .

# 2. 挂载源码并一键编译启动（将 shell-riscv 替换为 shell-loongarch 可启动龙芯平台）
docker run --rm -it --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/workspace" \
  boaros-dev make -j4 shell-riscv
```

镜像已预设 `PAHOLE` 与 `QEMU_LOONGARCH64` 环境变量，开箱即可完成内核构建与交互式启动。

---

## 七、常用开发与调试入口速查

| 命令 | 作用 |
| :--- | :--- |
| `make shell-riscv` / `make shell-loongarch` / `make shell-aarch64` | 编译对应架构内核、自动制作 ext4 根盘并启动进入交互式 `/ #` |
| `make run-riscv` / `make run-loongarch` / `make run-aarch64` | 无盘快速启动内核，检查早期引导、设备树探测与自检日志 |
| `make debug-riscv` | 以 GDB 调试模式启动 RISC-V 虚拟机（在入口暂停并监听端口 `1234`） |
| `make test-riscv` / `make test-loongarch` | 运行 RISC-V 64 与 LoongArch 64 核心子系统与驱动回归套件 |
| `make test-aarch64-boot` / `make test-aarch64-shell` / `make test-aarch64-smp` | 运行 AArch64 引导（EL1/EL2）、交互根盘与 2/4/8 核 SMP 验证 |
| `make test-stack-usage` / `make test-stack-usage-la` / `make test-stack-usage-aarch64` | 校验三架构生产内核的单函数栈帧占用预算 |
