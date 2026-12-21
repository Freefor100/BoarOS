# 原生 NVMe PCIe 存储与三架构 MSI-X 中断路由

非易失性存储器高速接口（Non-Volatile Memory Express，NVMe）是面向高速固态存储的现代协议，通过高速外围组件互连（Peripheral Component Interconnect Express，PCIe）总线与内存中的**提交队列（Submission Queue，SQ）**和**完成队列（Completion Queue，CQ）**异步交互，摆脱了传统单队列块设备的全局串行瓶颈。

BoarOS 在 **RISC-V 64、LoongArch 64 与 AArch64** 三个架构上均实现了原生 PCIe 枚举、多队列 NVMe 驱动及**扩展消息信号中断（Extended Message Signaled Interrupt，MSI-X）**分核投递，既服务于常规块设备与文件系统（如 `/dev/nvme0n1`），也通过 `io_uring` 向用户程序暴露原生设备直通命令接口（`/dev/nvme0` 与 `/dev/ng0n1`）。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/pci.c`、`include/kernel/pci.h` | 通用 PCIe 配置空间扫描、基址寄存器（Base Address Register，BAR）分配、总线主控与 MSI-X 表配置 |
| `platform/riscv_pci.c`、`arch/riscv/plic.c` | RISC-V PCIe ECAM 窗口与高级中断架构（Advanced Interrupt Architecture，AIA）IMSIC 分核 MSI-X 投递 |
| `platform/loongarch_pci.c` | LoongArch PCIe 枚举与扩展输入输出中断控制器（ExtIOI）分核 MSI-X（至多前 4 核） |
| `platform/aarch64_pci.c`、`aarch64_its.c`、`aarch64_smmuv3.c` | AArch64 PCIe 枚举、GICv3 中断转换服务（ITS）分核 MSI-X 与 SMMUv3 第二阶段 DMA 隔离 |
| `drivers/nvme/pci.c`、`include/kernel/nvme.h` | NVMe 控制器初始化、管理与多数据队列、批量提交、短轮询+睡眠等待、门铃合并、超时复位与 `io_uring` 直通命令 |
| `kernel/block.c`、`fs/block_file.c` | 通用块设备注册、分区扫描、锁序保护与裸块设备读写（详见[VirtIO 块设备与通用块层](virtio-block.md)） |

---

## 二、三架构 MSI-X 分核中断路由

传统 PCI 引脚中断（INTx）多设备共享中断线且统一汇聚到 0 号核；**MSI-X** 允许设备向中断控制器对应的内存地址写入消息，把每个独立队列的完成中断直接投递到指定处理器核。处理程序只需检查该向量对应的完成队列。

```mermaid
flowchart LR
    NVMe["NVMe PCIe 控制器<br/>管理队列（向量 0）+ 数据队列 1..N（向量 1..N）"]
    RV["RISC-V 64<br/>AIA（APLIC + IMSIC）<br/>消息直写目标核 IMSIC 文件"]
    LA["LoongArch 64<br/>PCH-MSI → ExtIOI<br/>1 位选核路由（至多前 4 核）"]
    ARM["AArch64<br/>GICv3 + ITS<br/>请求者 ID → LPI 投递目标核"]

    NVMe --> RV
    NVMe --> LA
    NVMe --> ARM
```

| 架构 | 分核 MSI-X 硬件路径 | 传统引脚中断（INTx）与回退行为 |
| :--- | :--- | :--- |
| **RISC-V 64** | 在 QEMU `virt,aia=aplic-imsic` 上，设备树描述每核 IMSIC 文件，设备消息直接写入目标核；APLIC 负责把引脚中断转为消息。 | 默认 PLIC 配置保留传统引脚中断路径（送启动核）。 |
| **LoongArch 64** | QEMU `virt` 将 PCI 消息转为 ExtIOI 向量。当前路由字段的低四位各代表一个硬件核。八核启动时，数据队列 1～4 和 5～8 各自按顺序投递到 0～3 号核，八条队列仍然各有独立向量。 | 共享引脚中断仍送往启动核。 |
| **AArch64** | 在 GICv3 且设备树提供 ITS 映射时，ITS 根据 PCI 请求者编号和事件号，将消息转换为局部外设中断（Locality-specific Peripheral Interrupt，LPI）并投递到目标核。 | 共享 MSI-X 向量由 ITS 自动选核。在没有 ITS 或无法配置 MSI-X 时，驱动尝试 INTx，成功时由启动核处理。 |

---

## 三、队列组织、提交与完成优化

### 3.1 单队列默认与多队列开启

- **默认配置**：三架构 QEMU `virt` 默认为每台 NVMe 控制器建立 **1 对数据提交/完成队列**，另保留 1 对管理队列（Admin Queue）。
- **多队列模式**：在 QEMU 启动参数中加入 `-append 'boaros.nvme_multiqueue=1'` 后，驱动先通过管理命令协商队列配额，再结合在线核数、平台能力与可用独立 MSI-X 向量建立最多 **8 对数据队列**。
- **队列路由**。采用独立 MSI-X 向量时，向量 0 把管理队列的完成中断投递给启动核，各数据队列的完成中断分别投递给配置的目标核。独立向量配置失败时，驱动先减少数据队列数并重试，再尝试让管理队列与单对数据队列共用 1 个 MSI-X 向量。数据队列各自持有队列锁和槽位表。线程通过 `io_uring` 提交原生命令时直接按当前执行核选择数据队列，普通裸块读写沿块层路径提交。

### 3.2 批量提交、混合等待与门铃合并

1. **批量准备与合并通知**：块层批量传入读写请求时，驱动先准备全部直接内存访问（Direct Memory Access，DMA）缓冲区，再批量写入提交队列描述符，共用一次门铃寄存器写入，降低虚拟机退出（VM Exit）频率。
2. **无锁观察 + 64 微秒短轮询 + 睡眠回退**：等待数据命令完成时，线程先在不持队列锁的情况下检查下一条完成项的阶段位（Phase Bit）；发现进展再加锁收割。可睡眠调用者至多短轮询 **64 微秒**，仍未完成时在队列锁内登记等待并解锁阻塞（避免通知丢失）；启动阶段或不可睡眠路径持续轮询直至完成或超时。
3. **完成队头门铃合并**：使用 MSI-X 的数据完成队列每积累 **8 个**已处理完成项合并写入一次完成队头门铃，将槽位批量归还控制器；队列接近满载时提前归还。管理队列与引脚中断模式每次处理后立即更新队头。

### 3.3 SMMUv3 隔离、超时复位与安全关机

- **SMMUv3 设备页表（AArch64）**：每台 NVMe 控制器使用独立第二阶段页表，驱动仅映射队列、地址列表与自有传输页并在容量足够时复用映射；释放或更换页面前先确认控制器已停用访问并等待地址转换失效。
- **超时复位**：命令超时后，取得复位资格的线程先阻止新提交，待所有队列提交临界区退出后向控制器发送停用命令，再逐队列结束在途请求并唤醒全部等待者；若控制器复位失败，驱动继续持有可能仍被设备访问的物理页，绝不盲目释放导致内存踩踏。
- **关机回收**：先停用控制器，再撤销中断映射并等待已进入的处理程序返回，最后释放队列与 DMA 内存。

---

## 四、用户态直通命令接口（`/dev/nvme0` 与 `/dev/ng0n1`）

除注册标准块设备节点 `/dev/nvme0n1`（供文件系统与常规读写使用）外，驱动还暴露控制器字符节点 `/dev/nvme0` 与命名空间通用节点 `/dev/ng0n1`：
- 应用可通过 **`io_uring`** 的 **`IORING_OP_URING_CMD`**（128 字节提交项 SQE + 32 字节完成项 CQE）直接下发控制器识别（Identify）、日志页读取、特性查询，以及命名空间读、写、比较和刷新命令；
- 内核在命令发布前核对权限、设备范围与用户缓冲区访问权，支持连续缓冲区与向量缓冲区，且用户数据复制在设备队列锁外执行。

---

<details>
<summary>展开查看：NVMe 与 PCIe MSI-X 定向验证入口</summary>

- **三架构四核单/多队列 MSI-X 验收**：
  - `make test-nvme-msix-riscv`
  - `make test-nvme-msix-loongarch`
  - `make test-aarch64-nvme-msix`
  三项入口均使用同一份内核镜像对比默认单队列与 `boaros.nvme_multiqueue=1`，把工作线程固定到各核，核对控制器建立的队列数与向量数、各队列收到的命令、中断处理程序的实际执行核，并在关机后核对写入内容与根盘一致性。
- **附加盘与超时复位验收**：
  - `make test-nvme-aarch64`（读写与持久化）
  - `make test-aarch64-nvme-reset`（限速触发双队列同时在途超时，核对单次停用与双队列等待者错误返回）
  - `make test-aarch64-smmuv3`（含 NVMe 在 SMMUv3 隔离下的实际读写与关机回收）

</details>
