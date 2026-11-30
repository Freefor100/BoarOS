# OSComp 评测测例、运行库与环境问题归因手册

初赛发布盘（`pre-20250615`）使用 Linux 测试项目（Linux Test Project，LTP）20240524。分析一个测例时，先从上游场景清单（`runtest/`）找到命令和参数，再核对发布盘的执行脚本。账号、设备、编译期头文件和系统调用编号都可能决定程序能否进入待测分支。

程序报告的断言、进程退出状态和比赛判分器提取的摘要各有自己的含义。本文按这些边界解释初赛和决赛公开盘上的典型问题。启动流程见[评测环境适配](../modules/oscomp-compat.md)。

---

## 一、发布镜像构建依赖与启动环境问题


| 测例 / 组件 | 根因分析 | 处理与判读方式 |
| :--- | :--- | :--- |
| **`acl1`** | 原发布二进制在交叉编译时未检测到 `HAVE_LIBACL`，直接编入了无 ACL 依赖的提示分支，启动后输出 `The acl library was missing upon compilation.` 并以状态码 `32` 退出。且上游无参直接调用也缺少目标文件、目录与测试用户参数（见 [上游源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/nfsv4/acl/acl1.c)）。 | 保留原发布文件。完整验证需链接 `libacl` 重编并传入完整测试参数，结合 `ACL TESTS RESULTS` 输出判读。 |
| **`io_setup01`** | 初赛盘中双架构、双 C 库的四份发布文件均因交叉编译环境缺少 `libaio.h` / `libaio` 未定义 `HAVE_LIBAIO`，启动即报告 `TCONF` 并退出 `32`，全程未触发 `io_setup` 系统调用（见 [测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/io_setup/io_setup01.c) 与 [构建检测](https://github.com/linux-test-project/ltp/blob/20240524/m4/ltp-eventfd.m4)）。 | 通用内核已支持原生异步 I/O（Asynchronous I/O，AIO）。初赛跳过表跳过此发布文件，验证内核 AIO 需在具备 `libaio` 头文件与库的环境中重编。 |
| **`setxattr01`（LoongArch glibc）** | 现象为误报缺少 `mkfs.ext4`，连 `system("exit 0")` 也返回 `127`。追踪发现 glibc 的 `posix_spawn()` 发起 `clone3` 时携带 `CLONE_CLEAR_SIGHAND`（要求子进程重置所有已捕获信号为默认动作）。旧内核返回 `EOPNOTSUPP`（95），而 glibc 仅在收到 `EINVAL` 或 `ENOSYS` 时回退传统 `clone`。 | 通用内核已实现 `CLONE_CLEAR_SIGHAND` 语义，原发布测例无需改动即可通过。 |
| **`nobody` 用户与权限测例** | `access01`、`mkdir02`、`readlink01`、`pidfd_send_signal02`、`pidfd_getfd02`、`mlock02`、`mlock202`、`shmctl02`、`mount03`、`umount03`、`mq_open01`、`mq_unlink01` 等通过 C 库从用户表查询 `nobody`。初赛发布盘缺少 `/etc/passwd`，`getpwnam("nobody")` 失败会使程序在降权之前退出。 | 启动脚本在可写根盘中补入 `nobody:x:65534:65534:nobody:/:/bin/false`。`umount03` 随后可以切换有效用户身份，验证缺少卸载权限时内核返回 `EPERM`。 |
| **`linkat02` 的准备条件** | `SAFE_GETPWNAM("nobody")` 从 `/etc/passwd` 取得用户编号，程序用该编号切换有效用户身份，验证缺少目录访问权限时 `linkat()` 返回 `EACCES`。查询失败时，程序在准备阶段以 `TBROK` 退出。 | 其他分支还会格式化测试分区、只读重挂载，并创建硬链接直至达到文件系统上限。原程序用旧式 `tst_resm()` 输出断言，初赛判分器只读取 `Summary:`。正式流程按预算跳过此项。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/linkat/linkat02.c) |
| **glibc `float_*` 五项浮点测例** | `float_bessel`、`float_exp_log`、`float_iperb`、`float_power`、`float_trigo` 在线程取消或退出时，glibc 依赖 `libgcc_s.so.1` 执行栈展开，发布镜像缺失该库导致动态加载失败。且双架构 `musl` 变体也均无可计分摘要。 | 按确切程序名列入跳过表。 |
| **LoongArch 动态加载器路径** | 动态可执行文件的解释器路径写死在 `PT_INTERP` 段（如 `/lib64/ld-linux-loongarch-lp64d.so.1` 与 `/lib64/ld-musl-loongarch-lp64d.so.1`）。缺同名路径链接在参考 Linux 上同样无法启动。 | 启动脚本按 `tests/oscomp/inputs.json` 清单创建指向原盘真实加载器的符号链接。 |
| **LoongArch `musl` 调度函数桩** | 发布盘的 LoongArch `musl` 将四个 `sched_*` 接口直接实现为返回 `ENOSYS`，根本不进入内核。 | 由工具分区 [linux-sched.so 调度适配](../modules/oscomp-compat.md) 经 `LD_PRELOAD` 桥接至原生系统调用。 |
| **`libc-test` 缺少 shebang** | 发布盘 `run-static.sh` 与 `run-dynamic.sh` 首行无 `#!/bin/sh`，LoongArch 原 `musl` BusyBox 在参考 Linux 上亦拒绝直接执行。 | `libctest-hook.sh` 仅在临时外层脚本副本中改用原 C 库 BusyBox `sh` 显式解释两行，保留内层脚本与参数。 |
| **`eventfd01/02`** | 准备阶段读取 Linux 内核配置，缺少 `CONFIG_EVENTFD` 配置项即以 `TBROK` 终止。 | 判读时归为准备阶段依赖缺失，实际 `eventfd` 语义由直接调用系统调用的测例覆盖。 |
| **`acct02`** | 发布程序读取 Linux 配置以选择记账记录格式。BoarOS 固定输出 v3，正式启动流程没有提供 Linux 配置文件。 | 原程序根据 `CONFIG_BSD_PROCESS_ACCT` 和 `CONFIG_BSD_PROCESS_ACCT_V3` 选择记录布局。缺少这份配置时，测例在解析实际记账记录之前就会退出。 |
| **`keyctl02`** | 程序临时提高 `/proc/sys/kernel/keys/root_maxkeys`，并发读取和撤销密钥。准备阶段还读取 `CONFIG_PREEMPT_RT` 与 `CONFIG_PREEMPT_RT_FULL`，据此决定是否给实时内核的线程清理留出额外时间。缺少配置文件会导致 `Cannot parse kernel .config`。 | 定向执行时，兼容脚本通过 `KCONFIG_PATH` 提供两项调度配置的实际值。原程序重复制造竞争，最终只报告整个并发场景的结果，正式跳过表按时间预算收录此项。 |
| **`accept03` / `readahead01` / `splice07`** | 三者通过 [tst_fd.c](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_fd.c) 的 `tst_fd_next()` 构造多类描述符。当前可构造 `perf_event_open` 的软件 CPU 时钟计数器、`fsopen("ext2", 0)` 的配置描述符和 `userfaultfd` 描述符。`io_uring_setup` 和 `memfd_secret` 分别用于创建共享输入输出环和秘密内存文件。任一辅助调用返回 `ENOSYS` 时，该类描述符的变体在准备阶段就会跳过。`userfaultfd01` 另行检查私有匿名映射的登记、缺页事件和页面填充。 | 按日志区分构造阶段的配置跳过与实际系统调用断言。保留发布程序及原判分规则。 |
| **`open_by_handle_at02` 的挂载实例假设** | `stale-dfd` 子项用标准输入（文件描述符 0）选定挂载实例。初赛启动时，标准输入是根盘上的 `/dev/console`，测例又在同一实例的 `/tmp` 建文件，句柄仍能打开。 | 判断 `ESTALE` 要核对描述符所属的挂载实例。参考 Linux 上的 `/dev/console` 位于独立的设备临时文件系统（devtmpfs）。在 BoarOS 上将另一文件系统的文件作为标准输入，也可构造跨实例条件。 |

### 为什么 `setfsgid03` 和 `setfsgid03_16` 先报找不到用户，后来又超时

两种架构的初赛原盘都缺少 `/etc/passwd`（用户表）和 `/etc/group`（组表）。两个测例使用同一份源码，要依次完成两次查询才能调用待测接口。

1. **先找以谁的身份运行。** 程序用 `getpwnam("nobody")` 查用户表，取得用户编号，再调用 `setuid()` 降权。原盘查不到这个用户，程序随即报告 `TBROK`（准备失败）并退出，根本走不到查组的代码。
2. **再找要切换到哪个组。** 只补上 `nobody` 后，程序从组编号 1 开始调用 `getgrgid()`。每次查不到就把编号加一，源码没有设置搜索上限。`/etc/passwd` 中的 65534 是 `nobody` 的主组编号，无法代替这一步所查的组表。组表缺失时，程序一直重试，直到监督程序在 120 秒后终止它。

初赛启动脚本在可写根盘补入 `nobody` 用户。遇到缺失的组表，它会创建 `root`（组 0）、`daemon`（组 1）和 `nogroup`（组 65534）。这样第一次查询组 1 就能找到 `daemon`。普通变体随后以低权限身份调用 `setfsgid(1)`，尝试改变内核检查文件访问权限时使用的组编号。按 Linux 约定，这个调用无论成功或失败都返回原来的组编号；原测例只检查返回值，没有再次查询调用后的组身份。`_16` 变体走完相同的准备步骤后，还需要旧式 16 位组编号入口。两种目标架构都没有这个入口，因此该变体报告 `TCONF`（当前架构不适用）。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/setfsgid/setfsgid03.c) · [初赛启动脚本](../../tests/oscomp/init.sh) · [Linux 的返回值约定](https://man7.org/linux/man-pages/man2/setfsgid.2.html)

---

## 二、挂载、文件系统与存储边界问题

### 2.1 `df01.sh` 工具选项缺失与挂载残留

初赛启动脚本执行 `busybox --install -s /bin` 后，`/bin/stat` 与 `/bin/df` 均指向发布盘内置的 BusyBox，其选项集与脚本依赖的 GNU Coreutils 存在三处不兼容：

1. RISC-V 原脚本挂载测试分区后调用 GNU 风格的 `stat -f ... --printf=%b` 读取块数以校验 `df` 输出。BusyBox `stat` 仅支持 `-c`，命令替换返回空字符串，脚本在算术求值处异常退出并把测试分区遗留在挂载状态。
2. 仅替换 `stat` 后，BusyBox `df` 仍缺少 `-t`、`-v`、`-H`、`--version` 与 `-x` 选项。
3. LoongArch 原 Shell 在进入断言前无法正确向内层传递外层局部变量 `sec`，导致测例超时准备失败。

工具分区提供 GNU Coreutils 9.5 的 `stat` 和 `df`。运行 `df01.sh` 时，脚本将工具目录加入 `PATH`，并在 LoongArch 上用 Dash 0.5.12 解释发布脚本。脚本卸载后，`ltp-device.sh` 按设备号核对挂载表，再结束对预置测试分区的租用。通过回环设备池取得的设备由上游工具解绑。

### 2.2 `umount2_02` 两步过期卸载（`MNT_EXPIRE`）

测例用 `MNT_EXPIRE` 进行两步过期卸载。第一次请求应设置过期标记并返回 `EAGAIN`。期间若有人访问该挂载，内核须清除标记。连续第二次请求才能卸载仍标记为过期且空闲的挂载。排查残留的叠放挂载时，应分别核对两次请求之间的访问以及每个绑定视图的标记。

### 2.3 `statx11` 准备阶段死循环与发布程序缺失对齐断言

`statx11` 有两个独立的运行前提。

1. **准备阶段缺 `sysfs` 导致越界死循环**：`setup` 先读取 `/sys/block/vdb3/queue/logical_block_size`。读不到时逐字符截短设备名以回退查询整盘 `/sys/block/vdb/queue/`（Linux 仅在整盘目录提供 `queue` 属性，分区目录无独立 `queue`）。由于发布程序循环缺少空串终止条件且存在越界写，当 `/sys` 未挂载时四组全部卡死超时、未进入 `statx`。初赛启动脚本现已将系统文件系统（sysfs）挂载至 `/sys` 并导出块设备队列属性（`/dev/vdb3` 节点用于打开分区，`/sys/block/vdb/queue/` 提供整盘队列参数，两者分属不同接口）。
2. **对齐字段由构建头文件决定。** BoarOS 在 `STATX_DIOALIGN` 中报告直接输入输出（direct I/O）的内存地址和文件偏移对齐要求。对于该测试设备，`logical_block_size = 512`、`dma_alignment = 511`，对应的 `stx_dio_mem_align` 与 `stx_dio_offset_align` 均为 512 字节。发布程序能否读取这两个字段，还取决于编译期结构体声明。缺字段时，程序进入 `TCONF` 分支，提示中的 glibc 字样也会出现在 musl 构建中。

通过 `readelf --debug-dump=info` 与 `rawline` 检查原发布盘二进制内保留的调试信息，确认 [LTP 源码](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/syscalls/statx/statx11.c) 由编译期宏 `HAVE_STRUCT_STATX_STX_DIO_MEM_ALIGN` 决定是否编入断言：

| 发布程序 | 交叉编译时 `struct statx` 声明来源 | 对齐字段编译结果 |
| :--- | :--- | :--- |
| **RISC-V glibc** | 工具链 `<linux/stat.h>` | 已有 `stx_mnt_id`，但两对齐字段仍处于保留成员 `__spare2`，选入 `TCONF` 分支 |
| **RISC-V musl** | LTP 兼容头 `include/lapi/stat.h` | 配置阶段未在 `<sys/stat.h>` 找到完整定义，两字段落入 `__spare2[14]`，选入 `TCONF` 分支 |
| **LoongArch musl** | 工具链 `<sys/stat.h>` 旧版定义 | 两字段落入 `__pad1[14]`，选入 `TCONF` 分支 |
| **LoongArch glibc** | 完整声明 `stx_dio_mem_align` 与 `stx_dio_offset_align` | 编入内存地址和文件偏移的对齐检查 |

使用带对齐字段的头文件重编原测例，可以独立检查内核返回值，同时保留正式流程使用的发布程序。

### 2.4 `fs_fill` 满盘写回 `ENOSPC` 与 ext4 区段树元数据预留

`fs_fill` 先用 `writev()` 并发写满测试盘，遇到空间不足（`ENOSPC`）时，通过 `fsync()` 提交已接纳的数据，再缩小请求继续填盘。

- **空间预留。** ext4 扩展区段树时可能需要新的元数据块。若接纳写入时只预留数据块，写回时会出现超级块仍有空闲块、扣除延迟预留与事务额度后却无法再分配元数据的情况。`ext4_write_spans` 将错误传回页缓存，应用可能在 `fsync()` 或随后卸载时才观察到错误。
- **写回与回滚。** 接纳空洞写入时同时预留数据块与区段树元数据块。写回按类型扣减，事务回滚恢复额度，提交后归还剩余额度。空间紧张时先推进同一实例的脏页写回再重查。完整填盘会占用较多设备时间，正式流程按预算跳过。

### 2.5 其他文件与通知测例判读说明

- **文件访问通知。** `fanotify03` 检查打开、读取和执行文件时的权限拦截。`fanotify10` 检查事件过滤以及 `/proc/self/fdinfo/<fd>` 报告的忽略标记，旧式忽略掩码对目录和子项的适用条件决定了哪些变体可执行。`fanotify16` 验证目录句柄、名称、目标句柄和改名事件。`fanotify23` 检查缓存回收时可回收标记与普通标记的寿命。[文件资源层](../modules/kernel-files.md)
- **`fanotify13` 的叠加文件系统变体。** 程序分别在基础挂载、叠加视图和后备层打开及关闭文件，按文件句柄核对事件归属和合并。BoarOS 要求 OverlayFS 的后备层为 ext4。使用 ext2、ext3、vfat 或 tmpfs 时，基础挂载仍可受测，叠加挂载无法建立，相应变体报告 `TCONF`。ext4 上还需看标记加在哪个挂载或文件系统实例上，底层挂载的标记只覆盖通过该挂载访问的对象。
- **`fspick01` 的通用挂载参数。** 四个 `fspick()` 标志均能取得挂载配置描述符。旧实现接受无值的 `sync` 标志，却在 `fsconfig(fd, FSCONFIG_SET_STRING, "sync", "false", 0)` 返回参数无效（`EINVAL`）。Linux 的虚拟文件系统按键名设置同步标志，`async` 才清除此标志。BoarOS 的挂载配置上下文采用相同语义，程序可以继续设置只读标志并提交重新配置。
- **ext2 写入时的 RISC-V 栈越界。** `fallocate06`、`fdatasync03`、`fsync04`、`sync01`、`sync_file_range02` 和 `syncfs01` 均会写入 ext2 测试分区。原 `fallocate06` 的首个保护页故障出现在写入者等待虚拟块设备完成时。此时用于复制用户数据的栈空间与同步写回、分区偏移转换的栈空间重叠。现在复制阶段先归还临时空间，VirtIO 在自己的批量请求工作区中完成分区地址转换。串口最后报告的陷入入口保存寄存器位置属于后续异常。定位首个故障需查看处理器异常轨迹。
- **文件系统变体的准备。** `fanotify01`、`fanotify13` 至 `fanotify16`、`fanotify20` 和 `fanotify21` 会遍历可用文件系统。需要分别确认格式化与挂载是否成功，以及该文件系统能否导出可用句柄。`fanotify22` 指定 ext4，并用 `debugfs` 修改独立测试分区的元数据。初赛盘缺少该工具，启动脚本将工具分区中对应架构的程序链接到 `/bin/debugfs`。
- **`fallocate04` 与 `fallocate05`。** 前者验证预分配、打洞和范围清零（`FALLOC_FL_ZERO_RANGE`），并按文件系统能力选择是否验证区间折叠（`FALLOC_FL_COLLAPSE_RANGE`）。后者先填满分区，再验证已有预分配范围能否写入及打洞释放的空间能否复用。排查超时时应先确认程序是否仍在填盘。
- **`readahead02` 与 `msync03` / `04`**：`readahead02` 依赖进程 I/O 统计、缓存清理与块设备预读参数。`msync04` 经 `/proc/self/pagemap` 与 `/proc/kpageflags` 验证共享映射脏页同步。`msync03` 锁页断言通过但发布程序无计分摘要。
- **早期块设备启动 `FLUSH` 超时诊断**：旧版块设备驱动在面对类型 4（`FLUSH`）持久刷盘请求 30 秒未见设备完成环推进时会强制复位设备，引发根文件系统挂载失败（日志见 `block queue fault reason=timeout`）。现行驱动改为持续等待设备结果并周期性打印诊断状态。遇到同类日志时需对照请求状态、完成环进展与宿主后备文件同步延迟（详见 [VirtIO 块设备](../modules/riscv-virtio-block.md)）。

---

## 三、`final-2026` 公开盘与工具链兼容问题

决赛公开盘以 Debian 用户空间运行 CAgent 与 BuildStorm。镜像挂载和编译工具链分别依赖以下内核行为。

1. **ext4 日志描述符零 UUID（`jbd_extract_block_tag`）**：公开根盘挂载时因日志重放被拒而失败。追查 `jbd_extract_block_tag()` 发现旧实现额外强制要求日志描述符块中可选的通用唯一标识符（Universally Unique Identifier，UUID）必须等于日志超级块中的值，而公开镜像的可选 UUID 字段为全零。参考 Linux 恢复路径按标志位跳过该可选字段并依靠日志校验和验证记录完整性。通用内核按此修正后，公开盘副本可直接由内核完成日志重放与挂载。
2. **Rust 构建输出管道的 `FIONBIO` 控制（BuildStorm）**：BuildStorm 准备阶段 Rust 工具链在 `Child::wait_with_output()` 中意外中止。系统调用追踪显示其向管道描述符发起了 `ioctl(pipefd, FIONBIO, &one)` 请求启用非阻塞读，旧内核对普通管道返回 `ENOTTY`（25）导致工具链退出。通用文件描述符分派层现已为支持非阻塞的描述符统一接入 `FIONBIO`，直接更新共享打开文件描述（Open File Description，OFD）的非阻塞标志。

---

## 四、系统调用接口、C 运行库与架构差异

| 测例 / 场景 | 现象与根因 | 归属与处理 |
| :--- | :--- | :--- |
| **`basic/brk`** | 发布程序把系统调用返回的 64 位堆末端地址存成 32 位整数，再做符号扩展，作为下一次 `brk` 的参数。地址超出该整数范围时，第二次调用收到的是另一个地址。 | 比较第一次调用的返回寄存器和第二次调用的参数寄存器可以定位截断。BoarOS 的 `brk()` 接收并返回完整的 64 位地址，不能扩展时返回原地址。评测使用发布程序和原判分。 |
| **`epoll_ctl04`** | 固定版 LTP 仅期望第 6 层嵌套返回 `EINVAL`，而较新 Linux 先检查向上嵌套深度并在第 6 层返回 `ELOOP`（BoarOS 遵循同一顺序，LTP 上游后续已[修改为同时接受两种错误](https://github.com/linux-test-project/ltp/commit/e84f0689cf7a8a77478a0e70aa62560f66c3bceb)）。 | 属新旧 Linux 错误优先级差异，内核保持现代 Linux 语义。 |
| **LoongArch musl `mremap06`** | 发布二进制写死 4 KiB 拆分步长，在 16 KiB 页大小的 LoongArch 系统上向 `mremap` 传入未对齐地址。同一二进制在 16 KiB 页参考 Linux 上同样首次搬移即报 `TBROK`。 | 属发布程序硬编码 4 KiB 页大小问题。 |
| **`sigtimedwait01` / `sigwaitinfo01`** | 测例要求信号打断空信号集等待并返回 `EINTR`。调用轨迹证实 BoarOS 与参考 Linux 均已返回 `EINTR` 且执行了信号处理函数，但双架构发布盘 `musl` 包装收到 `EINTR` 后自动重试 `rt_sigtimedwait`，空集合永远无法匹配新信号直至触发内部超时。 | 属发布盘 `musl` 封装重试行为。验证内核中断语义应直接调用原始 `rt_sigtimedwait`。 |
| **`mmap04`** | RISC-V Linux 会为 `PROT_WRITE` 映射自动附加 `VM_READ` 使 `/proc/<pid>/maps` 显示 `rw-`，而原测例断言 `-w-`。LoongArch 保留逻辑权限显示 `-w-`（硬件有效访问仍允许读）。 | 架构特定权限显示差异，需区分映射展示与实际硬件访问权限。 |
| **RISC-V musl `mount07`** | 挂载启用 `MS_NOSYMFOLLOW` 后，直接打开符号链接返回 `ELOOP`、`readlink()` 与 `statfs()` 均通过，但原 `musl` 的 `realpath()` 返回 `ELOOP`——同一发布程序在参考 Linux 上表现完全相同。 | 属 `musl` `realpath()` 实现与参考 Linux 一致的行为。 |
| **RISC-V musl `sendmsg01`** | 反汇编确认原 `musl` 包装在进入系统调用前先在用户态复制 `msg_control`，传入非法指针直接在用户态触发 `SIGSEGV`，与参考 Linux 一致。 | 属 C 库用户态前置拷贝行为。 |
| **RISC-V 静态 glibc 时钟断言** | 某些静态 glibc 程序在时钟调用返回 `0` 时断言 `errno == 0` 失败：原因是进入 `main` 前 `malloc` 初始化调用 `getrandom` 收到 `EAGAIN`，随后成功的时钟调用按 POSIX 规则不清空旧 `errno`。 | 初赛启动流程通过一次性种子提前完成内核随机源就绪，消除前置 `EAGAIN`。 |
| **`clock_getres01` / `timer_*` 闹钟分支** | 闹钟时钟（`CLOCK_REALTIME_ALARM` / `CLOCK_BOOTTIME_ALARM`）依赖运行环境提供可用实时时钟（Real-Time Clock，RTC）。 | 判读时区分单调/启动时钟、国际原子时（TAI）与需要探测到 RTC 才启用的闹钟接口。 |
| **RISC-V musl `iperf3` 的 `REVERSE_TCP`** | 反向传输会复用常驻服务端。若新连接到达时上一轮控制连接和监听器仍在收尾，错误可能表现为连接重置。 | 核对前一轮 `REVERSE_UDP` 结束、服务端处理关闭以及新连接建立的先后顺序。单独启动反向传输会改变这一时序。 |

### `cve-2016-7117` 为什么把时钟查询的错误报成接收错误

这个测例检查套接字的生命周期。一个线程用 `recvmmsg()` 批量接收消息，另一个线程关闭同一文件描述符。若关闭先完成，接收调用可以报告 `EBADF`（文件描述符无效）；若接收已经取得套接字引用，内核必须让该对象存活到本次操作结束。测例针对的是旧版 Linux 在这里过早释放对象的问题。

旧版 BoarOS 的调用跟踪里，接收确实报告了 `EBADF`。测例保存了接收调用的返回值，却在读取错误码前调用了计时函数。该函数通过 `clock_gettime(CLOCK_MONOTONIC_RAW)` 查询原始单调时钟，旧版 BoarOS 不支持这种时钟，因而报告 `EINVAL`（参数无效）。C 库把错误码写入当前线程的 `errno`，后一次失败覆盖了前一次。测例最后把接收调用的返回值和时钟查询的错误码配在一起，打印出 `recvmmsg failed unexpectedly`。BoarOS 现已支持该时钟查询。[LTP 的计时函数](https://github.com/linux-test-project/ltp/blob/20240524/include/tst_fuzzy_sync.h) · [BoarOS 时钟查询实现](../../kernel/syscall/time.c)

### `send02` 为什么发完最后 1 字节后还要等

测例检查发送标志 `MSG_MORE`。发送方用它告诉内核，应用还有数据要写，可以把当前数据留到后续写入时一起发送。测例先用传输控制协议（Transmission Control Protocol，TCP）的回环连接检查 `send()`，再用用户数据报协议（User Datagram Protocol，UDP）检查 `send()`、`sendto()` 和 `sendmsg()`。每种方式都按以下顺序收发。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/send/send02.c)

| 发送方的操作 | 测例在接收端检查什么 |
|---|---|
| 发 16 字节，不设标志 | 读到最初的 16 字节。 |
| 再发 16 字节，设置 `MSG_MORE` | 立即做一次非阻塞读取，此时应报告 `EAGAIN`（暂时没有可读数据）。 |
| 最后发 1 字节，不设标志 | 读到上一笔暂留的 16 字节和最后的 1 字节，共 17 字节。 |

旧版 BoarOS 的等待发生在 TCP 的最后一步。接收应用已经读走最初的 16 字节，但接收端协议栈推迟了给发送端的确认。通过 `TCP_INFO` 查询发送端状态，可以看到最后一次 `send()` 已经返回时，最初的数据段仍未得到确认。发送端的 Nagle 算法会在有数据尚未确认时暂缓发送后续的小段，于是接收应用反复读取都得到 `EAGAIN`。测例每轮新建一条连接，同一段等待便反复发生。

BoarOS 的 TCP 接收端现在收到每条连接的首个按序数据段时就安排发送确认。这样发送端在应用结束本批写入后便能及时发出剩余数据，第二笔写入的 `MSG_MORE` 仍然有效。[TCP 收包时的确认处理](../../third_party/lwip/src/core/tcp_in.c)

### `select03` 如何选择等待接口

`select03` 用无效描述符、负的描述符数量等输入检查等待接口的错误语义。测例分别通过 C 库和架构系统调用表发起请求。应用二进制接口（Application Binary Interface，ABI）决定原生进程可以调用哪些编号。RISC-V 64 位和 LoongArch 64 位的 C 库提供 `select()`，两种架构均提供原生 `pselect6`。

| 测例尝试的直接入口 | Linux 的约定 | 在上述两种原生 ABI 上的结果 |
|---|---|---|
| `__NR_select` | 是否分配编号取决于架构。x86-64 的原生编号为 23。 | 没有该编号，测例报告 `TCONF`。 |
| `__NR__newselect` | i386 的旧入口接收指向参数结构的指针，`_newselect` 则分别传递五个参数。64 位 MIPS 的 n64 ABI 也有 `_newselect`。 | 没有该编号，测例报告 `TCONF`。 |
| `__NR_pselect6_time64` | 为原先采用 32 位秒字段的 ABI 提供 64 位时间结构，64 位内核运行这类兼容程序时也可以提供此入口。 | 原生 `pselect6` 已使用 64 位秒字段，无需另设编号。 |

核对系统调用表时要选用发布程序的 ABI。测例打印的 `syscall(-1)` 中，`-1` 是 LTP 头文件表示“该架构无此编号”的标记。[测例的入口选择](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/select/select_var.h) · [x86-64 系统调用表](https://github.com/torvalds/linux/blob/v6.7/arch/x86/entry/syscalls/syscall_64.tbl) · [MIPS n64 系统调用表](https://github.com/torvalds/linux/blob/v6.7/arch/mips/kernel/syscalls/syscall_n64.tbl)

---

## 五、初赛 LTP 的调用与判分

### 5.1 上游场景清单与初赛脚本

LTP 的 `runtest/` 文件规定了测试场景。每行的第一个字段是测例标签，后面是执行命令及其参数。复现一个问题时，应先找到标签所在的清单，再核对启动环境。部分场景会让控制程序创建子进程、传递文件描述符或发送信号。初赛盘的 `ltp_testcode.sh` 遍历 `ltp/testcases/bin` 下的文件，对每项执行 `"$file"`。这种调用会丢失清单中的参数和控制程序提供的输入。[上游文件系统场景清单](https://github.com/linux-test-project/ltp/blob/20240524/runtest/fs) · [初赛执行脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/ltp/ltp_testcode.sh)

**`proc01` 的每文件读取上限。** LTP 20240524 在 `runtest/fs` 中写的是 `proc01 proc01 -m 128`。从已安装的 LTP 目录运行 `./runltp -f fs -s proc01` 即按该清单调用。程序递归读取可读的 `/proc` 文件，每次默认读 1 KiB。`-m 128` 给**每个文件**设定 128 MiB 阈值，累计读取量超过阈值后才转到下一项。初赛脚本无参数调用 `proc01`，程序会一直读到每个文件的末尾。

这项差别在 `pagemap` 上尤其明显。每个虚拟页对应 8 字节记录，地址空间中的空洞也占一个位置。测例顺序访问 `/proc/self/pagemap` 和主线程的 `/proc/self/task/<tid>/pagemap`，同一地址空间因此被读两遍。程序结束时用旧式 `tst_resm()` 报告遍历结果，再由 `tst_exit()` 返回退出状态。初赛判分器只从 `Summary:` 读取通过数，无法把这类成功结果计入成绩。兼容分支据此将无参数的 `proc01` 列入正式跳过表。[遍历与结果输出](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/fs/proc/proc01.c) · [初赛 LTP 判分器](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-glibc.py)

### 5.2 跳过条件与结果判读

共享跳过表按程序名作用于两种架构及两种 C 库。排查时应先确定哪一步缺少前提，再判断该程序的输出能否反映内核行为。[初赛跳过表](../../tests/oscomp/ltp-skips.tsv)

| 触发条件 | 典型测例及判读方法 |
|---|---|
| 缺少控制程序或输入 | `doio` 依赖 `iogen` 提供的结构化标准输入，`fs_racer_*` 和部分控制组辅助程序依赖父进程发起、协调并终止负载。直接无参执行辅助文件会改变测试语义。 |
| 程序输出超出判分器支持的格式 | `linkat02` 等旧式测例按断言打印 `TPASS` 并返回进程状态。`hackbench` 输出基准测试耗时。这些结果都缺少判分器要求的摘要。 |
| 发布程序缺少依赖 | `io_setup01` 在构建时裁掉了测试主体，部分 glibc 浮点程序在运行时缺少 `libgcc_s.so.1`。应分别核对编译条件和动态链接器的诊断。 |
| 工作量与整轮预算不相称 | `keyctl02` 反复并发读取和撤销密钥，最终只报告整个竞争场景的结果。`fs_fill` 和 `shm_test` 涉及填盘或持续内存压力，此类场景的完成时间受资源容量及监督策略影响。 |

初赛本地框架的虚拟机总时限为 3,600 秒，线上评测预算为 7,200 秒。兼容分支的单项监督独立计时，默认 120 秒。超时终止后的退出状态描述监督结果。`TCONF` 表示已启动的 LTP 程序检测到变体不适用。发布脚本统一打印的 `FAIL LTP CASE <name> : 0` 是单项结束标记，末尾的 0 表示程序成功退出。判断功能缺口应查看实际进入的断言和测试前提。另须注意 `mremap05` 的数据不符分支也可能打印 `TPASS`，判读时应核对搬移前后的内容。

某些测例还需要核对发布程序本身的构建条件。配额测例会调用 `quotacheck`，原 RISC-V 盘的 `futex_waitv01/02/03` 将系统调用编号编译为无效值 `-1`。LoongArch 的 `getrlimit03` 则要求该原生 ABI 未提供的旧限额入口。这些问题分别发生在用户态工具查找、二进制构建和架构接口选择阶段。

### 5.3 其他判分接口

- **BusyBox `kill 10`**：判分清单按固定标签 `kill 10` 匹配，但发布脚本实际运行 `sh -c 'sleep 5' & ./busybox kill $!` 并按整行输出，需把“信号发送成功”与“判分标签格式不匹配”分开判读。
- **IOzone 计分与提前停止**：原判分取多进程测试中的 `Max`（最快子进程速率），且自动模式各子项不进入同一计分公式。受提前停止（early stop）影响，评估真实整组吞吐须看每个子进程实际完成字节与共同计时区间。此外，发布程序对 `-i 11 -i 12` 报不支持并回退为普通初写与重写（仍可能进入判分），带 `-e` 诊断时应区分普通读取的 `fsync` 与标准 I/O 库的 `fflush` 是否落在方法计时内（详见 [VFS 与 ext4 文件系统](../modules/vfs-ext4.md)）。
- **决赛公开盘。** CAgent 的成绩包含时间奖励。BuildStorm 对 LoongArch 核数的提示仍按四核判断，而决赛发布说明要求八核。判读该提示时，应核对实际启动配置。
