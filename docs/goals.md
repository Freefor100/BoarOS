# BoarOS 演进路线与待完成项

本文如实记录 BoarOS 当前的功能边界、下一阶段的多核与架构演进重点，以及真实硬件开发板的适配计划。当前已具备的三架构能力与实现细节见[项目主页](../README.md)、[系统总体架构与核心设计](design.md)及各子系统手册（[文档中心](README.md)）。

---

## 一、多核与关键数据路径持续深化

| 优化方向 | 下一阶段重点工作 | 相关子系统 |
| :--- | :--- | :--- |
| **共享地址空间细粒度并发** | 进一步缩小固定地址覆盖替换、权限降级与文件映射装页的独占锁范围；深入验证同一地址空间并发 `fork`、解除映射、文件截断与退出时的物理页引用和跨核转换后备缓冲器（Translation Lookaside Buffer，TLB）失效时序。 | [虚拟内存管理](modules/kernel-mm.md) |
| **调度与有期限等待扩展** | 在多核独立对象高并发负载下，进一步拆分带超时等待的全局期限索引与跨核通知竞争，降低唤醒后等待调度（wake-to-run）的尾延迟。 | [进程与调度](modules/kernel-scheduler.md) |
| **存储写回与网络协议并行** | 细化页缓存前台接纳、后台写回、ext4 日志提交与最终同步之间的回压协调；持续降低网络协议内存池与跨连接共享路径的争用。 | [VFS 与 ext4](modules/vfs-ext4.md) · [多核网络协议栈](modules/kernel-network.md) |

---

## 二、尚未实现的 Linux 功能缺口

对于下列尚未覆盖的接口或扩展选项，BoarOS 均遵循 Linux 应用二进制接口（Application Binary Interface，ABI）约定明确返回 `-ENOSYS`（功能未实现）或 `-EOPNOTSUPP`（操作不支持），绝不伪造成功：

| 子系统领域 | 尚未实现的特性清单（附现有基础说明） |
| :--- | :--- |
| **文件系统与存储** | 挂载用户身份映射（ID-mapped mounts）、延迟时间戳更新（`lazytime`）、强制卸载（`MNT_FORCE`）、叠加文件系统（OverlayFS）跨层目录重命名、`fanotify` 文件范围预访问通知，以及非阻塞标志 `RWF_NOWAIT` 下的直接输入输出（Direct I/O）与写入。 |
| **内存与容器隔离** | 交换空间（Swap）、透明大页（Transparent Huge Pages，THP）的后台自动合并与文件后备，以及控制组第二版（cgroup v2）的按组内存回收、内存不足终止策略（OOM Killer）与更多资源控制器。<br>*已有基础*：7 类命名空间（含用户命名空间内[挂载临时文件系统、进程文件系统及继承挂载锁定](syscalls/mounts.md#用户命名空间内的挂载)）、[任务数与处理器时间控制器](modules/kernel-scheduler.md#54-控制组第二版的任务数限制)以及[驻留内存祖先限额计费](modules/kernel-mm.md#控制组的驻留内存)。 |
| **网络与 eBPF 扩展** | IPv6 报文分片重组、组播侦听发现协议第二版（Multicast Listener Discovery version 2，MLDv2）、虚拟以太网（veth）的 IPv6 配置、单接口多 IPv4 地址与策略路由。扩展伯克利包过滤器（Extended Berkeley Packet Filter，eBPF）待补齐部分挂载点、动态探针（`kprobe` 真正执行）以及三架构即时编译（Just-In-Time，JIT）后端。 |
| **异步输入输出深化** | 将 `io_uring` 共享环的异步执行从普通文件扩展到更多阻塞型操作；补齐提交队列轮询（`IORING_SETUP_SQPOLL`）、直接输入输出完成轮询（`IORING_SETUP_IOPOLL`）及常规套接字的多次完成（multishot）；扩展 Intel 82576 独立接收队列之外的零拷贝网卡与分流方式。 |

---

## 三、AArch64 虚拟平台待推进项

AArch64 已在 QEMU `virt`（1～8 核、EL1/EL2）完成完整内核接入、229 项真实程序单/多核 Linux 对照、离线 C 与 Lua 5.4.3 自编译、GICv3 ITS 分核扩展消息信号中断（MSI-X）、系统内存管理单元第三版（SMMUv3）隔离以及 MTE/PAuth/BTI/SVE2.1/SME2.1/FP8/MOPS/GCS/PMUv3/硬件调试支持——已实现细节已整理至[AArch64 平台架构与设备隔离](modules/aarch64-platform.md)和[AArch64 处理器安全与计算扩展](modules/aarch64-extensions.md)。

后续在 AArch64 上计划继续推进：
1. **极端异常与架构状态组合压测**：进一步加强异常进入/返回现场、用户拷贝跨页故障恢复，以及 4/8 核持续迁核叠加权限撤销、地址空间标识符（ASID）复用与安全/矩阵扩展现场的长期组合压力测试（覆盖支持与缺少 `FEAT_TLBIRANGE` 的处理器）。
2. **三架构性能基线横向对照**：在相同虚拟机配置下以固定版本 Linux 为基线，系统对照 RISC-V 64、LoongArch 64 与 AArch64 的陷入返回、页表维护以及多队列完成中断开销（同时记录客体延迟、宿主虚拟处理器开销与宿主 I/O 线程开销）。
3. **页大小与指令集扩展延伸**：本阶段固定 4 KiB 基页与 39 位用户虚拟地址，16 KiB / 64 KiB 基页、更宽用户地址空间以及 SVE2.2 / SME2.2 留待后续扩展。
4. **SMMUv3 运行时故障处理**：当前 SMMUv3 在关机时汇总设备越界访问故障；运行时故障中断上报、故障归属与设备恢复留待接入。

---

## 四、真实硬件开发板移植计划

当前内核的完整验证均在 **QEMU `virt`** 虚拟平台上完成。下一阶段面向两款真实硬件开发板独立推进实板验收：

- **RISC-V 64**：StarFive VisionFive 2（JH7110）
- **LoongArch 64**：龙芯 2K1000LA

实板移植按以下里程碑依次推进：

```mermaid
flowchart LR
    S1["1. 早期引导与串口输出"] --> S2["2. 物理内存探测与多核唤醒"]
    S2 --> S3["3. 平台中断控制器与定时器"]
    S3 --> S4["4. 存储与网卡驱动接入"]
    S4 --> S5["5. 实板断电恢复与实测吞吐"]
```

虚拟机结果用于验证内核软件逻辑与并发正确性；实板的硬件时序、外设带宽与掉电一致性将以真实硬件实测为准。
