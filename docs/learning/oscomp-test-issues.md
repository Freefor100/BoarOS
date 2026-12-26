# OSComp 官方测例分析、兼容边界与评测环境改进参考

初赛里有两件事让我印象很深。一个是 `basic` 的堆顶检查。内核返回了正确的地址，测例却在下一次调用前丢掉了地址的高 32 位。另一个是 IOzone 的四进程写入。分数更高的那次，四个进程反而花了更长时间才把文件全部写完。要解释这两类结果，我把测试盘上的程序、实际传给内核的参数和判分器读到的输出放在一起看。

**我希望尽可能多地运行 Linux 测试项目（Linux Test Project，LTP）里的程序。** 开发内核时，一条失败的断言就可能帮我找到一个缺陷。初赛排名看的是通过断言的总数，同一个测例对开发和对得分的价值，有时相差很远。

拿 `epoll_ctl03` 来说，它先把管道读端加入监听集合，再把 8 个事件标志逐个选上或去掉。每种组合都调用一次 `epoll_ctl(epfd, EPOLL_CTL_MOD, fds[0], &events)`，检查能否成功修改监听条件。这一项就有 2⁸ = 256 条断言。`splice07` 让不同类型的文件描述符两两配对，检查内核能否拒绝非法组合，也能产生几百条断言。还有些测例会遍历文件系统。例如，`fsmount02` 每多测一种文件系统，就会再做三次参数检查。

再看共享内存压力测试 `shmat1`。它让三个线程反复连接、读写和分离共享内存段，默认运行期限长达 24 小时。即使程序一直有输出，日志里也没有初赛判分器要读的 `Summary:`。这类压力测试能暴露死锁、资源泄漏和内核崩溃，单看 `passed` 的数量却看不出系统在持续负载下的表现。

我认为，LTP的目的和oscomp测试的目的可能并不一致，直接拿LTP来用作测例，可能是为了增加开发难度以及兼容性测试，但在现在LLM能力的情况下恐怕不太合适了。**把每条通过断言都算作一分，实际上让测例作者拆分断言的方式决定了各项内核功能在比赛中的权重。** 我任务功能测试应该按接口和使用场景计分，压力测试另给统一的运行时长和负载，检查系统能否持续推进、结束后能否归还资源。

初赛还有一个实际限制。上游清单会给程序传参数，有些程序由主控进程启动，等它发信号才退出。初赛脚本却逐个执行目录里的普通文件。每张盘的 glibc 目录有 2,840 个候选文件，musl 目录有 2,820 个，连测试数据和辅助程序也在其中。一个程序等不到停止信号，就可能耗掉后面许多项的时间。

因此我采用[跳过表](#6-ltp-跳过表与分类统计)（黑名单），默认运行其余文件。对准备跳过的程序，我会先在本地运行，检查它停在哪里、有没有触发内核崩溃，再决定是否列入表中。

**缺少运行条件时，先让测例有机会执行到它要检查的那一步。** 例如，`add_key05` 需要创建临时用户，才能检查不同用户的密钥配额。我们在工具盘上提供账户管理命令。用户能创建多少密钥、超出限额时操作是否失败、释放密钥后额度是否归还，都由内核实际处理。

我希望评测结果能帮助判断 BoarOS 对 Linux 应用二进制接口（Application Binary Interface，ABI）的支持程度。下文分别说明哪些检查已经执行，哪些程序在准备阶段就退出了，以及哪些结果会被判分程序计入总分。

双盘布局、启动种子、工具分区与单项监督器的工作过程见[比赛评测环境与启动流程](../modules/oscomp-compat.md)。

- **目录**：[指令计时与超时](#icount) · [`basic`](#21-basic-的-test_brk-截断问题) · [`BusyBox`](#22-busybox-的-kill-测例) · [`libcbench`](#25-libcbench-缺少字符编码数据时仍会打印耗时) · [`libc-test`](#24-libc-test-的执行环境与字符转换测试超时) · [`IOzone`](#14-iozone-计速窗口与调度配置) · [`iperf` / `netperf`](#13-iperf-官方六项测试命令与流量路径) · [`lmbench`](#15-lmbench-测量内容与采样设置) · [构建依赖与共享库](#41-编译时缺少开发库与运行时缺少共享库) · [测试工具](#52-测试脚本依赖的命令和选项) · [`LTP` 测例差异](#23-ltp-测例断言与版本差异) · [`LTP` 跳过表](#6-ltp-跳过表与分类统计) · [`final-2026`](#7-final-2026-阶段测例与判分细节说明) · [评测环境改进参考](#8-面向官方评测环境与测例套件的改进参考汇总)

---

## 1. 初赛怎样运行和计分

### 1.1 运行环境约束

1. **运行环境与时间预算。** [本地初赛框架](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/run_qemu.py)用系统模拟器（Quick Emulator，QEMU）分别启动 RISC-V 64（RV64）和 LoongArch 64（LA64）客机。[固定配置](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/config.json)为每台客机分配单核、1 GiB 内存（`-smp 1 -m 1G`）和 3,600 秒整机预算。我们在 2026 年 11 至 12 月参加的线上评测采用 7,200 秒预算。两种环境都要从开机算起，前面各组的耗时会影响最后能运行多少项 LTP 测例。客机中测例的计时方式见[第 1.6 节](#icount)。
2. **启动时的随机数来源。** 初赛命令提供 `virtio-net` 网卡，缺少虚拟随机数设备 `virtio-rng`。启动程序 [seed.c](../../tests/oscomp/seed.c) 从 `/dev/vdb` 偏移 4,096 字节处的记录中读出 64 字节种子，将这个 4,096 字节的槽位写零，等待 `fsync(raw)` 成功后才向内核申报 256 位熵。下面节选种子记录校验通过后的关键步骤，`transfer` 的最后一个参数为 1 时执行写入。

   ```c
   memcpy(entropy.data, slot + 24, sizeof(entropy.data));
   erase(slot, sizeof(slot));
   if (transfer(raw, slot, sizeof(slot), 4096, 1)) goto fail;
   if (fsync(raw)) goto fail;

   random = open("/dev/random", O_RDWR | O_CLOEXEC);
   if (random < 0) goto fail;
   if (ioctl(random, RNDADDENTROPY, &entropy)) goto fail;
   erase(&entropy, sizeof(entropy));
   int bits = 0;
   if (ioctl(random, RNDGETENTCNT, &bits)) goto fail;
   if (bits < 256) { errno = EIO; goto fail; }
   ssize_t received = getrandom(&ready_byte, 1, GRND_NONBLOCK);
   if (received != 1) { if (!received) errno = EIO; goto fail; }
   ```

   - `RNDADDENTROPY` 把 `entropy` 中的 64 字节材料和申报的 256 位熵交给内核，`RNDGETENTCNT` 查询内核实际计入的熵位数。
   - 生成器就绪前，`getrandom(&ready_byte, 1, GRND_NONBLOCK)` 通过 C 库返回 −1，并设置 `errno = EAGAIN`，表示暂时无法取得随机字节。就绪后同一调用应返回 1。启动程序检查的是实际返回的字节数。

### 1.2 官方判分逻辑与 BoarOS 兼容文件分工

初赛的 11 个测试组各有自己的[上游判分程序](https://github.com/oscomp/autotest-for-oskernel/tree/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge)。表末另列决赛的两个测试项目。

LTP 的原始分取自每项摘要中的 `passed`。线上平台按总分统计，下文比较测例时也采用原始分。[旧版框架汇总](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/postwork.py#L218-L244)还会把同一 C 库在两个架构上的分数相加后换算，公式见表后。

| 测试组 | 官方串口识别方式 | 实际计分规则（依据上游判分脚本） | BoarOS 兼容处理入口 |
| :--- | :--- | :--- | :--- |
| `basic` | 用正则表达式匹配测例输出 | 按匹配到的断言分别给分（如 `brk` 共 3 分） | 按原脚本运行；内核的 `brk` 系统调用（编号 214） 返回 64 位堆顶地址 |
| `busybox` | 正则匹配 `testcase <cmd> (success\|fail)` | 匹配到的实际命令各计 1/0 分，同时把脚本未输出到的旧内置清单项另列为 0 分 | 按盘内 `busybox_testcode.sh` 原样运行 |
| `cyclictest` | 分别读取空闲和带负载时 1 个、8 个测量线程的延迟 | 每场对各线程报告的最大延迟求平均，另检查停止后台负载的标记 | `cyclictest_testcode.sh` |
| `libc-test` | 匹配各子项的 `Pass!` 或失败记录 | 按通过的子项计分 | [脚本解释器与字符转换测试的等待期限](#24-libc-test-的执行环境与字符转换测试超时) |
| `iozone` | 匹配各读写项表头下的数据行 | 仅解析 `Max throughput per process`（单进程最大吞吐） | [沿用启动进程的调度策略，执行原盘脚本](#14-iozone-计速窗口与调度配置) |
| `iperf` | 匹配末尾 `receiver` 汇总行 | 解析单位为 `Mbits/sec` 或 `Gbits/sec` 的带宽（后者乘以 `1024`）；客机内连接 `127.0.0.1:5001` 走本机回环接口 `lo` | 按盘内 `iperf_testcode.sh` 原样运行（见第 1.3 节） |
| `libcbench` | 按函数名读取 `time:` 后的秒数 | 比较内存分配、字符串、线程、字符转换、标准输入输出和正则表达式等 27 项操作的耗时 | [字符转换所需的区域设置数据](#25-libcbench-缺少字符编码数据时仍会打印耗时) |
| `lmbench` | 按子命令识别延迟、每秒操作数和带宽 | 延迟越低越好，操作数和带宽越高越好 | [24 条测量命令与窗口设置](#15-lmbench-测量内容与采样设置) |
| `lua` | 按脚本名识别运行结果 | 分别核对日期、文件、数值计算、排序和字符串等九个脚本 | `lua_testcode.sh` |
| `netperf` | 读取各场结果行末尾的数值 | 连续传输看吞吐，短请求看每秒完成的往返次数 | `netperf_testcode.sh` |
| `ltp` | 匹配 `RUN LTP CASE <name>`、`Summary:` 与 `FAIL LTP CASE <name> : <ret>` | **结束标记 `FAIL LTP CASE <name> : <ret>` 触发该项结算（缺少结束标记时结果表不录入该项），分值取自前面 `Summary:` 中的 `passed`，退出码 `<ret>` 不参与算分**。旧版汇总另做换算 | [ltp-case.sh](../../tests/oscomp/ltp-case.sh)、[ltp-hook.sh](../../tests/oscomp/ltp-hook.sh)、[ltp-device.sh](../../tests/oscomp/ltp-device.sh)、[ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) |
| `buildstorm` / `cagent` | `final-2026` 独立阶段镜像 | `BuildStorm` 按工具链/编译通过与耗时评分；`CAgent` 按 10 题基分与提前完成奖励评分 | [final-2026-init.sh](../../tests/oscomp/final-2026-init.sh) 与 [final.py](../../tests/oscomp/final.py) |

[旧版计分说明](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/LTP_SCORING.md)把汇总后的原始分限制在 0 至 10,000 之间，再按 `500 × log₁₀(1 + 9 × 原始分 / 10000)` 换算。评估单项运行成本时，我们直接对照该项的执行时间和通过断言数。跳过依据见[第 6 节](#6-ltp-跳过表与分类统计)。

#### 怎样读 LTP 日志

[发布盘的遍历脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/scripts/ltp/ltp_testcode.sh)在每条命令返回后都会打印 `FAIL LTP CASE`，即使程序正常退出也一样。下例最后一行的 `0` 是退出状态，得分要看上方摘要中的 `passed`。

```text
RUN LTP CASE example
Summary:
passed   4
failed   0
broken   0
skipped  1
warnings 0
FAIL LTP CASE example : 0
```

[判分器](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-glibc.py)在同名结束标记处结算。这里一共记录五条，四条通过、一条跳过，得四分。若程序打印了四行 `TPASS` 就退出，缺少 `Summary:`，同样是退出状态 0，却得零分。反过来，程序超时后在清理时打印了这份摘要，哪怕监督器返回 124，已经通过的四条仍能计分。若下载的日志只有开始标记，还要看平台保留的判分结果，才能分清是日志被截短，还是该项确实没结束。

以 [`mount07`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/mount/mount07.c) 为例，一项挂载功能可以对应多条通过断言。测例先按默认设置挂载，再用 `mount(tst_device->dev, MNTPOINT, tst_device->fs_type, MS_REMOUNT | MS_NOSYMFOLLOW, NULL)` 重新设置同一挂载点。`MS_NOSYMFOLLOW` 禁止内核沿符号链接打开目标文件，因此 `open()` 应返回 −1 并设置 `errno = ELOOP`。而 `readlink()` 只读取链接中保存的路径，仍应成功。测例还会检查创建和删除链接、查询挂载标志等行为。初赛四组各通过 56 条断言。

#### 控制组清理失败可能导致重复计分

LTP 的控制组测例在统一层级中创建 `ltp` 子目录，并在下面建立各自的测试组。进程被强制终止后，独立的挂载命名空间可以回收挂载视图，已经创建的控制组仍然存在。如果 `ltp` 仍在向下分配内存控制器，下一项在根目录的 `cgroup.subtree_control` 中写入 `-memory` 时，内核会返回 `EBUSY`，表示下层仍在使用该控制器。

这个错误发生在第一份摘要打印之后。LTP 的 [`do_exit()`](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_test.c) 先输出摘要，再调用 [`tst_cg_cleanup()`](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_cgroup.c) 清理控制组。清理函数遇到致命错误会重新进入退出流程，再次打印摘要。此时测试目录已经删除，再次读取其中的 `cgroup.procs` 也会失败。日志中会出现多份 `passed` 相同、`broken` 逐次递增的摘要。判分器会累加这些数字，同一个通过断言因此可能被重复计分。

[初赛启动脚本](../../tests/oscomp/init.sh)在运行两组 LTP 前统一挂载 `cgroup2`，两组结束后再卸载。测试框架识别到现有挂载后，仍会执行原有断言并清理自己的测试组，根层级的控制器配置交由运行环境管理。

#### 性能分数与实际耗时的关系

以 [IOzone 判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py)为例，参考输出随脚本保存。评测时脚本解析本次串口输出，再与参考值比较。设某项有效吞吐与参考吞吐之比为 `r`。当 `0 < r < 1` 时得 1 分，当 `r ≥ 1` 时得 `2 − 1/r` 分，缺少有效结果时得 0 分。例如，参考吞吐为 100 时，实测 50 和 90 都得到 1 分，实测 200 得到 1.5 分。对于 `cyclictest` 等以延迟计分的项目，判分器用参考延迟除以实测延迟，耗时越小越好。

**`cyclictest` 在空闲和有负载时各测两场。** 脚本先执行下面两个命令，再启动 `./hackbench -l 100000000` 制造进程间通信负载，等待一秒后重复这两个命令。

```sh
./cyclictest -a -i 1000 -t1 -p99 -D 1s -q
./cyclictest -a -i 1000 -t8 -p99 -D 1s -q
```

`-t1` 和 `-t8` 指测量线程数，单核也可以有八个线程。`-a` 按可用处理器安排线程，`-p99` 请求实时优先级 99，`-D 1s` 指定每场运行一秒，`-q` 在结束时汇总。首个线程的间隔为 1,000 微秒，后续线程依次增加 500 微秒。线程用 `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)` 睡到单调时钟上的绝对期限 `next`，恢复执行后立即读时钟。两者之差包含定时器到期处理和线程就绪后等候处理器的时间。先看线程实际完成的周期数 `C`，再看延迟。[判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_cyclictest-glibc.py)从每行的 `Min` 与 `Max` 取较大值，在成功场次内对线程求算术平均。若缺少 `kill hackbench: success`，解析函数返回空结果。

**`libcbench` 分别记录 27 个函数从调用到返回的时间。** 父进程为每项创建子进程。子进程在被测函数前后读取实时时钟，随后读取 `/proc/self/smaps` 统计内存使用情况。字符串处理大多在用户态完成，分配内存可能引起缺页，线程测试还要创建线程、等待并回收。[线程测试源码](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/libc-bench/pthread.c)对两项串行创建测试设置了不同次数。RISC-V 各循环 2,500 次，LoongArch 各循环 10 次。分批创建的另一项则都执行 50 批，每批 50 个线程。因此，前两项的总耗时不能直接用来比较两个架构创建单个线程的速度。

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

`iperf` 和 `netperf` 用的都是本机回环，后者还可以看出每次都要等对方答复的代价。`netperf` 用 `./netserver -D -L 127.0.0.1 -p 12865` 启动服务端。连续传输的 `UDP_STREAM` 和 `TCP_STREAM` 看单位时间传送的数据量。短请求的 `UDP_RR` 和 `TCP_RR` 在已有套接字上反复收发。下面这条命令每次发送 64 字节，收到 64 字节应答后才开始下一次。换成 `TCP_CRR` 后，每次往返还要建立和关闭连接，因此特别容易暴露连接管理的开销。

```sh
./netperf -H 127.0.0.1 -p 12865 -t TCP_RR -l 1 -- -s 16k -S 16k -m 1k -M 1k -r 64,64 -R 1
```

比赛测试用的 `iperf` 和 `netperf` 都在客机（QEMU的内核）里走回环接口。如果把传输控制协议（Transmission Control Protocol，TCP）的回环连接简化成两个套接字之间的缓冲区传递，测到的吞吐主要反映数据搬运的速度。连接建立、确认、流量控制、重传和关闭也就失去了在这条路径上被检验的机会。我保留了这些协议行为，仍然维护TCP所提供的连接状态语义，沿本地回环和经过虚拟网卡的两条路径优化吞吐与延迟。

用户数据报协议（User Datagram Protocol，UDP）可以省掉的工作不同。符合条件的 IPv4 回环数据报可以直接交给接收队列，省去组装、校验和拆解IP和UDP报文首部的工作。接收者仍按 UDP 的地址和端口规则选出，数据报边界和接收队列限额也照常生效。[回环实现与适用条件](../modules/kernel-network.md)

### 1.4 IOzone 计速窗口与调度配置

我曾在启动脚本中单独为 IOzone 选择实时轮转调度（Round Robin，`SCHED_RR`），时间片设为 50 毫秒。四进程初写的分数提高了，等到四个进程全写完，反而比普通公平调度花了更长时间。

实时轮转本来就是内核提供的调度功能。只给 IOzone 设置这项策略，有针对测例特判的嫌疑。可如果我把内核的默认调度策略就设成 `SCHED_RR`，那不就 不是特判了？同样是这四个进程，得到的处理器时间和最终成绩仍然会受这项选择影响。这里体现了内核测试留给选手的操作空间很大，而且没有指定规则。调度策略本身属于操作系统的设计范畴。即使所有应用都使用统一的默认调度策略，不同内核选择的时间片长度、抢占规则和就绪任务选择算法，也会影响 IOzone 的成绩。因此，我认为评测规则还可以进一步明确哪些运行条件需要统一，哪些属于允许参赛者自主设计的内核机制。

现在，初赛启动脚本直接执行 `/$libc/busybox sh ./iozone_testcode.sh`，测试进程继承启动进程的调度策略。我建议评测规则明确哪些条件由平台统一指定，哪些留给内核开发者选择。对于四进程写入，我也更关心四个进程把数据全部写完用了多久。只取最快进程的吞吐，其他三个进程多等的时间就很难从成绩里看出来。

- **官方命令与判分口径**：`pre-20250615:scripts/iozone/iozone_testcode.sh` 先执行单进程自动模式（`-a -r 1k -s 4m`），再以 `-t 4 -r 1k -s 1m` 启动 4 个进程依次运行 7 组 `-i` 组合（`0/1`、`0/2`、`0/3`、`0/5`、`6/7`、`9/10`、`11/12`）。判分器 [judge_iozone-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py) 从各组结果仅提取 `Max throughput per process`（单进程最大吞吐）。
- **调度顺序怎样影响写回。** 四个进程各写 1 MiB。要看出两种调度策略的差别，可以从第一个进程调用 `fsync(fd)` 的时刻往回看，其他三个进程各自已经写了多少数据。
  - 假设四个进程 A、B、C、D 各写一个文件。轮转调度给了 A 一段连续的运行时间，A 先写完，开始把页缓存中的脏数据写回 ext4。如果 A 等待设备时仍持有保护挂载共享状态的锁，轮到 B 运行时，B 为下一段写入预留磁盘空间也需要这把锁，只能跟着睡眠。等 A 退出这段临界区，B 才能继续。C、D 如果也在这时申请空间，等待和切换还会继续增加。
  - 在普通公平调度（`SCHED_OTHER`）的对照中，A 开始同步时，B、C、D 已经把部分数据写进了页缓存。第一个进程完成得稍晚，其他进程却少等了几次锁。这解释了为什么单看最大值和等到全部进程退出，会对同一组改动作出不同判断。要核实一次运行是否也发生了这种竞争，还要对照各进程进入同步的时间、持锁者和等待记录。
- **存储路径也会改变结果。** 用只读 ext4 做叠加文件系统（OverlayFS）的下层、用 `ramfs` 或 `tmpfs` 做可写上层时，新建的测试文件在内存文件系统中。写这些文件可以省去 ext4 的磁盘空间预留和元数据更新，`fsync(fd)` 也无需向下层磁盘提交这些文件的日志和数据。即使都写 ext4，是否启用日志也会影响同步成本。我想知道 BoarOS 在 ext4 上分配空间、写回脏页和提交日志各花了多少时间，所以一直直接在启用日志的 ext4 测试盘上运行 IOzone，沿这条路径做优化。
- **提前结束计时。** 以初写为例，脚本未传 `-x`。最先写完的进程设置 `*stop_flag = 1`。其余写者看到标志后记录各自的已写入量和用时，再继续写完剩余数据。最先设置标志的进程和算出来吞吐最高的进程可能不同。[子进程计速](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L13355-L13404) · [设置停止标志与同步](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L13607-L13705)

  | IOzone 输出 | [父进程的计算方法](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L4184-L4283) |
  | --- | --- |
  | `Max throughput per process` | 取四个子进程各自报告的吞吐最大值，初赛采用这一项 |
  | `Children see throughput` | 把各子进程报告的吞吐相加，各自的计时区间可能不同 |
  | `Parent sees throughput` | 把各子进程计速窗口内的字节数相加，除以父进程等待全部子进程结束的计时长度。源码中只有编译时定义 `JTIME` 才会扣除首次等到子进程退出之后的等待时间 |

  当其他写者提前停表时，父进程累计的计量数据可能少于 4 MiB。我们从四个进程共同开始写入时计时，分别记录最后一次写入返回、最后一个进程的 `fsync(fd)` 返回这两个时刻。用实际写完的 4 MiB 分别除以这两段用时，就能看出把最终同步算进去后，整组吞吐下降了多少。
- **`-i 11 -i 12` 编译期回退**：若测试二进制编译时未启用 `-DHAVE_PREADV`，`iozone` 会输出 `"Selected test not available on the version."` 并将 `-i 12` 回退为执行 `0` 号测试（与判分脚本第 341–365 行兼容口径一致）。
- **LA64 `linux-sched.so` 预加载说明**：LA64 发布盘中 musl 的 `sched_setparam` / `sched_setscheduler` / `sched_getscheduler` / `sched_getparam` 四个库函数直接返回 `ENOSYS` 而未陷入内核；因此 [prepare.py](../../tests/oscomp/prepare.py) 与 [init.sh](../../tests/oscomp/init.sh) 仅在 LoongArch 的 musl 子环境中通过 `LD_PRELOAD=/boaros-tools/linux-sched.so`（[sched_compat.c](../../tests/oscomp/sched_compat.c)）把这四个调用改由 `syscall()` 转发到内核 `118..121` 号系统调用。

---

### 1.5 lmbench 测量内容与采样设置

初赛分别运行 glibc 和 musl 版本的 lmbench。每组用 24 条命令测量单次操作的延迟、每秒创建或删除的文件数以及数据传输速率。两组都排在 LTP 之前，共用同一台虚拟机的评测时间。

#### `/var/tmp` 的存储位置对文件操作的影响

[初赛测试脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh)在前三项完成后执行 `./busybox mkdir -p /var/tmp`。这条命令创建目录，文件实际存在哪里取决于系统的挂载方式。BoarOS 将测试盘 `/dev/vda` 上启用日志的第四代扩展文件系统（Fourth Extended Filesystem，ext4）挂载为可写根文件系统。[初赛启动脚本](../../tests/oscomp/init.sh#L20-L24)为共享内存目录 `/dev/shm` 挂载了临时文件系统（Temporary File System，tmpfs），而 `/var/tmp` 沿用根文件系统。

[文件系统层次结构标准（Filesystem Hierarchy Standard，FHS）3.0 第 5.15 节](https://specifications.freedesktop.org/fhs/latest/varTmp.html)规定，应用可以把重启后仍需使用的临时文件或目录放在 `/var/tmp`，系统启动时必须保留这些内容。管理员仍可按本机策略定期清理。若在这里单独挂载 [tmpfs](https://docs.kernel.org/filesystems/tmpfs.html)，卸载时其中的文件就会消失。标准规定了目录的用途，BoarOS 选择用测试盘上的 ext4 实现这一用途。

两种文件系统都要解析路径、检查权限并处理并发访问。以创建一个小文件为例，tmpfs 需要在内存中登记文件名和索引节点，ext4 还要安排目录块和索引节点表的持久化。下表按发布脚本的命令编号，列出这些差异会在哪些操作中体现。

| 测项 | BoarOS 初赛使用的 ext4 | 若将同一目录挂载为 tmpfs |
| --- | --- | --- |
| 第 4～6 项，查询属性、打开与关闭 | 按路径访问时要找到磁盘文件对应的目录项和索引节点。缓存命中后可以直接使用内存中的信息。`fstat` 还可以复用已打开的文件。 | 目录项和文件属性由内存中的对象维护。按路径查找与按描述符查询的区别仍然存在。 |
| 第 15 项，写入并同步 | 写入可以在数据进入页缓存后返回。同步时，内核要完成尚未结束的数据写回，等待相关元数据的日志事务提交，并在需要时刷新设备缓存。 | 内核分配内存页并写入数据。同步时没有需要提交给磁盘的文件数据和文件系统日志。 |
| 第 18 项，创建与删除小文件 | 创建时更新目录和索引节点分配位图，非空文件还涉及数据空间预留。删除时要处理链接计数和空间回收，相关元数据更新可合并进同一日志事务。 | 内核在内存中建立或移除文件名与文件对象的关联。最后一个文件名被删除，且所有打开的文件和映射都已释放后，内核归还内存页。 |
| 第 16、17、20～23 项，映射与读取 | 文件页若仍在页缓存中，读者可以直接使用。缺少文件内容时，内核还要查询磁盘块位置并读取数据。 | 文件内容由内存页提供。应用首次访问映射时，内核仍可能需要处理缺页并建立页表项。 |

以第 18 项为例，我们保留了 `/var/tmp` 的磁盘存储，把优化重点放在 ext4 如何回收小文件上。应用调用 `unlink(name)` 删除最后一个文件名后，其他进程仍可通过已打开的文件描述符或已有的内存映射访问文件内容。内核必须等这些使用者释放引用后才能回收文件。

如果删除时文件已无人使用，而且当前日志事务容得下回收所需的元数据，内核就可以[在删除目录项的同时回收索引节点](../modules/vfs-ext4.md#删除仍有缓存页的小文件)，省去一次单独的回收事务。数据库清理临时文件时也能用到这项优化。

#### 写入带宽、创建速度和删除速度的计分差异

 [glibc 判分脚本](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_lmbench-glibc.py#L168-L273)和 [musl 判分脚本](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_lmbench-musl.py#L168-L273)先从内置的基线输出中提取计分项，再从客机输出中查找同名结果。两个版本各提取出 36 项。下面用基线里的两行说明这个过程。

```text
File /var/tmp/XXX write bandwidth:5617 KB/sec
4k      18      13265    126595
```

**第 15 项 `lmdd` 的带宽包含同步耗时。** `of=/var/tmp/XXX` 指定输出文件，`move=1m` 指定总共写入 1 MiB。`fsync=1` 让程序在全部写完后调用一次 `fsync(out)`，其中 `out` 是输出文件描述符。程序[等同步返回后才停止计时](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lmdd.c#L648-L682)，再按 `print=3` 的要求以千字节每秒输出带宽。

判分器按空白分列，要求单位前一列是数值。第一行的冒号和数字之间没有空格，解析器读到的是 `bandwidth:5617`，因此这一行没有进入该版本的计分项列表。`lmdd` 写出的文件仍供后面的映射和读取测项使用。

**第 18 项 `lat_fs /var/tmp` 分开计算创建和删除速度。** 第二行的 `4k` 表示每个文件大小为 4 KiB，`18` 是创建测量的迭代次数。判分器取后两列，分别作为每秒创建 13,265 个文件和每秒删除 126,595 个文件的基准值。0、1、4、10 KiB 四种文件大小各有两个指标，共八项。

[`lat_fs` 的创建和删除循环](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lat_fs.c#L227-L271)都没有逐文件调用 `fsync`。因此，文件系统可以在计时结束后继续写回数据。比较这八项得分时，需要同时看文件放在哪种文件系统上，以及计时结束时还有多少工作留给后台处理。

#### 基础操作延迟

以下各表按发布脚本顺序列出 24 条命令。每行以 `./lmbench_all` 加上表中的子命令和参数执行。`-P 1` 指定一个采样工作进程，管道和上下文切换等测项仍会创建完成操作所需的子进程。采样窗口和轮数见本节末尾。

脚本用 `./busybox touch /var/tmp/lmbench` 准备第 4 至 6 项共用的文件。

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 1 | `lat_syscall -P 1 null` | 反复调用 `getppid()` 取得父进程的进程标识符，测一次简单系统调用的延迟。 |
| 2 | `lat_syscall -P 1 read` | 每次从已打开的 `/dev/zero` 读取一个字节，测单字节设备读取的延迟。 |
| 3 | `lat_syscall -P 1 write` | 每次向已打开的 `/dev/null` 写入一个字节，测单字节设备写入的延迟。 |
| 4 | `lat_syscall -P 1 stat /var/tmp/lmbench` | 反复调用 `stat("/var/tmp/lmbench", &sbuf)`，每次从路径找到文件并把属性写入 `sbuf`。 |
| 5 | `lat_syscall -P 1 fstat /var/tmp/lmbench` | 先打开同一个文件取得描述符 `fd`，计时期间反复调用 `fstat(fd, &sbuf)`，省去每次解析路径的工作。 |
| 6 | `lat_syscall -P 1 open /var/tmp/lmbench` | 每轮用 `fd = open("/var/tmp/lmbench", O_RDONLY)` 只读打开文件，再调用 `close(fd)`。计时包含打开和关闭。 |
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
| 16 | `lat_pagefault -P 1 /var/tmp/XXX` | 先单独测撤销、重建只读共享映射及请求映射失效的耗时，再加上按随机顺序从每页读取一个字节的操作。两次耗时之差除以访问页数，得到每页首次访问的平均额外耗时。 |
| 17 | `lat_mmap -P 1 512k /var/tmp/XXX` | 每轮建立 512 KiB 可读写共享映射，在偏移 0、16、32、48 KiB 处各写一个字节，再撤销映射。测量包含建立映射、首次写入和撤销映射的开销。 |

#### 文件创建与删除

| 顺序 | 子命令及参数 | 执行内容与测量目的 |
| ---: | --- | --- |
| 18 | `lat_fs /var/tmp` | 创建时，每轮调用 `fd = creat(name, 0666)`，非空文件再调用 `write(fd, buf, size)` 写入指定字节数，最后调用 `close(fd)`。删除测试先准备好文件，计时期间逐个调用 `unlink(name)` 移除文件名。 |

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

#### 采样机制、窗口选择与耗时分析

为了给后面的 LTP 留出更多时间，我曾把采样窗口指定为 10 毫秒，并把发布脚本中 22 条命令的采样轮数改成 3 轮。当时的对照中，分数没有提高。测的仍是同一批内核操作，但指定窗口会跳过自动校准中的窗口选择，采样轮数从 11 轮减到 3 轮后，偶发的调度延迟也更容易影响结果。为了避免嫌疑，现在这两项设置都已撤掉。

`lmbench` 的公共计时库（[`lib_timing.c`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c)）按三个阶段完成测量：

1. **自动选择采样窗口（`compute_enough()`）**：
   - 库依次试探 **5、10、50、100 毫秒**四档候选窗口 `W`。第一次从 `N = 10,000` 次指针追逐循环起步，换档时沿用上一次留下的 `N` 和耗时。每次用同一迭代数测 10 轮，取最短耗时 `T`，减小偶发调度延迟的影响。接着调整 `N`，直到 `0.98 W < T < 1.02 W`，或用完本档的试探次数。
   - 找到合适的 `N` 后，库用它重新测出基线，再把工作量增至基线的 `1.015`、`1.02` 和 `1.035` 倍。只有三次实测耗时都与按同一倍数推算的时间相差不超过 **0.25%**，才选用这一档。这个检查用来判断当前窗口能否稳定区分小幅增加的工作量。
   - 四档都未通过时，计时库采用 [`SHORT` 定义的 1 秒窗口](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/bench.h#L149)。在 `-icount shift=1` 下，每条客机指令推进 2 纳秒。若测量期间发生时钟中断或任务切换，客机还会执行中断处理程序或其他任务的指令，这些时间也计入样本。窗口选择取决于上述比例检查。
2. **校准计时与循环控制开销（`t_overhead()` / `l_overhead()`）**：
   - **时钟读取开销**：窗口不超过 50 毫秒时，循环调用 `gettimeofday(&tv, NULL)` 测 11 组取最低单次耗时（微秒），作为每轮样本扣除一次的固定开销（环境变量 `TIMING_O` 可覆盖）。
   - **循环控制开销**。库分别测量每次迭代包含一次和两次指针解引用的循环。每个样本先扣一次时钟读取开销，再除以该样本实际执行的迭代数。两组各取最低的每次迭代耗时，分别记作 `A` 和 `B`。设每次循环控制耗时为 `C`、一次解引用耗时为 `D`，则 `A ≈ C + D`、`B ≈ C + 2D`。`2A - B` 抵消了解引用成本，留下循环控制成本。估计值为负时取零，也可以用 `LOOP_O` 指定。正式采样执行 `N` 次被测操作时，从总耗时扣除一次时钟读取开销和 `N × C`。[开销校准源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L1300-L1430)
3. **正式采样的轮数与总耗时**
   - [启动脚本](../../tests/oscomp/init.sh)直接执行 `/$libc/busybox sh ./lmbench_testcode.sh`。使用公共计时库的子命令通常按默认的 11 轮采样。第 24 项 `lat_ctx` 先测一次基准开销，再依次测八种进程数，共九场。假设每场都采用 1 秒窗口，仅正式采样的目标时间就有 `9 × 11 × 1 = 99` 客机秒，另外还要花时间选择窗口、校准和创建进程。
   - 各子命令还可以指定采样下限。例如 `lat_pipe` 至少使用 1 秒窗口，`bw_pipe` 至少使用 2 秒窗口。`lmdd` 按指定字节数完成一次写入和同步。估算整组占用的评测预算时，应记录宿主收到组开始和结束标记的时间差。

> [!NOTE]
> **关于第 13 项 `lat_proc exec` 的发布盘输入说明**：发布脚本先运行 `lat_proc -P 1 exec`，之后才把 `hello` 复制到 `/tmp/hello`；且发布盘的 `hello` 是缺少 `#!` 解释器声明的文本文件。`lat_proc` 直接调用 `execve("/tmp/hello", argv, NULL)`，父进程只等待子进程退出，因此即使 `execve` 失败也会打印耗时。核对该项结果时应结合实际输出与子进程状态判读（[发布脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh)）。

<a id="icount"></a>

### 1.6 指令计时下的客机超时与宿主时间预算

以 `lftest` 为例。它连续写入 100 次，每次写入 1 MiB（1,048,576 字节）后都调用 `fsync(fd)`，等文件数据和必要的元数据同步到存储设备，再继续写下一块。在此前使用 `shift=3` 的环境中，宿主机上只过去几秒，测例自己的 30 秒计时器就可能到期。要解释这个现象，需要把**平台给整台虚拟机的运行预算**和**测例在客机内部看到的时间**分开。

#### 客机运行和空闲时的两种计时方式

初赛的 RISC-V 和 LoongArch 启动命令都加入了以下参数，见[兼容分支的启动选项](../../tests/oscomp/run.py)。

```sh
-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm
```

平台仍按宿主机实际经过的时间计算整机预算。过去未启用 `-icount` 时，QEMU 的虚拟时钟在客机运行期间随宿主时间推进。启用上述参数后，客机里同样一秒钟可能经历两种不同的过程。

- **处理器持续执行指令。** `shift=N` 让每条客机指令推进 2ᴺ 纳秒。当前 `shift=1` 时每条推进 2 纳秒，单核连续运行 5 亿条指令对应 1 秒客机时间。此前 `shift=3` 时每条推进 8 纳秒，1.25 亿条指令就能推进 1 秒。这里同时计入用户程序和内核执行的指令。`align=off` 允许虚拟时钟走在宿主时钟前面。宿主执行这些指令需要多久，取决于处理器性能、模拟开销和宿主调度。
- **客机所有处理器都在等待。** `sleep=off` 允许虚拟时钟直接前进到下一个定时事件。比如脚本调用 `sleep 1`，如果客机没有其他可运行任务，宿主可能很快就能看到脚本继续执行。磁盘读写仍由宿主处理，虚拟时钟前进一秒并不会使宿主磁盘也完成一秒钟的工作。

`-rtc base=utc,clock=vm` 让虚拟实时时钟（Real-Time Clock，RTC）按协调世界时（Coordinated Universal Time，UTC）设置初始日期和时间，此后跟随虚拟时钟。BoarOS 的单项监督器用单调时钟 `CLOCK_MONOTONIC` 计算经过的时间。调整日期或时区无法改变这段等待期限。

例如，若一个程序连续执行 5 亿条指令，客机计时会从 4 秒降到 1 秒。若程序改为持续发送数据直到客机计时满 10 秒，在处理器始终忙碌的条件下，它可以执行的指令数就会增加到原来的四倍，宿主机可能要花更长时间才跑完。在比较 `cyclictest` 的唤醒延迟、`lmbench` 的单次操作耗时或 `IOzone` 的吞吐量时，应同时注明 QEMU 的计时参数。测试程序用客机时间计算速率，评测平台用宿主时间决定还能继续运行多少项。

#### 整机预算、单项期限和程序内部计时

| 计时者 | 从何时开始、等待什么 | 初赛兼容分支的处理 |
| --- | --- | --- |
| 平台评测程序 | 从客机启动起计算整机耗时，所有测试组共用预算 | 线上预算为 7,200 秒宿主时间，本地参考框架的配置见[第 1.1 节](#11-运行环境约束) |
| BoarOS 的 [LTP 单项监督器](../../tests/oscomp/case.c) | 从准备子进程开始，等待该项退出，覆盖程序启动和文件系统准备等工作 | 默认期限为 180 客机秒，`if-mtu-change.sh` 单独使用 2700 客机秒，到期先请求退出，再给 2 秒清理和输出摘要 |
| LTP 的 C 测试框架 | 用 `alarm()` 监视测试进度。收到框架的进度通知后重新计时，一项测试可以有多个计时阶段 | [LTP 组入口](../../tests/oscomp/init.sh)设置 `LTP_TIMEOUT_MUL=3`，将默认超时余量从 30 秒放宽到 90 秒，再加上测例声明的运行时长 |
| LTP 的公共脚本 `tst_test.sh` | 启动计时辅助进程，等待脚本设定的期限 | 默认 300 秒乘以 3 得到 900 秒。对采用此默认值的脚本，外层 180 秒监督会先到期 |
| `libc-test` 的 `runtest.exe` | 启动子程序后等待它结束，默认最多等 5 个客机秒 | 执行器独立计时，LTP 的超时倍率对它无效。[`clocale_mbfuncs` 的单项期限与复测结果](#24-libc-test-的执行环境与字符转换测试超时) |

#### 磁盘同步与网络测试的超时原因

**同步写入要等宿主返回设备完成记录。** 在开头的 `lftest` 中，每轮同步都可能让客机进入空闲状态。这里有两道独立的期限。LTP 在用户态限制测试等待时间，放宽到 90 秒后，四组都能按原工作量完成 100 次写入和同步。块设备驱动原先还给单次请求设置了 30 秒期限。如果驱动仅凭客机时钟到期就复位设备，仍在处理的请求也会失败。初赛兼容分支在块设备启用中断后，等待设备报告请求结果。有已提交的请求时，驱动还会每隔约 1 毫秒客机时间复查完成队列。复查时若请求仍未完成，驱动继续保留缓冲区并等待。启动早期的轮询仍保留原有期限。[块设备完成与等待机制](../modules/oscomp-compat.md#客机的计时与宿主机的磁盘操作)

**前一项退出后，测试分区可能仍被占用。** `fallocate06` 与 `fanotify01` 共用辅助盘分区 `/dev/vdb3`。前者超时时，测试框架的父进程可能先退出，子进程仍在等待磁盘写入完成。后者在检查文件通知前需要先格式化这个分区。如果此时还有进程持有旧挂载，格式化工具就会因设备忙而退出。

监督器为每项建立独立的挂载命名空间。最后一个持有者退出后，内核还要写回脏页、提交日志，才能把分区交给下一个使用者。若格式化工具在这段清理期间请求阻塞式独占打开，内核会等清理结束后重新检查设备归属。

**固定等待时间也会影响测例选择。** `if-updown.sh` 和 `if-route-addlarge.sh` 仅发包间隔就需要约 99.8 秒客机时间，原先 90 秒的外层期限不足以完成全部检查。放宽外层期限后，两个脚本都能执行完整流程。评估它们占用多少整机预算时，应从宿主记录的起止时刻计算。[发包次数和间隔](#6-ltp-跳过表与分类统计)

#### 怎样从日志判断超时原因

先在同一测例的开始和结束标记之间寻找最早的异常，再核对退出状态与[判分摘要](#怎样读-ltp-日志)。要比较两种时钟，可以在宿主收到 `BOAROS-CASE START` 和 `BOAROS-CASE END` 时分别记录时间。两次记录之差是宿主从串口观察到的耗时，结束行中的 `elapsed_ms` 则是监督器在客机中测得的毫秒数。

- `BOAROS-CASE TIMEOUT seconds=180` 由外层监督器打印。`Test timeouted, sending SIGKILL!` 来自 LTP 的 C 测试框架。同一项重复打印后者，表示框架正在重试终止操作。若此前已有部分检查完成，应按实际输出的 `Summary:` 计分。
- `/dev/vdb3 is mounted; will not make a filesystem here!` 表示格式化被拒绝。应向前查找上一次挂载该分区的测例及其退出过程。
- `0h 0m 0s` 和 `1193046h 28m 15s` 是两类运行环境异常。前者来自 LoongArch 脚本解释器读取局部变量失败，后者来自 RISC-V 测例与运行库传递浮点返回值的约定不同。解决方法分别是选用 Dash 和匹配正确的 musl 动态装载器，详见[脚本计时](#loongarch-上的零秒超时来自脚本解释器)和[浮点返回值](#risc-v-上的异常超长时限来自浮点调用约定)。

---

## 2. 测例行为与判分差异

一次检查从测试程序准备参数开始，经过 C 库和内核，最后由判分程序读取输出。下面几个例子中，影响得分的环节各不相同。

### 2.1 `basic` 的 `test_brk` 截断问题

- **平台结果。** 在 `pre-20250615` 初赛发布盘上，BoarOS 多次评测的结果一致。RISC-V 和 LoongArch 各有 glibc、musl 两组，每组 `test_brk` 满分 3 分，实际都得到 1 分。**四组各丢 2 分，合计稳定丢失 8 分。**
- **内核接口与 C 库包装**。在 64 位 RISC-V 和 LoongArch 上，Linux 原始系统调用 `brk` 的编号为 214。内核接受请求时返回新的堆顶虚拟地址，因地址范围非法或内存可用资源限制拒绝调整时返回原地址。等待内存映射写锁被中断时可返回 `-EINTR`。glibc 的 `int brk(void *addr)` 调用内核后比较返回地址与请求地址，再交付 `0` 或 `-1`，并在返回 `-1` 时设置 `errno=ENOMEM`。musl 1.2.5 的同名接口直接返回 `-1` 并设置 `errno=ENOMEM`。 [Linux 手册](https://man7.org/linux/man-pages/man2/brk.2.html#NOTES) · [Linux 内核实现](https://github.com/torvalds/linux/blob/master/mm/mmap.c) · [glibc 源码](https://github.com/bminor/glibc/blob/glibc-2.39/sysdeps/unix/sysv/linux/brk.c#L30-L43) · [musl 1.2.5 源码](https://git.musl-libc.org/cgit/musl/tree/src/linux/brk.c?h=v1.2.5)
- **两个 C 库目录共用同一份测试程序。** `basic` 调用的是测例自己编写的 `brk` 包装函数。构建规则把 `basic/user/lib/` 编入 `ulib` 并链接到测例。测例里的 `syscall(SYS_brk, addr)` 由同一目录的宏展开，经架构代码进入内核。两张初赛盘按架构各自检查时，`/glibc/basic/brk` 与 `/musl/basic/brk` 内容完全相同，`brk` 函数定义在可执行文件内。用于传递原始系统调用结果的函数应保留完整机器字，例如返回 `long`。 [测例构建规则](https://raw.githubusercontent.com/oscomp/testsuits-for-oskernel/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/basic/user/CMakeLists.txt) · [测例的系统调用宏](https://raw.githubusercontent.com/oscomp/testsuits-for-oskernel/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/basic/user/lib/syscall.h)
- **测例源码与已发布二进制的实际问题**：
  - 在 `pre-20250615`（`4b40ee92`）的 `basic/user/include/unistd.h:41` 与 `basic/user/lib/syscall.c:196-199` 中，测例错误地将直接封装系统调用 `214` 的函数声明并定义为返回 32 位（4字节）有符号整数 `int`：
    ```c
    /* pre-20250615 (4b40ee92): basic/user/lib/syscall.c:196-199 */
    int brk(void *addr) {
        return syscall(SYS_brk, addr);
    }
    ```
    [上游在 2025 年 6 月 18 日的修正](https://github.com/oscomp/testsuits-for-oskernel/commit/a9acdc214a833b57bf6674c1fea5a9f181862959)将包装函数的返回类型改为 `void *`。6 月 15 日发布的两张初赛盘仍保留旧程序。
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
  - **截断发生在下一次请求之前。** 下表是本地跟踪发布程序时记录的一组地址。`cur_pos` 虽然是能保存完整指针的 `intptr_t`，接到的已经是包装函数截断后的结果。程序想把堆顶提高 64 字节，实际送入内核的地址却落到了堆起点以下。内核保留原堆顶，测例再次查询时就读到了同一个值。

    | 架构 | 内核返回的堆顶 | 包装函数交给测例的值 | 测例下一次请求的地址 |
    | --- | --- | --- | --- |
    | RISC-V 64 | `0x3564c2e000` | `0x64c2e000` | `0x64c2e040` |
    | LoongArch 64 | `0x557d6a210000` | `0x6a210000` | `0x6a210040` |

    这两次采样的低 32 位都能表示成正数，高位仍已丢失。即使把 `printf` 的 `%d` 换成能显示完整地址的格式，也无法补回在函数返回时丢掉的高位。
  - 官方判分器 [judge_basic-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_basic-glibc.py) 第 73–91 行匹配这三行输出并执行三项断言：`len(data) >= 3`（得 1 分）、`a1 + 64 == a2`（得 1 分）、`a2 + 64 == a3`（得 1 分）。当截断后的非法地址被内核拒绝时，仅第 1 条断言成立，后两条增量比较失败，从而每个组合丢失 2 分。
- **堆边界检查仍然保留。** 内核只能根据进程提交的地址决定能否调整堆顶。放宽检查既找不回已经丢失的高位，也会让其他程序提交的越界地址得到错误处理。我们保留了堆边界检查，接受这 8 分的损失。初赛使用测试盘上的原程序。[本地诊断工具](../../tests/oscomp/user_runtime_probe.py)在副本中临时替换两种架构各自的截断指令，用来对照系统调用返回值与下一次请求地址。

### 2.2 `BusyBox` 的 `kill` 测例

- **现象与调用链**。发布盘执行的命令和判分器内置清单使用了不同的条目名称。
  - `pre-20250615:scripts/busybox/busybox_cmd.txt` 第 23 行为 `sh -c 'sleep 5' & ./busybox kill $!`（`$!` 展开为最近后台子进程 PID；未指定信号时默认发送 `SIGTERM(15)`）。
  - `busybox_testcode.sh` 第 14–24 行执行 `eval "./busybox $line"` 后输出 `testcase busybox sh -c 'sleep 5' & ./busybox kill $! success`。
  - 官方判分器 [judge_busybox-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_busybox-glibc.py) 第 62–74 行先用正则 `testcase (.+) (\bsuccess\b|\bfail\b)` 收集所有已输出条目——因此实际命令行 **`busybox sh -c 'sleep 5' & ./busybox kill $!`** 被匹配并**记 1 分**；随后再核对内置清单 `cmds`（第 27 行为旧条目 `kill 10`，其中 `10` 是进程号 PID `10`、默认发送 `SIGTERM`），因为串口输出里没有 `testcase busybox kill 10 success`，判分器额外补录一条 **`busybox kill 10`** 并记 **0 分**。另 `busybox_cmd.txt` 第 18 行的 `printf "abc\n"` 不在内置 `cmds` 中，按实际输出直接计分。
- **BoarOS 处理**：按测试盘原 `busybox_testcode.sh` 执行，兼容层不改动 `busybox_cmd.txt` 或输出文本。

### 2.3 LTP 测例断言与版本差异

有些测例专门给系统调用传入错误参数，检查内核能否拒绝请求。读到 `passed unexpectedly`（调用意外成功）时，我先核对测例构造的错误条件是否真的成立。开头三个例子分别取决于标准输入来自哪里、C 库怎样传参，以及内核版本怎样定义这个参数。

#### 标准输入也有所属的文件系统

[`open_by_handle_at02`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/open_by_handle_at/open_by_handle_at02.c) 的七条检查中，初赛四组都只有 `stale-dfd` 失败。程序用文件句柄重新打开一个文件，预期内核报告 `ESTALE`（指定的文件系统无法解析这个句柄），实际却成功打开了它。

文件重命名后，原来的路径可能已经找不到它。应用可以事先取得文件句柄，以后凭句柄再次打开这个对象。句柄要交给相应的文件系统解释。比如两块 ext4 盘都可能有编号为 100 的索引节点，单凭这个编号无法确定要打开哪块盘上的文件。测例先分配用于保存句柄的缓冲区，再进行下面两次调用。

```c
name_to_handle_at(AT_FDCWD, "test_file", valid_fhp, &mount_id, 0);
int fd = open_by_handle_at(0, valid_fhp, O_RDWR);
```

第一行用 `AT_FDCWD` 指定从当前工作目录查找 `test_file`，将句柄写入 `valid_fhp` 指向的缓冲区，并通过 `mount_id` 返回挂载编号。第二行要求以读写方式打开文件。它的第一个参数是**已打开的文件描述符**。内核根据这个描述符找到挂载实例，再尝试解析句柄。这里传入的 `0` 指进程的标准输入。

测例假定标准输入和测试文件分属不同的文件系统。常见的 Linux 系统把设备文件系统 `devtmpfs` 挂在 `/dev`，控制台节点位于 `devtmpfs`，而测试文件位于 ext4。拿着 ext4 的句柄去另一个文件系统查找，内核就会返回 `ESTALE`。

[初赛启动脚本](../../tests/oscomp/init.sh)直接在根盘上创建 `/dev/console`，再用 `exec </dev/console` 把它设为标准输入。**控制台负责收发字符，存放控制台节点的却是根盘 ext4。** 测试文件也在这块盘上，描述符 0 恰好选对了文件系统。

我在每个架构上分别用同一份发布程序对照 Linux 和 BoarOS，保持测试文件在根盘上，只改变标准输入。两种架构、两种 C 库的结果一致。

- **同一台控制台，改变节点的位置。** 在根盘创建控制台节点时，两边都成功打开了目标文件，测例通过 6 项。改用独立挂载的 `devtmpfs` 中的控制台节点时，控制台的主、次设备号仍是 5 和 1，两边却都返回 `ESTALE`，通过全部 7 项。
- **换成普通文件作为标准输入。** 选择根盘上的文件时，两边都能打开目标文件。选择 `/dev/shm` 下独立的 tmpfs 文件时，两边都返回 `ESTALE`。

用 `fstat(0, &st)` 可以区分这两种身份。`st.st_dev` 标识存放节点的文件系统所在设备，字符设备节点的 `st.st_rdev` 则标识它所代表的设备。我们还对成功打开的文件核对了设备号和索引节点号，确认打开的就是原文件。要稳定测试失效句柄，测例可以显式打开另一文件系统中的目录，把得到的描述符传给 `open_by_handle_at()`。初赛仍沿用原来的标准输入。[Linux 如何选择挂载](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/fs/fhandle.c#L176) · [BoarOS 如何取得挂载](../../fs/files/path.c#L747) · [文件句柄校验](../../fs/vfs.c#L9777)

#### C 库把零长度请求改成了读取一个字节

[`readlinkat02`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/readlinkat/readlinkat02.c) 和 [`readlink03`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/readlink/readlink03.c) 都检查读取符号链接时的错误处理。假设 `symlink_file` 指向 `test_file`，正常读取会把链接中保存的文字 `test_file` 复制到用户缓冲区。测例给了一个有效缓冲区，却把允许写入的字节数设为零。

```c
char buf[256];
readlinkat(dir_fd, "symlink_file", buf, 0);
readlink("slink_file_2", buf, 0);
```

第一条调用从 `dir_fd` 指向的目录开始查找，第二条从当前工作目录开始查找。两者都期望返回 −1，并把 `errno` 设为 `EINVAL`（参数无效）。`readlinkat02` 日志里的 `NULL` 是打印模板中的固定文字。真正检查无效地址的是 `readlink03` 的另一项，它传入 `(char *)-1` 和非零长度，预期得到 `EFAULT`（用户地址不可访问）。

两架构的 glibc 组都把长度 0 传给了内核，零长度检查通过。反汇编两架构实际加载的 musl 运行库后，可以看到另一种处理方式。musl 在栈上留出一个字节，把临时地址和长度 1 交给内核。内核成功读出一个字节后，musl 丢弃它，向调用者返回 0，表示没有向原缓冲区写入数据。于是测例看到调用成功，两个 musl 组的这两项检查各少一分。

#### 同一个标志值，在新旧内核中的含义不同

[`fsmount02`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/fsmount/fsmount02.c) 先用 `fsopen()` 建立文件系统配置对象，再用 `fsconfig()` 指定设备并创建文件系统实例。此时 `fd` 指向准备好的配置对象。接下来，测例每次只改一个参数，检查 `fsmount()` 能否识别错误。

```c
fsmount(-1, FSMOUNT_CLOEXEC, 0);
fsmount(fd, 0x02, 0);
fsmount(fd, FSMOUNT_CLOEXEC, 0x100);
```

第一行的描述符 −1 无效，内核返回 `EBADF`。第三行的 `FSMOUNT_CLOEXEC` 要求在成功执行新程序时自动关闭返回的描述符，错误在第三个参数，`0x100` 不是有效的挂载属性，内核返回 `EINVAL`。两项都符合预期。

第二行用 `0x02` 代表未知标志，期望得到 `EINVAL`。仓库采用的 [Linux 接口定义](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/include/uapi/linux/mount.h#L113)已经将这个值分配给 `FSMOUNT_NAMESPACE`。具备权限的调用者可以据此创建一个以新挂载为根的挂载命名空间，取得指向该命名空间的描述符。[Linux](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/fs/namespace.c#L4532) 和 [BoarOS](../../fs/mount_context.c#L605) 都支持这一用法。测例在五种文件系统上重复这三项检查，因此每组有 10 项通过、5 项报告意外成功。

#### 同样拒绝过深的嵌套，错误码却不同

[`epoll_ctl04`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/epoll_ctl/epoll_ctl04.c) 先让第一个 epoll 实例监视管道的读端，再让第二个实例监视第一个，如此逐级建立五个实例。管道有数据可读时，就绪通知可以沿这条链向外传播。内核限制嵌套深度，以控制一次事件需要通知多少层。

测例再创建第六个实例，调用 `epoll_ctl(new_epfd, EPOLL_CTL_ADD, epfd, &events)`。`EPOLL_CTL_ADD` 要求把第五个实例 `epfd` 加入新实例的监视集合，`events.events = EPOLLIN` 表示关注可读事件。此时六个实例之间有五层嵌套，超过了四层上限。

测例期望 `EINVAL`。参考 [Linux](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/fs/eventpoll.c#L2610) 和 [BoarOS](../../fs/files/epoll.c#L545) 都用 `ELOOP` 表示监视关系成环或嵌套过深。这里的链没有形成环，触发的是深度限制。四组日志中的 `expected EINVAL: ELOOP (40)` 说明添加操作已被拒绝，失败的是最后的错误码比较。

#### RISC-V 上申请写权限后，映射记录里还会出现读权限

[`mmap04`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/mmap/mmap04.c) 把同一页分别映射为不同权限，然后读取 `/proc/self/maps`，逐字符比较映射权限。以其中一项为例，测例先预留两页地址空间，再从第二页开始建立一页新的映射。

```c
mmap(addr1 + pagesize, pagesize, PROT_WRITE,
     MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
```

`PROT_WRITE` 请求写权限，`MAP_FIXED` 指定替换该地址原有的映射。`MAP_ANONYMOUS` 让这页内存独立于普通文件，因此文件描述符填 −1，偏移填 0。`MAP_PRIVATE` 表示私有映射。测例期望看到 `-w-p`，四个位置依次表示可读、可写、可执行和私有映射。RISC-V 实际显示 `rw-p`。

RISC-V 普通页表不能用“可写、不可读”的组合表示普通数据页。支持影子栈的扩展还会用这个组合标记专门保存返回地址的页面。[Linux 的 RISC-V 实现](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/arch/riscv/include/asm/mman.h#L16)因此把写权限请求登记为读写权限。[BoarOS](../../mm/mm.c#L389)采用相同规则。只写、写且可执行两种请求又各分私有和共享两种映射，所以 RISC-V 的两个 C 库组各有四处字符串不同，均通过 10 项。

LoongArch 上，BoarOS 在虚拟内存区域记录里保留应用请求的权限，建立页表时再按硬件要求处理。两组都通过 14 项。测例比较的是映射记录中的权限字符串。要验证处理器是否允许读取这页内存，还需要让程序实际读一次。

#### LoongArch 的 16 KiB 页无法按 4 KiB 的间隔搬移

[`mremap06`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/mremap/mremap06.c) 在文件映射的四个等长区间开头分别写入字符 `0`、`1`、`2`、`3`。它先将第二段搬到第四段的位置，再搬回来，检查前三段的数据是否仍是 `0`、`1`、`2`。其中两轮还会把相邻区间改为只读，检查相邻映射权限不同时搬移是否仍然正确。

关键是每段有多大。[测例头文件](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/include/lapi/mmap.h)在构建时根据可用头文件选择共享内存挂接的对齐粒度 `SHMLBA` 或运行时页大小 `getpagesize()`。反汇编 LoongArch 盘上的 musl 程序，第一次搬移使用的实际参数相当于：

```c
mremap(buf + 4096, 4096, 4096,
       MREMAP_MAYMOVE | MREMAP_FIXED, buf + 12288);
```

`MREMAP_MAYMOVE` 允许改变地址，`MREMAP_FIXED` 要求搬到最后一个参数指定的位置。BoarOS 在 LoongArch 上使用 16 KiB 基础页。即使起点 `buf` 已经按页对齐，偏移 4,096 和 12,288 字节的两个地址仍落在同一页内部。普通页表的一个表项映射一整页，无法只把页内的第二个 4 KiB 区间挪到第四个区间。内核因而在[检查源地址对齐](../../mm/mm.c#L8131)时就会拒绝请求。

这份程序在第一次搬移时报告 `TBROK`（测试中断），没有执行后面的数据校验。LoongArch glibc 和 RISC-V 两组都通过了三轮检查。

#### `statx11` 要用设备属性核对直接读写的对齐要求

应用以 `O_DIRECT` 打开块设备进行直接输入输出时，用户缓冲区的起始地址、设备上的读写偏移和传输长度都可能受到对齐限制。[`statx11`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/statx/statx11.c)从两个渠道取得同一台设备的要求，再比较结果。

**先找设备属性。** 初赛提供的测试分区是 `/dev/vdb3`。分区与整盘共用请求队列，所以测例要从 `/sys/block/vdb/queue/` 读取属性。它先尝试分区名 `vdb3`，找不到就从末尾去掉一个字符，再试 `vdb`。如果没有在 `/sys` 挂载 sysfs，或者整盘也缺少相应属性，循环会一直删到空串，再向数组起点之前写入一个字节。这个缺陷发生在准备阶段。

**再查内核返回的对齐信息。** 测例调用 `statx(AT_FDCWD, "/dev/vdb3", 0, STATX_DIOALIGN, &buf)`。这里使用绝对路径，起始目录参数 `AT_FDCWD` 不影响查找。`STATX_DIOALIGN` 请求直接读写的对齐信息。程序先检查 `buf.stx_mask` 中是否包含这一位，随后才比较两个字段。

- `stx_dio_mem_align` 表示用户缓冲区地址的对齐字节数。设备的直接存储器访问（Direct Memory Access，DMA）属性 `dma_alignment` 用位掩码表示同一约束。例如按 512 字节对齐时，低 9 位必须为零，对应掩码 511，因此测例用字段值减 1 再比较。
- `stx_dio_offset_align` 表示偏移和传输长度的对齐字节数。测例将它与设备的逻辑块大小 `logical_block_size` 比较。

**三份程序停在字段比较之前。** 制盘时，只有 LoongArch glibc 的构建环境检测到了相应的结构体字段，编译进了这两条断言。它们均通过。RISC-V 两份程序和 LoongArch musl 程序在检查结果掩码之后，只能进入编译时保留的 `TCONF` 分支，打印 `glibc statx struct miss stx_dio_mem_align field`。这句提示中的 `glibc` 是固定文字，musl 版本也会打印。要让这些程序真正比较字段，需要用包含相应定义的头文件重新编译。

#### `mremap05` 的通过标记和实际校验结果

[`mremap05`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/mremap/mremap05.c#L123-L148) 除了检查非法标志、地址未对齐和区间重叠，还会在搬移映射后读取目标地址的第一个字节，确认它仍然等于搬移前写入的 `0x1`。源码在这里把两个分支都标成了通过。

```c
if (*(t->ret) == 0x1)
    tst_resm(TPASS, "%s value OK", t->msg);
else
    tst_resm(TPASS, "%s value failed", t->msg);
```

因此读日志时要看 `value OK` 还是 `value failed`。四组中，每组的两次搬移都打印了 `value OK`。它在初赛中得零分的原因是采用了旧版 LTP 的逐条输出格式，没有初赛判分程序读取的 `Summary:`，所以即使每次校验都正确，也不会产生原始分。

### 2.4 `libc-test` 的执行环境与字符转换测试超时

初赛盘上的 `libctest_testcode.sh` 先运行 `./run-static.sh`，再运行 `./run-dynamic.sh`。这两份脚本分别列出静态和动态链接程序要执行的检查。排查时，先看串口有没有打印相应子项的 `START` 标记。连这行都没出现，先查脚本能否启动。已经出现 `START`，随后才报告 `[timed out]`，说明执行器已经开始等待子程序。

#### 两份脚本怎样启动

`run-static.sh` 和 `run-dynamic.sh` 的开头就是测试命令，缺少 `#!/bin/sh` 这样的解释器声明。直接调用 `execve()` 执行这类文本文件时，内核会返回 `ENOEXEC`（无法识别可执行文件格式）。接下来能否运行，取决于发起调用的命令解释器是否会自行读入并解释这份文件。

[兼容脚本](../../tests/oscomp/libctest-hook.sh)在 `/tmp` 中生成一份外层脚本 `libctest_testcode.sh` 的副本，只改其中启动子脚本的两行。以 glibc 组为例，切换到 `/glibc` 目录后，下面两条命令让 BusyBox 直接解释测试盘上的原文件。

```sh
/glibc/busybox sh ./run-static.sh
/glibc/busybox sh ./run-dynamic.sh
```

musl 组相应使用 `/musl/busybox`。两个子脚本中的 `clocale_mbfuncs` 命令如下。

```sh
./runtest.exe -w entry-static.exe clocale_mbfuncs
./runtest.exe -w entry-dynamic.exe clocale_mbfuncs
```

[`runtest.exe`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/libc-test/src/common/runtest.c) 用 `-w` 指定承载测试函数的程序，最后一个参数是要执行的函数名。这两条命令都沿用执行器默认的 5 秒等待上限。

#### 指令计时下的 5 秒等待期限

官方评测环境改用 `-icount shift=3` 后，我们在本地用相同的计时参数复测了 `clocale_mbfuncs`。RISC-V 和 LoongArch 各有 glibc、musl 两组，每组又分静态和动态两种程序。原先能执行到结束的这八个程序，都报了 `FAIL clocale_mbfuncs [timed out]`。

[这项测试](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/libc-test/src/functional/clocale_mbfuncs.c)先检查 C 区域设置下单字节与宽字符之间的转换，再遍历从 `0` 到 `0x10ffff` 的 1,114,112 个编码值。程序会在先前建立的映射表中查找每个编码。对于表中没有的字符，它还要检查转换函数会不会错误地接受这些字符。

执行器启动子进程后，调用 `sigtimedwait(&set, 0, &(struct timespec){timeoutsec, 0})` 等待子进程状态变化。`set` 中只有 `SIGCHLD`，`timeoutsec` 默认为 5。等待到期后，执行器调用 `kill(pid, SIGKILL)` 终止子进程。在 [`shift=3` 的计时方式](#icount)下，单核连续执行 6.25 亿条客机指令就用完了这 5 秒。测试还在遍历字符编码，执行器已经结束了这次检查。

#### 从临时延长等待到恢复默认时限

在 `shift=3` 的环境下，我曾给这两条命令加上 `-t 30`，让执行器最多等 30 个客机秒。八次检查都能执行到结束。两架构的 musl 静态和动态程序全部通过，glibc 的四个程序仍然报告高位字节转换失败。这与引入指令计时前的结果一致。

平台改用 `shift=1` 后，单核在 5 个客机秒内能连续执行 25 亿条指令，是此前的四倍。我用测试盘上的原命令复测，八次检查都在默认期限内结束，因此撤掉了 `-t 30`。

读日志时，`[timed out]` 表示执行器等到期限后终止了子程序。`[status 1]` 表示子程序自行退出，报告检查失败。例如 glibc 的日志中，`mbrtowc()` 转换字节 `0x80` 时就已经报告错误。继续延长等待时间也不会改变这个结果。

### 2.5 `libcbench` 缺少字符编码数据时仍会打印耗时

初赛盘上，glibc 的两项字符转换测试只用了不到半毫秒，musl 却用了几百毫秒。最初让我起疑的是，两个函数都要处理十几万个字节的数据，连续做 50 轮。即使两个 C 库的实现差别很大，也很难解释近千倍的耗时差距。

#### 计时已经开始，字符转换还没有开始

[`b_utf8_bigbuf` 和 `b_utf8_onebyone`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/libc-bench/utf8.c) 使用相同的输入。前者通过 `mbstowcs(wbuf, buf, 500000)` 一次转换整串字符，后者反复调用 `mbrtowc(&wc, buf + j, 4, &st)`，每次读出一个宽字符，再按本次消耗的字节数前进。

这两个函数在构造输入之前，都要先让 C 库按 UTF-8（8 位 Unicode 转换格式，8-bit Unicode Transformation Format）解释多字节字符。第一步是调用 `setlocale(LC_CTYPE, "C.UTF-8")`。`LC_CTYPE` 只选择字符分类和转换规则。若设置失败，程序还会尝试其他几个区域名称，最后用 `nl_langinfo(CODESET)` 查询实际生效的字符编码。

```c
if (strcmp(nl_langinfo(CODESET), "UTF-8")) return -1;
```

两张初赛盘都缺少 glibc 在这里要读取的区域设置数据。即使 `libc-bench` 已经静态链接了 C 库，字符分类和转换所用的数据仍可以存放在程序外部。glibc 没有切换到所需的编码，函数就在上面这一行返回了。musl 在相同环境下能够使用内置的 UTF-8 支持，继续执行转换。

[计时程序](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/libc-bench/main.c)在调用前读时钟，调用后直接打印耗时。

```c
clock_gettime(CLOCK_REALTIME, &tv0);
bench(params);
print_stats(tv0);
exit(0);
```

这里没有检查 `bench(params)` 的返回值。找不到合适的字符编码时，串口仍会打印一条正数耗时，主要是尝试加载区域数据所用的时间。[初赛判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_libcbench-glibc.py)按 `time:` 后的数字计分，提前结束反而使这两项各自接近 2 分。

#### 补齐数据后，原程序执行了全部转换

我在 RISC-V 和 LoongArch 上分别用同一份发布程序对照 Linux 和 BoarOS。先按测试盘原有环境运行，再让 C 库能从默认目录找到 `C.utf8`。对照可执行文件的反汇编和模拟器记录的指令，两种内核上的 glibc 程序都从字符集检查后直接返回，补齐数据后才进入分配缓冲区和转换字符的循环。musl 两项的耗时前后接近。

[制盘程序](../../tests/oscomp/local_disks.py)把构建环境中的 `/usr/lib/locale/C.utf8` 目录复制到辅助盘。[启动脚本](../../tests/oscomp/init.sh)将它链接到两种架构使用的默认查找位置 `/usr/lib/locale/C.utf8` 和 `/usr/lib64/locale/C.utf8`。任何用户程序都可以自行选择该区域设置。原盘的 `libcbench_testcode.sh` 仍直接执行 `./libc-bench`。两项计时随之增加，得分降低，我们保留了这份数据，让测量覆盖完整的字符转换工作。

这里的 `C.utf8` 是一套数据文件。`locale` 则是用来查询区域设置的命令，依赖这条命令的[其他脚本](#缺少命令时先看最早的报错)仍可能因找不到命令而退出。前一节的 `clocale_mbfuncs` 检查默认 C 区域下的转换规则，它也不会因为安装了另一套可选数据而自动改变所用的字符编码。

---

## 3. 直接遍历目录会漏掉上游规定的启动条件

上游 LTP 用 `runtest/*` 清单指定启动命令，有些工作程序还要由主控进程提供输入或停止信号。初赛[遍历脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/scripts/ltp/ltp_testcode.sh)对 `ltp/testcases/bin/*` 逐一检查 `[ -f "$file" ]`。只要路径指向普通文件，脚本就尝试无参数执行它。由此会遇到下面几种情况。

1. **命令行参数会改变工作量**
   - **`proc01`** 的上游命令是 `proc01 -m 128`。参数限制从 `/proc` 下单个文件读取的数据量，单位是 MiB。无参数运行会失去这个限制，遇到很大的虚拟文件时可能耗尽时间预算。
   - `openfile` 默认使用 10 个线程和 10 个文件，`-t <线程数>` 和 `-f <文件数>` 可以修改这两个值。无参数时程序也能运行。它沿用旧版 `tst_resm` 输出格式，缺少判分所需的 `Summary:`，因此在 [跳过表](../../tests/oscomp/ltp-skips.tsv)中归入缺少摘要的类别。
   - `ebizzy` 让多个线程并发分配内存。`-t <线程数>` 和 `-S <秒数>` 指定并发程度和持续时间。它报告性能数据，初赛判分程序需要的 `Summary:` 不在输出中。
   - **`mknod07`、`recvfrom01`、`mincore01`** 在[上游系统调用清单](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/runtest/syscalls)中本来就按无参数方式运行。遇到准备阶段报错，需继续查实际失败的调用。
2. **被当成命令的测试数据 `sched_datafile`**
   - [构建规则](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/sched/sched_stress/Makefile#L21-L22)调用 `tools/make-file.sh "$@" 1200010`，生成包含 1,200,010 个字母 A 的文件，供 `sched_stress.sh` 读取。去掉执行权限后它仍是普通文件，照样满足 `-f` 条件。兼容分支在[跳过表](../../tests/oscomp/ltp-skips.tsv)中将它标为 `scheduler-input-data-not-executable`。
3. **主程序负责给辅助程序传参和建立通信环境**
   - 控制组脚本调用 `tst_cgctl require` 准备控制器，调用 `tst_cgctl cleanup` 清理环境。直接运行 `tst_cgctl` 时，程序收不到要执行的子命令。
   - `getrusage03` 启动 `getrusage03_child` 时会传入参数。单独启动子程序时，参数个数不足，程序会打印 `argc is %d, expected more than two` 并退出。
   - `creat07` 通过环境变量 `LTP_IPC_PATH` 告诉子进程在哪里找到用于同步的共享内存。单独启动 `creat07_child` 时缺少这条路径，程序在 `tst_reinit()` 初始化阶段就会退出。
   - 这三个程序单独运行时很快就会退出。初赛仍按原顺序执行它们。
4. **有些程序会一直等待主控进程的输入或停止信号**
   - 例如，`racer_*` 和部分控制组工作进程要等主控程序发出停止信号。另一些程序从标准输入读取启动指令。初赛逐个启动这些程序时，主控进程没有运行，子程序可能一直等到监督器终止它，也可能在读到输入结束后报错。
   - [ltp-hook.sh](../../tests/oscomp/ltp-hook.sh) 与 [ltp-case.sh](../../tests/oscomp/ltp-case.sh) 读取 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv)，跳过这些需要主控进程的独立入口。

---

## 4. 构建依赖、架构差异与 C 库行为

### 4.1 编译时缺少开发库与运行时缺少共享库

同样是“缺库”，有时把文件放到辅助盘就能解决，有时却必须重新编译测试程序。区别在于，**发布盘里的可执行文件是否已经包含要检查的那段代码**。

#### 制盘时没有编入的检查

LTP 的构建脚本 `configure` 会试着用目标架构的头文件和库编译、链接一段小程序。检查失败时，一些测例仍然能编译成可执行文件，但运行后只会打印缺少依赖的提示，报告 `TCONF`（缺少测试条件）并退出。此时即使给客机装上共享库，也没有代码去调用它。

**异步读写。** `io_setup01` 原本要为异步输入输出（Asynchronous Input/Output，AIO）创建执行上下文。制盘时，构建脚本没有同时找到 `libaio.h` 和库中的 `io_setup` 符号，测试主体被排除。兼容分支在[跳过表](../../tests/oscomp/ltp-skips.tsv)中将它标为 `published-without-libaio`。直接调用同一内核接口的 `io_setup02` 仍然执行。

**文件访问权限。** `acl1` 要检查文件的访问控制列表。构建时没有检测到配套的开发库 `libacl`，因此没有定义 `HAVE_LIBACL`。程序会打印 `The acl library was missing upon compilation.`，随后退出。

**用户命名空间中的进程权限。** `userns01` 要核对没有建立映射的用户和组编号，以及子进程获准使用和当前生效的权限。`userns06` 要检查不同身份的子进程调用 `execve()` 后，哪些权限还能保留。两者都用 `libcap` 比较进程能力集合。制盘时对 `sys/capability.h` 和 `cap_compare()` 的检查没有通过，构建系统未定义 `HAVE_LIBCAP`。四组程序都打印 `TCONF: System is missing libcap`，以状态 32 退出，尚未检查内核的用户命名空间行为。[构建检查](https://github.com/linux-test-project/ltp/blob/20240524/m4/ltp-cap.m4) · [`userns01` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/containers/userns/userns01.c) · [`userns06` 源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/containers/userns/userns06.c)

**通过 Netlink 切换路由。** `route-change-netlink-dst.sh`、`route-change-netlink-gw.sh` 和 `route-change-netlink-if.sh` 分别测试修改目的网络、网关和出口接口。脚本负责准备网卡，真正向内核发出路由请求的是同一个辅助程序 `route-change-netlink`。

构建这个辅助程序需要用 `libmnl` 构造和解析 Netlink 消息。制盘时未检测到所需的库和头文件 `libmnl/libmnl.h`，构建系统没有定义 `HAVE_LIBMNL`。所以即使日志已经显示网卡配置完成，紧接着仍会出现 `TCONF: libmnl library and headers are required`。四组中这三个脚本原定的 10,000 次切换均未开始，各得 0 分。[构建检查](https://github.com/linux-test-project/ltp/blob/20240524/m4/ltp-libmnl.m4) · [辅助程序源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/stress/route/route-change-netlink.c)

要恢复上述检查，制盘者需要为相应架构和 C 库准备开发包，重新运行构建检查，再编译测例或它调用的辅助程序。

#### 原程序能在运行时加载的库

以 glibc 的线程取消为例。程序可以正常启动，直到调用 `pthread_cancel()`，glibc 才需要加载 `libgcc_s.so.1`，以便在线程退出时沿调用栈执行清理。发布盘的 `/glibc/lib/` 中缺少这个文件。我们把与目标架构匹配的共享库放在辅助盘的 `/boaros-tools` 目录里。[单项启动脚本](../../tests/oscomp/ltp-case.sh)把这个目录加到 glibc 组的 `LD_LIBRARY_PATH` 中。动态装载器按这个路径找到库后，原来的程序就能继续运行。

### 4.2 架构原生系统调用与旧版接口差异

1. **64 个 `*_16` 遗留 16 位身份系统调用测试**：
   - 在较老的 32 位 Linux 架构（如 x86-32、ARM32）上，`uid_t`/`gid_t` 早期只有 16 位（`__kernel_old_uid_t`），后来新增了 32 位系统调用并保留了两套系统调用号；而 **RV64 与 LA64 自引入起仅支持 32 位身份原语**（如 `getuid(174)`、`setuid(146)`、`getgid(176)`、`setgid(144)`、`setresuid(147)`、`setresgid(149)` 等），通用 syscall 表（`references/linux/scripts/syscall.tbl`）根本不存在 16 位旧系统调用号。
   - 上游 LTP 的 `compat_tst_16.h` 宏在检测到架构未定义 16 位系统调用号时直接调用 `syscall(__LTP__NR_INVALID_SYSCALL)` 或返回 `ENOSYS`（`38`），测试打印 `TCONF` 不加分却仍需要执行进程加载与清理。
   - `getegid02_16` 虽然文件名带有 `_16`，实际调用的却是 `geteuid()` 和 `getegid()`，通过 175 号和 177 号系统调用取得有效用户编号和有效组编号。因此初赛仍运行这个程序。
2. **RISC-V 盘上的 `futex_waitv01` 没有调用内核**
   - `int futex_waitv(struct futex_waitv *waiters, unsigned int nr_futexes, unsigned int flags, struct timespec *timeout, clockid_t clockid)` 是 Linux 5.16 引入的多地址原子等待接口。
   - BoarOS 在两个架构上都实现了 449 号系统调用。RISC-V 盘上的程序在构建时没有识别出这个编号，运行后直接打印 `syscall(%d) __NR_futex_waitv not supported on your arch` 并报告 `TCONF`。LoongArch 盘上的程序会发起实际调用。
3. **`getrlimit03`（LTP 自带 `loongarch.in` 错列 `getrlimit` / `setrlimit`）**：
   - [BoarOS 的系统调用分派](../../kernel/syscall/dispatch.c#L559-L564)在 RISC-V 和 AArch64 上提供 `getrlimit`（163）与 `setrlimit`（164）。LoongArch 原生接口使用 `prlimit64`（261），例如 `syscall(SYS_prlimit64, 0, resource, NULL, &limit)` 查询本进程的指定资源限额。C 库对应的函数原型如下。
     ```c
     int prlimit(pid_t pid, int resource, const struct rlimit *new_limit, struct rlimit *old_limit);
     ```
   - LTP `20240524` 的 `include/lapi/syscalls/loongarch.in` 列出了 `getrlimit 163` 和 `setrlimit 164`。因此 `getrlimit03` 在 LoongArch 上尝试调用 163 号入口，得到 `ENOSYS`（没有这个系统调用）。

### 4.3 `sigwaitinfo()` 和 `sigtimedwait()` 被信号中断后的行为

`sigwaitinfo()` 和 `sigtimedwait()` 都使用 137 号系统调用。下面的调用对应第一个子项的无限期等待。

```c
long sig = syscall(SYS_rt_sigtimedwait, &uthese, &uinfo, NULL, 8UL);
```

`uthese` 是等待的信号集合，`uinfo` 接收取到的信号信息。第四个参数为 `NULL` 时没有等待期限，传入 `struct timespec` 的地址时则按给定的相对时长等待，超时后报告 `EAGAIN`。最后的 `8UL` 是这两个架构上内核信号集的字节数。

发布盘中的 `sigwaitinfo01` 和 `sigtimedwait01` 都把空信号集交给 C 库，且在第一项测试中以无限等待方式调用。子进程发送 `SIGUSR1`，父进程执行信号处理函数，测例期待 C 库随后以 `EINTR` 返回。musl 的 `sigtimedwait()` 收到 `EINTR` 后再次等待，`sigwaitinfo()` 也使用这层封装。空信号集没有可以消费的信号，重复等待直到测例框架的内部计时器到期。两种架构上的 Linux 和 BoarOS 使用发布盘原版 musl 程序均复现，glibc 对应项目分别通过 9 条和 11 条断言。RISC-V 和 LoongArch 的 musl 组跳过这两项，两架构的 glibc 组继续运行原版测例。 [LTP 信号等待公共代码](https://github.com/linux-test-project/ltp/blob/20240524/libs/libltpsigwait/sigwait.c) [musl 信号等待封装](https://github.com/ifduyue/musl/blob/v1.2.5/src/signal/sigtimedwait.c)

---

## 5. 测例运行所需的账户、工具和内核信息

权限测试需要一个可以切换到的普通用户，文件系统测试需要可供格式化的分区，网络测试还要确认服务端已经开始监听。缺少其中任何一项，测试程序都可能在准备阶段退出。判断内核是否缺少某项能力，先要查明测例执行到了哪一步。

### 5.1 权限测试需要能查到的用户和组

`umount03` 的目标是验证普通用户卸载文件系统时，内核会不会拒绝请求。测试程序以特权身份启动，先调用 `getpwnam("nobody")` 查出普通用户的编号，再调用 `seteuid(pw->pw_uid)` 切换有效用户身份，最后才执行 `umount(MNTPOINT)`。这时卸载失败且 `errno` 为 `EPERM`（权限不足），这条断言才算通过。

两张初赛盘都缺少 `/etc/passwd` 和 `/etc/group`。第一步查不到 `nobody`，程序就无法切换身份。`linkat02` 也要先取得该用户的身份，才能检查没有目录访问权限时创建硬链接是否失败。

`setfsgid03` 遇到同类问题时的表现不同。它从组号 1 开始反复调用 `getgrgid(gid)`，找不到就把组号加一，直到找到一个已有的非零组号。没有组记录时，测试会长时间停在查找循环里，还没有调用 `setfsgid(gid)` 设置文件访问时使用的组身份。

[启动脚本](../../tests/oscomp/init.sh)在可写根盘的 `/etc/passwd` 中补上缺少的 `root`（用户号 0）和 `nobody`（用户号 65534）。如果 `/etc/group` 不存在，脚本建立 `root`、`daemon` 和 `nogroup` 三条记录，组号依次为 0、1 和 65534。账户文件提供名字与编号的对应关系，内核根据进程实际持有的身份和权限决定是否允许操作。

### 5.2 测试脚本依赖的命令和选项

有的脚本需要测试盘没有的命令，有的能找到同名命令，运行时却发现 BusyBox 的精简版本不认识所需选项。[制盘程序](../../tests/oscomp/local_disks.py)把额外工具放在辅助盘的只读分区。客机将它挂载到 `/boaros-tools`，[单项启动脚本](../../tests/oscomp/ltp-case.sh)为需要这些工具的程序调整命令搜索路径 `PATH`。各工具的版本和安装位置见[工具分区清单](../modules/oscomp-compat.md#工具分区提供什么)。

#### `df01.sh` 要从命令输出中取出数字

脚本用 `stat -f $TST_MNTPOINT --printf=%b` 读取文件系统的总块数，再用 `--printf=%f` 读取空闲块数。`-f` 表示查询挂载点所在的文件系统，`--printf` 让命令只打印指定字段。脚本据此计算已用空间，再与 `df` 报告的用量比较。

测试盘上 BusyBox 的 `stat` 不认识 `--printf`，`df` 也缺少 `-T`、`-x`、`-P` 等选项。命令解析参数时就会报错，脚本拿不到可供比较的数字。辅助盘提供 GNU Coreutils 的 `stat` 和 `df`，两条命令都从当前挂载的文件系统查询数据。

#### `sendfile01.sh` 在传输前先确认服务端就绪

脚本在后台启动 `testsf_s`，随后反复执行 `ss -ltp`。`-l` 只列出监听套接字，`-t` 选择传输控制协议（Transmission Control Protocol，TCP），`-p` 显示占用套接字的进程。脚本要在同一行中找到预定端口和服务端进程名，才会启动客户端。缺少 `ss` 时，测试在准备阶段就会停止。

工具盘上的 `ss` 通过内核的 `NETLINK_SOCK_DIAG` 接口查询套接字状态，再从 `/proc/<pid>/fd` 找到持有套接字的进程。确认监听成功后，客户端才请求文件。传输结束后脚本调用 `diff` 比较原文件和收到的副本。

#### 归档、文件识别和临时账户

- `ar01.sh` 用 `ar` 调整归档中各个文件的顺序，还要用 `date` 解析 `next day` 这样的相对日期。`nm01.sh` 用 `nm` 列出符号，再用 GNU Awk 的 `gensub()` 去掉地址前多余的零，以便比较不同格式的输出。
- `file01.sh` 用 `readelf -h /bin/sh` 读取可执行文件头，再用 `file` 识别多种样本。识别文件格式所需的特征数据库与 `file` 一起放在工具盘上。
- `add_key05` 用 `useradd` 创建临时账户，使测试用户的密钥用量可以单独统计。测例读取 `/proc/key-users`，核对密钥数量和占用字节数是否符合配额限制，结束后用 `userdel` 和 `groupdel` 清理账户和组。

#### 缺少命令时，先看最早的报错

部分网络脚本在启动时检查 `locale`，找不到就报告 `TCONF`。磁盘配额测试也会检查 `quotacheck`。即使装上这条命令，仍需要内核和目标文件系统支持磁盘配额，测例才能完成检查。

`ldd01.sh` 则会继续往下执行。日志先出现 `ldd: not found`，随后才报告没有找到预期的共享库和 glibc 版本信息。脚本最终记录了两条失败。由于列出共享库依赖的命令根本没有运行，这两条失败都无法说明被检查的程序实际链接了哪些库。

### 5.3 文件系统测试使用的独立分区

`mkfs01` 需要创建文件系统，`fanotify22` 则需要主动破坏一处元数据，检查内核能否报告文件系统错误。为此，[引导配置](../../tests/oscomp/prepare.py)将辅助盘的第三分区交给 LTP，设置 `LTP_DEV=/dev/vdb3` 和 `LTP_DEV_FS_TYPE=ext4`。这块分区容量为 2 GiB，测例可以重新格式化它，根盘上的程序和只读工具分区仍可继续使用。测例结束后，[设备释放脚本](../../tests/oscomp/ltp-device.sh)确认分区已经卸载，留给下一项使用。

辅助盘提供 `mke2fs` 和 `debugfs`。启动脚本在 `/bin` 中建立工具链接，用 `MKE2FS_CONFIG=/boaros-tools/mke2fs.conf` 指定格式化时使用的配置文件。

`fanotify22` 用 `debugfs -w` 修改测试分区的元数据，再检查内核发现损坏后能否通知监听进程。下面是[测例源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/ltp-full-20240524/testcases/kernel/syscalls/fanotify/fanotify22.c)中建立监听的两次调用。

```c
fd_notify = SAFE_FANOTIFY_INIT(FAN_CLASS_NOTIF | FAN_REPORT_FID, O_RDONLY);
SAFE_FANOTIFY_MARK(fd_notify, FAN_MARK_ADD | FAN_MARK_FILESYSTEM,
                   FAN_FS_ERROR, AT_FDCWD, MOUNT_PATH);
```

第一次调用创建通知组。`FAN_CLASS_NOTIF` 让进程接收通知，`FAN_REPORT_FID` 指定用文件句柄标识对象。`O_RDONLY` 是事件文件的只读打开标志。第二次调用为整个文件系统添加监听标记，只订阅文件系统错误事件 `FAN_FS_ERROR`。测例将 `MOUNT_PATH` 定义为相对路径 `test_mnt`，`AT_FDCWD` 指示内核从进程当前工作目录开始查找这个挂载点。

### 5.4 影响计时的脚本解释器和运行库

#### LoongArch 上的零秒超时来自脚本解释器

LTP 公共脚本 `tst_test.sh` 把默认期限存入局部变量 `sec`，再调用 `_tst_multiply_timeout sec`。这里传入的是变量名，计时函数需要从调用者的作用域中取出它的值。发布盘的 BusyBox `hush` 在这一步读到空值，计算出的期限变成了零。

计时辅助程序 `tst_timeout_kill` 随即打印超时提示并调用 `kill(-pid, SIGTERM)`。负号表示向编号为 `pid` 的进程组发信号。脚本进程号与监督器建立的进程组号可能不同。若日志紧接着出现 `No such process`，说明目标进程组不存在，脚本仍可继续执行并输出摘要。

[单项入口](../../tests/oscomp/ltp-case.sh)在 LoongArch 上为 184 个脚本名称选择工具分区中的 Dash，覆盖两个 C 库目录的绑定挂载、网络、控制组等脚本。Dash 能正确读取局部变量，默认 300 秒乘以 `LTP_TIMEOUT_MUL=3` 得到 900 秒。外层监督器独立计时，默认在 180 秒时请求终止。

#### RISC-V 上的异常超长时限来自浮点调用约定

发布盘的 `/musl/lib/libc.so` 采用软浮点调用约定，`lftest` 等程序采用双精度硬浮点调用约定。调用约定是应用二进制接口（Application Binary Interface，ABI）的一部分，规定了函数从哪些寄存器接收参数、把结果放到哪里。用 `readelf -h` 查看两份文件的 `Flags` 字段，可以分别看到 `soft-float ABI` 和 `double-float ABI`。

例如，设置 `LTP_TIMEOUT_MUL=3` 时，测试框架调用 `strtod("3", &end)` 将字符串转换为双精度浮点数。软浮点库把结果放入整数寄存器 `a0`，而硬浮点程序从浮点寄存器 `fa0` 取值。此时 `fa0` 仍保存着先前传入的单精度下限 `0.099`，高 32 位全为 1。测试程序将这 64 位解释为双精度数时，得到的是非数（Not a Number，NaN）。乘以 30 后结果仍是非数，RISC-V 的 `fcvt.wu.s` 指令将它转换为 32 位无符号整数时得到最大值 4,294,967,295。

用同一份 `lftest` 在 Linux 和 BoarOS 上都能复现异常的 `1193046h 28m 15s`。装载匹配的库后，两边都按 30 秒乘以 3 得到 90 秒。

初赛启动脚本按程序请求的动态装载器路径选择运行库。`/lib/ld-musl-riscv64.so.1` 指向工具盘中的硬浮点库，`/lib/ld-musl-riscv64-sf.so.1` 继续指向发布盘的软浮点库。可以用 `readelf -l` 查看程序请求的路径。

### 5.5 内核配置查询（`/proc/config.gz`）

启动脚本挂载 `/proc` 后，LTP 可以通过 `zcat /proc/config.gz` 查看这份内核的构建配置。以 [`userns02`](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/containers/userns/userns02.c) 为例，`CONFIG_USER_NS=y` 是进入测试的前提。父进程创建处于新用户命名空间的子进程，写入用户和组编号映射，再通知子进程继续执行。子进程分别检查 `geteuid()` 和 `getegid()` 是否返回 100。[进程文件系统](../modules/procfs.md)

### 5.6 IPv4 组播脚本的驱动登记与命令包装

- **内建模块清单**：Linux 网络测例（如 `mcast-group-multiple-socket.sh`）通过检查 `/lib/modules/$(uname -r)/modules.builtin` 确认内核是否编入了虚拟以太网对（Virtual Ethernet Pair，`veth`）驱动。启动脚本在运行时登记已编入内核的 `veth`，避免测例因找不到文件误判内核不支持。
- **创建网卡和恢复网络设置。** 测试盘 BusyBox `ip` 会忽略 `ip link add name <接口> type veth peer name <对端>` 中的对端接口名，BusyBox `sysctl` 缺少 `-b`（仅输出裸值）选项；[命令适配脚本](../../tests/oscomp/ltp-net-tools.sh) 保留脚本指定的对端接口名，并让 `sysctl -b` 只打印参数值。这样脚本才能按名称找到对端网卡，并在结束时把原值写回。
- **组播测试需要同时打开大量套接字。** `mcast-group-multiple-socket.sh` 先调用 `ulimit -n 4000`，要求进程能够同时打开 4,000 个文件描述符。BoarOS 将每个进程的文件描述符硬上限（`RLIMIT_NOFILE`）设为 8,192。脚本提高软上限后，还要逐个创建套接字并加入组播组。[IPv4 组播实现](../modules/kernel-network.md)
- **`mc_commo.sh` 依赖的命令选项。** 该脚本调用 `netstat -ng`（`-n` 数字显示、`-g` 组播成员表）与 `ps -w`；发布盘 BusyBox 的 `netstat` 不支持 `-g`、`ps` 不支持 `-w`，在参考 Linux 与 BoarOS 上使用同一发布盘均直接报参数错误并以状态 `1` 退出（无 `Summary:`）（[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/multicast/mc_commo/mc_commo.sh)）。

---

## 6. LTP 跳过表与分类统计

[glibc 判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-glibc.py)和 [musl 判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_ltp-musl.py)都从 `Summary:` 提取 `passed`，但我们没有把缺少摘要的文件全部跳过。例如 `mremap05` 和 `tst_cgctl` 单独执行时很快就退出，仍保留在遍历流程中。对长时间等待外部控制、缺少运行条件或耗时过长的程序，再按具体原因决定是否列入[跳过表](../../tests/oscomp/ltp-skips.tsv)。

普通测例因为耗时长而进入跳过表前，先用同一发布程序和相同的设备、文件系统及工作量对照 Linux。若差距来自 BoarOS，先修复并复测，再用修复后的耗时和得分评估。固定时长的压力负载及入口、工具、摘要缺失等情况按实际原因记录。

当前[跳过表](../../tests/oscomp/ltp-skips.tsv)共记录 **184 个测例名**。前三列分别是完整文件名、上游路径和跳过原因。第四列限定 C 库，第五列限定处理器架构。对应列留空时，匹配该列的所有取值。

两张初赛盘逐项核对后，实际命中情况如下。

| 架构与目录 | 遍历的文件数 | 适用的规则 | 实际命中文件 | 留给监督器执行的文件 |
| --- | ---: | ---: | ---: | ---: |
| 两架构各自的 `/glibc` | 2,840 | 178 | 178 | 2,662 |
| RISC-V `/musl` | 2,820 | 184 | 181 | 2,639 |
| LoongArch `/musl` | 2,820 | 180 | 177 | 2,643 |

musl 目录没有 `cpuset_cpu_hog`、`cpuset_mem_hog` 和 `cpuset_memory_test`，所以少命中三条。最后一列只计算遍历到末尾时能交给监督器的文件数。实际完成了多少项要查结束标记，通过了多少条断言要查摘要。

下面按规则的主要原因统计，同一条规则只计一次。

| 入表的直接原因 | 项数 | 范围 |
| :--- | ---: | :--- |
| 调用方式或工作目录 | 37 | `fs_racer_*.sh` 等 9 个工作脚本需要主控程序。另有 6 个控制组脚本需停止信号、12 个工作程序需父控、客户端或信号、5 个压力子程序需主控终止、3 个入口需管道输入。其余两项是被直接执行的输入文件 `sched_datafile` 和从 C 库目录找不到相对路径辅助程序的 `memcg_test_4.sh`。 |
| 发布盘和 C 库环境 | 15 | 11 个网络文件系统（Network File System，NFS）测例缺 `exportfs` 或 `nfsstat`。另有 `mc_commo.sh` 依赖 BusyBox 缺少的选项、`io_setup01` 发布构建缺少 `libaio`、两项信号测例依赖 glibc 返回 `EINTR` 的行为。信号两项的规则仅适用于 musl。 |
| 压力或大量重复的回归负载 | 17 | 含下方列出的存储、内存、进程、并发回归和网络压力用例。部分用例按设定时长持续施压，部分按大量操作次数或资源规模推进。 |
| 组播查询停滞 | 4 | RISC-V 的 musl 组执行 `mcast-queryfld01.sh` 至 `mcast-queryfld04.sh` 时，加入组播组后未按预定时间结束。其余组合继续执行。 |
| 测试分区仍被占用 | 1 | `fallocate06` 写满分区期间可能触发内部超时。若子进程仍持有挂载，下一项可能在旧挂载开始清理前就请求独占分区。 |
| 缺计分摘要 | 44 | 37 个旧格式测例和辅助脚本、5 个只输出旧格式结果的浮点程序、2 个基准程序。包括 `diotest3`、`diotest5`、`openfile`、`mc_member.sh`、`mmap2`、`mmstress`、`sched_stress.sh`、`ebizzy` 和 `hackbench`。程序可能执行成功，判分器仍以可识别的摘要为准。 |
| 旧应用二进制接口（Application Binary Interface，ABI） | 64 | RISC-V 与 LoongArch 的原生 64 位系统调用表省略了 16 位身份接口。这些程序使用旧入口。通过 C 库调用现行接口的 `getegid02_16` 继续执行。 |
| 交换区与测试分区的复用 | 2 | `swapon01` 创建大文件并施加内存压力，`swapon03` 逐个启用交换文件直到达到数量上限。两项适合在独立运行盘上验证。核对错误码的 `swapon02` 仍随常规流程执行。 |

交换区的生存期由整个系统管理。调用 `swapon()` 的进程即使退出，其他进程的页面也可能仍保存在这个文件里。正常结束时，测例调用 `swapoff()` 读回页面并释放文件，随后才能卸载文件系统。在按指令计时的环境中，创建大文件和多次同步可能耗尽测例内部的等待时间。若进程在启用交换区后被强制终止，文件仍被内核占用。下一项测例尝试卸载或重新格式化同一分区时便会遇到设备忙。只切换挂载命名空间也无法解除这种占用。

下列 17 项压力负载适合单独运行。判断固定时长测例是否适合初赛时，要区分脚本规定的客机等待时间和占用的宿主评测时间。采用指令计时后，客机空闲时可以跳到下一次定时事件，持续发包期间则仍需执行协议处理。

- 存储与内存 9 项。反复写满文件系统的 `fs_fill`，并行执行直接读写的 `dio_append`、`dio_sparse`、`dio_truncate`，反复映射或分配内存的 `mmap1`、`mmap3`、`mallocstress`、`mmapstress01`，以及共享内存压力程序 `shm_test`。`fs_fill` 要等待写入触发空间不足，测例自身的 300 秒运行期限超过监督器的默认期限，另需准备和清理时间。`dio_truncate` 让多个子进程并发读取，父进程反复通过 `O_DIRECT` 写入并截断文件，两种内核的原版测例均在监督期限内未完成。
- 调度、进程和并发回归 7 项。`memcg_test_3`、`inotify09`、`starvation`、`fork14`、`keyctl02`、`cve-2016-7117`、`timerfd_settime02`。这些程序通过长循环、大规模映射或并发操作检查旧缺陷是否再次出现。例如，`cve-2016-7117` 检查批量接收与关闭套接字并发发生时的资源管理。它依赖的原始单调时钟查询 [`clock_gettime(CLOCK_MONOTONIC_RAW, &ts)`](../../kernel/syscall/time.c#L156) 已经可用。单核模拟环境中，两个线程要反复校准操作间隔，耗时较长，因此这项压力测试单独安排。
- 网络压力 1 项。 `mcast-pktfld02.sh`。

| 测例 | 工作内容、报告和初赛处理 |
| :--- | :--- |
| `if-updown.sh` | 将接口关闭后重新开启 100 次，每 5 次执行 `ping -I <接口名> -c 500 -s 56 -i 0.01 <对端地址>`。每次发送 500 个带 56 字节数据的回显请求，相邻请求间隔 10 毫秒。20 场检查的发包间隔合计约 99.8 秒，另需配置接口和处理回显报文。当前四组均运行此项。 |
| `if-route-addlarge.sh` | 逐条加入 100 条路由，每加入 5 条检查一次连通性，期间运行后台传输控制协议（Transmission Control Protocol，TCP）流量。与 `if-updown.sh` 使用相同的发包间隔，20 场检查共需约 99.8 秒客机时间用于间隔等待。两项在 LoongArch 上均由工具分区中的 Dash 解释。 |
| `mc_member.sh` | 检查接收进程退出后的组播成员状态。每轮针对 20 个组播地址各启动两个辅助进程，启动后各等待 5 秒，轮末再等待 60 秒。默认两轮的显式等待共需 520 秒。脚本的旧版 `tst_exit` 清理后直接退出，判分器读取的 `Summary:` 缺失，原始分为 0。正式初赛跳过此项。 |
| `mmap2` | 无参数时只执行一轮，创建并同步 128 MiB 文件，再共享映射、改写、同步和解除映射。程序完成后直接以状态 0 退出，缺少判分器读取的 `Summary:`，原始分为 0。初赛按文件名跳过此项。 |
| [`shmat1`](https://github.com/linux-test-project/ltp/blob/20240524/testcases/kernel/mem/mtest06/shmat1.c) | 主线程设置 24 小时闹钟，反复创建三个线程，分别负责连接和分离共享内存段、写入和读取。启动时打印的 1000 次是每批线程的循环次数。主线程等三个线程结束后会再创建一批。程序逐次打印操作结果，缺少判分器读取的 `Summary:`，因此在初赛中跳过。 |
| `if-mtu-change.sh` | 脚本切换 100 次接口的最大传输单元（Maximum Transmission Unit，MTU），每次用四种长度检查回显。每种长度发送 500 个包，间隔 0.01 秒，仅发包间隔就需要约 1996 客机秒。监督器为这项保留 2700 客机秒，覆盖接口配置、发送、等待应答和清理。LoongArch 使用 Dash 执行脚本，使计时函数能读取脚本设定的期限。 |
| `mmstress` | 对并发缺页、内存映射及进程创建和退出执行六项压力检查。`tst_resm(TPASS, ...)` 逐项报告通过，最后调用旧版 `tst_exit()`，没有判分器读取的 `Summary:`。六项全部通过且进程以 0 退出时，原始分仍为 0。正式初赛跳过此项。 |
| `mcast-pktfld02.sh` | 逐个为 20 个组播组准备接收套接字和后台发送进程。每个发送进程运行 10 秒，脚本启动完最后一组后再等待 10 秒，然后清理。发送阶段有重叠，整项还包括接口配置、端口查询和进程启动。通过时输出 `Summary:` 和 `passed 1`。初赛按网络压力负载跳过此项。 |
| `mcast-queryfld01.sh` 至 `mcast-queryfld06.sh` | 先建立组播成员，再持续 10 秒发送组播查询。六项覆盖通用查询、指定组的查询和指定组与来源的查询，并分别使用单套接字和多套接字。Linux 对照六项均输出 2 条通过断言。仅在 RISC-V 的 musl 组跳过前四项，后两项在四组均运行。 |

### 6.1 逐项执行、超时与后台进程清理

- **每组只读一次跳过表。** 如果每个程序启动前都用 `awk` 查一次表，一组就要额外创建数千个进程。`ltp-hook.sh` 在组开始时选出适用于当前架构和 C 库的规则，生成一段按完整文件名匹配的 `case` 语句。之后由正在遍历目录的命令解释器直接判断是否跳过。
- **等待退出与摘要输出**。单项限时启用且进程文件描述符可用时，正常运行和超时后的宽限期都通过该描述符等待退出通知。这样测例一退出，监督器就可以回收进程，无需等下一轮定时检查。单项期限到达时，监督器先发 `SIGTERM`，给测例最多 **2 秒**执行清理并输出 `Summary:`，仍未退出才发 `SIGKILL`。进程描述符等待不可用时，监督器改为间隔检查退出状态。[单项监督器说明](../modules/oscomp-compat.md#基于-pidfd-的单项超时监督与孤儿清理)
- **后台进程的影响**。组播和路由重定向脚本退出后留下的后台进程可能继续占用资源，拖慢后续测例。兼容入口为这类脚本启用孤儿进程接管与清理。[单项监督器说明](../modules/oscomp-compat.md#基于-pidfd-的单项超时监督与孤儿清理)

---

## 7. `final-2026` 阶段测例与判分细节说明

我们使用 2026 年全国赛线上决赛的公开镜像验证兼容性，也用 BuildStorm 的大型 Rust 编译任务定位性能问题。比如 Cargo 反复查询依赖文件时，内核会多次经过相同的目录前缀。我们沿着这些查询检查目录项复用，又通过编译器读取映射文件时的缺页记录检查相邻页能否成批装入。[路径查找与缓存](../performance.md#四虚拟文件系统virtual-file-systemvfs与-ext4-优化)

准备 LoongArch 运行环境时，我们还用[独立的随机数启动测试](../../tests/userland/rng.py)检查了没有固件种子的情形。早期装载程序时，内核可能漏掉辅助向量中的 `AT_RANDOM` 条目，glibc 在进入 `main()` 前读取它指向的 16 字节时访问了空地址。原版 BuildStorm 运行时保留了固件种子，故障是在这个独立测试中复现的。修复提交 `f16982fd` 修改了[各架构共用的程序装载代码](../../kernel/elf_image.c)，每次装载都提供这 16 字节，同时保留 `getrandom()` 对可信熵的等待条件。

`final-2026` 独立于 `pre-20250615` 测例盘，对应上游 `oscomp-testsuits` 的 `final-2026` 阶段（[README.md](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/README.md) 第 91、149 行与脚本 `buildstorm_testcode.sh` / `cagent_testcode.sh`），BoarOS 以原生全功能配置（`-smp 8 -m 8G`）在 `/dev/vda` 公共根镜像上直接执行：

### 7.1 BuildStorm（大型 Rust 工程交叉构建压测）

- **执行命令与计时边界**：[buildstorm_testcode.sh](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/scripts/buildstorm_testcode.sh) 在 `-smp 8 -m 8G` 下按顺序执行工具链检查（`rustc --version && cargo --version`）、最小工程试编（`/tmp/minibuild`）与 `tg-xtask` 预编译（`cargo build -p tg-xtask`）；以上三步均在**正式计时之前**完成。随后的正式编译计时段以脚本读取两次 `/proc/uptime`（`T0`、`T1`）为界，执行完整命令 `timeout 14400 cargo xtask arceos build -p arceos-helloworld --arch "$AXARCH"`（其中 `AXARCH` 按 `uname -m` 取 `riscv64` 或 `loongarch64`）。
- **决赛说明和判分程序对 LoongArch 核数的要求不同。**
  - 上游文档 [README.md](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/README.md) 第 91 行写明要求 `-smp 8 -m 8G`。
  - 但官方判分器 [judge_buildstorm-glibc.py](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/judge/judge_buildstorm-glibc.py) 第 47 行的核数常量写为 `EXPECTED_CORES = {"riscv64": 8, "loongarch64": 12}`。在 LoongArch 上若以 8 核启动，第 103–105 行会在标准错误与备注字段追加一条 `WARN: ...` 警告提示，但**不会将构建时间或通过分数清零**。
  - 总分 180 分由 4 项独立组成：`buildstorm env toolchain`（8 分，校验工具链可用性）、`buildstorm env minibuild`（12 分，最小工程试编）、`buildstorm compile ok`（40 分，完整编译成功）与 `buildstorm compile time`（120 分，依据实际编译耗时的分段/相对得分）。

### 7.2 CAgent（并发编程助手智能体评测任务）

- **测例行为与版本要求**。`cagent_testcode.sh` 依次检查运行环境与 10 个并发编程和构建子任务。其中的进程和运行时探针通过 `uname()`（系统调用编号 160）或 `/proc/sys/kernel/osrelease` 查询内核版本。BoarOS 的 `uname -r` 显示 `6.7.0-boaros`。 [决赛启动脚本](../../tests/oscomp/final-2026-init.sh)
- **各题分值与提前完成奖励。**
  - [judge_cagent-glibc.py](https://github.com/oscomp/testsuits-for-oskernel/blob/b5ec6ef8497e1818cbdec3b54bb722f036e57972/judge/judge_cagent-glibc.py) 第 9–20、41–56 行定义 10 个子任务：4 个 `Easy`（每个 `13.5` 分，限时 20 秒）、5 个 `Medium`（每个 `20.0` 分，限时 25–30 秒）与 1 个 `Hard`（`27.0` 分，限时 35 秒）；基础分为 `4×13.5 + 5×20.0 + 27.0 = 181.0` 分。
  - 若任务成功完成且耗时严格小于一半超时上限（`0 < elapsed_ms < timeout_ms / 2`），额外获得 `10%` 耗时奖励（`weight * 0.1`），即全满分总计 `199.1` 分（注：上游 `README.md` 第 33、55 行文字手算误将 Hard 含奖励写作 `30.6` 与总分 `200`，实际以判分脚本 `27.0 + 2.7 = 29.7`、总分 `199.1` 为准）。

---

## 8. 面向官方评测环境与测例套件的改进参考汇总

下面列出可以在制盘、运行和判分三个环节分别解决的问题。

| 所属范围 | 发现的具体问题 | 对评测准确性的影响 | 可行的完善建议 |
| :--- | :--- | :--- | :--- |
| **`basic` 的 `brk`** | 发布程序自带的包装函数用 `int` 返回 64 位堆顶地址，丢失高 32 位 | BoarOS 初赛四组各得 1/3 分，合计稳定丢失 8 分 | 用上游 `a9acdc21` 修正后的包装函数重新构建，并按指针宽度打印堆顶地址 |
| **`BusyBox` 判分清单** | `judge_busybox-glibc.py` 内置 `kill 10` 与 `busybox_cmd.txt` 的 `sh -c 'sleep 5' & ./busybox kill $!` 字符串不匹配 | 实际 `kill` 测试已通过并记 1 分，判分器仍额外生成一条 0 分的 `busybox kill 10` | 将判分器内置清单与 `busybox_cmd.txt` 保持同步 |
| **`libcbench` 字符转换** | 缺少 UTF-8 区域数据时，被测函数提前返回，执行器仍打印耗时 | 判分程序会把准备失败的时间当成转换耗时 | 制盘时提供区域数据，计时程序检查字符编码是否设置成功，并单独报告未执行的子项 |
| **`libc-test` 入口脚本** | `run-static.sh` 与 `run-dynamic.sh` 缺少 `#!` 解释器声明 | 直接调用 `execve()` 执行这两个文本文件会得到 `ENOEXEC` | 增加 `#!/bin/sh`，或分别运行 `sh ./run-static.sh` 和 `sh ./run-dynamic.sh` |
| **初赛指令计时** | 客机时钟与宿主时钟推进速度不同 | 测例内部可能提前超时，跨计时模式的吞吐和延迟读数也会改变 | 公布完整计时参数，使用相同配置生成性能参考值，并分别记录宿主整机耗时与客机单项超时来源 |
| **初赛随机数来源** | 启动命令缺少虚拟随机数设备 | 依赖此设备的内核需要另行准备启动种子，否则普通随机数请求可能等待就绪 | 在 RISC-V 和 LoongArch 启动命令中分别配置 `virtio-rng-device` 和 `virtio-rng-pci`，并指定宿主随机数来源 |
| **发布盘运行环境与构建依赖** | 盘内缺少账户、`libgcc_s.so.1` 和部分命令，制盘时还缺少 `libaio`、`libcap`、`libmnl` 开发库 | 前者影响程序启动和准备，后者会使编译器直接排除部分测试主体 | 为运行盘补齐账户、共享库和命令。为交叉编译环境安装目标架构开发库后重新构建受影响的测例 |
| **LTP 清理与计分** | 控制组清理失败时可能重复进入退出流程 | 同一测例的摘要被重复累加 | 测试框架应在清理完成后统一打印摘要，并避免清理错误再次触发同一清理流程。判分端可对重复摘要和异常退出提示复核 |
| **LTP 遍历方式** | `-f` 只检查普通文件，测试数据和需要主控进程的辅助程序也会被单独启动 | 部分程序缺少参数、输入或终止信号 | 按 `runtest/*` 清单启动测试，给需要的程序提供参数。若仍遍历目录，应明确排除 `sched_datafile` 和只能由主控程序启动的辅助项 |
| **LTP 断言与版本** | `mremap05` 用 `TPASS` 打印数值错误，`statx11` 可能将设备名裁成空串，`fsmount02` 和 `epoll_ctl04` 的预期与参考版本有差异 | 可能漏报数值错误、提前终止或误判返回值 | 修正结果标记，为设备名查找增加结束条件，按目标内核版本和架构核对标志、错误码与系统调用表 |
| **LoongArch 用户环境** | 盘内 musl 的四个调度入口直接报告 `ENOSYS`，BusyBox 的 `hush` 在计时函数中取不到外层局部变量 | 调度请求未进入内核。受影响的脚本会把期限算成零，计时辅助程序随即尝试向目标进程组发送终止信号 | 重新构建并核对四个调度入口，使用能正确解释 LTP 计时函数的命令解释器 |
| **IOzone 的统计口径** | 判分只取单进程最大值，其他进程可能提前停表 | 读者看不到完成固定总量所需的时间，也难以判断写入是否包含磁盘同步 | 记录文件系统和日志模式。可用 `-x` 关闭提前停表，另按整组实际完成量统计写入返回和全部同步完成时的吞吐 |
| **决赛文档和配置** | BuildStorm 判分器预期 LoongArch 使用 12 核，公开说明指定 8 核。CAgent 文档写满分 200 | 按说明运行会收到核数提示。按判分程序计算，CAgent 满分为 199.1 | 在启动说明和判分程序中采用同一核数，并按任务权重与奖励条件更新分值表 |
