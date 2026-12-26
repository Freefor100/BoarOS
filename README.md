# BoarOS · 全国大学生计算机系统能力大赛操作系统内核赛道

**[官方测例问题与判分分析](docs/learning/oscomp-test-issues.md)**　·　[评测环境与启动流程](docs/modules/oscomp-compat.md)　·　[构建与复现](#构建与评测复现)　·　[系统调用索引](docs/syscalls.md)

**BoarOS** 是我从第一条启动指令写起的 64 位宏内核。RISC-V 和 LoongArch 两个架构都能运行 Git、PostgreSQL、Redis 和 NGINX 等[真实应用](docs/verification.md#真实应用验证了哪些操作)。

这个分支 `oscomp-compat` 用于 2026 年全国大学生计算机系统能力大赛操作系统内核赛道（OS Kernel Competition，OSComp）。在仓库根目录执行 **`make all`**，即可为 RISC-V 64 和 LoongArch 64 分别构建内核与辅助盘。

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

## 两次丢分和一次意外的高分

排查初赛成绩时，我通常先看测例把什么参数传给了内核，再拿同一份程序到 Linux 上跑一遍。有一次，最值得查的反而是一个接近满分的结果。

**`clone301` 让我发现了进程等待逻辑里的错误。** 父进程调用 `waitpid()` 等待子进程退出。子进程退出时发来的信号唤醒了父进程，BoarOS 却给它返回了 `EINTR`（等待被信号中断）。父进程等的事情明明已经发生了。对照 Linux 的实现，我发现自己漏了一步。父进程醒来后，内核应该先检查能否取到子进程的退出状态。只有仍需等待时，才要考虑信号是否中断这次调用。修复后，两个架构的 glibc 和 musl 四组都通过了全部 7 条断言。[等待逻辑](kernel/sched/process.c#L1768-L1814) · [回归检查](tests/host/process_child_links.c)

**basic组的`test_brk` 四种架构*libc 合计丢了 8 分，仍然保留了堆边界检查。** 内核返回了完整的 64 位堆顶地址，`basic` 测例自带的包装函数却用 32 位整数接收它。测例把截断后的值加上 64，再传给内核。它原本想把堆扩大 64 字节，实际请求的地址却已经低于堆起点。放宽检查既找不回丢失的地址高位，也会改变其他应用提交越界请求时的行为。四组各得 1 分，满分各 3 分。[两种架构的反汇编、实际地址和三条断言](docs/learning/oscomp-test-issues.md#21-basic-的-test_brk-截断问题)

**`libcbench` 的高分来自一次提前返回。** 测例要求做 50 轮字符转换，musl 要用几百毫秒，glibc 却只用了不到半毫秒。我在 Linux 上复现了这个现象，又对照反汇编和实际执行的指令，发现 glibc 找不到测试需要的 `C.UTF-8` 区域数据，连转换循环都没进入。计时程序照常打印耗时，判分器给了接近满分的成绩。我把缺少的数据补到辅助盘上。分数降了，但这次计时终于包含了 50 轮字符转换。[提前返回的原因与对照方法](docs/learning/oscomp-test-issues.md#25-libcbench-缺少字符编码数据时仍会打印耗时)

### 我对评测环境做了哪些调整

初赛每台客机依次运行 11 组测试，每组先跑 glibc，再跑 musl。排在最后的 Linux 测试项目（Linux Test Project，LTP）里，有些程序只贡献一两分，却能暴露普通应用很少触发的错误。我希望尽可能多地运行这些程序，所以采用[跳过表](tests/oscomp/ltp-skips.tsv)（黑名单），默认执行其余文件。

上游 LTP 用清单指定启动命令，初赛脚本则直接遍历目录。有些辅助程序本该等主控进程发信号才退出。单独启动它们，等到整机预算耗尽也可能收不到这个信号。我们把这类程序列入跳过表，给其余测例留下运行时间。

按当前跳过表和两张盘的文件名核对，每个架构的 glibc 组有 2,662 个文件交给监督器执行，musl 组在 RISC-V 上有 2,639 个，在 LoongArch 上有 2,643 个。一个程序可以检查多条断言，判分器从 `Summary:` 中读取通过数。[跳过原因和逐类统计](docs/learning/oscomp-test-issues.md#6-ltp-跳过表与分类统计) · [串口日志与得分示例](docs/learning/oscomp-test-issues.md#怎样读-ltp-日志)

**测试盘缺少工具时，我把用户态工具放在辅助盘上。** 例如，`add_key05` 需要先创建临时用户，才有机会检查不同用户的密钥配额。辅助盘提供账户管理命令，内核负责按用户计费、限制超额请求，并通过 `/proc/key-users` 报告实际用量。[工具清单与使用范围](docs/learning/oscomp-test-issues.md#52-测试脚本依赖的命令和选项)

**计时方式也会决定一项检查能否完成。** 官方环境在 2026 年 12 月下旬改用 `-icount shift=3` 后，`clocale_mbfuncs` 在遍历字符编码时超过了执行器默认的 5 秒期限。我用执行器的 `-t 30` 选项延长了这一项的等待时间。程序跑到结束后，musl 通过，glibc 仍然报告字符转换错误。平台改用 `shift=1` 后，我用原命令复测，两架构的静态和动态程序都能在 5 秒内完成检查，因此撤掉了 `-t 30`。[指令计时原理](docs/learning/oscomp-test-issues.md#icount) · [字符转换测试的调用与结果](docs/learning/oscomp-test-issues.md#24-libc-test-的执行环境与字符转换测试超时)

---

## 开发理念与工程规模

### 从引导处理器到运行数据库

调度、内存、文件系统、网络和系统调用由 [`main` 分支](https://github.com/Freefor100/BoarOS/tree/main)统一开发。通用修复先进入主线，再合入比赛分支。AArch64 移植、交互式启动和日常开发也在主线维护。[内核设计](docs/design.md) · [性能优化](#从应用负载定位性能问题)

项目始于 2026 年 8 月 10 日。先让 RISC-V 从 OpenSBI 固件进入内核，能在异常时输出现场，再根据设备树识别可用内存，建立物理页分配器、Sv39 页表和多核调度。移植到 LoongArch 时，基础页从 4 KiB 变为 16 KiB，地址转换缓存需要软件重填，外设发现和中断路由也不同。我们把这些差异放在架构和平台代码中，通过 `include/arch/` 向上提供公共接口。三个架构共用进程、内存和文件管理代码。

两个比赛架构都运行过 **Git、SQLite、DuckDB、RocksDB、PostgreSQL、Redis 和 NGINX**。我还在两种架构的客机内用 Ninja 编译 zlib，用 Linux 内核构建系统生成 `vmlinux`，并用内存映射数据库（Lightning Memory-Mapped Database Manager，LMDB）做多进程查询、用 NATS 做消息分发、用 HAProxy 代理短连接。[应用验证范围](docs/verification.md#真实应用验证了哪些操作)列出了每个场景检查的结果。

Redis 在后台保存快照时，父进程仍在修改数据。内核通过写时复制让子进程继续读到创建快照时的内容，同时还要处理快照文件写回、同步和子进程退出后的资源回收。

我还用八核、8 GiB 内存运行决赛公开镜像中的 BuildStorm 与 CAgent。BuildStorm 的 Rust 构建过程会反复查找依赖文件、映射编译输入和同步产物。把准备、编译和收尾分开计时，能看出哪些开销随文件数增长，哪些来自读入的数据量。详见[编译阶段与计时范围](docs/learning/oscomp-test-issues.md#7-final-2026-阶段测例与判分细节说明)。

### 工程规模与统计范围

截至 `48e7fd3c`，本分支共有 **3,012 次提交，其中 708 次为合并提交**。这段历史包含主线 `86cfd639` 的 2,019 次提交。按主线提交标题分类，`feat`（新增功能）有 311 次，`fix`（缺陷修复）273 次，`perf`（性能优化）651 次，`test`（测试）129 次。

下表统计本分支内核源码目录中由 Git 跟踪的 `.c`、`.h`、`.S` 和 `.inc` 文件，包含由内存管理模块编入的[交换区实现](mm/swap.inc)。行数包含注释和空行，三种架构共用的文件只计一次。

| 源码目录范围 | 文件数 | 物理行数 | 核心职责 |
| :--- | ---: | ---: | :--- |
| `arch/`、`platform/`、`drivers/` | 104 | 31,756 | 三架构启动、异常处理、页表、中断路由、存储与网络设备驱动 |
| `kernel/` | 117 | 65,920 | 系统调用、物理页分配、调度与同步、信号、时钟、控制组和跟踪 |
| `mm/` | 12 | 20,329 | 地址空间、并发缺页、写时复制、大页与页面交换 |
| `fs/` | 72 | 66,950 | 路径解析、文件对象、统一页缓存、挂载和各文件系统后端 |
| `net/` | 14 | 16,532 | 套接字、连接分配、路由、回环通信与网络命名空间 |
| `include/`、`lib/`、`vdso/` | 219 | 17,752 | 公共接口、基础函数和内核映射到用户空间的共享代码 |
| **内核源码主体合计** | **538** | **219,239** | **三架构共用同一套核心源码树** |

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

## 应用依赖的内核行为

**启动时取得随机数。** 初赛启动命令没有提供虚拟随机数设备。每次制作辅助盘时，制盘程序从宿主取得新的随机种子。客机的[启动程序](tests/oscomp/seed.c)读出种子，把存放种子的区域写零并同步到磁盘，再向内核申报 256 位熵。它调用 `getrandom(&ready_byte, 1, GRND_NONBLOCK)` 尝试读取一个字节。如果生成器尚未就绪，调用会立即失败，启动程序据此发现问题。[随机数生成器与熵源](docs/learning/random-source.md)

**回环连接中的流量控制。** 当客户端和服务端都在本机时，数据无需经过网卡。接收端暂停读取后，接收窗口会逐渐缩小。等发送缓冲区也满了，发送端就得等待，或在非阻塞模式下收到 `EAGAIN`。接收端继续读取并通告可用窗口后，传输才能继续。这是我们检查传输控制协议（Transmission Control Protocol，TCP）实现时使用的场景之一。回环连接同样要处理握手、确认、重传和关闭。用户数据报协议（User Datagram Protocol，UDP）则要保留每条消息的边界，并遵守接收队列的容量限制。[协议实现](docs/modules/kernel-network.md) · [验证程序](tests/host/network_owner.c)

**写入返回和数据落盘。** IOzone 的测试文件和 lmbench 在 `/var/tmp` 创建的文件都存放在测试盘 `/dev/vda` 上启用日志的 ext4 文件系统中。缓冲写入时，数据进入页缓存后 `write()` 就可以返回。应用调用 `fsync(fd)` 时，内核还要等相关数据写回、日志事务提交和必要的设备刷新完成。我分别记录这两个时刻，才能判断一次优化究竟缩短了整段写入时间，还是把更多工作留给了最后一次同步。[持久化验证](docs/verification.md#文件同步与持久化)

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

### 本地复现

```sh
make test-oscomp-host     # 宿主机单元测试（引导、双盘、脚本与报告采集）
make test-oscomp-pre      # 以当前提交在初赛官方容器 + QCOW2 写时复制层内完整复现
make test-oscomp-final    # 以 8 核 / 8 GiB 复现决赛公开镜像（CAgent 与 BuildStorm）
```

## AI 使用说明

开发主要使用 Codex，也用过 Antigravity 和 ZCode。用过的模型包括 GPT 5.6 sol/luna、GPT 6 sol/luna/astra、GLM 5.3 flash、Gemini 3.8 flash、Gemini 4 Neon 和 4 Hydrogen。

这几年AI模型的能力进步很快，在现在AI核弹爆炸的背景下，不能为了虚报自己的工作而说AI只是起到辅助作用，但是也必须承认AI能力的边界，它思考范围的局限性，以及人类所拥有的全局视角带来的优势。我把 BoarOS 的大量代码实现交给了模型。我的时间有很大一部分花在读懂开发Agent的汇报、顺着源码弄清 Linux 内核各层怎样分工、设计，以及反复设计和推敲怎么让AI能更好的实现以及优化代码表现并加以必要的限制。还是不能放心把全流程交给Agent自动化完成。模型通常围绕我交给它的问题展开。我需要把各条线的发现放回整个系统，决定先解决哪些问题，判断一处改动会影响哪些模块，以及这些取舍对实际运行的应用有什么意义。

### 功能实现与验证

模型已经能自行查对接口语义、设计测例，在复现故障和沿调用过程找问题时也很有用。它自行设计的测试往往只覆盖当前任务的一部分，我还会扩大测试范围，指明用真实应用检查多个接口配合起来能否完成工作。

对照 Linux 源码时，我也遇到过主线代码里留着已知错误的例子。`riscv_hwprobe()` 的旧查询项 `RISCV_HWPROBE_KEY_CPUPERF_0` 用一个整数表示标量未对齐访存的性能类别。用它筛选处理器时，Linux 却把分类值当成位掩码比较。请求 `1`（软件模拟）时，分类值为 `3`（快速）的处理器也会被选中，因为 `(3 & 1) == 1`。Linux 文档已经说明旧项的误分类，新查询项 `RISCV_HWPROBE_KEY_MISALIGNED_SCALAR_PERF` 按完整数值比较。我对照的主线代码仍保留了旧项的筛选行为。[Linux 接口说明](https://docs.kernel.org/arch/riscv/hwprobe.html) · [主线比较代码](https://github.com/torvalds/linux/blob/master/arch/riscv/include/asm/hwprobe.h)

### 性能优化

早期我主要盯着功能能不能跑通，后期花了不少时间补性能。我的经验是，如果只给功能目标，模型往往会在程序跑通后停下来。要追求性能，还要明确让它去查一次调用做了多少工作、用了什么算法、是否有重复操作。

我认为，给经过强化学习训练的大语言模型（LLM）一个冲榜目标，它可能很快找到拿分的捷径。要在相同条件下做通用优化，我仍得反复核对实验环境、负载、测量方法和比较标准。有时模型会一直追一个占比很小的环节，甚至还没用同一负载复测，就把局部指标变好当成整个负载变快。和 Linux 做过这些对照，我更佩服它在这些路径上的设计。即使用前沿模型辅助优化，BoarOS 的一些短操作在内核态耗时上仍有明显差距。

### 评测分析与文档书写

我会核对模型对官方评测环境和测例的汇报，确认程序实际跑到了哪一步，再判断问题来自内核、运行环境还是测例本身。是否修内核、补运行条件或保留现有行为，由我根据源码和对照结果决定。

文档由我定结构、起草框架，再交给 Gemini 和 GPT 补充。我核对技术表述、润色文字，模型按我的反馈修改。尽量让语言更面向人类，减少AI风味
