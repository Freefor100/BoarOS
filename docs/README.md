# BoarOS 文档中心

本分支 `oscomp-compat` 在通用内核文档基础上，补充了面向**全国大学生计算机系统能力大赛操作系统内核赛道（OSComp）**的评测环境解析、双盘引导规范与官方测例归因分析。首次构建与复现比赛请从[分支首页](../README.md)或下方比赛专题入口开始。

通用内核的交互式调试、AArch64 平台验证与日常开发命令维护在 [`main` 分支](https://github.com/Freefor100/BoarOS/tree/main)。

## 推荐阅读路线

| 阅读目标 | 推荐入口 |
| :--- | :--- |
| **了解比赛交付、双盘结构与复现入口** | [评测环境与启动流程](modules/oscomp-compat.md) — 双盘分工、一次性熵种子、`pidfd` 监督器与 `pre`/`final-2026` 复现 |
| **查阅官方测例问题与改进参考** | [官方测例整理与判分剖析](learning/oscomp-test-issues.md) — 11 组判分逻辑、`test_brk`/`iperf`/`iozone`/`lmbench`/LTP 逐项归因及改进建议 |
| **理解全局架构、锁序与 ABI 底线** | [系统总体架构与核心设计](design.md) — 三架构静态绑定、两级锁序、跨核 TLB 回收与密码学/协议完整性承诺 |
| **查询系统调用编号与语义边界** | [系统调用覆盖与语义索引](syscalls.md) 及十篇分类分卷 — 明确区分已接入、部分支持、错误码顺序与三层封装差异 |
| **评估真实应用与性能优化工程** | [性能工程与关键优化](performance.md) — 从应用耗时追查锁等待和跨核交接。参见[固定工作量下的多核对照](performance.md#61-固定工作量下的多核对照)和[应用验证范围](verification.md#真实应用验证了哪些操作) |
| **核查接口行为与多层测试证据** | [接口行为与验证](verification.md) — 宿主故障注入、三架构硬件特性验证、Linux 专题差分与 229 项用户态清单 |
| **搭建环境、修改源码或核对开源组件** | [工具链与开发环境](toolchain.md) · [参与开发与贡献指南](../CONTRIBUTING.md) · [性能优化与开发待办](Todo.md) · [第三方来源与许可](third-party.md) |

---

## 子系统技术手册（53 篇）

### 1. 启动、硬件发现与设备驱动

| 关注问题 | 技术手册 |
| :--- | :--- |
| 第一条指令执行后，内核如何接管处理器、挂载根盘并唤醒从核？ | [RISC-V 引导](modules/riscv-boot.md) · [根盘启动](modules/riscv-root-boot.md) · [多核运行](modules/riscv-smp.md) · [硬件定时器](modules/riscv-timer.md) |
| 跨架构移植时，启动、中断控制器与硬件扩展如何实现隔离？ | [LoongArch 启动与多核](modules/loongarch-boot.md) · [AArch64 平台与设备隔离](modules/aarch64-platform.md) · [AArch64 处理器扩展](modules/aarch64-extensions.md) |
| 内核如何发现物理内存布局与磁盘分区？ | [设备树与物理内存](modules/dtb-memory.md) · [磁盘分区表](modules/gpt.md) |
| VirtIO 请求队列如何向虚拟设备批提交与安全回收缓冲区？ | [VirtIO 传输与队列](modules/virtio-framework.md) · [块设备](modules/virtio-block.md) · [虚拟网卡](modules/virtio-net.md) · [随机数设备](modules/virtio-rng.md) |
| 高性能存储控制器如何通过 MSI-X 将多队列中断直达目标核？ | [非易失性存储器接口与多队列中断](modules/nvme-pci.md) |
| 虚拟机串口怎样接入标准终端设备？ | [串口传输与终端接入](modules/riscv-uart-tty.md) |
| 比赛双盘挂载、工具分区与 `pidfd` 单项监督器如何工作？ | [评测环境与启动流程](modules/oscomp-compat.md) |

### 2. 异常陷入、系统调用与内核观测

| 关注问题 | 技术手册 |
| :--- | :--- |
| 系统调用如何从寄存器进入公共分派器？跨页访存故障如何恢复？ | [RISC-V 异常入口](modules/riscv-trap.md) · [系统调用分派](modules/kernel-syscall.md) · [访问用户内存](modules/kernel-uaccess.md) |
| 线程切换时，何时按需保存并恢复浮点与向量寄存器现场？ | [RISC-V 寄存器现场](modules/riscv-fpu.md) · [LoongArch 寄存器现场](modules/loongarch-fpu.md) |
| 如何通过 eBPF、BTF 与诊断计数器剖析内核内部执行与等待？ | [程序过滤与事件跟踪](modules/kernel-bpf.md) · [内核成本观测](modules/kernel-cost.md) · [内核日志](modules/kernel-log.md) |

### 3. 内存管理

| 关注问题 | 技术手册 |
| :--- | :--- |
| 物理页框与小型内核对象分别怎样分配、复用和跨核回收？ | [物理页分配](modules/physical-pages.md) · [内核堆](modules/kernel-heap.md) |
| 进程建立映射后，如何按需装页、并发裁切、支持大页并维护页表？ | [虚拟内存区域](modules/kernel-vma.md) · [缺页与映射](modules/kernel-mm.md) · [RISC-V 三级页表](modules/riscv-sv39.md) · [大页与复合页](modules/hugepages.md) |

### 4. 进程、调度与终端

| 关注问题 | 技术手册 |
| :--- | :--- |
| 线程阻塞与唤醒如何避免丢失通知？资源记账与 cgroup 限额如何生效？ | [调度与同步](modules/kernel-scheduler.md) · [资源记账与限额](modules/kernel-accounting.md) · [控制组的驻留内存](modules/kernel-mm.md#控制组的驻留内存) |
| `execve` 装载 ELF 程序时，如何解析区段与构造用户初始栈？ | [可执行文件解析](modules/user-elf.md) · [程序装载与替换](modules/kernel-exec.md) |
| 进程号如何随命名空间映射？调试器如何拦截系统调用与信号？ | [进程号命名空间](modules/pid-namespace.md) · [进程调试跟踪](modules/kernel-ptrace.md) |
| 线程睡眠、投递信号与终端作业控制如何协同？ | [时钟与定时器](modules/kernel-time.md) · [信号处理](modules/kernel-signal.md) · [终端与作业控制](modules/kernel-tty.md) |

### 5. 文件系统与存储

| 关注问题 | 技术手册 |
| :--- | :--- |
| 多个描述符如何共享文件偏移？何时真正触发最终关闭与回收？ | [文件描述符、打开文件与读写](modules/kernel-files.md) |
| 路径解析、统一页缓存、ext4 日志事务与 OverlayFS 如何协同？ | [虚拟文件系统、ext4 和 OverlayFS](modules/vfs-ext4.md) |
| FAT32 磁盘文件、内存文件与进程信息文件各自如何管理数据？ | [磁盘文件与长文件名](modules/fat32.md) · [内存文件系统](modules/tmpfs.md) · [进程文件系统](modules/procfs.md) |

### 6. 网络与进程间通信

| 关注问题 | 技术手册 |
| :--- | :--- |
| 本机回环与外部网卡连接如何利用归属核分片与路由快照加速？ | [多核网络协议栈与套接字](modules/kernel-network.md) · [接口地址与路由配置](modules/network-rtnetlink.md) |
| 跨 IPC 命名空间时，共享内存、信号量与消息队列如何隔离？ | [进程间通信命名空间](modules/ipc-namespace.md) · [System V 共享内存](modules/sysv-shm.md) |
| 进程间信号量、消息队列与 POSIX 优先级队列如何实现唤醒与排队？ | [System V 信号量](modules/sysv-sem.md) · [System V 消息队列](modules/sysv-msg.md) · [按优先级收取的消息队列](modules/posix-mqueue.md) |

---

## 专题机制剖析、评测整理与实验工具（7 篇）

| 关注问题 | 专题文档 |
| :--- | :--- |
| 如何用同一可执行文件在三架构上对标 BoarOS 与参考 Linux 的语义？ | [Linux 三架构专题对照](modules/differential-abi.md) · [用户程序构建与离线编译](modules/program-environment.md) |
| 官方测例盘有哪些自身缺陷、环境缺口或版本差异？如何核对与改进？ | [官方测例整理与改进参考](learning/oscomp-test-issues.md) |
| `epoll_wait()` 在并发事件交付与描述符关闭期间如何保证不丢不错？ | [事件监视与就绪通知](learning/epoll-subsystem.md) · [事件交付与并发取消](learning/epoll-delivery.md) |
| 文件时间戳何时更新？运行时 `/proc` 控制参数何时生效？ | [文件时间戳](learning/file-timestamps.md) · [进程文件系统中的控制文件](learning/proc-controls.md) |
| 密码学随机数生成器如何实现 BLAKE2s 混种、ChaCha20 输出与 256 位熵门槛？ | [内核随机数与可信熵](learning/random-source.md) |
| 如何精确隔离并测量处理器时间记账、定时器与信号投递开销？ | [处理器时间记账的测量方法](learning/cpu-accounting-cost.md) |
