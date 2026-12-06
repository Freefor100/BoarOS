# OSComp 官方测例问题与兼容说明

本文档面向开发者与评测评审人员，按**问题成因**系统梳理中国大学生操作系统竞赛内核赛道（OS Kernel Competition，OSComp）官方测试盘与评测脚本中的已知问题、对应 Linux 系统调用语义、完整函数调用与宏定义背景，以及 BoarOS 兼容层在运行时补环境或跳过测例的具体策略。

兼容机制（第二硬盘布局、环境初始化、`case` 监督器与正式评测脚本）的架构说明见 [OSComp 兼容层说明](../modules/oscomp-compat.md)。

- **按评测组快速导航**：[`basic`](#21-basic-的-test_brk-截断问题) · [`BusyBox`](#22-busybox-的-kill-标签差异) · [`libc-test`](#42-架构原生-abi-与-libc-test-入口脚本) · [`IOzone`](#14-iozone-计速窗口与调度配置) · [`iperf`](#13-iperf-官方六项测试命令与流量路径) · [`lmbench`](#15-lmbench-测量内容与采样设置) · [`LTP` 测例问题](#23-ltp-测例断言与版本差异) · [`LTP` 跳过表（159 项）](#6-ltp-跳过表与分类统计) · [`final-2026`](#7-final-2026-阶段测例与判分细节说明)

---

## 1. 评测运行环境与判分机制背景

### 1.1 运行环境约束

1. **宿主机启动参数与时限范围**：依据 [run_qemu.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/run_qemu.py) 与仓库固定的本地初赛评测配置 [config.json](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/config.json)（由 [pre.py](../../tests/oscomp/pre.py) 第 335 行校验），本地初赛框架在 RISC-V 64（RV64）与 LoongArch 64（LA64）上固定使用单核 1 GiB 内存（`-smp 1 -m 1G`）、本地框架预算 `3600` 秒（注：该 `3600` 秒适用于仓库固定的本地初赛评测配置；线上评测平台实际总时限可能更长，例如 `7200` 秒）、启用 `virtio-net` 网络设备，且 **QEMU 命令行未挂载虚拟随机数设备（`virtio-rng`）**。
2. **伪随机熵池初始化顺序**：由于 QEMU 未挂载随机数设备，内核启动后熵池初始可用比特数为 `0`。启动程序 [seed.c](../../tests/oscomp/seed.c)（第 112–139 行）按以下顺序完成初始化：先从 `/dev/vdb` 偏移 `4096` 读取 64 字节宿主机种子，用全零覆写该 4096 字节槽位并调用 `fsync(raw)` 将擦除落盘，**确认擦盘成功后**才打开 `/dev/random` 注入 256 位熵并做非阻塞读校验：
   ```c
   pwrite(raw, zero_slot, 4096, 4096);
   fsync(raw);                                  /* 擦盘与落盘由启动程序 seed.c 负责 */
   struct { int bits; int size; unsigned char data[64]; } entropy = { 256, 64, { ... } };
   int random_fd = open("/dev/random", O_RDWR | O_CLOEXEC);
   ioctl(random_fd, RNDADDENTROPY, &entropy);   /* RNDADDENTROPY = 0x40085203UL：向熵池注入并计入 256 位熵 */
   int bits = 0;
   ioctl(random_fd, RNDGETENTCNT, &bits);       /* RNDGETENTCNT  = 0x80045200UL：读取当前熵池可用熵比特数 */
   ssize_t n = getrandom(&ready_byte, 1, GRND_NONBLOCK);
   ```
   - `getrandom(buf, buflen, flags)` 中的 `GRND_NONBLOCK`（`0x1`）在熵池不足 256 位时返回 `-1` 并置 `errno = EAGAIN(11)`。完成上述 256 位注入后，后续进程（如静态 glibc 启动代码）调用 `getrandom(..., GRND_NONBLOCK)` 直接返回随机字节，不再留下 `errno = EAGAIN`。

### 1.2 官方判分逻辑与 BoarOS 兼容文件分工

官方判分脚本位于上游 [autotest kernel/judge](https://github.com/oscomp/autotest-for-oskernel/tree/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge)，各测试组（共 11 组）与 `final-2026` 的判分差异是理解本文档所有处理措施的前提：

| 测试组 | 官方串口识别方式 | 实际计分规则（依据上游判分脚本） | BoarOS 兼容处理入口 |
| :--- | :--- | :--- | :--- |
| `basic` | 解析自定义输出行与正则 | 每个子测例按固定输出格式/断言分项给分（如 `brk` 共 3 分） | 按原脚本运行；内核 `brk(214)` 返回 64 位堆顶地址 |
| `busybox` | 正则匹配 `testcase <cmd> (success\|fail)` | 匹配到的实际命令各计 1/0 分，同时把脚本未输出到的旧内置清单项另列为 0 分 | 按盘内 `busybox_testcode.sh` 原样运行 |
| `libc-test` | 匹配 `Pass!` 与失败日志 | 逐项校验输出；盘内入口脚本缺 `#!` 时直接执行会返 `ENOEXEC` | [libctest-hook.sh](../../tests/oscomp/libctest-hook.sh) |
| `iozone` | 匹配各读写项表头下的数据行 | 仅解析 `Max throughput per process`（单进程最大吞吐） | [init.sh](../../tests/oscomp/init.sh) 调 `sched_rr_timeslice_ms=50` 并 `chrt -r 1` 运行（见第 1.4 节） |
| `iperf` | 匹配末尾 `receiver` 汇总行 | 解析单位为 `Mbits/sec` 或 `Gbits/sec` 的带宽（后者乘以 `1024`）；客机内连接 `127.0.0.1:5001` 走本机回环接口 `lo` | 按盘内 `iperf_testcode.sh` 原样运行（见第 1.3 节） |
| `ltp` | 匹配 `RUN LTP CASE <name>`、`Summary:` 与 `FAIL LTP CASE <name> : <ret>` | **结束标记 `FAIL LTP CASE <name> : <ret>` 触发该项结算（缺少结束标记时结果表不录入该项），分值取自前面 `Summary:` 中的 `passed`，退出码 `<ret>` 不参与算分**；原始分上限 `10000`，按对数公式换算 | [ltp-case.sh](../../tests/oscomp/ltp-case.sh)、[ltp-hook.sh](../../tests/oscomp/ltp-hook.sh)、[ltp-device.sh](../../tests/oscomp/ltp-device.sh)、[ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) |
| `buildstorm` / `cagent` | `final-2026` 独立阶段镜像 | `BuildStorm` 按工具链/编译通过与耗时评分；`CAgent` 按 10 题基分与提前完成奖励评分 | [final-2026-init.sh](../../tests/oscomp/final-2026-init.sh) 与 [final.py](../../tests/oscomp/final.py) |

关于 LTP（Linux 测试项目，Linux Test Project）的最终对数映射规则（见 [LTP_SCORING.md](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/LTP_SCORING.md)）：原始通过总数经 `min(raw, 10000)` 截断后，按 `500 * log10(1 + 9 * raw / 10000)` 换算为赛道得分。这也解释了为什么**没有 `Summary:` 输出**或**耗时较长而仅产生 1～2 点原始分**的测例需要从运行序列中跳过，从而将单核有限时间预算集中在有效计分项上。

### 1.3 `iperf` 官方六项测试命令与流量路径

官方初赛脚本（`pre-20250615:scripts/iperf/iperf_testcode.sh`）先在客机内启动服务端 `./iperf3 -s -p 5001 -D`，再以客户端连续连接本机回环地址 **`127.0.0.1:5001`**（数据全程走客机内核回环接口 `lo`，不经由宿主机或 QEMU `virtio-net` 外发），固定公共参数为 `-c 127.0.0.1 -p 5001 -t 2 -i 0`，依次执行以下六项测试：

| 顺序 | 测试项名 | 附加客户端参数 | 协议、并发与数据流向说明 |
| ---: | :--- | :--- | :--- |
| 1 | `BASIC_UDP` | `-u -b 1000G` | 单流 UDP，目标带宽 1000 Gbit/s，客户端发、服务端收 |
| 2 | `BASIC_TCP` | （无） | 单流 TCP，客户端发、服务端收 |
| 3 | `PARALLEL_UDP` | `-u -P 5 -b 1000G` | 5 条并行 UDP 流，客户端发、服务端收 |
| 4 | `PARALLEL_TCP` | `-P 5` | 5 条并行 TCP 流，客户端发、服务端收 |
| 5 | `REVERSE_UDP` | `-u -R -b 1000G` | 单流反向 UDP，由客户端发起会话、`-R` 切换为服务端发送数据 |
| 6 | `REVERSE_TCP` | `-R` | 单流反向 TCP：**仍由客户端主动向 `127.0.0.1:5001` 发起 TCP 连接**，`-R`（reverse）让服务端向客户端发送测试数据、客户端接收 |

官方判分器 [judge_iperf-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iperf-glibc.py) 匹配每段输出末尾的 `receiver` 速率行（缺失则该项记 `0.0`）。

### 1.4 IOzone 计速窗口与调度配置

- **官方命令与判分口径**：`pre-20250615:scripts/iozone/iozone_testcode.sh` 先执行单进程自动模式（`-a -r 1k -s 4m`），再以 `-t 4 -r 1k -s 1m` 启动 4 个进程依次运行 7 组 `-i` 组合（`0/1`、`0/2`、`0/3`、`0/5`、`6/7`、`9/10`、`11/12`）。判分器 [judge_iozone-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py) 从各组结果提取 `Max throughput per process`。
- **`stop_flag` 提前截断计速窗口**：在未传 `-x`（`!xflag`）时，上游 `iozone.c` 第 13607–13612 行让最先完成的子进程置位 `*stop_flag = 1`，**提前截断其余写进程的计速窗口，而这些写进程本身仍继续完成剩余写入**。
- **`-i 11 -i 12` 回退**：若编译时未启用 `-DHAVE_PREADV`，`iozone` 打印 `"Selected test not available on the version."` 并将 `-i 12` 回退为执行 `0` 号测试（`initial writers` / `rewriters`），与判分脚本第 341–365 行兼容口径一致。
- **BoarOS 启动调度配置**：[init.sh](../../tests/oscomp/init.sh) 第 90–99 行先保存 `/proc/sys/kernel/sched_rr_timeslice_ms` 原值并将其设为 `50` 毫秒，随后以 `/glibc/busybox chrt -r 1 /$libc/busybox sh ./iozone_testcode.sh` 运行，结束后恢复原值。`chrt -r 1` 调用：
  ```c
  int sched_setscheduler(pid_t pid, int policy, const struct sched_param *param);
  /* policy = SCHED_RR(2，实时时间片轮转；其余常用值为 SCHED_OTHER=0、SCHED_FIFO=1、SCHED_BATCH=3、SCHED_IDLE=5) */
  /* param->sched_priority = 1（实时优先级范围 1..99；普通分时策略必须为 0） */
  ```
- **LA64 `linux-sched.so` 预加载说明**：LA64 发布盘中 musl 的 `sched_setparam` / `sched_setscheduler` / `sched_getscheduler` / `sched_getparam` 四个库函数直接返回 `ENOSYS` 而未陷入内核；因此 [prepare.py](../../tests/oscomp/prepare.py) 与 [init.sh](../../tests/oscomp/init.sh) 仅在 LA64 的 musl 子环境中通过 `LD_PRELOAD=/boaros-tools/linux-sched.so`（[sched_compat.c](../../tests/oscomp/sched_compat.c)）把这四个调用改由 `syscall()` 转发到内核 `118..121` 号系统调用，RV64 不挂载该库。

---

### 1.5 lmbench 测量内容与采样设置

初赛用 glibc 和 musl 两种 C 库各运行一组 lmbench，测量常见内核操作的延迟和数据传输速率。两组都排在 Linux 测试项目（Linux Test Project，LTP）之前，共用同一虚拟机的评测预算。下表按发布脚本顺序列出 24 条测量命令。每行以 `./lmbench_all` 加上表中的子命令和参数执行。`-P 1` 指定一个采样工作进程，管道和上下文切换等测项仍会创建完成操作所需的子进程。 [初赛启动脚本](../../tests/oscomp/init.sh) · [发布脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh)

#### 基础操作延迟

脚本在前三项完成后创建 `/var/tmp`，再用 `touch /var/tmp/lmbench` 准备第 4 至 6 项使用的文件。

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 1 | `lat_syscall -P 1 null` | 反复调用 `getppid()` 取得父进程的进程标识符，测一次简单系统调用的延迟。 |
| 2 | `lat_syscall -P 1 read` | 每次从已打开的 `/dev/zero` 读取一个字节，测单字节设备读取的延迟。 |
| 3 | `lat_syscall -P 1 write` | 每次向已打开的 `/dev/null` 写入一个字节，测单字节设备写入的延迟。 |
| 4 | `lat_syscall -P 1 stat /var/tmp/lmbench` | 每次按路径调用 `stat()`，测路径查找和文件属性查询的合计延迟。 |
| 5 | `lat_syscall -P 1 fstat /var/tmp/lmbench` | 先打开文件，再反复对同一文件描述符调用 `fstat()`，测按描述符查询属性的延迟。 |
| 6 | `lat_syscall -P 1 open /var/tmp/lmbench` | 每次以只读方式打开文件，随后关闭描述符，测一次打开和关闭的合计延迟。 |
| 7 | `lat_select -n 100 -P 1 file` | 用 `dup()` 得到指向同一临时文件的 100 个描述符，并放入待检查的写就绪集合。以零超时调用 `select()`，检查集合中编号小于 100 的描述符是否可写，测一次就绪检查的延迟。 |
| 8 | `lat_sig -P 1 install` | 反复用 `sigaction()` 安装 `SIGUSR1` 的信号处理函数，测一次安装的延迟。 |
| 9 | `lat_sig -P 1 catch` | 先测 `kill(pid, 0)`，其中 `pid` 是当前进程号，参数 0 表示只做目标和权限检查。再测 `kill(pid, SIGUSR1)`，由当前进程执行空的信号处理函数。按每次操作的耗时相减，估算信号交付与处理的额外延迟。 |
| 10 | `lat_sig -P 1 prot lat_sig` | 先重复第 9 项的两场信号对照，再尝试写入文件 `lat_sig` 的只读映射来触发内存保护异常。从异常处理耗时中扣除估算的信号交付与处理延迟。 |
| 11 | `lat_pipe -P 1` | 两个进程用两条管道传递数据。一方发出一个字节，另一方读到后回送一个字节，测一次完整往返的延迟。 |
| 12 | `lat_proc -P 1 fork` | 父进程调用 `fork()`，子进程随后退出。父进程等待并回收子进程，测创建到回收的延迟。 |
| 13 | `lat_proc -P 1 exec` | 父进程创建子进程，子进程用 `execve()` 直接启动 `/tmp/hello`。父进程等待并回收子进程，测直接启动程序的延迟。发布盘输入的实际执行情况见本节末尾。 |
| 14 | `lat_proc -P 1 shell` | 脚本先用 `cp hello /tmp` 准备输入。父进程创建子进程，子进程通过 `/bin/sh -c /tmp/hello` 执行命令，父进程等待并回收子进程，测经过命令解释器启动程序的延迟。 |

#### 文件准备与虚拟内存

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 15 | `lmdd label="File /var/tmp/XXX write bandwidth:" of=/var/tmp/XXX move=1m fsync=1 print=3` | 写入 1 MiB 到 `/var/tmp/XXX`，再调用一次 `fsync()`。统计包含同步的写入速率，以千字节每秒输出。同一文件供后续映射和读取测项使用。 |
| 16 | `lat_pagefault -P 1 /var/tmp/XXX` | 按随机顺序访问映射中的各页，每次遍历后撤销并重新建立映射。扣除单独测得的重建映射开销，再按访问页数折算缺页处理延迟。 |
| 17 | `lat_mmap -P 1 512k /var/tmp/XXX` | 反复建立 512 KiB 共享映射，写入映射开头的一小段，再撤销映射，测这一组操作的延迟。 |

#### 文件创建与删除

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 18 | `lat_fs /var/tmp` | 在 `/var/tmp` 分别测 0、1、4、10 KiB 文件。每种大小分开测创建和删除，共八场，输出每秒可完成的创建次数与删除次数。 |

#### 数据传输带宽

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 19 | `bw_pipe -P 1` | 一个进程向管道连续写入数据，另一个进程持续读取，测管道的连续传输速率。 |
| 20 | `bw_file_rd -P 1 512k io_only /var/tmp/XXX` | 复用已打开的文件，每轮把文件位置移回开头并读取 512 KiB，测复用文件描述符时的读取速率。 |
| 21 | `bw_file_rd -P 1 512k open2close /var/tmp/XXX` | 每轮重新打开文件、读取 512 KiB，再关闭文件，测计入打开和关闭后的读取速率。 |
| 22 | `bw_mmap_rd -P 1 512k mmap_only /var/tmp/XXX` | 复用已建立的文件映射，每轮遍历 512 KiB 映射区域，测复用映射时的数据读取速率。 |
| 23 | `bw_mmap_rd -P 1 512k open2close /var/tmp/XXX` | 每轮打开文件、建立映射、遍历 512 KiB、关闭文件并撤销映射，测计入这些操作后的读取速率。 |

#### 上下文切换

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 24 | `lat_ctx -P 1 -s 32 2 4 8 16 24 32 64 96` | 先测管道传递和内存访问的基准开销，再按八种进程数分别测量。进程沿管道组成的环依次传递令牌，每个进程访问 32 KiB 工作集。把一整轮耗时折算到一次交接，再扣除基准开销，估算上下文切换延迟。 |

#### 采样阶段与耗时

**计时框架分三步。**

1. **选择采样窗口。** 发布脚本启动各子程序，每个子程序由 lmbench 的计时库调用 `compute_enough()`，按 **5、10、50、100 毫秒**的顺序检查候选窗口。

   - **先找与候选窗口接近的迭代次数。** 设候选窗口为 `W`，循环次数为 `N`。第一次从 10,000 次循环开始。每轮连续读取 10 次指针，每次读取的地址由上一次的结果给出。对给定的 `N` 连续执行 10 次测量，取最短耗时 `T`。当 `T` 严格落在 `0.98 × W` 和 `1.02 × W` 之间时，使用当前 `N` 继续做比例检查。若 `T` 少于 1 毫秒，下一次把 `N` 放大 10 倍。其他情况下按 `N × W ÷ T + 1` 重新计算并截断为整数。最多检查 10 轮，仍找不到符合条件的次数就试下一档窗口。
   - **再检查耗时是否按工作量同比增加。** 对找到的 `N` 重新计时，得到基准耗时 `T₀`。随后依次选用 **1.015、1.02、1.035** 三个倍数。每次把循环次数设为 `N × 倍数`，取整数后实测，同时把 `T₀ × 倍数` 截断为整数微秒，作为预期耗时。每组仍执行 10 次测量并取最短值。用「实测与预期耗时之差的绝对值 ÷ 预期耗时」计算相对误差，**每个倍数都须在 0.25% 以内**。例如基准耗时为 10,000 微秒，按 1.02 倍测试时预期为 10,200 微秒。若实测为 10,221 微秒，相对误差约为 0.206%，这一次检查通过。
   - **三次比例检查都通过时，立即选用当前候选窗口。** 任一比例检查超出误差范围，就停止这一档并试下一档。四档均未通过时采用 1 秒。显式传入 `ENOUGH=10000` 会直接选用 10,000 微秒，跳过整个窗口试测过程。 [窗口选择源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L1435-L1559)

2. **校准计时开销。** 框架分别估算采一个样本的固定计时成本，以及每次循环的控制成本。这两个结果在子程序首次初始化计时时得到，供后续样本复用。

   - **读取时钟的成本。** `t_overhead()` 在基准窗口不超过 50 毫秒时，在循环内反复调用 `gettimeofday(&tv, NULL)`。框架测 11 组，在「总耗时 ÷ 调用次数」最小的一组取比值，以整数微秒保存，作为每个正式样本扣除一次的固定计时开销。基准窗口超过 50 毫秒时默认取零。环境变量 `TIMING_O` 可以直接指定该值。
   - **循环控制的成本。** `l_overhead()` 分别测两种循环。第一种每轮解引用一次指针，第二种每轮连续解引用两次。两种各测 11 组，各组先扣除固定计时开销，再除以实际迭代次数，取每种循环最低的单轮耗时。设第一种为 `A`，第二种为 `B`，循环控制开销为 `C`，一次指针解引用耗时为 `D`。框架按 `A = C + D`、`B = C + 2 × D` 估算，得出 `C = 2 × A − B`，低于零时按零处理。例如两种循环的单轮耗时分别为 40 和 70 纳秒，估算的循环控制开销就是 10 纳秒。环境变量 `LOOP_O` 可以用微秒直接指定这个值。
   - **从正式样本扣除。** 一轮执行 `N` 次被测操作时，框架从整轮实测时间里扣除「一次固定计时开销 + `N × C`」，结果低于零时按零计。初赛的 10 毫秒配置仍执行两种校准，`-N 3` 控制的是后续的正式采样轮数。 [开销校准源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L1300-L1430) · [正式样本扣除规则](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L669-L680)

3. **采集正式样本。** 每个样本重复执行被测操作，框架调整迭代次数，使每轮耗时接近目标窗口。默认每场采 11 轮。以第 24 项 `lat_ctx` 的九场测量为例，若自动窗口退到 1 秒，正式采样目标合计约为 99 秒。10 毫秒窗口配合 `-N 3` 时，目标合计约为 0.27 秒。启动、校准、准备和回收时间另外计算。 [正式采样源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L659-L742) · [上下文切换场次](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lat_ctx.c#L96-L123)

兼容启动脚本在 lmbench 组导出 `ENOUGH=10000`，并为 24 条命令中的 22 条加上 `-N 3`。例如 `ENOUGH=10000 ./lmbench_all lat_syscall -N 3 -P 1 null` 启动一组工作进程，采集三个样本，每个样本内执行多次 `getppid()`。实际窗口取基准窗口与子项自身下限的较大值。管道往返和管道带宽仍分别使用 1 秒和 2 秒下限，glibc 与 musl 两组的正式采样目标合计从 66 秒降至 18 秒。发布版 `lat_fs` 从第一个参数槽读取目录，在目录前加 `-N 3` 会读错路径，因此保留 `lat_fs /var/tmp` 和 11 轮。它同样采用 10 毫秒基准窗口。`lmdd` 仍执行一次固定工作量的写入与同步。短窗口和少量样本缩减了整组时间，也让结果更容易受偶发调度延迟影响。 [兼容启动脚本](../../tests/oscomp/init.sh) · [计时常量](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/bench.h) · [`lat_fs` 参数解析](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lat_fs.c)

**耗时口径。** 本地单核对照从 glibc 组进入计到 musl 组结束。使用上述配置时，RISC-V 耗时 46.1 秒，LoongArch 耗时 44.2 秒。同一批原配置的两台虚拟机在本地 240 秒诊断上限到达时仍处于 glibc 延迟阶段。平台串口日志能确认两组均已结束，且随后进入 LTP。首个 LTP 测例的 `monotonic_ms` 记录的是从虚拟机启动到该测例开始的累计时间，涵盖此前的所有测试组。单独计算 lmbench 的平台用时，需要它自己的进入和退出时间戳。 [单测例计时代码](../../tests/oscomp/case.c)

进程执行项有一处发布输入需要留意。脚本先运行 `lat_proc -P 1 exec`，再把 `hello` 复制到 `/tmp/hello`。发布盘的 `hello` 是一行没有指定解释器的文本命令。`lat_proc` 直接调用 `execve("/tmp/hello", argv, NULL)`，父进程只等待子进程退出，执行失败时同样会打印耗时。核对进程执行项时应结合程序实际输出与子进程执行结果。 [发布脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh) · [`lat_proc` 执行与等待](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lat_proc.c)

---

## 2. 测例或判分脚本自身缺陷（上游无法通过或判分失配）

本类问题的共同特征是：**测例源码、发布盘已编译二进制或官方判分脚本自身与 Linux 标准语义不一致**，内核按 Linux ABI 正确实现时反而会触发错误输出或判分失配。

### 2.1 `basic` 的 `test_brk` 截断问题

- **现象**：在有记录的官方 `pre-20250615`（对应上游源码提交 `4b40ee92`）评测配置与运行中，`basic` 组的 `brk` 子测例单次总分 3 分；按标准 Linux 64 位内核语义运行时，单个“架构 × C 库”配置（RV64/LA64 × glibc/musl）仅拿到 1 分、丢失 2 分。
- **技术背景与 Linux ABI 对比**：
  - 标准 C 库（glibc / musl）提供给普通应用程序的包装函数原型为 `int brk(void *addr)`，成功返回 `0`、失败返回 `-1` 并设置 `errno`；而 **Linux 内核的系统调用号 `__NR_brk`（214）并不返回 `0/-1`**，而是无论成功还是失败，都直接返回更新后（或保持不变）的**64 位进程堆顶地址（`unsigned long` / `uintptr_t`）**。
  - 若要直接透传系统调用，测试框架必须把 `syscall(SYS_brk, addr)` 的返回值声明为 64 位无符号/指针宽度整型（如 `uintptr_t` 或 `void *`）。
- **测例源码与已发布二进制的实际问题**：
  - 在 `pre-20250615`（`4b40ee92`）的 `basic/user/include/unistd.h:41` 与 `basic/user/lib/syscall.c:196-199` 中，上游测例错误地将直接封装系统调用 `214` 的函数声明并定义为返回 32 位有符号整数 `int`：
    ```c
    /* pre-20250615 (4b40ee92): basic/user/lib/syscall.c:196-199 */
    int brk(void *addr) {
        return syscall(SYS_brk, addr);
    }
    ```
    （注：上游在随后的提交 `a9acdc21` 才将其修正为 `void *brk(void *addr)`，但官方发布评测盘 `sdcard-rv.img` 与 `sdcard-la.img` 仍基于旧版本编译。）
  - 对发布盘内的 `/glibc/basic/brk` 执行反汇编可直接观察到系统调用返回后的 32 位符号扩展截断指令：
    - **RV64**：在指令地址 `0x1e10`（`ecall` 之后、`ret` 之前）生成 `0125`（`c.sext.w a0`，将 64 位返回值 `a0` 按低 32 位符号扩展并丢弃高 32 位）。
    - **LA64**：在指令地址 `0x2478`（`syscall 0` 之后、`jirl` 之前）生成 `84804000`（`slli.w $a0, $a0, 0`，同样截断并符号扩展低 32 位）。
  - 与此同时，测试主程序 `basic/user/src/oscomp/brk.c:17-26` 以如下形式执行三次查询与两次加 64 扩展：
    ```c
    intptr_t cur_pos, alloc_pos, alloc_pos_1;
    cur_pos = brk(0);
    printf("Before alloc,heap pos: %d\n", cur_pos);
    brk(cur_pos + 64);
    alloc_pos = brk(0);
    printf("After alloc,heap pos: %d\n", alloc_pos);
    brk(alloc_pos + 64);
    alloc_pos_1 = brk(0);
    printf("Alloc again,heap pos: %d\n", alloc_pos_1);
    ```
  - 截断后的 64 位值是否为负取决于原始堆顶地址低 32 位的最高位（第 31 位）；而后续扩展是否丢分，取决于内核实际返回的 64 位堆顶地址经 32 位符号扩展截断后是否不再等于真实地址。在有记录的评测地址布局下，被截断改变的地址加 `64` 传回内核后无法落入有效堆区间，内核按 Linux 语义拒绝调整并返回原堆顶，导致三次 `brk(0)` 打印出相同数值。
  - 官方判分器 [judge_basic-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_basic-glibc.py) 第 73–91 行匹配这三行输出并执行三项断言：`len(data) >= 3`（得 1 分）、`a1 + 64 == a2`（得 1 分）、`a2 + 64 == a3`（得 1 分）。当被截断的地址使两次加 `64` 扩展均被内核拒绝时，仅第 1 条断言成立、两次增量比较失败，从而丢失 2 分。
- **BoarOS 处理**：不在正式运行路径中修改二进制指令，也不破坏内核 `brk(214)` 的 64 位 Linux ABI 契约；[user_runtime_probe.py](../../tests/oscomp/user_runtime_probe.py) 仅用于在诊断实验中替换上述两处符号扩展指令（`c.sext.w a0` -> `c.nop`，`slli.w $a0, $a0, 0` -> `nop`）以验证根本原因确实在用户态截断。

### 2.2 `BusyBox` 的 `kill` 标签差异

- **现象与调用链**：
  - `pre-20250615:scripts/busybox/busybox_cmd.txt` 第 23 行为 `sh -c 'sleep 5' & ./busybox kill $!`（`$!` 展开为最近后台子进程 PID；未指定信号时默认发送 `SIGTERM(15)`）。
  - `busybox_testcode.sh` 第 14–24 行执行 `eval "./busybox $line"` 后输出 `testcase busybox sh -c 'sleep 5' & ./busybox kill $! success`。
  - 官方判分器 [judge_busybox-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_busybox-glibc.py) 第 62–74 行先用正则 `testcase (.+) (\bsuccess\b|\bfail\b)` 收集所有已输出条目——因此实际命令行 **`busybox sh -c 'sleep 5' & ./busybox kill $!`** 被匹配并**记 1 分**；随后再核对内置清单 `cmds`（第 27 行为旧条目 `kill 10`，其中 `10` 是进程号 PID `10`、默认发送 `SIGTERM`），因为串口输出里没有 `testcase busybox kill 10 success`，判分器额外补录一条 **`busybox kill 10`** 并记 **0 分**。另 `busybox_cmd.txt` 第 18 行的 `printf "abc\n"` 不在内置 `cmds` 中，按实际输出直接计分。
- **BoarOS 处理**：按测试盘原 `busybox_testcode.sh` 执行，兼容层不改动 `busybox_cmd.txt` 或输出文本。

### 2.3 LTP 测例断言与版本差异

| 测例名 | 涉及调用与完整参数 | 测例自身缺陷或过时假设 | BoarOS 处理与依据 |
| :--- | :--- | :--- | :--- |
| `mremap05` | `void *mremap(void *old_address, size_t old_size, size_t new_size, int flags, ...)`（测试使用 `MREMAP_MAYMOVE \| MREMAP_FIXED`） | 上游测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/mremap/mremap05.c` 第 137 行误将错误输出语句写为 `tst_resm(TPASS, "%s value failed", t->msg)`，本身采用旧框架缺少 `Summary:` | 属旧框架（无 `Summary:`、运行极快），未列入跳过表，执行结束计 `0` 分 |
| `readlinkat02` 与 `readlink03` | `ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz)` 与 `ssize_t readlink(const char *pathname, char *buf, size_t bufsiz)` | 1. `readlinkat02.c` 第 35–56 行的零长度子项传入**有效栈缓冲区 `buf` 与 `bufsiz = 0`**，断言期望 **`EINVAL(22)`**；日志模板中的 `"readlinkat(%d, %s, NULL, %ld)"` 里的 `"NULL"` 只是固定打印文案而非实参。<br>2. `readlink03.c` 第 55–63 行分别以 `bufsiz = 0` 期望 `EINVAL`，以及以无效地址 **`(char *)-1`** 期望 **`EFAULT(14)`**。<br>3. 在发布盘的 **LoongArch musl** 环境下，C 库包装的 `readlink()` 与 `readlinkat()` 遇到 `bufsiz == 0` 时改用 1 字节临时缓冲区发起系统调用并向调用者返回 `0`，不再向内核传入 `0` 长度，从而导致零长度期望 `EINVAL` 的断言失败 | 内核原始 `readlinkat(78)` 对 `bufsiz == 0` 返回 `-EINVAL`、对 `(char *)-1` 返回 `-EFAULT`；LoongArch musl 失败归因于盘内 C 库包装 |
| `statx11` | `int statx(int dirfd, const char *pathname, int flags, unsigned int mask, struct statx *statxbuf)`（测试请求 `STATX_DIOALIGN = 0x2000`） | 存在两重问题：<br>1. 测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/statx/statx11.c` 第 67–73 行按字符从尾部裁剪 `dev_name` 检测挂载点时写为 `while (access(...) != 0) dev_name[strlen(dev_name) - 1] = '\0';`，路径全删空后会写入 `dev_name[-1]` 触发栈下溢；<br>2. 发布盘的 RV64 glibc、RV64 musl 与 LA64 musl 头文件编译时缺少 `stx_dio_mem_align` / `stx_dio_offset_align` 字段，直接输出 `glibc statx struct miss stx_dio_mem_align field` 并返回 `TCONF`（仅 LA64 glibc 编译进了该字段） | BoarOS 内核 `statx(291)` 已实现 `STATX_DIOALIGN`；RV64 与 musl 分支因测试盘构建期头文件缺失而自行 `TCONF` |
| `fsmount02` | `int fsmount(int fs_fd, unsigned int flags, unsigned int attr_flags)`（`invalid-flags` 子项调用 `fsmount(fd, 0x02, 0)`；`invalid-attrs` 子项调用 `fsmount(fd, FSMOUNT_CLOEXEC, 0x100)`） | 上游测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/fsmount/fsmount02.c` 第 20–22 行的 `invalid-flags` 子项在**第二个参数 `flags`** 传入 `0x02`、第三个参数 `attr_flags` 传 `0`，期待内核按旧版 ABI 返回 `EINVAL`（`22`）；但仓库固定的现代 Linux UAPI（`include/uapi/linux/mount.h`）已将 `flags = 0x02` 正式定义为 **`FSMOUNT_NAMESPACE`**（在独立的新挂载命名空间中创建挂载实例）。测例中真正检查非法挂载属性的是另一条 `invalid-attrs` 子项（`attr_flags = 0x100`） | BoarOS 按参考 Linux 实现了 `FSMOUNT_NAMESPACE(0x02)`，因此对 `fsmount(fd, 0x02, 0)` 正常创建挂载并返回新描述符；对 `attr_flags = 0x100` 正常返回 `-EINVAL` |
| `epoll_ctl04` | `int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)`（使用 `op = EPOLL_CTL_ADD (1)` 嵌套注册超过 `MAX_NESTS = 4` 层） | 测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/epoll/epoll_ctl04.c` 第 55 行将深层嵌套超限期待值硬编码为 `EINVAL`（`22`），而 Linux 2.6.32 之后对嵌套超深或成环返回的是 `ELOOP`（`40`，Too many levels of symbolic links / loop detected） | BoarOS 按现代 Linux ABI 返回 `ELOOP` |
| `mount07` | `int mount(const char *source, const char *target, const char *filesystemtype, unsigned long mountflags, const void *data)`（使用 `MS_NOSYMFOLLOW = 256`） | 测例校验 `MS_NOSYMFOLLOW`（禁止在此挂载点下解析符号链接）与 `AT_SYMLINK_NOFOLLOW`、`linkat` 等边界语义时的期望依赖特定内核版本分支行为 | 按现代 Linux VFS 语义处理 `MS_NOSYMFOLLOW` |
| `open_by_handle_at02` | `int open_by_handle_at(int mount_fd, struct file_handle *handle, int flags)` | 测例中验证过期/失效 `mount_fd`（`stale-dfd` 用例）时直接将 `mount_fd` 设为 `0`（标准输入 stdin）并期待 `ESTALE`（`116`）；当标准输入为控制台/字符设备而非目标文件所在挂载树对象时，Linux 路径与 BoarOS 按设计返回 `EINVAL` / `EBADF` | 按 VFS 文件句柄校验规则返回对应错误码 |
| `mremap06` 与 `mmap04` | `mremap(..., MREMAP_MAYMOVE \| MREMAP_FIXED, ...)` 与 `mmap(addr, len, prot, flags, fd, offset)` | `mremap06` 依赖架构页着色/共享内存对齐宏 `SHMLBA` 作为 `MMAP_GRANULARITY`（大粒度对齐假设）；`mmap04` 通过字符串参数如 `-w -p`（`PROT_WRITE` + `MAP_PRIVATE`）、`-w -s`（`PROT_WRITE` + `MAP_SHARED`）组合验证隐式可读权限（在 RISC-V / LoongArch 上硬件页表允许无读权限仅写或统一读合并语义存在差异） | 按目标架构 MMU 权限位语义处理 |
| `cve-2016-7117` | `int recvmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags, struct timespec *timeout)` 与 `int clock_gettime(clockid_t clk_id, struct timespec *tp)`（其中 `clk_id = CLOCK_MONOTONIC_RAW = 4`） | 测例在竞争测试包装头 `pre-20250615:ltp-full-20240524/include/tst_fuzzy_sync.h` 第 319–320 行的 `tst_fzsync_end_race_a()` 中高频调用 `clock_gettime(CLOCK_MONOTONIC_RAW, t)` 来校准双线程竞争时间窗口，随后检查共享套接字关闭竞争下的 `errno != EBADF`。早期无 `CLOCK_MONOTONIC_RAW` 时该校准调用失败并返回 `EINVAL` 直接导致错误循环/误判；当前 BoarOS 已在 [time.c](../../kernel/syscall/time.c) 第 28、100、169 行完整支持 `CLOCK_MONOTONIC_RAW`（`4`），但在单核 QEMU 下 `tst_fuzzy_sync` 校准迭代仍开销极大 | BoarOS 已补全 `CLOCK_MONOTONIC_RAW` 的 `clock_gettime` / `clock_getres` 查询支持；竞争校准耗时受单核评测环境制约 |

---

## 3. 评测脚本或调用方式不当（缺命令行参数、无控制进程或无输入流）

在上游 LTP 仓库中，许多测例并不是无参数独立可执行的，而是通过 `runtest/*` 清单按固定参数调用、由父控程序发送信号驱动，或者借助管道读入数据。**官方 `pre-20250615` 的脚本 `pre-20250615:scripts/ltp/ltp_testcode.sh` 直接遍历 `testcases/bin/*` 目录中每个可执行文件并无参数运行**，且未注入标准输入或控制端进程，必然导致以下测例挂死或立即报错退出：

1. **需要外部命令行参数，否则无上限运行或直接参数报错退出的测例**：
   - **`proc01`**：LTP `runtest/fs` 指定以 `proc01 -m 128` 启动，将读取 `/proc` 下每个文件/目录时的最大字节读取与测试上限控制在 128 MiB 以内；无参数运行时会逐个读取虚拟文件导致卡死或耗尽时间。
   - **`openfile`（补充辨析：可无参运行，跳过原因为无 `Summary:`）**：上游源码 `pre-20250615:ltp-full-20240524/testcases/kernel/fs/openfile/openfile.c` 第 55 行将默认值设为 `numthreads = 10, numfiles = 10`，命令行选项 `-f <文件数>` 与 `-t <线程数>` 仅用于覆盖默认值，因此该程序**可以无参正常运行**；其在 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 第 71 行被跳过的实际原因是采用旧框架 `tst_resm` 编译、发布程序不输出可计分的 `Summary:`（原因标为 `evaluation-no-score-without-summary`）。
   - **`ebizzy`**：内存并发分配压测基准，缺少 `-t <线程数> -S <秒数>` 参数时与上游基准表语义偏离且本就不输出 LTP `Summary:`。
   - **`mknod07` / `recvfrom01` / `mincore01`**：这些程序依赖目标文件参数或配套进程。评测脚本无参数启动时，程序可能在准备阶段报错退出。
2. **被错标为可执行文件的纯文本数据文件 — `sched_datafile`**：
   - `sched_datafile` 由 LTP `testcases/kernel/sched/cfs-scheduler/Makefile` 调用 `tools/make-file.sh "$@" 1200010` 生成，本质是一个包含 `1,200,010` 个 `'A'` 字符的**纯数据文件**（供 `sched_stress.sh` 当作输入读取），并非 ELF 可执行文件或 `#!` 脚本，只因构建目录统一设置了 `0755` 权限而被 `ltp_testcode.sh` 误当成测试用例尝试 `execve`。BoarOS 在 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 中直接跳过该项（原因标为 `scheduler-input-data-not-executable`）。
3. **只读工具/子进程辅件（单独调用直接缺参数或缺共享 IPC 路径退出）**：
   - `tst_cgctl`：cgroup（控制组，Control Group）Shell 辅助工具，需要命令行子命令（`require` / `cleanup`）。
   - `getrusage03_child`：仅限 `getrusage03` 用 `execve` 启动的子进程，第 21–22 行检查 `argc <= 2` 即打印 `argc is %d, expected more than two` 并失败返回。
   - `creat07_child`：仅限 `creat07` 派生并在共享 `LTP_IPC_PATH` 环境变量指向的共享内存完成 IPC 同步的子进程，单独启动调用 `tst_reinit()` 必定报错。
   - 这些辅件（如 `tst_cgctl`、`getrusage03_child`、`creat07_child`）独立启动时缺少前置上下文，很快退出且没有计分摘要，因此继续执行。
4. **必须由外部控制进程发信号、喂标准输入或无终止上限压测的测例（在 `ltp-skips.tsv` 中跳过）**：
   - 部分测试（如 `racer_*`、`iogen`、`mmapstress06`/`07`/`09`、需要外部向进程发送信号的 `controller-*`、无边界的 `freezer` 压测和依赖标准输入的管道测例）依赖上游执行器提供参数、控制进程或输入。单独无参运行时，有些会一直等待，直到监督器在 90 秒时开始终止，有些会在读到输入结束后报错，来不及输出计分所需的 `Summary:`。
   - 因此，BoarOS 通过 [ltp-hook.sh](../../tests/oscomp/ltp-hook.sh) 与 [ltp-case.sh](../../tests/oscomp/ltp-case.sh) 对照 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 跳过此类确定无法计分的项目（详见第 6 节统计清单）。

---

## 4. 制盘构建缺失、过时系统调用与架构 ABI 差异

### 4.1 发布盘制盘环境缺少依赖库导致的构建期降级（非内核问题）

官方测试盘在交叉编译 LTP 时未安装部分第三方开发头文件与静态/动态库，导致测试二进制文件在编译期直接将核心测试路径替换成了“打印不支持提示然后以 `TCONF` 退出”的空壳程序：

| 测例名 | 缺失的构建依赖 | 编译结果与运行时输出 | 说明 |
| :--- | :--- | :--- | :--- |
| `acl1` | POSIX ACL（访问控制列表，Access Control List）开发库 `libacl` | `#ifndef HAVE_LIBACL` 分支输出 `The acl library was missing upon compilation.` 并返回 `TCONF` | `0` 分，非内核缺陷 |
| `io_setup01` | 异步输入输出（Asynchronous Input/Output，AIO）库 `libaio` | 制盘时，LTP 的 `configure` 检查目标平台的 `libaio.h` 和库中的 `io_setup` 符号。缺少依赖时，`HAVE_LIBAIO` 条件分支把程序编译成配置跳过入口，兼容分支以 `published-without-libaio` 跳过该项。 | 恢复此项需要用目标平台的开发库重新编译原程序。直接调用同一内核接口的 `io_setup02` 随 LTP 组运行。 |
| `userns01`、`userns06` | Linux 进程能力库（Linux capabilities library，`libcap`）的开发头文件和链接库 | 制盘时，LTP 检查 `sys/capability.h` 以及 `libcap` 中的 `cap_compare()`。发布程序编译时未定义 `HAVE_LIBCAP`，RISC-V 和 LoongArch 的 glibc、musl 四组均在进入测试主体前输出 `TCONF: System is missing libcap`，退出状态为 32。 | `userns01` 检查用户命名空间内未映射的用户和组身份，以及子进程的有效和许可能力。`userns06` 检查不同身份的子进程执行 `execve()` 后的能力集合。运行这两项的测试主体需要用目标平台的 `libcap` 开发库重新构建原程序。 [构建检查](https://github.com/linux-test-project/ltp/blob/20240524/m4/ltp-cap.m4) · [`userns01` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/containers/userns/userns01.c) · [`userns06` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/containers/userns/userns06.c) |
| `pthread_cancel` 相关测例 | GCC 栈展开库 `libgcc_s.so.1` | 评测盘 `/glibc/lib/` 下完全缺少 `libgcc_s.so.1`；glibc 实现 `pthread_cancel` 时需 `dlopen("libgcc_s.so.1")` 调用 `_Unwind_Resume`，失败后运行终止报错 `File not found` | BoarOS 兼容环境挂载的 `/boaros-tools`（`/dev/vdb1`）提供了 `libgcc_s.so.1` 并在运行时链接补齐（见第 5 节） |

### 4.2 架构原生 ABI 与 `libc-test` 入口脚本

1. **64 个 `*_16` 遗留 16 位身份系统调用测试**：
   - 在较老的 32 位 Linux 架构（如 x86-32、ARM32）上，`uid_t`/`gid_t` 早期只有 16 位（`__kernel_old_uid_t`），后来新增了 32 位系统调用并保留了两套系统调用号；而 **RV64 与 LA64 自引入起仅支持 32 位身份原语**（如 `getuid(174)`、`setuid(146)`、`getgid(176)`、`setgid(144)`、`setresuid(147)`、`setresgid(149)` 等），通用 syscall 表（`references/linux/scripts/syscall.tbl`）根本不存在 16 位旧系统调用号。
   - 上游 LTP 的 `compat_tst_16.h` 宏在检测到架构未定义 16 位系统调用号时直接调用 `syscall(__LTP__NR_INVALID_SYSCALL)` 或返回 `ENOSYS`（`38`），测试打印 `TCONF` 不加分却仍需要执行进程加载与清理。
   - 注意区分：**`getegid02_16` 是个例外**——尽管名字带有 `_16`，其源码 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/getegid/getegid02.c` 第 26、32 行调用的是标准 libc 的 `geteuid()` 与 `getegid()`（分别走 32 位原语 `175` 与 `177`），因此 BoarOS 保留运行 `getegid02_16`，仅在 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 中跳过实际依赖失效 16 位接口的 **64** 项。
2. **`futex_waitv01`（RV64 测试盘编译器未定义 `__NR_futex_waitv = 449`）**：
   - `int futex_waitv(struct futex_waitv *waiters, unsigned int nr_futexes, unsigned int flags, struct timespec *timeout, clockid_t clockid)` 是 Linux 5.16 引入的多地址原子等待接口。
   - BoarOS 内核已在系统调用号 `449` 实现 `futex_waitv`；但已发布的 `sdcard-rv.img` 内编译出的 `futex_waitv01` ELF 在汇编/头文件阶段未识别该编号，直接写死打印 `"syscall(%d) __NR_futex_waitv not supported on your arch"` 并返回 `TCONF`。LA64 镜像编译较新则正常发起系统调用。
3. **`getrlimit03`（LTP 自带 `loongarch.in` 错列 `getrlimit` / `setrlimit`）**：
   - 依据 Linux 通用系统调用表与 BoarOS 系统调用分发（[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c) 第 615–619 行），`getrlimit`（`163`）与 `setrlimit`（`164`）**仅在 RV64 存在，LA64 原生 ABI 已废弃并统一使用 `prlimit64`（`261`）**：
     ```c
     int prlimit(pid_t pid, int resource, const struct rlimit *new_limit, struct rlimit *old_limit);
     ```
   - 但 LTP `20240524` 自带的 `include/lapi/syscalls/loongarch.in` 误把 `getrlimit 163` 与 `setrlimit 164` 写入表内，导致 `getrlimit03` 在 LA64 上直接通过 `tst_syscall(__NR_getrlimit, ...)` 发起 `163` 号调用并从内核收到 `-ENOSYS`（`38`），而并非内核遗漏。
4. **`libc-test` 无 Shebang 入口脚本问题**：
   - 官方发布盘中 `libc-test` 的 `run-static.sh` 与 `run-dynamic.sh` 首行均为 `./runtest.exe -w ...`，**没有 `#!/bin/sh` 解释器头部（Shebang）**。Linux 内核执行 `execve`（`221`）要求可执行脚本以 `#!` 开头，否则返回 `-ENOEXEC`（`-8`）。因此 BoarOS 通过 [libctest-hook.sh](../../tests/oscomp/libctest-hook.sh) 将执行改写为显式通过 Shell 解析运行（`"$BOAROS_CASE_SHELL" sh ./run-static.sh` 与 `./run-dynamic.sh`）。

### 4.3 `sigtimedwait` / `sigwaitinfo` 专项语义说明

`sigwaitinfo` / `sigtimedwait` 底层共用 `__NR_rt_sigtimedwait(137)`：
```c
long sig = syscall(SYS_rt_sigtimedwait, &uthese, &uinfo, &uts, 8UL);
```
- `uthese` 为等待并消费的信号掩码集合（`sigsetsize` 在 64 位架构必须等于 `8` 字节；`SIGKILL(9)` 与 `SIGSTOP(19)` 按 POSIX 规则不可阻塞也不可消费）；`uinfo` 非空时写入 128 字节 `siginfo_t`；`uts == NULL` 等价于 `sigwaitinfo()` 无限等待，非空时按相对单调时长超时（超时置 `errno = EAGAIN`，非法时间字段置 `errno = EINVAL`）。

发布盘中的 `sigwaitinfo01` 和 `sigtimedwait01` 都把空信号集交给 C 库，且在第一项测试中以无限等待方式调用。子进程发送 `SIGUSR1`，父进程执行信号处理函数，测例期待 C 库随后以 `EINTR` 返回。musl 的 `sigtimedwait()` 收到 `EINTR` 后再次等待，`sigwaitinfo()` 也使用这层封装。空信号集没有可以消费的信号，重复等待直到测例框架发出 30 秒超时。两种架构上的 Linux 和 BoarOS 使用发布盘原版 musl 程序均复现，glibc 对应项目分别通过 9 条和 11 条断言。RISC-V 和 LoongArch 的 musl 组跳过这两项，两架构的 glibc 组继续运行原版测例。 [LTP 信号等待公共代码](https://github.com/linux-test-project/ltp/blob/20240524/libs/libltpsigwait/sigwait.c) [musl 信号等待封装](https://github.com/ifduyue/musl/blob/v1.2.5/src/signal/sigtimedwait.c)

---

## 5. 测试盘缺环境、账户或工具——BoarOS 兼容环境补齐清单

当问题是测试盘自身环境缺失（而非测例代码与内核 ABI 矛盾）时，BoarOS 不修改内核语义、也不篡改测试盘镜像内的任何测例文件，而是通过第二只读工具磁盘分区 `/dev/vdb1`（挂载在 `/boaros-tools`）、PID 1 启动脚本 [init.sh](../../tests/oscomp/init.sh) 以及运行时包装脚本补齐标准 Linux 环境：

### 5.1 缺失系统账户文件 `/etc/passwd` 与 `/etc/group`

- **问题根源**：发布版 `sdcard-rv.img` 与 `sdcard-la.img` 的 `/etc/` 目录下均缺少 `/etc/passwd` 与 `/etc/group`（内核目录查找返回 `-ENOENT`）。
- **受影响的代表测例与完整调用**：
  - **`setfsgid03`**：在 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/setfsgid/setfsgid03.c` 第 358–360 行循环执行 `gid = 1; while (!getgrgid(gid)) gid++;`，意图在 `/etc/group` 中找到一个存在的非 `0` 组 ID 来测试 `int setfsgid(uid_t fsgid)`（`152`，设置文件系统操作使用的组身份并检查特权降权语义）；缺少 `/etc/group` 时循环会直接扫到溢出或报错。
  - **`linkat02`**：调用 `SAFE_GETPWNAM(cleanup, "nobody")` 查询低特权用户 `nobody` 以切换到非 root 身份测试硬链接权限控制（`int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags)`，使用 `CAP_DAC_READ_SEARCH` 与属主校验）。
- **BoarOS 补齐**：[init.sh](../../tests/oscomp/init.sh) 第 32–52 行在启动测试前检查并在不存在时写入标准的最小 `/etc/passwd`（`root` UID=0、`nobody` UID=65534）与 `/etc/group`（`root` GID=0、`daemon` GID=1、`nogroup` GID=65534）。

### 5.2 缺失工具、缺失共享库与精简版 BusyBox 命令能力不足

`ar01.sh` 和 `nm01.sh` 使用 GNU Binutils 2.43.1 的 `ar` 和 `nm`。前者用 GNU `date` 解析 `next day` 来检查归档成员的时间戳更新，后者用 GNU awk 的 `gensub()` 和词边界表达式比较两种符号表格式。`file01.sh` 用 `readelf` 查询 `/bin/sh` 的字节序，再用 `file` 5.45 和格式识别数据库识别样本。`add_key05` 使用 Shadow 4.16.0 的 `useradd`、`userdel` 和 `groupdel` 在当前可写根盘上创建、清理临时账户，并读取 `/proc/key-users` 核对该账户的密钥额度。两种架构的命令均由工具盘交付，各测例通过自己的命令搜索路径访问工具。 [工具构建](../../tests/oscomp/local_disks.py) · [启动入口](../../tests/oscomp/ltp-case.sh)

1. **BusyBox `stat` / `df` 缺少 GNU 参数（以 `df01.sh` 为代表）**：
   - 问题：LTP 脚本 `df01.sh` 调用 `stat -f $TST_MNTPOINT --printf=%c/%d/%b/%f/%s` 读取文件系统总块数、空闲块数和块大小（对应 `statfs` 系统调用），随后遍历调用 `df` 的 `-a`、`-i`（inode 统计）、`-k`、`-t`（指定类型）、`-T`（打印文件系统类型）、`-v`、`-h`、`-H`、`-m`、`--version`、`-x`（排除类型）、`-P`（POSIX 格式输出）。测试盘自带 BusyBox 的 `stat` 不支持 `--printf`，`df` 也缺少 `-T`、`-x`、`-P` 等多个参数，导致脚本误报文件系统的空间统计全错。
   - 补齐：[local_disks.py](../../tests/oscomp/local_disks.py) 静态编译了 Coreutils 9.5 的 `stat` 与 `df` 放入 `/boaros-tools`，[ltp-case.sh](../../tests/oscomp/ltp-case.sh) 运行时将 `/boaros-tools` 置于 `PATH` 最前方优先命中完整工具。
2. **缺少 `ext2`/`ext3`/`ext4` 制盘与调试工具（影响 `mkfs01`、`fanotify22` 等）**：
   - 问题：磁盘不含 `mke2fs`、`mkfs.ext2/3/4` 及 `debugfs`；其中 `fanotify22` 使用 `debugfs -w` 故意损坏镜像结构触发文件系统错误事件并通过 `fanotify_init(FAN_CLASS_NOTIF | FAN_REPORT_FID, ...)` + `fanotify_mark(..., FAN_MARK_FILESYSTEM, FAN_FS_ERROR, ...)` 监听 `FAN_FS_ERROR`（文件系统错误通知）。
   - 补齐：`local_disks.py` 交叉静态编译了 `e2fsprogs 1.47.2` 的 `mke2fs`、`mke2fs.conf`、`debugfs`，[prepare.py](../../tests/oscomp/prepare.py) 在 `/bin/` 建立对应工具及 `mkfs.ext2/3/4` 软链接并设置 `MKE2FS_CONFIG=/boaros-tools/mke2fs.conf`。
3. **LoongArch 的脚本解释器与通用缺失工具**：
   - **Shell 怎样运行测例**。初赛测试盘使用 BusyBox 提供 `/bin/sh` 以及 `ip`、`sysctl` 等命令。BusyBox 在同一个可执行文件中提供这些工具，执行 `busybox sh` 时启动 Shell，执行 `busybox ip` 时运行网络配置工具。LoongArch 测试盘的 Shell 是 BusyBox 的 `hush`。
   - **为什么会立刻报超时**。Linux 测试项目（Linux Test Project，LTP）的 `tst_test.sh` 先把默认限时 300 秒存入局部变量 `sec`，然后调用 `_tst_multiply_timeout sec`。参数 `sec` 是变量名。函数里的 `eval "local timeout=\$$1"` 展开为 `local timeout=$sec`，应当从调用它的函数中读到 300，再按 `LTP_TIMEOUT_MUL` 计算限时并写回 `sec`。LoongArch 测试盘的 `hush` 执行这段代码时，`timeout` 为空，后续日志显示限时为 `0h 0m 0s`。LTP 的计时辅助程序收到 `0` 秒就会立即尝试向测例进程组发送终止信号 `SIGTERM`。
   - **适配范围**。LoongArch 的 `ar01.sh`、`nm01.sh`、`file01.sh`、`df01.sh`、`arping01.sh`、`route-redirect.sh`、`if-route-addlarge.sh`、`if-updown.sh`、`mcast-group-multiple-socket.sh` 和 `mcast-group-same-group.sh` 由 `/boaros-tools/dash` 解释。该文件是交叉静态编译的 Dash 0.5.12，由评测工具分区随内核一起交付。glibc 和 musl 两组共用同一个 Dash。两组的测例遍历仍分别由 `/glibc/busybox sh` 和 `/musl/busybox sh` 执行，脚本中调用的 `ping` 等命令也按原路径查找。RISC-V 由监督器启动对应 C 库组的 BusyBox 来执行脚本。这两个接口脚本的首行是 `#!/bin/sh`，实际解释器由启动时安装的 BusyBox `/bin/sh` 提供。原版 LTP 计时函数通过 Dash 得到默认的 300 秒内部限时，初赛监督器独立执行 90 秒单项限时。 [脚本启动入口](../../tests/oscomp/ltp-case.sh)
   - **`libgcc_s.so.1`**：放入 `/boaros-tools/libgcc_s.so.1` 供动态链接或测试加载补齐展开库依赖。
   - **仍缺且未注入的工具**：测试盘同时缺少 `quotacheck`（影响 `quota_remount_test01`、`quotactl01`/`06`，且内核未配置磁盘配额系统）、`ldd`（影响 `ldd01.sh`）、`cut` 与 `locale`（导致通过 `check_envval` 检查依赖命令存在性的测试直接退出并返回 `TCONF`）。
4. **共享测试块设备 `$LTP_DEV` 与环境变量**：
   - [prepare.py](../../tests/oscomp/prepare.py) 与 [inputs.json](../../tests/oscomp/inputs.json) 通过内核驱动和设备节点将第三分区（**2 GiB** ext4 分区 `/dev/vdb3`，`scratch_bytes = 2147483648`、`size_mib = 2048`）导出为 `LTP_DEV=/dev/vdb3`、`LTP_DEV_FS_TYPE=ext4`，并在 `/dev/vda2` 链接第二分区 `/dev/vdb2` 满足依赖特定设备名测试需求。
   - 每个需用到 `$LTP_DEV` 的测试结束后，若测试内部未清理挂载，[ltp-device.sh](../../tests/oscomp/ltp-device.sh) 负责在下次测试前安全卸载并释放占用，防止后续测例收到 `-EBUSY`（`-16`）。

`sendfile01.sh` 在对端用 `ss -ltp` 确认原版 `testsf_s` 已开始监听，并核对占用端口的进程。工具盘提供同版 iproute2 的 `ss`。它通过内核套接字诊断接口取得监听记录，通过 `/proc/<pid>/fd` 将记录关联到实际进程。glibc 和 musl 两组执行发布盘原脚本。

### 5.3 内核配置查询

初赛启动脚本挂载进程文件系统后，LTP 按原有查找顺序读取当前内核的 `/proc/config.gz`。glibc 和 musl 测例通过 BusyBox 的 `zcat` 读取同一份构建配置。例如，`userns02` 读到 `CONFIG_USER_NS=y` 后创建用户命名空间，写入用户和组标识映射，再由子进程核对映射结果。 [启动脚本](../../tests/oscomp/init.sh) · [内核构建配置](../modules/procfs.md)

### 5.4 IPv4 组播脚本的驱动登记和工具接口

初赛启动脚本将已编入内核的 `veth` 登记到 `/lib/modules/$(uname -r)/modules.builtin`。`mcast-group-multiple-socket.sh` 的驱动检查从这个文件查找 `veth`。 [初赛启动脚本](../../tests/oscomp/init.sh)

测试盘的 BusyBox `ip` 会略过 `ip link add name <接口> type veth peer name <对端>` 中的对端名称。兼容工具将两个名称一并交给内核创建接口。BusyBox 的 `sysctl` 也缺少 `-b` 选项，兼容工具按脚本期待的格式返回参数值，供脚本在清理时恢复原设置。 [命令适配](../../tests/oscomp/ltp-net-tools.sh)

`mcast-group-multiple-socket.sh` 在 `ulimit -n 4000` 失败后会提前进入清理。组播辅助进程尚未启动时，清理函数把空字符串传给 `pkill -SIGHUP -f`，从而匹配到评测进程。文件描述符额度、组播资源和网络配置均已接通，该项继续由正式流程执行。紧随其后的 `mcast-group-same-group.sh` 复用相同接口，重新配置后检查同一组的多套接字加入和退出。 [IPv4 组播实现](../modules/kernel-network.md)

`mc_commo.sh` 通过 `netstat -ng` 检查接口的组播成员。参数 `-n` 要求以数字形式显示地址，`-g` 选择组播成员表。发布盘里的 BusyBox `netstat` 支持 `-n`，缺少 `-g`。脚本的辅助查询还使用了同一份 BusyBox `ps` 缺少的 `-w`。BoarOS 和 Linux 使用同一发布盘都报参数错误，组播成员检查随后失败，脚本以状态 1 退出且无计分摘要。初赛归为发布盘工具问题。 [测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/multicast/mc_commo/mc_commo.sh)

---

## 6. LTP 跳过表与分类统计

由于判分脚本 [judge_ltp-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-glibc.py) 与 `judge_ltp-musl.py` 在匹配到 `FAIL LTP CASE <name> : <ret>` 后仅按前面 `Summary:` 中的 `passed` 数值结算得分，[ltp-case.sh](../../tests/oscomp/ltp-case.sh) 在启动前对照 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) **按名单跳过**一批确定不产出有效得分或会阻塞队列的测例（包括旧 ABI 失效项、无 `Summary:` 的耗时旧框架/基准项、必须由父控方介入否则卡死的项以及低性价比超时项；前文提及的 `mremap05`、`tst_cgctl` 等快速退出且不阻塞队列的旧框架与辅件项未列入该名单，仍会正常执行并计 `0` 分）。

普通测例因为耗时长而进入跳过表前，先用同一发布程序和相同的设备、文件系统及工作量对照 Linux。若差距来自 BoarOS，先修复并复测，再用修复后的耗时和得分评估。固定时长的压力负载及入口、工具、摘要缺失等情况按实际原因记录。

当前 `ltp-skips.tsv` 共记录 **188 个测例名**。前三列记录完整文件名、上游路径和跳过原因。可选第四列指定 C 库，留空时适用所有组。两架构的 glibc 组各适用 186 条规则，musl 组各适用 188 条。实际跳过数还取决于各盘收录的程序。 [完整规则表](../../tests/oscomp/ltp-skips.tsv)

| 入表的直接原因 | 项数 | 范围 |
| :--- | ---: | :--- |
| 调用方式或工作目录 | 37 | `fs_racer_*.sh` 等 9 个工作脚本需要主控程序。另有 6 个控制组脚本需停止信号、12 个工作程序需父控、客户端或信号、5 个压力子程序需主控终止、3 个入口需管道输入。其余两项是被直接执行的输入文件 `sched_datafile` 和从 C 库目录找不到相对路径辅助程序的 `memcg_test_4.sh`。 |
| 发布盘和 C 库环境 | 15 | 11 个网络文件系统（Network File System，NFS）测例缺 `exportfs` 或 `nfsstat`。另有 `mc_commo.sh` 依赖 BusyBox 缺少的选项、`io_setup01` 发布构建缺少 `libaio`、两项信号测例依赖 glibc 返回 `EINTR` 的行为。信号两项的规则仅适用于 musl。 |
| 压力或大量重复的回归负载 | 25 | 含下方列出的存储、内存、进程、并发回归和网络压力用例。部分用例按设定时长持续施压，部分按大量操作次数或资源规模推进。 |
| 固定采样时长 | 1 | `gettimeofday02` 按设定时长重复采样时钟，只结算一项通过断言。 |
| 普通测例的执行预算 | 2 | `fallocate05` 和 `fanotify05` 继续按平台执行预算处理。`copy_file_range01`、`dio_read` 和 `fallocate04` 已恢复执行。 |
| 缺计分摘要 | 41 | 34 个旧格式测例和辅助脚本、5 个只输出旧格式结果的浮点程序、2 个基准程序。包括 `openfile`、`mc_member.sh`、`mmap2`、`mmstress`、`sched_stress.sh`、`ebizzy` 和 `hackbench`。程序可能执行成功，判分器仍以可识别的摘要为准。 |
| 旧应用二进制接口（Application Binary Interface，ABI） | 64 | RISC-V 与 LoongArch 的原生 64 位系统调用表省略了 16 位身份接口。这些程序使用旧入口。通过 C 库调用现行接口的 `getegid02_16` 继续执行。 |
| 内核功能缺口 | 3 | `swapon01`、`swapon02`、`swapon03` 依赖启用交换空间的后端。 |

压力类的 25 项包括以下程序。

- 存储与内存 9 项。反复写满文件系统的 `fs_fill`，并行执行直接读写的 `dio_append`、`dio_sparse`、`dio_truncate`，反复映射或分配内存的 `mmap1`、`mmap3`、`mallocstress`、`mmapstress01`，以及共享内存压力程序 `shm_test`。`fs_fill` 要等待写入触发空间不足，原版允许的 300 秒运行上限超过初赛单项预算。`dio_truncate` 让多个子进程并发读取，父进程反复通过 `O_DIRECT` 写入并截断文件，两种内核的原版测例均在监督期限内未完成。
- 调度、进程和并发回归 6 项。`inotify09`、`starvation`、`fork14`、`keyctl02`、`cve-2016-7117`、`timerfd_settime02`。它们使用长循环、大规模映射或并发压力验证回归。
- 网络压力 10 项。`if-mtu-change.sh`、`if-route-addlarge.sh`、`if-updown.sh`、`mcast-queryfld01.sh` 至 `mcast-queryfld06.sh`、`mcast-pktfld02.sh`。前三项在 Linux 上同样触及 90 秒监督期限。`mcast-queryfld` 每项持续发送 10 秒的组播查询。

| 测例 | 工作内容、报告和初赛处理 |
| :--- | :--- |
| `if-updown.sh` | 将接口关闭后重新开启 100 次，每 5 次执行 `ping -I <接口名> -c 500 -s 56 -i 0.01 <对端地址>`。每次发送 500 个带 56 字节数据的回显请求，相邻请求间隔 10 毫秒。20 场检查的发包间隔合计约 99.8 秒，已经超过单项 90 秒上限。收到终止信号后，脚本可以在清理时打印部分摘要，判分器据此计入已经通过的检查。Linux 对照同样达到 90 秒上限。初赛跳过此项。 |
| `if-route-addlarge.sh` | 逐条加入 100 条路由，每加入 5 条检查一次连通性，期间运行后台传输控制协议（Transmission Control Protocol，TCP）流量。和 `if-updown.sh` 一样，20 场检查的发包间隔就超过单项上限。脚本收到终止信号后可以打印已完成检查的摘要。Linux 对照同样达到 90 秒上限。若单独复查，LoongArch 使用工具分区中的 Dash 解释脚本。初赛跳过此项。 |
| `mc_member.sh` | 检查接收进程退出后的组播成员状态。每轮针对 20 个组播地址各启动两个辅助进程，启动后各等待 5 秒，轮末再等待 60 秒。默认两轮的显式等待共需 520 秒。脚本的旧版 `tst_exit` 清理后直接退出，判分器读取的 `Summary:` 缺失，原始分为 0。正式初赛跳过此项。 |
| `mmap2` | 无参数时只执行一轮，创建并同步 128 MiB 文件，再共享映射、改写、同步和解除映射。程序完成后直接以状态 0 退出，缺少判分器读取的 `Summary:`，原始分为 0。初赛按文件名跳过此项。 |
| `mmstress` | 对并发缺页、内存映射及进程创建和退出执行六项压力检查。`tst_resm(TPASS, ...)` 逐项报告通过，最后调用旧版 `tst_exit()`，没有判分器读取的 `Summary:`。六项全部通过且进程以 0 退出时，原始分仍为 0。正式初赛跳过此项。 |
| `mcast-pktfld02.sh` | 逐个为 20 个组播组准备接收套接字和后台发送进程。每个发送进程运行 10 秒，脚本启动完最后一组后再等待 10 秒，然后清理。发送阶段有重叠，整项还包括接口配置、端口查询和进程启动。通过时输出 `Summary:` 和 `passed 1`。初赛跳过此项，把约半分钟留给后续测例。 |
| `mcast-queryfld01.sh` 至 `mcast-queryfld06.sh` | 先建立组播成员，再持续 10 秒发送组播查询。六项覆盖通用查询、指定组的查询和指定组与来源的查询，并分别使用单套接字和多套接字。Linux 对照六项均输出 2 条通过断言。初赛按固定时长的网络压力负载规划预算。 |

每组开始时，兼容脚本一次性按当前 C 库筛选跳过表，生成按完整文件名匹配的 Shell 分支。原遍历循环仍逐项输出开始与结束标记，文件名由 Shell 从路径中直接提取。启动原生程序时，监督器优先直接执行文件。需要解释器时继续走 Shell 路径。进程文件描述符（Process File Descriptor，pidfd）在子进程退出时触发等待返回，等待同时受单项期限约束。 [启动脚本](../../tests/oscomp/ltp-hook.sh) [监督器](../../tests/oscomp/case.c)

组播脚本调用 `ns-mcast_join` 创建守护进程。该程序创建新的会话，随后循环等待挂断信号。脚本提前结束时，单独清理原进程组无法回收这些进程，残留进程会占用下一项测例所在的处理器。对启动这类守护进程的网络脚本，监督器开启子收割者（child subreaper）资格，在脚本结束后接管孤儿后代。等待接口发现仍有后代时，监督器查询这些进程的父进程身份，用进程文件描述符结束并回收它们。 [单项执行规则](../../tests/oscomp/ltp-case.sh)

监督器对每个实际启动的 LTP 测例设置 **90 秒**上限。到期仍在运行时，监督器先发终止信号 `SIGTERM`，给测例 **2 秒**退出宽限，必要时再发强制终止信号 `SIGKILL`。`if-updown.sh` 和 `if-route-addlarge.sh` 共用 Linux 测试项目的 Shell 框架。框架收到 `SIGTERM` 后记录一项 `broken`，执行清理并打印 `Summary:`。判分器收到测例结束标记后，按已输出的 `passed` 数量结算。脚本须在宽限期内完成摘要输出。 [单测例监督器](../../tests/oscomp/case.c)

---

## 7. `final-2026` 阶段测例与判分细节说明

`final-2026` 独立于 `pre-20250615` 测例盘，对应上游 `oscomp-testsuits` 的 `final-2026` 阶段（[README.md](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/README.md) 第 91、149 行与脚本 `buildstorm_testcode.sh` / `cagent_testcode.sh`），BoarOS 以原生全功能配置（`-smp 8 -m 8G`）在 `/dev/vda` 公共根镜像上直接执行：

### 7.1 BuildStorm（大型 Rust 工程交叉构建压测）

- **执行命令与计时边界**：[buildstorm_testcode.sh](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/scripts/buildstorm_testcode.sh) 在 `-smp 8 -m 8G` 下按顺序执行工具链检查（`rustc --version && cargo --version`）、最小工程试编（`/tmp/minibuild`）与 `tg-xtask` 预编译（`cargo build -p tg-xtask`）；以上三步均在**正式计时之前**完成。随后的正式编译计时段以脚本读取两次 `/proc/uptime`（`T0`、`T1`）为界，执行完整命令 `timeout 14400 cargo xtask arceos build -p arceos-helloworld --arch "$AXARCH"`（其中 `AXARCH` 按 `uname -m` 取 `riscv64` 或 `loongarch64`）。
- **判分器与核数警告差异**：
  - 上游文档 [README.md](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/README.md) 第 91 行写明要求 `-smp 8 -m 8G`。
  - 但官方判分器 [judge_buildstorm-glibc.py](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/judge/judge_buildstorm-glibc.py) 第 47 行的核数常量写为 `EXPECTED_CORES = {"riscv64": 8, "loongarch64": 12}`。在 LoongArch 上若以 8 核启动，第 103–105 行会在标准错误与备注字段追加一条 `WARN: ...` 警告提示，但**不会将构建时间或通过分数清零**。
  - 总分 180 分由 4 项独立组成：`buildstorm env toolchain`（8 分，校验工具链可用性）、`buildstorm env minibuild`（12 分，最小工程试编）、`buildstorm compile ok`（40 分，完整编译成功）与 `buildstorm compile time`（120 分，依据实际编译耗时的分段/相对得分）。

### 7.2 CAgent（并发编程助手智能体评测任务）

- **测例行为与版本要求**。`cagent_testcode.sh` 依次检查运行环境与 10 个并发编程和构建子任务。其中的进程和运行时探针通过 `uname()`（系统调用编号 160）或 `/proc/sys/kernel/osrelease` 查询内核版本。BoarOS 的 `uname -r` 显示 `6.7.0-boaros`。 [决赛启动脚本](../../tests/oscomp/final-2026-init.sh)
- **官方权重与文档小笔误**：
  - [judge_cagent-glibc.py](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/judge/judge_cagent-glibc.py) 第 9–20、41–56 行定义 10 个子任务：4 个 `Easy`（每个 `13.5` 分，限时 20 秒）、5 个 `Medium`（每个 `20.0` 分，限时 25–30 秒）与 1 个 `Hard`（`27.0` 分，限时 35 秒）；基础分为 `4×13.5 + 5×20.0 + 27.0 = 181.0` 分。
  - 若任务成功完成且耗时严格小于一半超时上限（`0 < elapsed_ms < timeout_ms / 2`），额外获得 `10%` 耗时奖励（`weight * 0.1`），即全满分总计 `199.1` 分（注：上游 `README.md` 第 33、55 行文字手算误将 Hard 含奖励写作 `30.6` 与总分 `200`，实际以判分脚本 `27.0 + 2.7 = 29.7`、总分 `199.1` 为准）。
