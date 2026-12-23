# BoarOS · 全国大学生计算机系统能力大赛操作系统内核赛道

<p align="center">
  <img src="assets/boaros_header.png" alt="BoarOS 吉祥物与字标" width="100%">
</p>

<p align="center">
  <a href="docs/modules/riscv-boot.md"><img src="https://img.shields.io/badge/RISC--V-64--bit%20Sv39-0369A1?style=for-the-badge&logo=riscv&logoColor=white" alt="RISC-V 64"></a>
  <a href="docs/modules/loongarch-boot.md"><img src="https://img.shields.io/badge/LoongArch-64--bit%20LA464-9F1239?style=for-the-badge" alt="LoongArch 64"></a>
  <a href="docs/design.md"><img src="https://img.shields.io/badge/Kernel-Monolithic-059669?style=for-the-badge" alt="Monolithic Kernel"></a>
  <a href="docs/syscalls.md"><img src="https://img.shields.io/badge/Compatibility-Linux%20ABI-D97706?style=for-the-badge&logo=linux&logoColor=white" alt="Linux ABI Compatible"></a>
  <a href="docs/modules/oscomp-compat.md"><img src="https://img.shields.io/badge/OSComp-2026%20Kernel%20Track-1D4ED8?style=for-the-badge" alt="OSComp 2026 Kernel Track"></a>
  <a href="docs/modules/riscv-smp.md"><img src="https://img.shields.io/badge/SMP-1~8%20Cores-6D28D9?style=for-the-badge" alt="SMP 1~8 Cores"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0-475569?style=for-the-badge" alt="License"></a>
</p>

**BoarOS** 是从第一条启动指令写起的 64 位宏内核。本分支 `oscomp-compat` 用于全国大学生计算机系统能力大赛操作系统内核赛道（OS Kernel Competition，OSComp）。在仓库根目录执行 **`make all`**，即可为 RISC-V 64 与 LoongArch 64 分别构建内核和辅助盘。

进程调度、虚拟内存、文件系统、网络协议栈和系统调用由 [`main` 分支](https://github.com/Freefor100/BoarOS/tree/main)统一开发。这里另外维护比赛的双盘启动、用户态工具、测例运行参数和超时监督。AArch64 移植、交互式启动和日常开发也在 `main` 维护。

[工程规模](#开发理念与工程规模) · [实现取舍](#开发原则与实现取舍) · [性能优化](#从应用负载定位性能问题) · [构建与复现](#构建与评测复现) · [内核设计](docs/design.md) · [系统调用索引](docs/syscalls.md) · [评测环境](docs/modules/oscomp-compat.md) · [测例分析](docs/learning/oscomp-test-issues.md)

---

## 开发理念与工程规模

### 从引导处理器到运行数据库

项目始于 2026 年 8 月 10 日。先让 RISC-V 从 OpenSBI 固件进入内核，能在异常时输出现场，再根据设备树识别可用内存，建立物理页分配器、Sv39 页表和多核调度。移植到 LoongArch 时，基础页从 4 KiB 变为 16 KiB，地址转换缓存需要软件重填，外设发现和中断路由也不同。我们把这些差异放在架构和平台代码中，通过 `include/arch/` 向上提供公共接口。三个架构共用进程、内存和文件管理代码。

两个比赛架构都运行过 **Git、SQLite、DuckDB、RocksDB、PostgreSQL、Redis 和 NGINX**。我还在两种架构的客机内用 Ninja 编译 zlib，用 Linux 内核构建系统生成 `vmlinux`，并用内存映射数据库（Lightning Memory-Mapped Database Manager，LMDB）做多进程查询、用 NATS 做消息分发、用 HAProxy 代理短连接。[应用验证范围](docs/verification.md#真实应用验证了哪些操作)列出了每个场景检查的结果。

Redis 在后台保存快照时，父进程仍在修改数据。内核通过写时复制让子进程继续读到创建快照时的内容，同时还要处理快照文件写回、同步和子进程退出后的资源回收。

我还用八核、8 GiB 内存运行决赛公开镜像中的 BuildStorm 与 CAgent。BuildStorm 的 Rust 构建过程会反复查找依赖文件、映射编译输入和同步产物。把准备、编译和收尾分开计时，能看出哪些开销随文件数增长，哪些来自读入的数据量。详见[编译阶段与计时范围](docs/learning/oscomp-test-issues.md#7-final-2026-阶段测例与判分细节说明)。

### 工程规模与统计范围

截至 `846146c9`，本分支的 Git 历史共 **3,006 次提交，其中 706 次为合并提交**。其中包含主线 `3ed3ba1a` 的 2,017 次提交。按主线提交标题分类，`feat`（新增功能）有 311 次，`fix`（缺陷修复）273 次，`perf`（性能优化）651 次，`test`（测试）129 次。

下表统计本分支内核源码目录中由 Git 跟踪的 `.c`、`.h`、`.S` 和 `.inc` 文件，包含由内存管理模块编入的[交换区实现](mm/swap.inc)。行数包含注释和空行，三种架构共用的文件只计一次。

| 源码目录范围 | 文件数 | 物理行数 | 核心职责 |
| :--- | ---: | ---: | :--- |
| `arch/`、`platform/`、`drivers/` | 104 | 31,756 | 三架构启动、异常处理、页表、中断路由、存储与网络设备驱动 |
| `kernel/` | 117 | 65,916 | 系统调用、物理页分配、调度与同步、信号、时钟、控制组和跟踪 |
| `mm/` | 12 | 20,329 | 地址空间、并发缺页、写时复制、大页与页面交换 |
| `fs/` | 72 | 66,950 | 路径解析、文件对象、统一页缓存、挂载和各文件系统后端 |
| `net/` | 14 | 16,532 | 套接字、连接分配、路由、回环通信与网络命名空间 |
| `include/`、`lib/`、`vdso/` | 219 | 17,752 | 公共接口、基础函数和内核映射到用户空间的共享代码 |
| **内核源码主体合计** | **538** | **219,235** | **三架构共用同一套核心源码树** |

- **第三方组件。** `third_party/lwip` 和 `third_party/lwext4` 共 258 个同类文件。BoarOS 在上游代码上分别管理报文描述符与正文的引用，按连接分配协议处理工作，并为 ext4 实现延迟分配和分组日志提交。详见[第三方来源与许可](docs/third-party.md)。
- **测试与评测。** `tests/` 共 1,086 个文件，其中 698 个为 C 源文件、头文件和汇编文件，加上 Python 与 Shell 脚本共 1,005 个。它们用于宿主机故障注入、客机运行、与 Linux 对照及比赛环境复现。
- **系统调用。** 按 Linux 应用二进制接口（Application Binary Interface，ABI）编号统计。一个编号可能接受多种参数组合，具体支持范围和错误码见[系统调用索引](docs/syscalls.md)。

| 比赛架构 | 已接入 | 部分支持 | BoarOS 旧入口 | 合计 |
| :--- | ---: | ---: | ---: | ---: |
| **RISC-V 64** | 226 | 64 | 1 | **291** |
| **LoongArch 64** | 224 | 62 | 1 | **287** |

可在仓库根目录执行以下命令独立复核内核源码规模：

```sh
git ls-files arch drivers fs include kernel lib mm net platform vdso \
  | grep -E '\.(c|h|S|inc)$' | xargs wc -l
```

---

## 开发原则与实现取舍

比赛测例让我们发现了许多问题，但每项分数反映的只是特定条件下的表现。即使运行同一条命令，文件存放在哪里、程序等到哪一步才停止计时，都会影响测量结果。

**我更希望优化让普通应用受益，不仅是测例。** 开发时，我们先核对应用依赖的行为，再沿调用过程寻找可以省掉的工作。一次写入究竟完成了多少，地址越界后堆顶有没有移动，接收端停读后发送端还能写多少，都可以用同一个程序在 BoarOS 和参考 Linux 上核对。

不为了通过错误的测例而故意忽略检查条件：保留堆地址检查，即使这会丢 8 分。 初赛 `basic` 使用自带的 `brk` 包装函数。内核返回完整的 64 位堆顶地址，包装函数却只保留低 32 位。测例拿这个值加 64 再传回内核，请求地址已经低于堆起点。放宽检查无法还原原地址，还会改变其他应用遇到越界请求时的行为。我们保留了这项检查。初赛平台上，RISC-V 和 LoongArch 的 glibc、musl 四组各得 1 分，满分各 3 分，合计稳定丢失 8 分。[两种架构的反汇编、实际地址与三条断言](docs/learning/oscomp-test-issues.md#21-basic-的-test_brk-截断问题)

| 另外三个设计问题 | 我们怎么处理 | 怎样核对 |
| --- | --- | --- |
| 初赛没有虚拟随机数设备，程序启动时从哪里取种？ | 每次制盘从宿主取得新种子。客机将种子槽写零并同步成功后，再向内核申报 256 位熵。普通随机数请求仍要等生成器就绪。 | [启动程序](tests/oscomp/seed.c)检查熵计数，并用 `getrandom(&byte, 1, GRND_NONBLOCK)` 确认能读到一个字节。 |
| 本机通信省掉了什么？ | 回环数据无需经过网卡。传输控制协议（Transmission Control Protocol，TCP）仍处理握手、序号、确认、重传、窗口和关闭。UDP 保留消息边界和接收队列限额。保留TCP/UDP的语义边界 | 接收端暂停读取后，观察发送端是否受窗口约束，再恢复读取并核对数据。[协议实现](docs/modules/kernel-network.md) · [验证程序](tests/host/network_owner.c) |
| IOzone 写入的数据落在哪里？ | 测试文件直接写到 `/dev/vda` 上启用日志的 ext4。缓冲写入可在数据进入页缓存后返回，`fsync(fd)` 还要等待数据写回、相关事务提交及必要的设备刷新。而不是使用Ramfs/tmpfs来减少工作量提高分数表现 | 分别测写入返回和最后一次同步完成，再与判分器提取的单进程最大吞吐对照。[调度与计速](docs/learning/oscomp-test-issues.md#14-iozone-计速窗口与调度配置) · [持久化验证](docs/verification.md#文件同步与持久化) |

---

## 从应用负载定位性能问题

我们固定应用版本、输入、并发度和完成条件，先比较整段耗时与处理器时间。对差距大的阶段，使用 `COST_DIAGNOSTICS` 记录各层操作次数和等待时间，找出重复工作，再关闭诊断，用相同负载对照 Linux 复测。[性能文档](docs/performance.md)列出具体指标、样本条件和仍有差距的场景。

| 应用场景 | 从调用链看到的问题 | 已做的优化 |
| --- | --- | --- |
| 创建线程、用 `fork()` 创建子进程 | 为新栈选址时可能反复扫描相邻的已占用区域。复制页表时，很多相邻页属于同一个映射。 | [选址时跳过连续占用区间](docs/modules/kernel-vma.md)，插入时优先移动较短的一侧。按相邻页表项[批量处理写保护和地址转换失效](docs/modules/kernel-mm.md)。 |
| 内存受限时，多个进程访问同一段共享内存 | 回收一页时，如果撤销整段映射，进程再访问相邻页就要重建页表。这一步也会消耗内存，可能让进程再次触及上限。 | 按实际缺口选择回收范围，保留相邻映射。连续页面合批写出，多个进程再次访问同一页时[共用一份读回的数据](docs/modules/sysv-shm.md#首个访问者怎样恢复共享)。 |
| Git 扫描工作树、编译器查找头文件 | 相邻路径反复经过相同的父目录，有些文件名还会被反复确认不存在。 | 复用父目录和索引节点信息，在目录内容变化前复用[文件名不存在的查询结果](docs/performance.md#四虚拟文件系统virtual-file-systemvfs与-ext4-优化)。 |
| SQLite 事务、RocksDB 合并、DuckDB 临时文件排序 | 前台请求和后台写回竞争日志空间。临时文件刚写完就被删除，回收又可能需要单独的日志事务。 | 合并连续写回。对没有其他使用者、满足回收条件的小文件，[在删除事务中一并回收](docs/modules/vfs-ext4.md#删除仍有缓存页的小文件)。 |
| NGINX 反向代理 | 发送额度恢复时，协议层可能还没有可用的正文缓冲。过早唤醒会让写者再次阻塞。 | 分别跟踪额度和缓冲的归还，合并同一连接的[重复可写通知](docs/modules/kernel-network.md)。 |
| HAProxy 短连接 | 代理每领取一个客户端连接，还要向上游建立连接。若两次握手都长时间占用网络层锁，其他连接就只能排队。 | 按连接分配协议处理工作。对符合条件的主动连接，在提交握手报文前释放网络层锁。[一核、四核和八核对照](docs/performance.md#61-固定工作量下的多核对照) |

例如，连续创建线程时，我们把相同数量的成功创建分为一批。若后面的批次越来越慢，先比较每批系统调用次数，再数每次为线程栈选址要检查和搬移多少条映射记录。修改算法后，仍从第一个线程开始计时，核对新线程能否运行、退出，父线程能否回收资源。[测量方法与调用链分析](docs/performance.md#一性能测量方法与成本归因体系)

---

## 构建与评测复现

### 一键交付构建

在仓库根目录执行 `make all`，或在初赛容器镜像中直接执行离线构建：

```sh
docker run --rm --network none --user "$(id -u):$(id -g)" \
  --mount "type=bind,source=$PWD,target=/coursegrader/submit" \
  --workdir /coursegrader/submit \
  zhouzhouyi/os-contest:20260510 make all
```

| 架构 | 交付内核 | 交付辅助盘 | 平台提供的测试盘 |
| :--- | :--- | :--- | :--- |
| **RISC-V 64** | `kernel-rv` | `disk.img` | `sdcard-rv.img` |
| **LoongArch 64** | `kernel-la` | `disk-la.img` | `sdcard-la.img` |

平台先挂入测试盘 `/dev/vda`，再挂入辅助盘 `/dev/vdb`。内核挂载可写根盘，启动 BusyBox 执行[初赛初始化脚本](tests/oscomp/init.sh)。脚本挂载 `/proc`、`/sys` 与 `/dev/shm`，从只读工具分区 `/dev/vdb1` 运行 `seed`。`/dev/vdb2` 和 `/dev/vdb3` 留给需要独立分区的测试。启动程序会清空当前辅助盘的种子槽，再次运行时需要重新制盘。

### 评测结果判读与本地复现

每台客机依次运行 11 组测试，每组先运行 glibc 目录，再运行 musl 目录。Linux 测试项目（Linux Test Project，LTP）排在最后。每张盘的 `/glibc/ltp/testcases/bin/` 有 2,840 个候选文件，`/musl/ltp/testcases/bin/` 有 2,820 个。按当前跳过表与盘内文件名核对，两架构的 glibc 组各有 **2,660** 个文件可交给监督器运行，musl 组在 RISC-V 上有 **2,637** 个，在 LoongArch 上有 **2,641** 个，其中也有辅助程序。实际完成数取决于整机预算，得分取决于各程序输出的通过断言数。

- [评测环境与启动流程](docs/modules/oscomp-compat.md)介绍两块盘的分工、辅助工具、LoongArch 的调度函数与脚本适配，以及按客机时钟计算的默认 180 秒单项期限和 2 秒退出宽限期。
- [测例分析与改进建议](docs/learning/oscomp-test-issues.md)介绍初赛 11 组测例各自考察的能力、判分器采用的指标，以及怎样区分环境缺失、接口差异和判分问题。

本地可以按需选择以下命令。

```sh
make test-oscomp-host     # 宿主机单元测试（引导、双盘、脚本与报告采集）
make test-oscomp-pre      # 以当前提交在初赛官方容器 + QCOW2 写时复制层内完整复现
make test-oscomp-final    # 以 8 核 / 8 GiB 复现决赛公开镜像（CAgent 与 BuildStorm）
```
