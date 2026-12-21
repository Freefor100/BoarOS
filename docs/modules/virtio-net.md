# VirtIO 网卡与以太网数据路径

BoarOS 的物理网络接入由共用的 VirtIO 网卡驱动（`drivers/virtio/net.c`）与以太网协议适配层（`net/ethernet.c`）组成。下层依托[共用 VirtIO 框架](virtio-framework.md)在 RISC-V MMIO、LoongArch PCI 与 AArch64 MMIO/PCI（支持 GICv3 ITS 扩展消息信号中断与 SMMUv3 DMA 隔离）上实现统一硬件抽象，提供**接收缓冲区零拷贝借用**、**发送间接描述符零拷贝散列-聚集**、**发送合批通知**与**类 NAPI 中断抑制轮询**；上层则通过独立的可汇合内核工作线程将以太网帧接入多核 `lwIP` 协议栈（见[多核网络协议栈与套接字](kernel-network.md)）。

---

## 一、源码组织与内存布局

| 源码路径 | 核心职责 |
| :--- | :--- |
| `drivers/virtio/net.c`、`include/kernel/virtio_net.h` | VirtIO 网卡驱动核心，管理收发分裂队列、缓冲池、接收借用、间接描述符发送、合批和 5 秒发送看门狗 |
| `arch/riscv/virtio_mmio_net.c`、`platform/aarch64_virtio.c`、`drivers/virtio/pci_net.c` | 平台薄适配层：按设备 ID `1` 发现并绑定 RISC-V/AArch64 MMIO 或 LoongArch/AArch64 Modern PCI（AArch64 启用 SMMUv3 时仅授权队列与驱动自有收发缓冲页） |
| `net/ethernet.c`、`include/kernel/network.h` | 以太网 `netif` 注册、自定义 `pbuf` 零拷贝接收包装、UDP 预算接纳、工作线程有界轮询与无网卡定时器工作线程 |

### 队列与 DMA 缓冲池规格

驱动协商网卡硬件地址 `VIRTIO_NET_F_MAC`（bit 5，必需）、链路状态 `VIRTIO_NET_F_STATUS`（bit 16）与间接描述符 `VIRTIO_RING_F_INDIRECT_DESC`（bit 28）；不协商可合并接收缓冲区、校验和/分段卸载（Checksum/GSO）、压缩环或多队列。

| 资源项 | 规格与对齐 |
| :--- | :--- |
| **接收与发送队列深度** | 接收优先使用 128 个描述符，设备容量较小时尝试 64 或 32 个。发送优先使用 64 个，设备容量较小时使用 32 个。 |
| **接收与发送缓冲池** | 每槽 2 KiB，接收 256 槽（512 KiB），发送 64 槽（128 KiB）。 |
| **发送软件队列** | 最多保留 32 份报文引用和分段地址，在设备发送槽紧张时使用。 |
| **队列控制页开销** | RISC-V 旧版传输 16 KiB，现代传输 8 KiB。LoongArch 现代传输使用一页 16 KiB。 |
| **帧头与槽内对齐** | Legacy 网卡头 `10 B`、Modern 网卡头 `12 B`。发送帧从槽偏移 `16 B` 开始。接收帧从 `22 B` 开始，普通以太网 IPv4 数据报的 IP 首部位于 `36 B`，用户数据报协议（User Datagram Protocol，UDP）的载荷位于 `64 B`。设备描述符的可写长度扣除相应前置填充，交给协议栈的缓冲视图以实际完成长度为界。 |

---

## 二、接收路径：零拷贝借用与预算接纳

驱动收割接收完成项后，可以用同一描述符投递新的空闲缓冲区。载有已接收数据的 2 KiB 缓冲区通过自定义协议缓冲区（`pbuf_custom`）借给协议栈，最后一个引用释放时再归还。

```mermaid
flowchart TD
    IRQ["网卡完成中断<br/>确认中断，收割完成环，按需补充接收描述符并唤醒工作线程"]
    Batch["工作线程或调用者在协议资格内取帧<br/>每批最多 32 帧，暂存于网卡工作区"]
    Budget{"UDP / 非直接 TCP·ICMPv6<br/>检查容量预算"}
    Drop["统计 drops 并立即归还 RX 槽"]
    Lend{"可借用接收缓冲区？"}
    ZeroCopy["零拷贝借用（RX_LOAN）<br/>包装为 pbuf_custom 交协议栈<br/>末引用释放触发 rx_free() 归还槽位"]
    UdpBorrow{"本地未分片 IPv4 UDP<br/>且无原始套接字监听？"}
    LazyCopy["临时借用包装<br/>仅当套接字接纳时才拷贝至 PBUF_POOL"]
    Pool{"固定报文池有空位？"}
    PoolCopy["复制报文并立即归还网卡缓冲区"]
    Burst{"符合条件的 TCP 帧<br/>成功借到临时存储？"}

    IRQ --> Batch --> Budget
    Budget -- "超出预算" --> Drop
    Budget -- "通过" --> Lend
    Lend -- "是" --> ZeroCopy
    Lend -- "否（已达 128 上限）" --> UdpBorrow
    UdpBorrow -- "是" --> LazyCopy
    UdpBorrow -- "否" --> Pool
    Pool -- "有" --> PoolCopy
    Pool -- "无" --> Burst
    Burst -- "是" --> PoolCopy
    Burst -- "否" --> Drop
```

- **接收缓冲区借用上限**。256 个接收缓冲区中最多同时借出 128 个。`rx_free()` 将缓冲区归还空闲队列。空闲队列原本为空且存在可补充的接收描述符时，归还动作唤醒工作线程。
- **多条连接同时突发接收**。当多个对端同时发送大响应时，应用线程可能还来不及读取，网卡可借的缓冲区和固定报文池就都已用满。对于网络层首部直接指明传输控制协议（Transmission Control Protocol，TCP）、且长度不超过单个池缓冲区的帧，内核此时尝试从堆中申请一份临时存储。成功后复制报文，立即将网卡缓冲区归还驱动。只有最后一个引用释放时，才归还临时存储及其额度。全系统最多同时借用 2,048 份，按需分配。额度耗尽或分配失败时，驱动计入丢包并归还网卡缓冲区。
- **UDP 接收预算**。网卡接收 IPv4 UDP 和可能携带 UDP 的 IPv6 帧时，内核合计协议堆、报文缓冲池（`PBUF_POOL`）和网卡借出缓冲区的占用。接纳一帧后，缓冲池须至少剩余 16 个槽，合计预算须至少剩余 68 KiB。回环数据报可以直接占用协议堆。此时套接字层单独检查堆内余量，防止空闲的网卡接收槽掩盖堆空间不足。
- **本地 UDP 延迟拷贝**。接收缓冲区借满后，目的地址为本机、无分片且没有原始套接字观察者的 IPv4 UDP 帧，仍可用临时视图交给协议栈。目标套接字接纳报文时，`boaros_lwip_udp_copy_borrowed()` 只复制正文，1,472 字节可放入一个 `PBUF_POOL` 缓冲。入队所需的地址和控制消息元数据取自原始首部。

---

## 三、发送路径：间接表零拷贝、合批通知与异步退休

网卡发送端同样围绕“减少数据拷贝”与“减少虚拟机退出通知”两条主线优化：

1. **间接描述符零拷贝（`virtio_net_send_segments`）**：当设备协商了 `VIRTIO_RING_F_INDIRECT_DESC`（bit 28），且待发送 `pbuf` 链不超过 **`VIRTIO_NET_TX_SEGMENTS = 2`** 段、无需拷贝（非 `PBUF_NEEDS_COPY`）且所有段均落在内核直接映射区时，`submit_link_frame()` 通过 `pbuf_ref()` 增加引用计数，在对应发送槽的偏移 `64 B`（`VIRTIO_NET_TX_TABLE_OFFSET`）处原地构造间接描述符表（第 0 项指向 10/12 字节 VirtIO 头，后续 1~2 项直指 `pbuf` 物理载荷），零拷贝直交硬件。若条件不满足则无缝回退至拷贝路径（`virtio_net_send_copy`），两者分别由 `tx-sg` 与 `tx-copy` 统计。
2. **64 位空闲槽位图与按需回收**：驱动在设备状态短锁内用 64 位位图 `tx_available` 分配发送槽，避免热路径遍历数组；仅当发送槽全部耗尽时，提交者才在返回 `-EAGAIN`（向上转为 `ERR_MEM`）前主动扫描一次完成环，尽快腾出刚完成的槽位。
3. **发送合批与统一通知**。独立发送报文立即提交。连续提交时，驱动将报文按序放入 `tx_pending`，批次结束、累计 16 个待发包或空闲槽耗尽时批量写入描述符，一次推进可用环索引并通知设备。协议层退出发送循环时也可以显式调用 `virtio_net_tx_flush()`。
4. **锁外批量释放引用**。驱动处理设备完成项时，将已完成的报文缓冲引用移入 32 槽队列 `tx_retired`，立即归还发送槽并推进容量代次 `tx_capacity_generation`。若队列已满，完成项留在 `tx_done` 并暂时保留原槽。网络工作线程调用 `virtio_net_tx_release()`，在设备锁外成批释放引用。发送线程遇到槽不足时也可先归还一小批已完成项。若软件还未登记完成项，发送线程会重新检查设备完成索引，处理第一次提交失败后到达的完成项。
5. **发送槽耗尽时的接纳**。软件队列为空时，发送者优先回收已经登记的设备完成项。仍无槽位时，使用间接描述符的报文可进入有界软件队列 `tx_deferred`，队列持有原报文的引用和分段地址。设备完成发送并腾出槽位后，驱动按入队顺序为这些报文准备描述符。软件队列也满时，调用方收到发送资源不足的结果。停止时，驱动确认设备复位后再归还剩余引用。关机统计的 `tx-deferred-peak` 记录软件队列的最大占用。

---

## 四、中断抑制轮询、工作线程与停止回收

### 4.1 中断抑制与有界服务轮询

为降低高吞吐下的中断风暴，网卡实现了类似 Linux NAPI（New API）的中断-轮询切换：
- **进入轮询并补充接收描述符**。中断处理函数 `interrupt()` 确认中断并收割完成环。发现进展时，驱动请求设备暂缓中断。若在途接收描述符不超过一半且没有待处理的发送，驱动检查设备状态，用空闲缓冲区补充描述符，再唤醒工作线程。收发都有积压时，由工作线程统筹补充接收和提交发送。轮询期间的辅助收割也使用这项规则。
- **有界工作轮次**。工作线程检查设备完成和发送超时，归还已完成的发送引用，在协议执行资格内发布发送额度、处理最多 32 个以太网帧，再处理回环、套接字队列和协议定时器。有协议执行资格的辅助接收者使用同一帧暂存区，交付完成后才归还执行资格。
- **按接收进度切换中断与轮询**。一轮处理达到四帧（多核）或八帧（单核）时继续轮询。低于该阈值时，工作线程准备把后续唤醒交回设备。设备可能已在中断抑制期间写入完成项。`virtio_net_service()` 先恢复通知，再用直接内存访问（Direct Memory Access，DMA）屏障约束恢复通知和读取完成索引的次序。重新检查完成环可发现此前积累的完成项，之后到达的完成项可以再触发中断。工作线程确认还有没有待处理工作，才决定是否睡眠。
- **无物理网卡模式**：若平台未挂载 VirtIO 网卡，`kernel_network_start()` 以 `device == NULL` 启动轻量级的 `timer_worker`，保留相同的有界回环与协议定时推进能力，确保套接字定时器与资源回收不依赖用户态重新陷入系统调用。

### 4.2 故障隔离与严谨的停止顺序

驱动按提交顺序记录已经发布但尚未完成的发送描述符。检查发送超时只读取最早的在途描述符，设备乱序完成时按编号摘除相应项。发现非法完成、设备请求复位、未协商的卸载标志或 5 秒发送超时时，驱动停止新发布并报告链路断开。复位确认设备停止直接内存访问后，驱动才归还仍在途的发送引用。已经借出的接收槽还须等消费者归还。

系统退出或网络关闭时遵循严格的所有权清理顺序：
1. `virtio_net_begin_stop()` 阻断新提交，注销网络回调挂钩并唤醒工作线程。
2. 在协议锁和关中断区外 `kernel_thread_join()` 汇合工作线程，并停止多核 TCP 归属核（SMP）。
3. `virtio_net_quiesce()` 复位硬件并确认 DMA 停止，随后注销硬件中断；若设备拒绝确认复位，返回 `-EIO` 并保留全部 DMA/中断所有权供后续重试。
4. 取得协议资格清理 IPv4 分片重组表、ARP 缓存与链路层抓包器，卸载 `netif`（同步中止仍关联旧本地地址的活跃/孤儿 TCP 控制块，归还其乱序队列中借用的 RX `pbuf`）。
5. 此时硬件 DMA 已确认停止，调用 `virtio_net_tx_release(..., abandon = 1)` 回收全部残留发送引用；确认所有接收借用与发送所有者归零后，`virtio_net_stop()` 释放队列与 RX/TX 物理页，平台最后销毁 PCI 传输并归还 BAR。若仍有未归还引用，返回 `-EBUSY` 绝不提前释放物理页。

---

## 五、网络接口配置与用户态控制

默认网卡接口 `eth0` 的静态 IPv4 地址由构建参数 `BOAROS_NET_IPV4` / `BOAROS_NET_NETMASK`（默认 `10.77.0.2/24`）生成，MTU 固定上限 `1500`（回环接口 `lo` 范围 `68..65536`，协议栈内部 MTU `0` 对外映射为 `65536`），同时自动按 MAC 派生 IPv6 链路本地地址并执行重复地址检测（DAD）。

用户态接口控制如下：
- **查询接口**：`SIOCGIFFLAGS`、`SIOCGIFADDR`、`SIOCGIFNETMASK`、`SIOCGIFHWADDR`、`SIOCGIFMTU`、`SIOCGIFINDEX`、`SIOCGIFNAME`、`SIOCGIFCONF`（64 位下 `ifreq` 为 40 字节、`ifconf` 为 16 字节），以及 `NETLINK_ROUTE` 查询与运行时管理接口（见[rtnetlink 网络接口与路由管理](network-rtnetlink.md)）。
- **修改接口与路由**：`SIOCSIFFLAGS`（UP/DOWN）、`SIOCSIFADDR`、`SIOCSIFNETMASK`、`SIOCSIFMTU`、`SIOCADDRT`/`SIOCDELRT`（管理一条带网关的 IPv4 默认路由，导出至 `/proc/net/route`），修改操作均要求 `CAP_NET_ADMIN` 权能。

---

<details>
<summary>展开查看：生命周期存储前提、成本诊断指标与定向验证入口</summary>

### 存储生命周期与诊断统计

- **冷启动对象前提**：`virtio_net_init()` 要求传入全新的零初始化 `struct virtio_net_device`。仅在 `virtio_net_stop()` 返回 `0` 归还全部借用、发送引用、DMA 页和中断所有权后，调用方才可清零并复用该存储；若复位失败返回 `-EIO`，必须保留原对象继续完成停止流程。
- **成本诊断指标**：开启 `BOAROS_COST_DIAGNOSTICS=1` 时，退出统计额外报告 `tx-done-free-*`（从软件收割完成到槽位归还）与 `tx-free-post-*`（同一槽归还至下次发布）的次数、总 tick、最大值、时钟频率及溢出标记；发布构建不引入额外时钟读取开销。
- **串行纯 ACK 合并**：单核或串行接收路径下，`receive_inline()` 在观察到 `frames[0].more_ready` 时自动开启纯 ACK 批次合并，遇到非纯 ACK 以太网帧时先冲刷当前批次再递交。

### 定向验证入口

- **宿主驱动与所有权模型**：`make test-virtio-net-host`、`make test-lwip-reassembly-host`、`make test-ethernet-worker-host`、`python3 -B tests/host/virtio_net.py --sanitize`、`python3 -B tests/host/network_owner.py --sanitize`。
- **双架构客机与真实 TAP 外部网络验证**：
  - `python3 -B tests/userland/network-external.py --transport both`（RISC-V legacy/modern MMIO）
  - `python3 -B tests/userland/network-external.py --arch loongarch`（LoongArch modern PCI）
  - `make test-net-failures-loongarch`（9 类分配/IRQ/复位失败注入与资源基线回收）
  - `python3 -B tests/userland/run.py --only boaros --workload interface`

</details>
