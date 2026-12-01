# OSComp 官方测例、发布盘与判分问题

初赛盘 `pre-20250615` 随盘分发了 Linux 测试项目（Linux Test Project，LTP）20240524 的程序。上游 LTP 用场景清单指定命令、参数和辅助程序，初赛则有自己的执行脚本和判分器。同一个程序在这两种环境中可能执行不同的工作。下文按问题发生的位置说明原因。BoarOS 的启动配置和工具安装方式见[评测环境适配](../modules/oscomp-compat.md)。

## 初赛怎样调用程序、怎样计算分数

初赛的 `ltp_testcode.sh` 逐个执行 `ltp/testcases/bin` 下的普通文件，不传参数。脚本在每个程序结束时都打印 `FAIL LTP CASE <程序名> : <退出码>`，成功退出时也打印这个标记。判分器遇到标记就结束本项统计，只从程序的 `Summary:` 段提取 `passed` 的数值。旧式程序即使逐条输出 `TPASS`（断言通过）并以 0 退出，只要没有该摘要，仍然得零分。[初赛执行脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/ltp/ltp_testcode.sh) · [初赛判分器](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-glibc.py)

**`proc01` 同时受调用方式和判分格式影响。** 上游文件系统场景指定 `proc01 -m 128`。程序递归读取 `/proc` 中可读的文件，默认每次读 1 KiB。`-m 128` 表示**每个文件**的累计读取量超过 128 MiB 后，转读下一个文件。初赛省略了这个选项，程序会一直读到文件末尾。例如 `pagemap` 为每个虚拟页保留 8 字节记录，虚拟地址空间中的空洞也占位置。程序分别读取进程和主线程的 `pagemap`，会把同一地址空间读两遍。即使完成整轮遍历，程序也只输出旧式断言，判分器仍取不到摘要。[上游场景清单](https://github.com/linux-test-project/ltp/blob/20240524/runtest/fs) · [遍历、停止条件与输出格式](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/fs/proc/proc01.c)

**有些文件只能由控制程序调用。** 例如 `doio` 从标准输入读取 `iogen` 生成的操作指令，`fs_racer_*` 等辅助程序由父进程组织并发并负责终止。按文件名逐个启动会丢失这些前提。`hackbench` 则可以独立运行，但输出的是基准测试耗时，同样没有判分器所需的摘要。

- **`sched_datafile` 是调度压力测试读入的数据。** 上游的 `runtest/sched` 指定执行 `sched_stress.sh`。构建时生成的 `sched_datafile` 由 1,200,010 个字符 `A` 组成。脚本把它的路径写入环境变量 `KERNEL`，再启动 `sched_driver`。初赛脚本把同目录下的普通文件都当作命令，导致 Shell 尝试执行这份数据，报告文件名过长或可执行格式错误。兼容分支只跳过对该文件的独立调用，调度测试仍可读取它。[上游调度场景](https://github.com/linux-test-project/ltp/blob/20240524/runtest/sched) · [数据文件生成规则](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/sched/sched_stress/Makefile) · [调用脚本](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/sched/sched_stress/sched_stress.sh)
- **`tst_cgctl` 是控制组（control group）测例调用的辅助工具。** 上游脚本执行 `tst_cgctl require "$ctrl" $$`，传入要使用的控制器名称及当前测试进程编号，并保存工具输出的配置。清理时，脚本再把这份配置传给 `tst_cgctl cleanup`。初赛单独、无参数执行工具，参数检查便打印用法并返回 1，程序尚未访问任何控制器。这条报错来自初赛的调用方式。[上游调用者](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/controllers/cgroup_lib.sh) · [参数检查](https://github.com/linux-test-project/ltp/blob/20240524/testcases/lib/tst_cgctl.c)

**压力测例的耗时与计分单位不同。** `fs_fill` 会反复写入、同步，直到填满测试分区。`shm_test` 的默认压力场景没有内部运行上限，也不输出摘要。`keyctl02` 反复并发读取和撤销密钥，最后对整个场景报告结果，增加循环次数不会增加可计分的断言。类似的有 `dio_append`、`dio_sparse`、`inotify09`、`mmap1`、`mmap3` 和 `starvation`。兼容分支因整轮时间预算跳过的程序及逐项理由见[初赛跳过表](../../tests/oscomp/ltp-skips.tsv)。线上整轮预算为 7,200 秒，本地初赛框架的虚拟机时限为 3,600 秒。兼容分支对单个程序另设 120 秒的默认监督时限。监督程序终止、测例自行报告 `TCONF`（配置不适用）和无摘要得零分各有不同原因。

### 零分时，怎样判断程序执行到了哪一步

**配置跳过（`TCONF`）表示测例检查了一项运行前提，并决定不执行相应变体。** 同一种结果可以来自三处，归因取决于紧跟在 `TCONF` 后的诊断。

| 官方程序检查的前提 | 谁提供这项条件 | 日志能说明什么 |
|---|---|---|
| 网络压力脚本在启动收发程序前加载 `check_envval`。这个公共脚本先查 `cut`、`locale`、`rsh` 三条命令，再用 `locale` 枚举需要清除的语言环境变量。 | 发布盘的用户态工具与双端测试环境 | `command locale not found` 表示程序在准备环境时就退出。许多网络脚本复用同一段代码，因此同一个缺失命令可以让整批脚本跳过。补入命令后还需满足远端执行和网络接口等条件。[公共脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/network/stress/ns-tools/check_envval) |
| 旧式身份变体检查用户编号（User ID，UID）或组编号（Group ID，GID）的 16 位系统调用。 | 目标架构的系统调用表 | RISC-V 64 位和 LoongArch 64 位的原生身份接口使用 32 位编号。测例打印 `16-bit version … is not supported` 时，是在寻找旧入口的阶段报告 `TCONF`。 |

旧入口涉及文件所有者修改（`chown`、`fchown`、`lchown`）、身份查询（`getuid`、`geteuid`、`getgid`、`getegid`、`getgroups`、`getresuid`、`getresgid`）和身份修改（`setuid`、`setgid`、`setgroups`、`setreuid`、`setregid`、`setresuid`、`setresgid`、`setfsuid`、`setfsgid`）。`_16` 是构建变体的文件名后缀。具体还要看测例实际调用哪个函数。例如 `getegid01_16` 直接调用 C 库的 `getegid()`，并与 `/proc/self/status` 中的有效组编号比较，因此它在这两种架构上仍可运行。[旧接口选择](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/utils/compat_tst_16.h) · [`getegid01` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/getegid/getegid01.c)

初赛按完整文件名跳过确实要求旧入口的变体。原生版本及调用原生接口的 `_16` 变体仍由初赛脚本执行。[初赛跳过表](../../tests/oscomp/ltp-skips.tsv)

**断言失败（`TFAIL`）要看程序在比较什么。** 有的断言比较系统调用的返回值，有的只检查启动参数。例如 `getrusage03_child` 是由父程序传参启动的辅助程序。初赛把它当独立程序无参启动时，它首先检查参数数量，然后报告 `argc is 1, expected more than two`。这条失败属于初赛调用方式，尚未检查进程资源用量。[父程序的启动调用](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/getrusage/getrusage03.c) · [辅助程序的参数检查](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/getrusage/getrusage03_child.c)

**`mmapstress06`、`mmapstress07` 和 `mmapstress09` 需要上游场景清单提供的参数。** `mmapstress06 20` 指定等待 20 秒。`mmapstress07` 接收清单用 `mktemp` 创建的文件路径。`mmapstress09 -p 20 -t 0.2` 指定 20 个映射子进程和 0.2 分钟的运行时间。初赛无参执行这三个程序时，它们在参数检查阶段打印用法并退出，尚未进入各自的映射压力场景。[上游内存测试清单](https://github.com/linux-test-project/ltp/blob/20240524/runtest/mm)

**测试中断（`TBROK`）表示程序无法正常继续。** 例如 `acct02` 的 `Cannot parse kernel .config` 出现在选择记账记录格式时。测试环境没有提供可读取的配置，程序还没有比较实际记账数据。`creat07_child` 单独启动时报的是另一项前提缺失：父程序没有通过 `LTP_IPC_PATH` 告诉它到哪里连接测试框架的进程间通信区。中断也可能发生在执行或清理阶段。同一程序既有 `TFAIL` 又有 `TBROK` 时，应分别看哪条断言失败、哪个步骤中断。

**没有摘要，只说明判分器取不到通过数。** `mincore01` 会逐条报告旧式 `TPASS`，其中 `failed as expected` 表示内核正确拒绝了非法输入。[mincore01 的断言](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/mincore/mincore01.c)

| 程序 | 上游规定的行为 | 初赛为什么不计分 |
|---|---|---|
| `openfile` | 多个线程打开同一个文件。主线程等到所有工作线程都到达等待点，唤醒它们，再打印 `TPASS: Threads are done reading`。 | 程序用旧式 `tst_resm()` 报告这条断言，清理后直接调用 `_exit(0)`，没有输出 `Summary:`。初赛判分器只读取摘要中的 `passed`，因此正常退出也得 0 分。正式流程按文件名 `openfile` 跳过该项。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/fs/openfile/openfile.c) |
| `ebizzy` | 可以无参数独立运行。多个线程反复选取内存中的数据块，分配缓冲区、复制记录、查找键并释放缓冲区，用以模拟应用服务器的内存负载。默认测量约十秒。 | 正常输出是每秒处理的记录数（`records/s`）、实际经过时间、用户态和内核态处理器时间。初赛 LTP 判分器只读 `Summary:` 中的 `passed`，没有将这项基准的吞吐换算为分数。兼容分支在正式枚举时跳过它。[上游用法](https://github.com/linux-test-project/ltp/blob/20240524/utils/benchmark/ebizzy-0.3/README) |
| `mknod07` | 无参数运行有效。程序检查创建特殊文件时目录不可写、创建设备节点的权限不足、文件系统只读和符号链接层数过多等错误。 | 每条符合预期的结果由旧式 `tst_resm(TPASS, …)` 单独报告，程序没有输出计分摘要。初赛兼容流程按时间预算跳过该项。[原始断言](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/mknod/mknod07.c) |
| `recvfrom01` | 建立本机传输控制协议（Transmission Control Protocol，TCP）连接，检查非法文件描述符、缓冲区、地址长度和接收标志等情况。 | 程序用旧式 `tst_resm()` 逐条报告结果，再调用 `tst_exit()`。发布程序没有输出 `Summary:`，因此断言通过也不计分。初赛兼容流程按文件名跳过该项。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/recvfrom/recvfrom01.c) |

## 发布盘缺少账户、命令或运行库

### 权限测例为什么需要两份账户文件

**两种架构的初赛原盘都缺少用户表 `/etc/passwd` 和组表 `/etc/group`。** 内核用数字身份检查权限，测例却要先通过 C 库把账户名转换为编号。`umount03`、`linkat02`、`access01`、`mkdir02`、`readlink01`、`pidfd_send_signal02`、`pidfd_getfd02`、`mlock02`、`mlock202`、`shmctl02`、`mount03` 和 `mq_open01`、`mq_unlink01` 等都需要低权限用户 `nobody`。查不到该用户时，程序可以在降权之前就报告 `TBROK`（测试准备失败）。例如 `umount03` 此时还没有发起那次预期会被内核拒绝的卸载请求。[初赛根盘的账户配置](../../tests/oscomp/init.sh)

- **`root` 用户也需要自己的记录。** `getegid02` 通过 `getpwuid()` 查当前有效用户编号对应的账户，再比较账户的主组和进程的有效组。`setgid02` 和 `setresgid01` 用 `getpwnam("root")` 取得要测试的身份。三者的 `_16` 构建变体也有相同的准备步骤。`/etc/group` 中的 `root` 组无法满足这些用户查询。启动脚本在可写根盘的 `/etc/passwd` 补齐缺少的 `root` 和 `nobody`；其中 `setgid02_16` 和 `setresgid01_16` 查到用户后还需要旧系统调用，`getegid02_16` 则使用原生查询接口。[`getegid02` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/getegid/getegid02.c) · [`setgid02` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/setgid/setgid02.c) · [`setresgid01` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/setresgid/setresgid01.c)

- **`setfsgid03` 和 `setfsgid03_16` 要依次查两张表。** 第一步用 `getpwnam("nobody")` 取得用户编号，再调用 `setuid()` 降权。第二步从组编号 1 开始调用 `getgrgid()`，找到一个有记录的组后才尝试改变文件访问检查所用的组身份。缺用户表时，第一步就退出。只补用户后，第二步仍会对不存在的组表逐号重试，因为测例没有为搜索设上限。初赛兼容启动脚本在可写根盘补入 `nobody`，并在组表缺失时创建包含 `daemon`（组 1）的组表，两个查询因而都能完成。普通变体随后检查 `setfsgid(1)` 的返回值。这个接口按约定返回原组编号，测例没有再次查询改变后的身份。`_16` 变体还要求旧式 16 位组编号入口，RISC-V 64 位和 LoongArch 64 位原生接口都没有该编号，这一处 `TCONF` 属于架构差异。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/setfsgid/setfsgid03.c) · [返回值约定](https://man7.org/linux/man-pages/man2/setfsgid.2.html)
- **`linkat02` 查的是用户表。** 程序要取得 `nobody` 的编号，切换有效用户，再检查缺少目录访问权限时创建硬链接是否返回 `EACCES`（权限不足）。补入用户即可满足这一步。另一些断言要只读重挂载或创建硬链接直至达到文件系统上限。即使全部执行完，初赛判分器也无法从它的旧式输出取得分数。这是独立于缺账户的第二个问题。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/linkat/linkat02.c)

### `df01.sh` 需要发布盘 BusyBox 没有提供的命令选项

这是**脚本与盘内工具不匹配**。脚本先挂载测试分区，再用 `stat -f … --printf=%b` 等命令读取块数和块大小，以便独立核对 `df` 的输出。初赛盘通过 BusyBox 提供这两条命令。其 `stat` 不识别 GNU Coreutils 的 `--printf`，命令替换就得不到数值。RISC-V 盘的脚本随即在算术表达式处退出，来不及卸载，后续程序再格式化同一分区便会遇到“设备仍已挂载”。即使提供所需的 `stat`，盘内 `df` 也缺少脚本使用的 `-t`、`-v`、`-H`、`--version` 和 `-x` 选项。

LoongArch 盘还有一处独立的 Shell 兼容问题。LTP 的计时函数通过变量名读取调用者的局部变量 `sec`，盘内 BusyBox 的 hush 解释器无法按脚本预期取到该值，因此在开始检查 `df` 前就无法设定超时。执行原脚本需要兼容的解释器，以及支持上述选项的 `stat` 和 `df`。[原版脚本](https://github.com/linux-test-project/ltp/blob/20240524/testcases/commands/df/df01.sh) · [兼容分支为该脚本选择的工具](../../tests/oscomp/ltp-case.sh)

### 其他发布盘依赖

| 问题归属 | 受影响的测例与原因 |
|---|---|
| 发布程序的编译配置 | `acl1` 在构建时未启用 `libacl` 支持，发布文件启动后只打印 `The acl library was missing upon compilation.`。即使重编出实际检查访问控制列表的程序，还需要传入目标文件、目录和用户。两种架构、两种 C 库的 `io_setup01` 均编入了缺少 `libaio` 的配置跳过分支，运行它们不会调用 `io_setup()`。[acl1 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/nfsv4/acl/acl1.c) · [io_setup01 的编译条件](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/io_setup/io_setup01.c) |
| 发布盘缺少线程栈展开运行库 | glibc 的 `float_bessel`、`float_exp_log`、`float_iperb`、`float_power`、`float_trigo` 和 `openfile` 均涉及线程退出。glibc 在这条路径上按需装入 `libgcc_s.so.1`，以展开调用栈并执行线程清理。初赛盘缺少该库，所以程序可以正常启动，甚至已打印通过断言，之后仍会中止。工具盘为两种架构分别提供官方编译容器中的 glibc 版运行库。浮点测例的公共主程序在生成参考数据的子进程退出时也会打印旧式 `TPASS`。主进程此后才启动计算线程并等待它们结束，单凭第一条通过行不能判定整个测例完成。原程序没有计分摘要。[浮点测例的公共主程序](https://github.com/linux-test-project/ltp/blob/20240524/testcases/misc/math/float/main.c) · [openfile 的线程退出路径](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/fs/openfile/openfile.c) |
| 动态加载器路径与脚本解释器 | 部分 LoongArch 程序要求从 `/lib64/ld-linux-loongarch-lp64d.so.1` 或 `/lib64/ld-musl-loongarch-lp64d.so.1` 装入解释器。即使盘上的库文件存在，程序头指定的路径也必须可访问。另有 `libc-test` 的 `run-static.sh` 和 `run-dynamic.sh` 缺少指定解释器的首行，盘内 LoongArch BusyBox 直接执行会失败，在参考 Linux 上也如此。 |
| 发布盘缺少 `ldd` 和通用 `mkfs` 命令 | `ldd01.sh` 用 `ldd` 和 `ldd -v` 检查上游随测例提供的程序依赖哪些共享库。`ldd: not found` 表示命令没有启动，后面的依赖匹配失败来自空输出。`mkfs01.sh` 调用通用 `mkfs`，按测试项选择文件系统类型、格式化选项和大小，再检查结果。`mkfs: not found` 表示这次格式化没有开始。提供 `mkfs.ext4` 等某种文件系统专用的工具，仍不能满足脚本对 `mkfs` 命令名的查找。[`ldd01.sh`](https://github.com/linux-test-project/ltp/blob/20240524/testcases/commands/ldd/ldd01.sh) · [`mkfs01.sh`](https://github.com/linux-test-project/ltp/blob/20240524/testcases/commands/mkfs/mkfs01.sh) |
| 文件系统工具 | `fanotify22` 会调用 `debugfs` 直接操作独立 ext4 测试分区的元数据，初赛原盘缺少这个用户态工具。部分磁盘配额测例也要执行外部命令 `quotacheck`。工具找不到时，相应准备步骤无法完成。 |
| Linux 内核配置文件 | LTP 的配置读取器优先检查环境变量 `KCONFIG_PATH` 指定的文件，再尝试 `/proc/config.gz` 和 `/boot/config-<内核版本>` 等常见路径。找不到配置路径时，测例会在准备阶段报告 `Cannot parse kernel .config`。`eventfd01/02` 用 `CONFIG_EVENTFD` 决定是否开始测试，`acct02` 用 `CONFIG_BSD_PROCESS_ACCT` 和 `CONFIG_BSD_PROCESS_ACCT_V3` 选择进程记账记录布局，`keyctl02` 用 `CONFIG_PREEMPT_RT` 和 `CONFIG_PREEMPT_RT_FULL` 决定是否延长实时抢占内核的线程退出等待时间。配置数据应与被测内核的实际行为一致。[LTP 配置读取器](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_kconfig.c) |

## 测例自身的诊断与断言问题

### `cve-2016-7117` 可能把计时失败误报成接收失败

这个测例检查一个线程接收消息、另一个线程关闭同一套接字时，内核能否保证正在使用的对象仍然有效。**测例自身的问题是没有及时保存接收失败的错误码。**如果文件描述符先被关闭，接收函数 `recvmmsg()` 可以返回 −1，并将本线程的 `errno`（C 库错误码）设为 `EBADF`，即文件描述符无效。测例明确允许这个结果。

问题出在读取错误码的顺序。测例保存了 `recvmmsg()` 的返回值，却先调用计时辅助函数记录结束时间，然后才读取 `errno`。辅助函数会调用 `clock_gettime(CLOCK_MONOTONIC_RAW)` 读取原始单调时钟。如果运行内核不支持该时钟，C 库就会把同一线程的 `errno` 改为 `EINVAL`（参数无效）。此时打印的 `recvmmsg failed unexpectedly` 会把接收函数的名字与时钟查询的错误拼在一起。要知道接收本身为什么失败，必须在调用计时函数前保存它的错误码。初赛跳过表将此项列入的依据是压力场景耗时长、可计分断言少。[初赛跳过表](../../tests/oscomp/ltp-skips.tsv) · [LTP 的计时辅助函数](https://github.com/linux-test-project/ltp/blob/20240524/include/tst_fuzzy_sync.h)

### 返回值、数据内容与断言标签

| 测例 | 问题归属与对结果的影响 |
|---|---|
| `basic/brk` | 发布程序对地址值的处理存在 32 位截断。堆末端地址超出有符号 32 位范围时，截断再符号扩展会改变下一次传给 `brk` 的地址。判读打印值和连续两次调用的地址时要考虑这个前提。 |
| `mremap05` | 测例在检查搬移后的内存内容时，数值错误的分支也调用 `tst_resm(TPASS, …)`，同时打印 `value failed`。该分支的通过标志与实际比较结果相反。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/mremap/mremap05.c) |
| `libc-test` 的 `clock_gettime` | 程序在检查返回值为 0 的同时还要求 `errno == 0`。成功的时钟查询没有清除先前错误码的义务。运行库在进入 `main()` 前留下的错误码就足以让断言失败。[发布源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/libc-test/src/functional/clock_gettime.c) |
| `epoll_ctl04` | LTP 20240524 对嵌套超过上限只接受 `EINVAL`。部分 Linux 版本优先检测到嵌套过深，返回 `ELOOP`。这是测例预期与内核版本之间的差异，上游已将两种错误都列为有效结果。[上游修订](https://github.com/linux-test-project/ltp/commit/e84f0689cf7a8a77478a0e70aa62560f66c3bceb) |
| `fsmount02` | LTP 20240524 把 `fsmount()` 第二个参数 `flags` 的 `0x02` 当成非法值，期待 `EINVAL`。较新的 Linux 在这个参数中把 `0x02` 定义为 `FSMOUNT_NAMESPACE`，有权限的调用者可用它在新的挂载命名空间中创建挂载并取得该命名空间的文件描述符。BoarOS 采用这个语义。该断言的预期取决于测试所对应的接口版本。[原断言](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/fsmount/fsmount02.c) · [Linux 标志定义](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/include/uapi/linux/mount.h#L113) |

## 发布程序与环境能覆盖哪些变体

### `statx11` 的设备路径与编译期头文件

`statx11` 要比较两套接口给出的直接输入输出对齐要求。它先从系统文件系统（sysfs）读取块设备的队列属性，再用 `statx()` 查询设备的内存地址对齐和文件偏移对齐要求。文件偏移对齐与 `logical_block_size` 比较。内存地址对齐减一后与 `dma_alignment`（设备的直接内存访问对齐掩码）比较。[发布测例源码](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/syscalls/statx/statx11.c)

**缺少整盘属性属于运行环境问题，设备名耗尽后还继续查找属于测例缺陷。** 运行环境必须挂载 sysfs 并提供整盘队列属性。测例拿到分区名 `vdb3` 后，先尝试 `/sys/block/vdb3/queue/logical_block_size`，读不到便删去设备名的最后一个字符，继续查整盘 `vdb`。如果整盘路径也不可用，程序没有在名字变空时停止，仍会继续向前写。这解释了为什么一个缺失的设备属性能让程序在准备阶段失去正常退出路径。

**三个发布程序在构建时没有编入对齐断言。** 源码用 `HAVE_STRUCT_STATX_STX_DIO_MEM_ALIGN` 判断头文件是否定义了所需字段。下表的声明来源取自发布文件的调试信息。缺字段的程序会打印带有“glibc”字样的固定提示，即使用 musl 构建也会出现这行文字。

| 初赛发布程序 | 编译时使用的结构声明 | 可执行的对齐断言 |
|---|---|---|
| RISC-V glibc | 工具链的 `<linux/stat.h>`，相应位置仍是保留字段 `__spare2` | 配置跳过 |
| RISC-V musl | LTP 的 `include/lapi/stat.h`，相应位置仍是 `__spare2[14]` | 配置跳过 |
| LoongArch musl | 工具链的 `<sys/stat.h>`，相应位置仍是 `__pad1[14]` | 配置跳过 |
| LoongArch glibc | 声明了 `stx_dio_mem_align` 和 `stx_dio_offset_align` 两个字段 | 可检查两种对齐要求 |

### `select03` 为什么会跳过部分系统调用入口

**跳过哪些入口，由目标架构的应用二进制接口（Application Binary Interface，ABI）决定。** 测例用无效文件描述符、负的描述符数量等参数检查等待接口，并分别通过 C 库和原始系统调用发起请求。RISC-V 64 位和 LoongArch 64 位均可测试 C 库的 `select()` 和原生的 `pselect6`。以下三个原始入口在这两种架构上没有单独编号。

| 入口 | 适用条件 |
|---|---|
| `__NR_select` | 是否提供取决于架构。例如 x86-64 的原生编号为 23。 |
| `__NR__newselect` | 部分架构用它分别传递五个参数。i386 有此入口，64 位 MIPS 的 n64 ABI 也有。 |
| `__NR_pselect6_time64` | 用于在原先使用 32 位秒字段的 ABI 上传递 64 位时间。两种参赛架构的原生 `pselect6` 已使用 64 位秒字段。 |

例如同为 64 位系统，x86-64 可以直接测原生 `select`，RISC-V 和 LoongArch 则通过 C 库和 `pselect6` 验证等待语义。日志中的 `syscall(-1)` 来自 LTP 对无编号入口使用的占位值。[测例选择入口的源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/select/select_var.h) · [x86-64 系统调用表](https://github.com/torvalds/linux/blob/v6.7/arch/x86/entry/syscalls/syscall_64.tbl) · [MIPS 系统调用表](https://github.com/torvalds/linux/blob/v6.7/arch/mips/kernel/syscalls/syscall_n64.tbl)

两种架构的原生接口也没有 `socketcall`、`epoll_create`、`getdents`、旧 `readdir`、`sigpending`、`sgetmask/ssetmask`、`stime`、`futimesat`、`_sysctl`、旧 `sysfs()` 和 `ustat`。它们使用独立套接字调用、`epoll_create1`、`getdents64`、`rt_sigpending`、`utimensat` 及对应的文件系统查询接口。类似地，旧 `getrlimit` 和 `setrlimit` 只在这两个架构中的 RISC-V 原生表保留，LoongArch 使用 `prlimit64`。应分别核对发布文件的编号和目标架构的表。例如盘内 RISC-V 程序把 `futex_waitv` 编译为 `-1`，但两种架构都已分配 449 号。[Linux 通用系统调用表](https://github.com/torvalds/linux/blob/master/scripts/syscall.tbl)

### C 库、页大小和架构入口的其他差异

| 归属 | 原程序的行为与判读依据 |
|---|---|
| LoongArch 发布盘的 musl | `sched_getparam`、`sched_setparam`、`sched_getscheduler`、`sched_setscheduler` 四个库函数直接报告 `ENOSYS`（接口未实现），没有进入对应系统调用。[发布运行库适配说明](../modules/oscomp-compat.md) |
| `readlink03`、`readlinkat02` 的 LoongArch musl 发布程序 | 测例传入长度 `0`，期待 `EINVAL`（无效参数）。盘内的 `readlink()` 和 `readlinkat()` 库函数都改用一个字节的临时缓冲区发起 `readlinkat` 系统调用，读取成功后向测例返回 `0`。`readlinkat02` 日志中的 `NULL` 是固定文案，实际传给库函数的是栈上的缓冲区。原始 `readlinkat` 系统调用可直接检查内核对零长度的处理。[`readlink03` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/readlink/readlink03.c) · [`readlinkat02` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/readlinkat/readlinkat02.c) |
| 两架构发布盘的 musl | `sigwaitinfo01` 和 `sigtimedwait01` 要求信号打断等待后报告 `EINTR`（调用被中断）。发布库收到这个结果后重新等待空信号集，直到测例内部超时。同一发布程序及库在参考 Linux 上亦如此。 |
| 两架构发布盘的 musl `sbrk()` | `sbrk()` 的非零增量用于移动进程数据段的末端。盘内两份库都对非零增量直接返回 `ENOMEM`（内存不足），只有零增量查询会调用内核 `brk`。`sbrk01` 因此无法检验期望的增减行为。`shmt09` 和 `mmapstress02/03/05` 则在调整数据段、准备后续共享内存或映射操作时失败。这些返回值来自盘内 C 库。[`sbrk01` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/sbrk/sbrk01.c) · [`shmt09` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/mem/shmt/shmt09.c) |
| RISC-V 发布盘的 musl `epoll_create()` | `epoll_create02` 分别调用旧系统调用和 C 库包装，检查 `size` 为 `0` 或 `-1` 时是否返回 `EINVAL`。两种参赛架构都没有旧系统调用入口。RISC-V 盘内库直接丢弃 `size` 并调用 `epoll_create1(0)`，其中 `0` 是新接口的标志参数，属于合法值。LoongArch 盘内包装先检查 `size`，再调用新入口。因此 RISC-V musl 的失败落在库函数变体。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/epoll_create/epoll_create02.c) |
| RISC-V 发布盘的 musl | `sendmsg01` 的无效控制消息指针在 C 库复制控制信息时就触发段错误。`mount07` 在禁止跟随符号链接的挂载上调用库函数 `realpath()`，得到 `ELOOP`。同一程序和库在参考 Linux 上也有这两种表现。 |
| 页大小与映射权限 | LoongArch musl 版 `mremap06` 按 4 KiB 步长计算搬移地址，放在 16 KiB 页的参考 Linux 上也无法满足页对齐要求。`mmap04` 把只请求写入权限的映射预期为 `-w-`。RISC-V Linux 在 `/proc/self/maps` 还会显示读权限，因而与该断言有差异。 |
| 编译期调用编号与架构入口 | 初赛 RISC-V 版 `futex_waitv01/02/03` 把调用编号编成了无效值 −1。LoongArch 版 `getrlimit03` 则要求本架构没有提供的旧式限额查询入口。前者属于发布程序的构建，后者属于架构差异。 |

### 文件系统、设备和挂载布局的前提

- **`fanotify13` 按挂载层次分变体。** 基础变体在普通挂载上打开和关闭文件。叠加文件系统（OverlayFS）变体还要在上层、下层或叠加视图设置监视，并核对事件所属的文件系统和文件句柄。叠加视图允许 ext2、ext3、ext4、VFAT 和 tmpfs 作为下层。需要可写上层的变体须使用 ext3 或 ext4。变体若把 ext2、VFAT 或 tmpfs 同时用作可写上层，仍受上层文件系统范围限制。其他遍历文件系统的通知测例也分别依赖格式化、挂载及句柄支持。[fanotify13 的变体定义](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/fanotify/fanotify13.c)
- **`open_by_handle_at02` 的 `stale-dfd` 假定标准输入与测试文件来自不同文件系统。** 它用标准输入（描述符 0）选择挂载实例，却用临时目录中的文件生成句柄。两者来自不同实例时，期望的结果是 `ESTALE`（文件句柄失效）。若标准输入是根盘上的 `/dev/console`，临时目录又在同一实例，这个前提就不成立。归属是测例对启动环境挂载布局的假设。[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/syscalls/open_by_handle_at/open_by_handle_at02.c)
- **准备工作也可能先触发配置跳过。** `accept03`、`readahead01`、`splice07` 用公共函数构造不同种类的描述符。如果用于构造描述符的接口不可用，该变体无法进入待测调用。`readahead02` 依赖进程输入输出统计、清理缓存和设置块设备预读的权限。`msync04` 要读取 `/proc/self/pagemap` 和 `/proc/kpageflags` 判断共享映射是否仍脏。`clock_getres01` 和 `timer_*` 的闹钟分支还取决于系统有无可用的实时时钟设备（Real-Time Clock，RTC）。[描述符构造函数](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_fd.c)

**填盘与同步测例有不同的完成条件。** `fallocate04` 根据文件系统支持情况验证预分配、打洞、范围清零和区间折叠。`fallocate05` 先填满分区，再向已预分配的范围写入，随后打洞并尝试复用释放的空间。填盘耗时取决于测试分区大小。`msync03` 则使用旧式输出，判分器无法为它的锁页断言计分。

## 其他官方测试的调用与判分

- **BusyBox 的 `kill 10`。** 判分器按固定标签 `kill 10` 查找结果。发布脚本实际启动后台进程，再用 `kill $!` 向该进程的实际编号发送信号。若输出中的命令标签不匹配，即使命令成功也不会取得对应分数。
- **IOzone 的多进程吞吐。** 初赛脚本先跑自动模式，再分别运行四进程的多种读写方法。判分器从选定方法的 `Max throughput per process` 取最快子进程的速率。程序允许有进程先完成时提前结束其他进程的计速，因此该数值不能代表所有进程完成的总字节数除以整组耗时。发布程序还可能对向量读写选项 `-i 11 -i 12` 报不支持并回退为普通初写和重写，判读时应以实际输出的方法名为准。[初赛 IOzone 命令](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/iozone/iozone_testcode.sh) · [判分器](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py)
- **iperf 的反向传输。** 初赛脚本只启动一次回环服务端，接连运行六个客户端。`REVERSE_TCP` 紧跟在 `REVERSE_UDP` 之后，两者复用服务端和监听端口。单独启动一个新服务端测试最后一项，会改变连接建立时的前置条件。[初赛 iperf 脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/iperf/iperf_testcode.sh)
- **决赛 BuildStorm 的核数提示。** 仓库固定的 `final-2026` 发布说明要求以八核运行正式编译。同版本判分器却把 LoongArch 的预期核数设为 12，RISC-V 设为 8。LoongArch 如实报告八核时会收到核数警告。该判断只追加警告文字，编译时间分仍由编译结果和耗时计算。工具链检查和小项目编译各自判分，大项目编译失败时仍可能保留这两项的分数。决赛另一项 CAgent 的分数由功能结果和时间奖励组成。[决赛发布说明](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/README.md) · [BuildStorm 判分器](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/judge/judge_buildstorm-glibc.py)
