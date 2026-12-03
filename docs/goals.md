# BoarOS 演进路线与待完成项

本文如实记录 BoarOS 当前的功能边界、下一阶段的多核与架构演进重点，以及真实硬件开发板的适配计划。当前已具备的能力见 [项目主页](../README.md) 与 [系统总体架构与核心设计](design.md)。

---

## 一、多核与关键数据路径持续深化

| 优化方向 | 下一阶段重点工作 | 相关子系统 |
| :--- | :--- | :--- |
| **共享地址空间细粒度并发** | 进一步缩小固定地址覆盖替换、权限降级与文件映射装页的独占锁范围；深入验证同一地址空间并发 `fork`、解除映射、文件截断与退出时的页引用和跨核 TLB 失效时序。 | [虚拟内存管理](modules/kernel-mm.md) |
| **调度与有期限等待扩展** | 在多核独立对象高并发负载下，进一步拆分带超时等待的全局期限索引与跨核通知竞争，降低唤醒后等待调度（wake-to-run）的尾延迟。 | [进程与调度](modules/kernel-scheduler.md) |
| **存储写回与网络协议并行** | 细化页缓存前台接纳、后台写回、ext4 日志提交与最终同步之间的回压协调；持续降低网络协议内存池与跨连接共享路径的争用。 | [VFS 与 ext4](modules/vfs-ext4.md) · [网络协议栈](modules/kernel-network.md) |

---

## 二、尚未实现的 Linux 功能缺口

对于下列尚未覆盖的接口或扩展选项，BoarOS 均遵循 Linux 约定明确返回 `ENOSYS`（未实现）或 `EOPNOTSUPP`（不支持），不伪造成功：

| 子系统领域 | 待补齐的特性清单 |
| :--- | :--- |
| **文件系统与存储** | 挂载用户身份映射（ID-mapped mounts）、同步挂载属性、延迟时间戳更新（`lazytime`）、强制卸载（`MNT_FORCE`）、叠加文件系统（OverlayFS）的跨层目录重命名、`fanotify` 文件范围预访问通知，以及 `RWF_NOWAIT` 的直接输入输出和写入。 |
| **内存与容器隔离** | 交换空间（Swap）、透明大页（Transparent Huge Pages，THP）的后台合并和文件后备、用户命名空间（User Namespace）及控制组第二版（cgroup v2）的内存与处理器时间控制器。现有[任务数控制器](modules/kernel-scheduler.md#54-控制组第二版的任务数限制)按组限制线程数。 |
| **网络与 eBPF 扩展** | IPv6 报文分片重组、组播侦听发现协议第二版（Multicast Listener Discovery version 2，MLDv2）、虚拟以太网的 IPv6 配置、每接口多个 IPv4 地址和策略路由。扩展伯克利数据包过滤器（extended Berkeley Packet Filter，eBPF）还需补齐部分挂载点及双架构即时编译（Just-In-Time，JIT）后端。 |
| **异步输入输出深化** | 将共享输入输出环的异步执行从普通文件扩展到更多操作。补齐提交轮询、直接输入输出完成轮询及常规套接字的多次完成。扩展独立接收队列之外的网卡与分流方式。 |

---

## 三、虚拟平台移植

### AArch64 QEMU virt

在单核 Cortex-A57 配置上，启动代码从异常级别（Exception Level，EL）1 直接进入内核，或从 EL2 切换到 EL1。启动页表将执行位置切换到高半区。内核通过设备树划定可用内存和保留区间，初始化共用的物理页分配器，然后安装正式页表并撤掉低地址的启动恒等映射。内核经通用中断控制器第二版（Generic Interrupt Controller version 2，GICv2）接收物理定时器中断。

内核的代码、数据和设备使用转换表基址寄存器 1（Translation Table Base Register 1，`TTBR1_EL1`）选择的页表。每个用户地址空间独立使用转换表基址寄存器 0（Translation Table Base Register 0，`TTBR0_EL1`）。用户页表覆盖 39 位低地址范围，以 4 KiB 为一页并按需创建各级页表。切换用户页表时保留内核的全局地址转换。

- `make kernel-aarch64` 用 `aarch64-linux-gnu-gcc` 生成 `build/aarch64/Image`。可用 `AARCH64_CROSS_COMPILE` 指定工具链前缀。
- `make run-aarch64` 用 `qemu-system-aarch64` 启动镜像并输出串口日志。`make test-aarch64-boot` 分别检查 512 MiB 下的 EL1 入口和 1 GiB 下的 EL2 入口。
- `make test-aarch64-user` 将同一个静态可执行与可链接格式（Executable and Linkable Format，ELF）程序装入两个独立地址空间。两项任务交替进入 EL0，并在独立内核栈之间切换。程序分别验证高位用户栈、低地址映射复用、高半区内核隔离、系统调用陷入现场，以及浮点与单指令多数据（Single Instruction, Multiple Data，SIMD）现场。测试在同一用户页表保持使用时依次将一个页面改为只读、禁止访问、恢复、解除映射并重新映射，检查实际访问异常、读回值和页帧归还。

AArch64 已提供基础页映射、页表项快照、权限变更和解除映射接口。用户态专项镜像直接调用这些接口。后续工作是接入共用虚拟内存管理、系统调用分派与调度，再接通 VirtIO 块设备和 ext4 根文件系统。首个 Linux 程序验收目标是用单核镜像从 ext4 启动原版静态 BusyBox shell。

## 四、真实硬件开发板移植计划

当前内核的完整验证均在 **QEMU `virt`** 虚拟平台上完成。下一阶段将面向两款真实硬件开发板独立推进实板验收：

- **RISC-V 64**：StarFive VisionFive 2
- **LoongArch 64**：龙芯 2K1000LA

实板移植将按 **早期引导与串口输出 → 物理内存探测与多核唤醒 → 平台中断控制器与定时器 → 存储与网卡驱动 → 真实硬件掉电恢复与吞吐测量** 依次推进。虚拟机结果用于验证内核软件逻辑与并发正确性，实板的硬件时序、外设带宽与掉电一致性将以真实硬件实测为准。
