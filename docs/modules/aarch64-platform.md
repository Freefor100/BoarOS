# AArch64 平台架构、内存管理、中断与设备隔离

BoarOS 的 **AArch64** 后端面向 64 位 Armv8-A 体系结构（在 QEMU `virt` 虚拟平台上以 `cortex-a57` 与 `max` 处理器模型验证），复用与 RISC-V 64、LoongArch 64 相同的调度器、虚拟内存管理、虚拟文件系统（Virtual File System，VFS）、多核网络栈和扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）公共源码。

本文系统说明 AArch64 平台层的引导、39 位分页与地址空间标识符（Address Space Identifier，ASID）管理、通用中断控制器（Generic Interrupt Controller，GIC）与中断转换服务（Interrupt Translation Service，ITS）、系统内存管理单元第三版（System Memory Management Unit version 3，SMMUv3）直接内存访问（Direct Memory Access，DMA）隔离、外设驱动与 1～8 核对称多处理（Symmetric Multiprocessing，SMP）机制。处理器安全与向量/矩阵计算扩展见[AArch64 处理器安全与计算扩展](aarch64-extensions.md)。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `arch/aarch64/boot.S`、`main.c`、`linker.ld` | 异常级别（Exception Level，EL）2 降级与 EL1 入口、早期高半区页表建立、设备树物理内存划定与内核启动 |
| `arch/aarch64/mmu.c`、`include/arch/aarch64/mmu.h` | 39 位 3 级页表（4 KiB 基页 / 2 MiB 大页）、ASID 分配与范围 TLB 失效、S1PIE 间接权限、写时复制与秘密内存直映撤除 |
| `arch/aarch64/context.c`、`context_switch.S`、`task.c`、`trap.c` | 任务上下文切换、异常与系统调用（`SVC`）陷入分发、`TPIDR_EL0`/`TPIDR_EL1` 管理与系统调用返回 |
| `arch/aarch64/user_copy.S` | 本核用户内存直接拷贝（`LDTR` / `STTR` 按用户态权限访存并配合异常表精准恢复） |
| `arch/aarch64/smp.c` | 1～8 核电源状态协调接口（Power State Coordination Interface，PSCI）从核唤醒、跨核指令缓存同步与停驻关机 |
| `platform/aarch64_virt.c`、`aarch64_uart.c` | GICv2 / GICv3 初始化、每核虚拟定时器、PL011 串口终端与 PL031 硬件实时时钟（Real-Time Clock，RTC） |
| `platform/aarch64_its.c`、`aarch64_pci.c`、`aarch64_smmuv3.c` | PCIe 配置空间枚举、GICv3 ITS 分核扩展消息信号中断（MSI-X）路由与 SMMUv3 第二阶段 DMA 隔离 |
| `platform/aarch64_root.c`、`aarch64_virtio.c` | VirtIO-MMIO / VirtIO-PCI / NVMe / Intel 82576（`igb`）外设探测、ext4 根文件系统挂载与首个用户进程启动 |

---

## 二、异常级别引导与内存地址空间

### 2.1 EL2 / EL1 引导与高半区切换

Armv8-A 把特权级称为**异常级别（Exception Level，EL）**。`EL0` 运行用户程序，`EL1` 运行操作系统内核，`EL2` 通常由虚拟化监控程序使用。在 BoarOS 使用的 QEMU `virt` 直接引导配置中，默认从 `EL1` 进入，向 `-machine` 加入 `virtualization=on` 后从 `EL2` 进入。引导测试分别用 512 MiB 和 1 GiB 搭配这两个入口。QEMU 的 `-m` 参数只设置客体内存大小。

BoarOS 的启动汇编（`arch/aarch64/boot.S`）同时兼容两种入口：若从 `EL2` 进入，先配置硬件转发与计时器访问权限后平滑降级至 `EL1`；随后建立临时启动页表，将执行位置切换到高半区内核虚拟地址，通过扁平设备树（Flattened Device Tree，DTB）探测可用物理内存与保留区，初始化共用伙伴物理页分配器，安装正式页表并撤除低地址恒等映射。

### 2.2 双页表根、39 位分页与大页支持

与单页表根架构不同，AArch64 硬件原生提供两套页表基址寄存器：
- **内核页表（`TTBR1_EL1`）**：映射内核代码、数据、直映物理内存与设备寄存器，在切换用户进程时始终保留全局地址转换；每个 16 KiB 内核栈下方均保留 1 页未映射的 4 KiB 硬件防溢出保护页。
- **用户页表（`TTBR0_EL1`）**：每个用户地址空间独立拥有一套 39 位 3 级页表（第 1 级起步，第 3 级为 4 KiB 基础页，第 2 级块描述符支持 **2 MiB 原生大页**）。

页表后端完全对接共用虚拟内存管理（Virtual Memory Management，VMM）的准备与延迟回收协议：
- **批量编辑与延迟退页**：缺页路径可在同一末级页表内一次发布多项邻页映射；`mprotect` 等批量改权每次至多处理 16 项并允许批次间释放保护锁；范围拆除先摘除页表项，待跨核转换后备缓冲器（Translation Lookaside Buffer，TLB）失效完成后再归还数据页与空页表。
- **两阶段 `fork` 与远端写时复制**：页表复制先在准备阶段构建子页表，再于提交阶段把共享私有页改为只读并同步父页表转换；`process_vm_writev` 对正在其他核运行的目标进程触发写时复制（Copy-on-Write，CoW）时，先撤销旧项并等待相关核 TLB 失效，再发布新页表项（覆盖 4 KiB 基页与 2 MiB 大页拆分）。
- **秘密内存（`memfd_secret`）**：启动时物理页分配器管理区使用 4 KiB 细粒度直映，首次装入秘密页时可精准撤除该页内核直映并在相关核失效 TLB，归还时恢复直映。
- **一级权限间接扩展（Stage 1 Permission Indirection Extension，S1PIE）**：硬件支持时配置 `PIR_EL1` / `PIRE0_EL1` 实现更丰富的页权限编码（如受保护控制栈专用页），旧核自动回退直接权限编码。

### 2.3 ASID 标签与分级 TLB 失效策略

为了避免每次进程切换都清空整个 TLB，AArch64 为每个用户地址空间分配**地址空间标识符（ASID）**（按启动处理器能力选用 8 位或 16 位宽度）：

- **独占 ASID 与页表根借用**。切换到另一个用户地址空间时，处理器把新页表根与 ASID 写入 `TTBR0_EL1`，保留其他地址空间的转换缓存。单核和多核都可在切到内核任务时保留刚离开的用户页表根。多核仅借用独占 ASID 的根，返回同一个地址空间时复用已持有的页表根和内存管理记录引用。独占 ASID 用尽时，使用预留共享标签，切入时执行本地失效。
- **销毁前归还借用**。最后一个地址空间持有者先确认没有处理器仍在执行该地址空间，再用核间中断（Inter-Processor Interrupt，IPI）通知还借用页表根的处理器。目标核切到空页表根并归还引用后予以确认。销毁方使旧转换失效，再释放页表并归还 ASID。 [地址空间生命周期](../../mm/mm.c) · [跨核确认](../../arch/aarch64/smp.c)
- **返回用户态**。调度切换和 `exec` 在交付用户寄存器之前安装目标进程的页表根。系统调用和中断返回沿用这个页表根，省去每次返回时读取 `TTBR0_EL1` 的操作。独立的用户程序执行入口负责安装和恢复临时页表根。 [用户态入口](../../arch/aarch64/context.c)
- **分级 TLB 失效**：
  - 变更 ≤ 16 个基页：按虚拟地址与 ASID 逐页失效；
  - 变更 17～32 页且全部在线核支持范围失效扩展（`FEAT_TLBIRANGE`）：使用 `RVAE1` / `RVAE1IS` 范围失效（奇数页末尾补 1 次单页失效）；
  - 变更 > 32 页、整地址空间回收或缺少 `FEAT_TLBIRANGE` 且超过 16 页：直接按 ASID 失效（`ASIDE1IS`），兼顾硬件规范与 QEMU 软件模拟性能。

### 2.4 本核直接用户拷贝

在当前核访问已激活的用户地址空间时，`arch/aarch64/user_copy.S` 使用 `LDTR` / `STTR` 指令按 **EL0 用户态权限**直接读写用户虚拟地址，配合异常表与共用缺页重试路径完成精确前缀统计，免去逐页查询软件页表的固定开销；跨地址空间拷贝仍走共用页表查询与物理页固定借用接口。

---

## 三、中断控制器（GICv2 / GICv3 / ITS）与多核 SMP

### 3.1 中断架构与 MSI-X 分核路由

内核从设备树自动识别 GIC 版本与寄存器窗口：
- **GICv2**（默认，`AARCH64_GIC_VERSION=2`）：通过内存映射的处理器接口收发中断；
- **GICv3**（`AARCH64_GIC_VERSION=3`）：按处理器亲和标识定位每核重分发器（Redistributor），通过系统寄存器低开销收发中断。

两代控制器均接入每核虚拟定时器（`CNTV_CVAL_EL0` / `CNTVCT_EL0`，内核与 vDSO 共享同一虚拟计数基准）和跨核软件触发中断（Software Generated Interrupt，SGI）。串口、实时时钟、内存映射输入输出（Memory-Mapped I/O，MMIO）VirtIO 设备和 PCI 传统引脚中断（INTx）使用共享外设中断（Shared Peripheral Interrupt，SPI），由启动核处理。ITS 根据 PCI 请求者编号和事件号选择局部外设中断（Locality-specific Peripheral Interrupt，LPI）及其目标核。

```mermaid
flowchart LR
    subgraph Devices["外设与总线"]
        MMIO["PL011 / PL031 / VirtIO-MMIO<br/>（传统共享外设中断 SPI）"]
        PCI["VirtIO-PCI 多队列 · NVMe 多队列<br/>Intel 82576（igb）网卡"]
    end

    subgraph GIC["GICv3 + 中断转换服务（ITS）"]
        Dist["分发器（Distributor）"]
        ITS["ITS 请求者编号与事件号 → LPI"]
    end

    subgraph CPUs["1～8 核处理器（Redistributor）"]
        CPU0["CPU0（启动核）"]
        CPUN["其他已上线的核"]
    end

    MMIO --> Dist --> CPU0
    PCI -- "启用 ITS MSI-X" --> ITS
    PCI -- "MSI-X 不可用时尝试 INTx" --> Dist
    ITS -- "目标为启动核" --> CPU0
    ITS -- "目标为其他核" --> CPUN
```

在 GICv3 且设备树提供 `msi-map` 指向 ITS 时，内核优先为 PCIe 设备启用 **MSI-X**：
- **VirtIO-PCI 块设备**。单队列使用 1 个数据向量。多队列优先为每条请求队列申请独立向量，并为配置变化另申请 1 个向量。独立向量申请失败时，驱动保留全部请求队列，先尝试用 1 个共享 MSI-X 向量处理完成中断，再尝试 INTx。单队列或共享向量按设备自动分配目标核，多核配置从首个次级核开始轮转。
- **VirtIO 与 Intel 82576 网卡**：收发队列共用 1 个队列向量（`igb` 的零拷贝接收队列亦复用该向量），链路状态变化使用独立向量。
- **NVMe 控制器**。使用独立向量时，管理队列的向量 0 交给启动核。开启 `boaros.nvme_multiqueue=1` 后最多建立 8 对数据队列。独立向量不足时先缩减数据队列数，再尝试让管理队列和单对数据队列共用 1 个 MSI-X 向量。共享向量由 ITS 自动选核。MSI-X 不可用时尝试 INTx。 [NVMe PCIe 存储与多架构 MSI-X](nvme-pci.md)
- **设备停机**。驱动屏蔽设备中断并确认设备停止 DMA 后，撤销 ITS 消息映射，等待已进入的中断处理程序返回，再归还向量。

### 3.2 1～8 核 SMP 启动与用户态调度

通过 `AARCH64_CPUS=1|2|4|8` 选择核数上限。启动核解析设备树处理器拓扑，经 **PSCI `CPU_ON`** 唤醒从核；从核切换到独立启动栈、接入共用调度器，并在实际收到本地定时器中断与 SGI 后发布上线状态。多核构建默认开启用户态 SMP 调度（`AARCH64_USER_SMP=1`）：
- 支持 `sched_setaffinity` / `sched_getaffinity` / `getcpu`；
- 共享地址空间发布新生成代码后，通过核间中断通知正在执行该地址空间的远端核同步指令上下文；
- 关机时等待全部从核停止定时器并进入停驻状态，再由 PSCI 关闭虚拟机。

---

## 四、SMMUv3 设备 DMA 隔离

PCIe 设备取得总线主控权限后，可以发起 DMA。SMMUv3 是 Arm 平台的输入输出内存管理单元（Input–Output Memory Management Unit，IOMMU），为接入的设备转换 DMA 地址并检查访问权限。驱动负责建立设备发起请求所需的内存映射。

Make 变量 `AARCH64_IOMMU=smmuv3` 让 QEMU 启动时提供 SMMUv3。手动启动时在 `-machine` 中加入 `iommu=smmuv3`。内核根据设备树中的 `iommu-map` 初始化隔离，接入的 VirtIO-PCI 设备需声明 `VIRTIO_F_ACCESS_PLATFORM`（QEMU 设备参数 `iommu_platform=on`）。`make shell-aarch64` 的 MMIO 根盘、网卡和随机数设备继续使用原有 DMA 路径。 [PCIe 根盘启动参数](../toolchain.md#43-手动启动时怎样设置参数)

1. **按设备隔离**：每台 NVMe 控制器、PCI VirtIO 块/网卡/随机数设备与 Intel 82576 网卡拥有独立的第二阶段页表与虚拟机标识符（Virtual Machine Identifier，VMID），彼此之间及对未授权内核/用户页的 DMA 访问均被硬件拦截。
2. **输入输出虚拟地址（IOVA）直通映射**：设备可见的 IOVA 与物理地址保持一致；GICv3 ITS 消息写入页仅授予只写权限。
3. **最小权限授权**：
   - **VirtIO 块/网卡/随机数**：仅映射队列环、设备可见请求区、间接描述符与驱动自有的数据槽缓冲；请求所有者、等待队列与批处理工作区留在设备不可见的私有内存中。
   - **NVMe**：映射提交/完成队列、地址列表与传输页，容量满足时复用原映射，跨连续页复用叶级页表遍历。
   - **Intel 82576（`igb`）**：除自有收发环与缓冲外，启用 `io_uring` 零拷贝接收时额外授权应用已固定的接收页，关闭队列先停硬件再撤映射，最后才允许应用解除页固定。
4. **安全撤除**。设备复位或关机时，驱动先停止设备 DMA，再撤销第二阶段映射，等 SMMUv3 的 TLB 失效完成后归还物理页。

---

## 五、串口、实时时钟与外设生态

- **PL011 串口与终端**：以 `115200 8N1` 运行，支持 `termios2` 线路配置，接收中断转交内核工作线程接入共用终端层，为 1 号进程提供标准输入/输出/错误流。
- **PL031 实时时钟**：比较中断接入共用 RTC 设备，支持读取时间、设置闹钟与秒级更新中断。
- **根盘与附加设备**：优先使用 MMIO VirtIO 根盘（亦支持直接从 PCIe VirtIO 磁盘启动），支持附加 PCIe VirtIO、NVMe 磁盘（含 MBR/GPT 分区与 FAT32）及 VirtIO / Intel 82576 网卡（`make shell-aarch64` 默认网卡地址 `10.77.0.2/24`，QEMU 用户网宿主侧为 `10.77.0.1`）。

---

<details>
<summary>展开查看：AArch64 平台定向验证入口速查</summary>

| 验证主题 | Make 入口 | 覆盖内容 |
| :--- | :--- | :--- |
| **引导与 GICv3** | `make test-aarch64-boot`、`make test-aarch64-gicv3` | 512 MiB EL1 与 1 GiB EL2 入口、1/2/4/8 核定时与跨核调度、磁盘/网卡/RTC 与关机回收 |
| **页表、ASID 与远端 CoW** | `make test-aarch64-user`、`make test-aarch64-remote-cow`、`make test-aarch64-secretmem` | EL0 切换、按需装页、写时复制、2 MiB 大页拆分、ASID 复用、`FEAT_TLBIRANGE`、S1PIE、`LDTR`/`STTR` 拷贝与秘密内存直映撤除 |
| **调度与多核组合** | `make test-aarch64-scheduler`、`make test-aarch64-smp`、`make test-aarch64-user-smp`、`make test-user-smp-composition-aarch64` | 2/4/8 核从核唤醒、跨核 TLB 广播、并发缺页/降权/解除映射、管道/`futex` 取消与 SQLite WAL 重启恢复 |
| **外设、MSI-X 与 SMMUv3** | `make test-aarch64-block`、`make test-aarch64-devices`、`make test-aarch64-rng`、`make test-pci-aarch64`、`make test-rtc-aarch64`、`make test-aarch64-virtio-msix`、`make test-aarch64-igb-msix`、`make test-aarch64-igb-zcrx`、`make test-nvme-aarch64`、`make test-aarch64-nvme-msix`、`make test-aarch64-smmuv3` | VirtIO MMIO/PCI、NVMe 多队列、`igb` 零拷贝接收、ITS 分核中断、SMMUv3 设备隔离（含两台 QEMU EDU 越界拦截测试） |
| **真实生态与离线自编译** | `make test-aarch64-shell`、`make test-aarch64-dynamic`、`make test-aarch64-dynamic-busybox`、`make inventory-userland-aarch64`、`make test-user-smp-programs-aarch64`、`make test-offline-c-aarch64`、`make test-offline-c-tmpfs-aarch64`、`make test-offline-project-aarch64` | 静动态 BusyBox、musl/glibc PIE 与 `ET_EXEC` 线程 TLS、229 项真实程序单/多核 Linux 对照、原生 C 离线编译与完整构建 Lua 5.4.3 |
| **Linux ABI 差分对照** | `make test-futex2-aarch64`、`make test-abi-boundary-aarch64`、`make test-abi-selected-aarch64`、`make AARCH64_GIC_VERSION=3 test-abi-shared-aarch64`、`make test-elf-boundary-aarch64` | 单核 EL1/512 MiB 与双核 EL2/1 GiB 下与固定 Linux 对照 845+ 条记录（详见[专题对照指南](differential-abi.md)） |

</details>
