# OSComp 官方测例分析、兼容边界与评测环境改进参考

初赛中，程序打印了通过信息，为什么最后得零分？同一份测例装在两个 C 库目录里，为什么会在同一个位置出错？这里从发布盘实际执行的命令出发，对照测例源码、系统调用和判分程序，说明我们怎样判断问题出在内核、运行环境还是测例本身。

初赛盘上，Linux 测试项目（Linux Test Project，LTP）的 glibc 目录有 2,840 个候选文件，musl 目录有 2,820 个。里面还有脚本、辅助程序和测试数据。我们没有逐一查完所有文件。尤其是有些程序在准备阶段就因缺少依赖退出，后面的检查还没有机会执行。下文分别注明判断依据，方便读者对照原程序复核。

双盘布局、启动种子、工具分区与单项监督器的工作过程见[比赛评测环境与启动流程](../modules/oscomp-compat.md)。

- **按评测组与专题快速导航**：[指令计时与超时](#icount) · [`basic`](#21-basic-的-test_brk-截断问题) · [`BusyBox`](#22-busybox-的-kill-测例) · [`libc-test`](#42-架构原生-abi-与-libc-test-入口脚本) · [`IOzone`](#14-iozone-计速窗口与调度配置) · [`iperf` / `netperf`](#13-iperf-官方六项测试命令与流量路径) · [`lmbench`](#15-lmbench-测量内容与采样设置) · [`LTP` 测例差异](#23-ltp-测例断言与版本差异) · [`LTP` 跳过表（187 项）](#6-ltp-跳过表与分类统计) · [`final-2026`](#7-final-2026-阶段测例与判分细节说明) · [评测环境改进参考](#8-面向官方评测环境与测例套件的改进参考汇总)

---

## 1. 评测运行环境与判分机制背景

### 1.1 运行环境约束

1. **运行环境与时间预算。** [本地初赛框架](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/run_qemu.py)用系统模拟器（Quick Emulator，QEMU）分别启动 RISC-V 64（RV64）和 LoongArch 64（LA64）客机。[固定配置](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/config.json)为每台客机分配单核、1 GiB 内存（`-smp 1 -m 1G`）和 3,600 秒整机预算。我们在 2026 年 11 至 12 月参加的线上评测采用 7,200 秒预算。两种环境都要从开机算起，前面各组的耗时会影响最后能运行多少项 LTP 测例。客机中测例的计时方式见[第 1.6 节](#icount)。
2. **启动时怎样取得随机数。** 初赛命令提供 `virtio-net` 网卡，缺少虚拟随机数设备 `virtio-rng`。启动程序 [seed.c](../../tests/oscomp/seed.c) 从 `/dev/vdb` 偏移 4,096 字节处的记录中读出 64 字节种子，将这个 4,096 字节的槽位写零，等待 `fsync(raw)` 成功后才向内核申报 256 位熵。下面节选种子记录校验通过后的关键步骤，`transfer` 的最后一个参数为 1 时执行写入。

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

[上游判分程序](https://github.com/oscomp/autotest-for-oskernel/tree/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge)按组解释串口输出。前 11 组来自初赛，最后一行是决赛公开镜像中的两道题。

下表的判分规则对应仓库固定的初赛框架。特别要注意 LTP 的两步计分。每项先按摘要里的 `passed` 计原始分。下面的对数公式用于[旧版框架汇总](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/postwork.py#L218-L244)，按 C 库合计两种架构的原始分后才换算。平台按总分统计时，直接看原始分即可。具体例子见[怎样读 LTP 日志](#怎样读-ltp-日志)。

| 测试组 | 官方串口识别方式 | 实际计分规则（依据上游判分脚本） | BoarOS 兼容处理入口 |
| :--- | :--- | :--- | :--- |
| `basic` | 解析自定义输出行与正则 | 每个子测例按固定输出格式/断言分项给分（如 `brk` 共 3 分） | 按原脚本运行；内核 `brk(214)` 返回 64 位堆顶地址 |
| `busybox` | 正则匹配 `testcase <cmd> (success\|fail)` | 匹配到的实际命令各计 1/0 分，同时把脚本未输出到的旧内置清单项另列为 0 分 | 按盘内 `busybox_testcode.sh` 原样运行 |
| `cyclictest` | 分别读取空闲和带负载时 1 个、8 个测量线程的延迟 | 每场对各线程报告的最大延迟求平均，另检查停止后台负载的标记 | `cyclictest_testcode.sh` |
| `libc-test` | 匹配 `Pass!` 与失败日志 | 逐项校验输出；盘内入口脚本缺 `#!` 时直接执行会返 `ENOEXEC` | [libctest-hook.sh](../../tests/oscomp/libctest-hook.sh) |
| `iozone` | 匹配各读写项表头下的数据行 | 仅解析 `Max throughput per process`（单进程最大吞吐） | [init.sh](../../tests/oscomp/init.sh) 调 `sched_rr_timeslice_ms=50` 并 `chrt -r 1` 运行（见第 1.4 节） |
| `iperf` | 匹配末尾 `receiver` 汇总行 | 解析单位为 `Mbits/sec` 或 `Gbits/sec` 的带宽（后者乘以 `1024`）；客机内连接 `127.0.0.1:5001` 走本机回环接口 `lo` | 按盘内 `iperf_testcode.sh` 原样运行（见第 1.3 节） |
| `libcbench` | 按函数名读取 `time:` 后的秒数 | 比较内存分配、字符串、线程、字符转换、标准输入输出和正则表达式等 27 项操作的耗时 | `libcbench_testcode.sh` |
| `lmbench` | 按子命令识别延迟、每秒操作数和带宽 | 延迟越低越好，操作数和带宽越高越好 | [24 条测量命令与窗口设置](#15-lmbench-测量内容与采样设置) |
| `lua` | 按脚本名识别运行结果 | 分别核对日期、文件、数值计算、排序和字符串等九个脚本 | `lua_testcode.sh` |
| `netperf` | 读取各场结果行末尾的数值 | 连续传输看吞吐，短请求看每秒完成的往返次数 | `netperf_testcode.sh` |
| `ltp` | 匹配 `RUN LTP CASE <name>`、`Summary:` 与 `FAIL LTP CASE <name> : <ret>` | **结束标记 `FAIL LTP CASE <name> : <ret>` 触发该项结算（缺少结束标记时结果表不录入该项），分值取自前面 `Summary:` 中的 `passed`，退出码 `<ret>` 不参与算分**。旧版汇总另做换算 | [ltp-case.sh](../../tests/oscomp/ltp-case.sh)、[ltp-hook.sh](../../tests/oscomp/ltp-hook.sh)、[ltp-device.sh](../../tests/oscomp/ltp-device.sh)、[ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) |
| `buildstorm` / `cagent` | `final-2026` 独立阶段镜像 | `BuildStorm` 按工具链/编译通过与耗时评分；`CAgent` 按 10 题基分与提前完成奖励评分 | [final-2026-init.sh](../../tests/oscomp/final-2026-init.sh) 与 [final.py](../../tests/oscomp/final.py) |

[旧版计分说明](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/LTP_SCORING.md)把汇总后的原始分限制在 0 至 10,000 之间，再按 `500 × log₁₀(1 + 9 × 原始分 / 10000)` 换算。评估单项运行成本时，我们直接对照该项的执行时间和通过断言数。跳过依据见[第 6 节](#6-ltp-跳过表与分类统计)。

#### 怎样读 LTP 日志

为什么串口里连正常退出的测例也写着 `FAIL`？[发布盘的遍历脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/scripts/ltp/ltp_testcode.sh)在每条命令返回后都会打印这行。下面这段示例中，最后一个 `0` 是程序的退出状态。要知道拿了几分，得往上找摘要。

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

#### 控制组测例为什么会反复打印同一份摘要

LTP 的控制组测例在统一层级中创建 `ltp` 子目录，并在下面建立各自的测试组。进程被强制终止后，独立的挂载命名空间可以回收挂载视图，已经创建的控制组仍然存在。如果 `ltp` 仍在向下分配内存控制器，下一项在根目录的 `cgroup.subtree_control` 中写入 `-memory` 时，内核会返回 `EBUSY`，表示下层仍在使用该控制器。

这个错误发生在第一份摘要打印之后。LTP 的 [`do_exit()`](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_test.c) 先输出摘要，再调用 [`tst_cg_cleanup()`](https://github.com/linux-test-project/ltp/blob/20240524/lib/tst_cgroup.c) 清理控制组。清理函数遇到致命错误会重新进入退出流程，再次打印摘要。此时测试目录已经删除，再次读取其中的 `cgroup.procs` 也会失败。日志中会出现多份 `passed` 相同、`broken` 逐次递增的摘要。判分器会累加这些数字，同一个通过断言因此可能被重复计分。

[初赛启动脚本](../../tests/oscomp/init.sh)在运行两组 LTP 前统一挂载 `cgroup2`，两组结束后再卸载。测试框架识别到现有挂载后，仍会执行原有断言并清理自己的测试组，根层级的控制器配置交由运行环境管理。

#### 为什么相近的分数可能对应很不一样的性能

以 [IOzone 判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py)为例，参考输出随脚本保存。评测时脚本解析本次串口输出，再与参考值比较。设某项有效吞吐与参考吞吐之比为 `r`。当 `0 < r < 1` 时得 1 分，当 `r ≥ 1` 时得 `2 − 1/r` 分，缺少有效结果时得 0 分。例如，参考吞吐为 100 时，实测 50 和 90 都得到 1 分，实测 200 得到 1.5 分。对于 `cyclictest` 等以延迟计分的项目，判分器用参考延迟除以实测延迟，耗时越小越好。

**`cyclictest` 为什么要测四场？** 脚本先执行下面两个命令，再启动 `./hackbench -l 100000000` 制造进程间通信负载，等待一秒后重复这两个命令。

```sh
./cyclictest -a -i 1000 -t1 -p99 -D 1s -q
./cyclictest -a -i 1000 -t8 -p99 -D 1s -q
```

`-t1` 和 `-t8` 指测量线程数，单核也可以有八个线程。`-a` 按可用处理器安排线程，`-p99` 请求实时优先级 99，`-D 1s` 指定每场运行一秒，`-q` 在结束时汇总。首个线程的间隔为 1,000 微秒，后续线程依次增加 500 微秒。线程用 `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL)` 睡到单调时钟上的绝对期限 `next`，恢复执行后立即读时钟。两者之差包含定时器到期处理和线程就绪后等候处理器的时间。先看线程实际完成的周期数 `C`，再看延迟。[判分程序](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_cyclictest-glibc.py)从每行的 `Min` 与 `Max` 取较大值，在成功场次内对线程求算术平均。若缺少 `kill hackbench: success`，解析函数返回空结果。

**`libcbench` 的 27 项计时包括哪些工作？** 父进程为每项创建子进程。子进程在被测函数前后读取实时时钟，随后读取 `/proc/self/smaps` 统计内存使用情况。判分用的是函数执行时间。字符串处理大多在用户态完成，分配内存可能引起缺页，线程测试还要创建线程、等待并回收。[线程测试源码](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/libc-bench/pthread.c)对两项串行创建测试设置了不同次数。RISC-V 各循环 2,500 次，LoongArch 各循环 10 次。分批创建的另一项则都执行 50 批，每批 50 个线程。跨架构比较要先核对工作量。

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

### 1.4 IOzone 计速窗口与调度配置

四个进程各写 1 MiB，最快的那个先写完了，剩下三个还要多久？下面用当时观察到的调度顺序解释这个问题。要量出完整的 4 MiB 写完有多快，可以从四个进程共同开始写的时刻算起，分别计到最后一次写入返回和最后一个进程的 `fsync(fd)` 返回。用 4 MiB 分别除以这两段时间，就能看出把最终同步算进去以后，整组吞吐还剩多少。

- **官方命令与判分口径**：`pre-20250615:scripts/iozone/iozone_testcode.sh` 先执行单进程自动模式（`-a -r 1k -s 4m`），再以 `-t 4 -r 1k -s 1m` 启动 4 个进程依次运行 7 组 `-i` 组合（`0/1`、`0/2`、`0/3`、`0/5`、`6/7`、`9/10`、`11/12`）。判分器 [judge_iozone-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_iozone-glibc.py) 从各组结果仅提取 `Max throughput per process`（单进程最大吞吐）。
- **为什么轮转调度的最高成绩更好，公平调度下整组却能更早结束？** 在我们做的四进程初写对照中，使用实时轮转调度（Round Robin，`SCHED_RR`）时，最快子进程的吞吐更高。使用普通公平调度（`SCHED_OTHER`）时，四个进程全部写回并退出的总耗时更短。要解释这个差异，得看看第一个写进程进入 `fsync(fd)` 时，其他三个进程写到了哪里。
  - 假设四个进程 A、B、C、D 各写一个文件。轮转调度给了 A 一段连续的运行时间，A 先写完，开始把页缓存中的脏数据写回 ext4。如果 A 等待设备时仍持有保护挂载共享状态的锁，轮到 B 运行时，B 为下一段写入预留磁盘空间也需要这把锁，只能跟着睡眠。等 A 退出这段临界区，B 才能继续。C、D 如果也在这时申请空间，等待和切换还会继续增加。
  - 在公平调度的对照中，A 开始同步时，B、C、D 已经把部分数据写进了页缓存。第一个进程完成得稍晚，其他进程却少等了几次锁。这解释了为什么单看最大值和等到全部进程退出，会对同一组改动作出不同判断。要核实一次运行是否也发生了这种竞争，还要对照各进程进入同步的时间、持锁者和等待记录。
- **存储路径也会改变结果。** 用只读 ext4 做叠加文件系统（OverlayFS）的下层、用 `ramfs` 或 `tmpfs` 做可写上层时，新建的测试文件在内存文件系统中。写这些文件可以省去 ext4 的磁盘空间预留和元数据更新，`fsync(fd)` 也无需向下层磁盘提交这些文件的日志和数据。即使都写 ext4，是否启用日志也会影响同步成本。BoarOS 初赛直接在测试盘的可写 ext4 根文件系统上运行 IOzone，两张发布盘均启用了日志。
- **谁先停表，谁的吞吐最高？** 以初写为例，脚本未传 `-x`。最先写完的进程设置 `*stop_flag = 1`。其余写者看到标志后记录各自的已写入量和用时，再继续写完剩余数据。最先设置标志的进程和算出来吞吐最高的进程可能不同。[子进程计速](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L13355-L13404) · [设置停止标志与同步](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L13607-L13705)

  | IOzone 输出 | [父进程的计算方法](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/iozone/iozone.c#L4184-L4283) |
  | --- | --- |
  | `Max throughput per process` | 取四个子进程各自报告的吞吐最大值，初赛采用这一项 |
  | `Children see throughput` | 把各子进程报告的吞吐相加，各自的计时区间可能不同 |
  | `Parent sees throughput` | 把各子进程计速窗口内的字节数相加，除以父进程等待全部子进程结束的计时长度。源码中只有编译时定义 `JTIME` 才会扣除首次等到子进程退出之后的等待时间 |

  当其他写者提前停表时，父进程累计的计量数据可能少于 4 MiB。要比较完成相同工作量的速度，仍需按本节开头的方法，用实际写完的 4 MiB 和整组完成时间计算。
- **`-i 11 -i 12` 编译期回退**：若测试二进制编译时未启用 `-DHAVE_PREADV`，`iozone` 会输出 `"Selected test not available on the version."` 并将 `-i 12` 回退为执行 `0` 号测试（与判分脚本第 341–365 行兼容口径一致）。
- **BoarOS 的调度设置。** 考虑到初赛按单进程最大吞吐计分，我们在 [IOzone 组](../../tests/oscomp/init.sh#L100-L108)选用实时轮转调度。脚本保存 `/proc/sys/kernel/sched_rr_timeslice_ms` 的原值，将时间片临时设为 50 毫秒，再执行 `/glibc/busybox chrt -r 1 /$libc/busybox sh ./iozone_testcode.sh`。`chrt -r 1` 将实时优先级设为 1，子进程继承这一策略。组结束后脚本恢复原时间片。对应的调度接口如下。
  ```c
  int sched_setscheduler(pid_t pid, int policy, const struct sched_param *param);
  /* policy = SCHED_RR(2，实时时间片轮转；其余常用值为 SCHED_OTHER=0、SCHED_FIFO=1、SCHED_BATCH=3、SCHED_IDLE=5) */
  /* param->sched_priority = 1（实时优先级范围 1..99；普通分时策略必须为 0） */
  ```
- **LA64 `linux-sched.so` 预加载说明**：LA64 发布盘中 musl 的 `sched_setparam` / `sched_setscheduler` / `sched_getscheduler` / `sched_getparam` 四个库函数直接返回 `ENOSYS` 而未陷入内核；因此 [prepare.py](../../tests/oscomp/prepare.py) 与 [init.sh](../../tests/oscomp/init.sh) 仅在 LoongArch 的 musl 子环境中通过 `LD_PRELOAD=/boaros-tools/linux-sched.so`（[sched_compat.c](../../tests/oscomp/sched_compat.c)）把这四个调用改由 `syscall()` 转发到内核 `118..121` 号系统调用。

---

### 1.5 lmbench 测量内容与采样设置

初赛分别运行 glibc 和 musl 版本的 lmbench。每组用 24 条命令测量单次操作的延迟、每秒创建或删除的文件数以及数据传输速率。两组都排在 LTP 之前，共用同一台虚拟机的评测时间。

#### 为什么保留 `/var/tmp` 所在的 ext4 文件系统

[初赛测试脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh)在前三项完成后执行 `./busybox mkdir -p /var/tmp`。这条命令创建目录，文件实际存在哪里取决于系统的挂载方式。BoarOS 将测试盘 `/dev/vda` 上启用日志的第四代扩展文件系统（Fourth Extended Filesystem，ext4）挂载为可写根文件系统。[初赛启动脚本](../../tests/oscomp/init.sh#L20-L24)为共享内存目录 `/dev/shm` 挂载了临时文件系统（Temporary File System，tmpfs），而 `/var/tmp` 沿用根文件系统。

[文件系统层次结构标准（Filesystem Hierarchy Standard，FHS）3.0 第 5.15 节](https://specifications.freedesktop.org/fhs/latest/varTmp.html)规定，应用可以把重启后仍需使用的临时文件或目录放在 `/var/tmp`，系统启动时必须保留这些内容。管理员仍可按本机策略定期清理。若在这里单独挂载 [tmpfs](https://docs.kernel.org/filesystems/tmpfs.html)，卸载时其中的文件就会消失。标准规定了目录的用途，BoarOS 选择用测试盘上的 ext4 实现这一用途。

**同一条命令，内核实际要完成哪些工作？** 下表按发布脚本中的编号对照。两种文件系统都要解析路径、检查权限、管理打开的文件和处理并发访问。差异主要来自文件内容的存放方式，以及操作返回之前需要完成的工作。tmpfs和ext4文件系统差异会影响测试表现以及分数。

| 测项 | BoarOS 初赛使用的 ext4 | 若将同一目录挂载为 tmpfs |
| --- | --- | --- |
| 第 4～6 项，查询属性、打开与关闭 | 按路径访问时要找到磁盘文件对应的目录项和索引节点。缓存命中后可以直接使用内存中的信息。`fstat` 还可以复用已打开的文件。 | 目录项和文件属性由内存中的对象维护。按路径查找与按描述符查询的区别仍然存在。 |
| 第 15 项，写入并同步 | 写入可以在数据进入页缓存后返回。同步时，内核要完成尚未结束的数据写回，等待相关元数据的日志事务提交，并在需要时刷新设备缓存。 | 内核分配内存页并写入数据。同步时没有需要提交给磁盘的文件数据和文件系统日志。 |
| 第 18 项，创建与删除小文件 | 创建时更新目录和索引节点分配位图，非空文件还涉及数据空间预留。删除时要处理链接计数和空间回收，相关元数据更新可合并进同一日志事务。 | 内核在内存中建立或移除文件名与文件对象的关联。最后一个文件名被删除，且所有打开的文件和映射都已释放后，内核归还内存页。 |
| 第 16、17、20～23 项，映射与读取 | 文件页若仍在页缓存中，读者可以直接使用。缺少文件内容时，内核还要查询磁盘块位置并读取数据。 | 文件内容由内存页提供。应用首次访问映射时，内核仍可能需要处理缺页并建立页表项。 |

以第 18 项为例，我们保留了 `/var/tmp` 的磁盘存储，把优化重点放在 ext4 如何回收小文件上。应用调用 `unlink(name)` 删除最后一个文件名后，其他进程仍可通过已打开的文件描述符或已有的内存映射访问文件内容。内核必须等这些使用者释放引用后才能回收文件。

如果删除时文件已无人使用，而且当前日志事务容得下回收所需的元数据，内核就可以[在删除目录项的同时回收索引节点](../modules/vfs-ext4.md#删除仍有缓存页的小文件)，省去一次单独的回收事务。数据库清理临时文件时也能用到这项优化。

#### 为什么写入带宽没有单独计分，而文件创建和删除有八个得分项？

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

`lmbench` 的公共计时库（[`lib_timing.c`](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c)）按三个阶段完成测量：

1. **自动选择采样窗口（`compute_enough()`）**：
   - 库依次试探 **5、10、50、100 毫秒**四档候选窗口 `W`。第一次从 `N = 10,000` 次指针追逐循环起步，换档时沿用上一次留下的 `N` 和耗时。每次用同一迭代数测 10 轮，取最短耗时 `T`，减小偶发调度延迟的影响。接着调整 `N`，直到 `0.98 W < T < 1.02 W`，或用完本档的试探次数。
   - 找到合适的 `N` 后，库用它重新测出基线，再把工作量增至基线的 `1.015`、`1.02` 和 `1.035` 倍。只有三次实测耗时都与按同一倍数推算的时间相差不超过 **0.25%**，才选用这一档。这个检查用来判断当前窗口能否稳定区分小幅增加的工作量。
   - 在 QEMU 软件动态翻译环境下，短窗口极易因微小抖动突破 0.25% 误差阈值；四档全未通过时，库函数会退化为 **1 秒**默认窗口。在测试流程中通过环境变量显式指定 `ENOUGH=10000`（单位微秒，即 10 毫秒）可直接选定窗口并跳过耗时的窗口试探（[窗口选择源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L1435-L1559)）。否则窗口探测过程会很耗时，而且最终回退到1s也会让后面采样阶段耗时增加。减少耗时，把时间留给后面LTP组。
2. **校准计时与循环控制开销（`t_overhead()` / `l_overhead()`）**：
   - **时钟读取开销**：窗口不超过 50 毫秒时，循环调用 `gettimeofday(&tv, NULL)` 测 11 组取最低单次耗时（微秒），作为每轮样本扣除一次的固定开销（环境变量 `TIMING_O` 可覆盖）。
   - **循环控制开销**。库分别测量每次迭代包含一次和两次指针解引用的循环。每个样本先扣一次时钟读取开销，再除以该样本实际执行的迭代数。两组各取最低的每次迭代耗时，分别记作 `A` 和 `B`。设每次循环控制耗时为 `C`、一次解引用耗时为 `D`，则 `A ≈ C + D`、`B ≈ C + 2D`。`2A - B` 抵消了解引用成本，留下循环控制成本。估计值为负时取零，也可以用 `LOOP_O` 指定。正式采样执行 `N` 次被测操作时，从总耗时扣除一次时钟读取开销和 `N × C`。[开销校准源码](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/lmbench_src/src/lib_timing.c#L1300-L1430)
3. **正式采样与兼容配置**：
   - 默认每项采 **11 轮**。以第 24 项 `lat_ctx`（9 场测量）为例，若退化为 1 秒窗口，仅正式采样目标就达 `9 × 11 = 99` 秒；改用 10 毫秒窗口配合 `-N 3` 后降至约 `0.27` 秒。
   - [兼容启动脚本](../../tests/oscomp/init.sh) 导出 `ENOUGH=10000` 并为 24 条命令中的 22 条追加 `-N 3`（管道延迟与带宽仍受自身 1 秒 / 2 秒下限约束，双 C 库组正式采样目标由 66 秒降至 18 秒；`lat_fs` 从首个参数位置读目录路径，故保留 `lat_fs /var/tmp` 与 11 轮；`lmdd` 固定执行单次 1 MiB 写入并同步）。
   - **耗时对照**：在本地单核对照中（从 `glibc` 组进入计至 `musl` 组结束），采用上述配置后 RISC-V 耗时 **46.1 秒**、LoongArch 耗时 **44.2 秒**；同等环境下原默认配置在 240 秒局部诊断限时到达时仍未跑完 `glibc` 延迟阶段（平台日志需通过独立起止时间戳计算单组用时，首个 LTP 测例的 `monotonic_ms` 为开机累计时间）。

> [!NOTE]
> **关于第 13 项 `lat_proc exec` 的发布盘输入说明**：发布脚本先运行 `lat_proc -P 1 exec`，之后才把 `hello` 复制到 `/tmp/hello`；且发布盘的 `hello` 是缺少 `#!` 解释器声明的文本文件。`lat_proc` 直接调用 `execve("/tmp/hello", argv, NULL)`，父进程只等待子进程退出，因此即使 `execve` 失败也会打印耗时。核对该项结果时应结合实际输出与子进程状态判读（[发布脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/8b58dd16d26d30f7c74d48d5832d870d3051b703/scripts/lmbench/lmbench_testcode.sh)）。

<a id="icount"></a>

### 1.6 初赛改用指令计时后，为什么宿主只过了几秒，客机却已超时？

以 `lftest` 为例。它连续写入 100 次，每次写入 1 MiB（1,048,576 字节）后都调用 `fsync(fd)`，等文件数据和必要的元数据同步到存储设备，再继续写下一块。在此前使用 `shift=3` 的环境中，宿主机上只过去几秒，测例自己的 30 秒计时器就可能到期。要解释这个现象，需要把**平台给整台虚拟机的运行预算**和**测例在客机内部看到的时间**分开。

#### 两个时钟怎样前进

初赛的 RISC-V 和 LoongArch 启动命令都加入了以下参数，见[兼容分支的启动选项](../../tests/oscomp/run.py)。

```sh
-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm
```

平台仍按宿主机实际经过的时间计算整机预算。过去未启用 `-icount` 时，QEMU 的虚拟时钟在客机运行期间随宿主时间推进。启用上述参数后，客机里同样一秒钟可能经历两种不同的过程。

- **处理器持续执行指令。** `shift=N` 让每条客机指令推进 2ᴺ 纳秒。当前 `shift=1` 时每条推进 2 纳秒，单核连续运行 5 亿条指令对应 1 秒客机时间。此前 `shift=3` 时每条推进 8 纳秒，1.25 亿条指令就能推进 1 秒。这里同时计入用户程序和内核执行的指令。`align=off` 允许虚拟时钟走在宿主时钟前面。宿主执行这些指令需要多久，取决于处理器性能、模拟开销和宿主调度。
- **客机所有处理器都在等待。** `sleep=off` 允许虚拟时钟直接前进到下一个定时事件。比如脚本调用 `sleep 1`，如果客机没有其他可运行任务，宿主可能很快就能看到脚本继续执行。磁盘读写仍由宿主处理，虚拟时钟前进一秒并不会使宿主磁盘也完成一秒钟的工作。

`-rtc base=utc,clock=vm` 让虚拟实时时钟（Real-Time Clock，RTC）按协调世界时（Coordinated Universal Time，UTC）设置初始日期和时间，此后跟随虚拟时钟。BoarOS 的单项监督器用单调时钟 `CLOCK_MONOTONIC` 计算经过的时间。调整日期或时区无法改变这段等待期限。

例如，若一个程序连续执行 5 亿条指令，客机计时会从 4 秒降到 1 秒。若程序改为持续发送数据直到客机计时满 10 秒，在处理器始终忙碌的条件下，它可以执行的指令数就会增加到原来的四倍，宿主机可能要花更长时间才跑完。在比较 `cyclictest` 的唤醒延迟、`lmbench` 的单次操作耗时或 `IOzone` 的吞吐量时，应同时注明 QEMU 的计时参数。测试程序用客机时间计算速率，评测平台用宿主时间决定还能继续运行多少项。

#### 哪一层先到期，哪一层就可能结束测例

| 计时者 | 从何时开始、等待什么 | 初赛兼容分支的处理 |
| --- | --- | --- |
| 平台评测程序 | 从客机启动起计算整机耗时，所有测试组共用预算 | 线上预算为 7,200 秒宿主时间，本地参考框架的配置见[第 1.1 节](#11-运行环境约束) |
| BoarOS 的 [LTP 单项监督器](../../tests/oscomp/case.c) | 从准备子进程开始，等待该项退出，覆盖程序启动和文件系统准备等工作 | 默认期限为 180 客机秒，`if-mtu-change.sh` 单独使用 2700 客机秒，到期先请求退出，再给 2 秒清理和输出摘要 |
| LTP 的 C 测试框架 | 用 `alarm()` 监视测试进度。收到框架的进度通知后重新计时，一项测试可以有多个计时阶段 | [LTP 组入口](../../tests/oscomp/init.sh)设置 `LTP_TIMEOUT_MUL=3`，将默认超时余量从 30 秒放宽到 90 秒，再加上测例声明的运行时长 |
| LTP 的公共脚本 `tst_test.sh` | 启动计时辅助进程，等待脚本设定的期限 | 默认 300 秒乘以 3 得到 900 秒。对采用此默认值的脚本，外层 180 秒监督会先到期 |
| `libc-test` 的 `runtest.exe` | 启动子程序后通过 `sigtimedwait()` 等待子进程状态改变，默认最多等 5 秒 | 只给 `clocale_mbfuncs` 的静态和动态入口传入 `-t 30`。该执行器独立计时，不读取 LTP 的倍率 |

#### 同一种计时变化，怎样影响不同测例

下面的超时现场和复测结果来自此前的 `shift=3` 环境。

**字符转换检查消耗了大量指令。** `clocale_mbfuncs` 逐个检查字符编码，循环中还要搜索宽字符表。单核持续执行时，5 秒在 `shift=3` 下对应 6.25 亿条客机指令，在 `shift=1` 下对应 25 亿条。原版程序可能在遍历结束前被执行器终止。对同一批静态和动态程序，单独将等待期限延长到 30 秒后，两架构的 musl 程序都能完成遍历并通过检查。glibc 程序则在退出前报告高位字节转换失败，说明原来的超时信息掩盖了字符转换本身的差异。[静态与动态入口的调用参数](#42-架构原生-abi-与-libc-test-入口脚本)

**同步写入要等宿主返回设备完成记录。** 在开头的 `lftest` 中，每轮同步都可能让客机进入空闲状态。这里有两道独立的期限。LTP 在用户态限制测试等待时间，放宽到 90 秒后，四组都能按原工作量完成 100 次写入和同步。块设备驱动原先还给单次请求设置了 30 秒期限。如果驱动仅凭客机时钟到期就复位设备，仍在处理的请求也会失败。初赛兼容分支在块设备启用中断后，等待设备报告请求结果。有已提交的请求时，驱动还会每隔约 1 毫秒客机时间复查完成队列。复查时若请求仍未完成，驱动继续保留缓冲区并等待。启动早期的轮询仍保留原有期限。[块设备完成与等待机制](../modules/oscomp-compat.md#客机的计时与宿主机的磁盘操作)

**为什么一个写满分区的测例会影响后面的文件通知测试？** `fallocate06` 与 `fanotify01` 共用辅助盘分区 `/dev/vdb3`。前者超时时，测试框架的父进程可能先退出，子进程仍在等待磁盘写入完成。后者在检查文件通知前需要先格式化这个分区。如果此时还有进程持有旧挂载，格式化工具就会因设备忙而退出。

监督器为每项建立独立的挂载命名空间。最后一个持有者退出后，内核还要写回脏页、提交日志，才能把分区交给下一个使用者。若格式化工具在这段清理期间请求阻塞式独占打开，内核会等清理结束后重新检查设备归属。

**固定等待时间也会影响测例选择。** `if-updown.sh` 和 `if-route-addlarge.sh` 仅发包间隔就需要约 99.8 秒客机时间，原先 90 秒的外层期限不足以完成全部检查。放宽外层期限后，两个脚本都能执行完整流程。评估它们占用多少整机预算时，应从宿主记录的起止时刻计算。[发包次数和间隔](#6-ltp-跳过表与分类统计)

#### 怎样从日志判断超时原因

先在同一测例的开始和结束标记之间寻找最早的异常，再核对退出状态与[判分摘要](#怎样读-ltp-日志)。要比较两种时钟，可以在宿主收到 `BOAROS-CASE START` 和 `BOAROS-CASE END` 时分别记录时间。两次记录之差是宿主从串口观察到的耗时，结束行中的 `elapsed_ms` 则是监督器在客机中测得的毫秒数。

- `BOAROS-CASE TIMEOUT seconds=180` 由外层监督器打印。`Test timeouted, sending SIGKILL!` 来自 LTP 的 C 测试框架。同一项重复打印后者，表示框架正在重试终止操作。若此前已有部分检查完成，应按实际输出的 `Summary:` 计分。
- `FAIL clocale_mbfuncs [timed out]` 表示 `runtest.exe` 等待到期。`[status 1]` 表示子程序已退出并报告失败，需要查看前面的断言。
- `/dev/vdb3 is mounted; will not make a filesystem here!` 表示格式化被拒绝。应向前查找上一次挂载该分区的测例及其退出过程。
- `0h 0m 0s` 和 `1193046h 28m 15s` 是两类运行环境异常。前者来自 LoongArch 脚本解释器读取局部变量失败，后者来自 RISC-V 测例与运行库传递浮点返回值的约定不同。解决方法分别是选用 Dash 和匹配正确的 musl 动态装载器，详见[第 5.2 节](#52-缺失工具缺失共享库与精简版-busybox-命令能力不足)。

---

## 2. 怎样区分测试程序、接口版本与判分差异

程序打印的值可能经过用户态转换，判分器还可能使用旧的命令名称。下面先从两个能追到具体代码的例子说起，再看 Linux 应用二进制接口（Application Binary Interface，ABI）和测例版本对断言的影响。

### 2.1 `basic` 的 `test_brk` 截断问题

- **平台结果。** 在 `pre-20250615` 初赛发布盘上，BoarOS 多次评测的结果一致。RISC-V 和 LoongArch 各有 glibc、musl 两组，每组 `test_brk` 满分 3 分，实际都得到 1 分。**四组各丢 2 分，合计稳定丢失 8 分。**
- **内核接口与 C 库包装**。在 64 位 RISC-V 和 LoongArch 上，Linux 原始系统调用 `brk` 的编号为 214。内核接受请求时返回新的堆顶虚拟地址，因地址范围非法或内存可用资源限制拒绝调整时返回原地址。等待内存映射写锁被中断时可返回 `-EINTR`。glibc 的 `int brk(void *addr)` 调用内核后比较返回地址与请求地址，再交付 `0` 或 `-1`，并在返回 `-1` 时设置 `errno=ENOMEM`。musl 1.2.5 的同名接口直接返回 `-1` 并设置 `errno=ENOMEM`。 [Linux 手册](https://man7.org/linux/man-pages/man2/brk.2.html#NOTES) · [Linux 内核实现](https://github.com/torvalds/linux/blob/master/mm/mmap.c) · [glibc 源码](https://github.com/bminor/glibc/blob/glibc-2.39/sysdeps/unix/sysv/linux/brk.c#L30-L43) · [musl 1.2.5 源码](https://git.musl-libc.org/cgit/musl/tree/src/linux/brk.c?h=v1.2.5)
- **为什么 glibc 和 musl 组同时出错？** `basic` 调用的是测例自己编写的 `brk` 包装函数。构建规则把 `basic/user/lib/` 编入 `ulib` 并链接到测例。测例里的 `syscall(SYS_brk, addr)` 由同一目录的宏展开，经架构代码进入内核。两张初赛盘按架构各自检查时，`/glibc/basic/brk` 与 `/musl/basic/brk` 内容完全相同，`brk` 函数定义在可执行文件内。用于传递原始系统调用结果的函数应保留完整机器字，例如返回 `long`。 [测例构建规则](https://raw.githubusercontent.com/oscomp/testsuits-for-oskernel/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/basic/user/CMakeLists.txt) · [测例的系统调用宏](https://raw.githubusercontent.com/oscomp/testsuits-for-oskernel/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/basic/user/lib/syscall.h)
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
- **为什么保留这项检查？** 内核只能根据进程提交的地址决定能否调整堆顶。放宽检查既找不回已经丢失的高位，也会让其他程序提交的越界地址得到错误处理。我们保留了堆边界检查，接受这 8 分的损失。正式评测运行盘内原程序。[本地诊断工具](../../tests/oscomp/user_runtime_probe.py)在副本中临时替换两种架构各自的截断指令，用来对照系统调用返回值与下一次请求地址。

### 2.2 `BusyBox` 的 `kill` 测例

- **现象与调用链**。发布盘执行的命令和判分器内置清单使用了不同的条目名称。
  - `pre-20250615:scripts/busybox/busybox_cmd.txt` 第 23 行为 `sh -c 'sleep 5' & ./busybox kill $!`（`$!` 展开为最近后台子进程 PID；未指定信号时默认发送 `SIGTERM(15)`）。
  - `busybox_testcode.sh` 第 14–24 行执行 `eval "./busybox $line"` 后输出 `testcase busybox sh -c 'sleep 5' & ./busybox kill $! success`。
  - 官方判分器 [judge_busybox-glibc.py](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/judge_busybox-glibc.py) 第 62–74 行先用正则 `testcase (.+) (\bsuccess\b|\bfail\b)` 收集所有已输出条目——因此实际命令行 **`busybox sh -c 'sleep 5' & ./busybox kill $!`** 被匹配并**记 1 分**；随后再核对内置清单 `cmds`（第 27 行为旧条目 `kill 10`，其中 `10` 是进程号 PID `10`、默认发送 `SIGTERM`），因为串口输出里没有 `testcase busybox kill 10 success`，判分器额外补录一条 **`busybox kill 10`** 并记 **0 分**。另 `busybox_cmd.txt` 第 18 行的 `printf "abc\n"` 不在内置 `cmds` 中，按实际输出直接计分。
- **BoarOS 处理**：按测试盘原 `busybox_testcode.sh` 执行，兼容层不改动 `busybox_cmd.txt` 或输出文本。

### 2.3 LTP 测例断言与版本差异

| 测例名 | 涉及调用与完整参数 | 测例自身缺陷或过时假设 | BoarOS 处理与依据 |
| :--- | :--- | :--- | :--- |
| `mremap05` | `void *mremap(void *old_address, size_t old_size, size_t new_size, int flags, ...)`（测试使用 `MREMAP_MAYMOVE \| MREMAP_FIXED`） | 上游测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/mremap/mremap05.c` 第 137 行误将错误输出语句写为 `tst_resm(TPASS, "%s value failed", t->msg)`，本身采用旧输出格式（缺少 `Summary:` 不计入判分）| 属旧框架（无 `Summary:`、运行极快），未列入跳过表，执行结束计 `0` 分 |
| `readlinkat02` 与 `readlink03` | `ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz)` 与 `ssize_t readlink(const char *pathname, char *buf, size_t bufsiz)` | 1. `readlinkat02.c` 第 35–56 行的零长度子项传入**有效栈缓冲区 `buf` 与 `bufsiz = 0`**，断言期望 **`EINVAL(22)`**；日志模板中的 `"readlinkat(%d, %s, NULL, %ld)"` 里的 `"NULL"` 只是固定打印文案而非实参。<br>2. `readlink03.c` 第 55–63 行分别以 `bufsiz = 0` 期望 `EINVAL`，以及以无效地址 **`(char *)-1`** 期望 **`EFAULT(14)`**。<br>3. 在发布盘的 **LoongArch musl** 环境下，C 库包装的 `readlink()` 与 `readlinkat()` 遇到 `bufsiz == 0` 时改用 1 字节临时缓冲区发起系统调用并向调用者返回 `0`，不再向内核传入 `0` 长度，从而导致零长度期望 `EINVAL` 的断言失败 | 内核原始 `readlinkat(78)` 对 `bufsiz == 0` 返回 `-EINVAL`、对 `(char *)-1` 返回 `-EFAULT`；LoongArch musl 失败归因于盘内 C 库包装 |
| `statx11` | `int statx(int dirfd, const char *pathname, int flags, unsigned int mask, struct statx *statxbuf)`（测试请求 `STATX_DIOALIGN = 0x2000`） | 存在两重问题：<br>1. 测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/statx/statx11.c` 第 67–73 行按字符从尾部裁剪 `dev_name` 检测挂载点时写为 `while (access(...) != 0) dev_name[strlen(dev_name) - 1] = '\0';`，路径全删空后会写入 `dev_name[-1]` 触发栈下溢；<br>2. 发布盘的 RV64 glibc、RV64 musl 与 LA64 musl 头文件编译时缺少 `stx_dio_mem_align` / `stx_dio_offset_align` 字段，直接输出 `glibc statx struct miss stx_dio_mem_align field` 并返回 `TCONF`（仅 LA64 glibc 编译进了该字段） | BoarOS 内核 `statx(291)` 已实现 `STATX_DIOALIGN`；RV64 与 musl 分支因测试盘构建期头文件缺失而自行 `TCONF` |
| `fsmount02` | `int fsmount(int fs_fd, unsigned int flags, unsigned int attr_flags)`（`invalid-flags` 子项调用 `fsmount(fd, 0x02, 0)`；`invalid-attrs` 子项调用 `fsmount(fd, FSMOUNT_CLOEXEC, 0x100)`） | 上游测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/fsmount/fsmount02.c` 第 20–22 行的 `invalid-flags` 子项在**第二个参数 `flags`** 传入 `0x02`、第三个参数 `attr_flags` 传 `0`，期待内核按旧版 ABI 返回 `EINVAL`（`22`）；但仓库固定的现代 Linux UAPI（`include/uapi/linux/mount.h`）已将 `flags = 0x02` 正式定义为 **`FSMOUNT_NAMESPACE`**（在独立的新挂载命名空间中创建挂载实例）。测例中真正检查非法挂载属性的是另一条 `invalid-attrs` 子项（`attr_flags = 0x100`） | BoarOS 按参考 Linux 实现了 `FSMOUNT_NAMESPACE(0x02)`，因此对 `fsmount(fd, 0x02, 0)` 正常创建挂载并返回新描述符；对 `attr_flags = 0x100` 正常返回 `-EINVAL` |
| `epoll_ctl04` | `int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event)`（使用 `op = EPOLL_CTL_ADD (1)` 嵌套注册超过 `MAX_NESTS = 4` 层） | 测例 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/epoll/epoll_ctl04.c` 第 55 行将深层嵌套超限期待值硬编码为 `EINVAL`（`22`），而 Linux 2.6.32 之后对嵌套超深或成环返回的是 `ELOOP`（`40`，Too many levels of symbolic links / loop detected） | BoarOS 按现代 Linux ABI 返回 `ELOOP` |
| `mount07` | `int mount(const char *source, const char *target, const char *filesystemtype, unsigned long mountflags, const void *data)`（使用 `MS_NOSYMFOLLOW = 256`） | 测例校验 `MS_NOSYMFOLLOW`（禁止在此挂载点下解析符号链接）与 `AT_SYMLINK_NOFOLLOW`、`linkat` 等边界语义时的期望依赖特定内核版本分支行为 | 按现代 Linux VFS 语义处理 `MS_NOSYMFOLLOW` |
| `open_by_handle_at02` | `int open_by_handle_at(int mount_fd, struct file_handle *handle, int flags)` | 测例中验证过期/失效 `mount_fd`（`stale-dfd` 用例）时直接将 `mount_fd` 设为 `0`（标准输入 stdin）并期待 `ESTALE`（`116`）；当标准输入为控制台/字符设备而非目标文件所在挂载树对象时，Linux 路径与 BoarOS 按设计返回 `EINVAL` / `EBADF` | 按 VFS 文件句柄校验规则返回对应错误码 |
| `mremap06` 与 `mmap04` | `mremap(..., MREMAP_MAYMOVE \| MREMAP_FIXED, ...)` 与 `mmap(addr, len, prot, flags, fd, offset)` | `mremap06` 依赖架构页着色/共享内存对齐宏 `SHMLBA` 作为 `MMAP_GRANULARITY`（大粒度对齐假设）；`mmap04` 通过字符串参数如 `-w -p`（`PROT_WRITE` + `MAP_PRIVATE`）、`-w -s`（`PROT_WRITE` + `MAP_SHARED`）组合验证隐式可读权限（在 RISC-V / LoongArch 上硬件页表允许无读权限仅写或统一读合并语义存在差异） | 按目标架构 MMU 权限位语义处理 |
| `cve-2016-7117` | `int recvmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags, struct timespec *timeout)` 与 `int clock_gettime(clockid_t clk_id, struct timespec *tp)`（其中 `clk_id = CLOCK_MONOTONIC_RAW = 4`） | 测例在竞争测试包装头 `pre-20250615:ltp-full-20240524/include/tst_fuzzy_sync.h` 第 319–320 行的 `tst_fzsync_end_race_a()` 中高频调用 `clock_gettime(CLOCK_MONOTONIC_RAW, t)` 来校准双线程竞争时间窗口，随后检查共享套接字关闭竞争下的 `errno != EBADF`。早期无 `CLOCK_MONOTONIC_RAW` 时该校准调用失败并返回 `EINVAL` 直接导致错误循环/误判；当前 BoarOS 已在 [time.c](../../kernel/syscall/time.c) 第 28、100、169 行完整支持 `CLOCK_MONOTONIC_RAW`（`4`），但在单核 QEMU 下 `tst_fuzzy_sync` 校准迭代仍开销极大 | BoarOS 已补全 `CLOCK_MONOTONIC_RAW` 的 `clock_gettime` / `clock_getres` 查询支持；竞争校准耗时受单核评测环境制约 |

拿 `statx11` 来说，测例从分区 `vdb3` 开始找属性，去掉末尾的 3 才能找到整盘的 `/sys/block/vdb/queue/`。这是因为分区和整盘共用请求队列。这里查不到设备属性，和程序已经拿到属性、却在编译时缺少结构体字段，会在不同的地方停下来。

随后程序调用 `statx(AT_FDCWD, "/dev/vdb3", 0, STATX_DIOALIGN, &buf)`。`AT_FDCWD` 指定相对路径以当前工作目录为起点，这里使用绝对路径。`STATX_DIOALIGN` 请求直接输入输出的对齐要求。程序先检查结果掩码中是否有这一位。有相应字段的版本还会检查 `stx_dio_mem_align − 1` 是否与 `dma_alignment` 的掩码相同，`stx_dio_offset_align` 是否等于 `logical_block_size`。由此可以分开判断设备属性缺失、内核未返回对齐数据和测试程序缺少字段这三种情况。

---

## 3. 直接遍历目录与按上游清单执行有什么差别

上游 LTP 用 `runtest/*` 清单指定启动命令，有些工作程序还要由主控进程提供输入或停止信号。初赛[遍历脚本](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/scripts/ltp/ltp_testcode.sh)对 `ltp/testcases/bin/*` 逐一检查 `[ -f "$file" ]`。只要路径指向普通文件，脚本就尝试无参数执行它。由此会遇到下面几种情况。

1. **哪些程序需要参数？**
   - **`proc01`** 的上游命令是 `proc01 -m 128`。参数限制从 `/proc` 下单个文件读取的数据量，单位是 MiB。无参数运行会失去这个限制，遇到很大的虚拟文件时可能耗尽时间预算。
   - **`openfile`（补充辨析：可无参运行，跳过原因为无 `Summary:`）**：上游源码 `pre-20250615:ltp-full-20240524/testcases/kernel/fs/openfile/openfile.c` 第 55 行将默认值设为 `numthreads = 10, numfiles = 10`，命令行选项 `-f <文件数>` 与 `-t <线程数>` 仅用于覆盖默认值，因此该程序**可以无参正常运行**；其在 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 第 71 行被跳过的实际原因是采用旧框架 `tst_resm` 编译、发布程序不输出可计分的 `Summary:`（原因标为 `evaluation-no-score-without-summary`）。
   - **`ebizzy`**：内存并发分配压测基准，缺少 `-t <线程数> -S <秒数>` 参数时与上游基准表语义偏离且本就不输出 LTP `Summary:`。
   - **`mknod07`、`recvfrom01`、`mincore01`** 在[上游系统调用清单](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/runtest/syscalls)中本来就按无参数方式运行。遇到准备阶段报错，需继续查实际失败的调用。
2. **被当成命令的测试数据 `sched_datafile`**
   - [构建规则](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/sched/sched_stress/Makefile#L21-L22)调用 `tools/make-file.sh "$@" 1200010`，生成包含 1,200,010 个字母 A 的文件，供 `sched_stress.sh` 读取。去掉执行权限后它仍是普通文件，照样满足 `-f` 条件。兼容分支在[跳过表](../../tests/oscomp/ltp-skips.tsv)中将它标为 `scheduler-input-data-not-executable`。
3. **只读工具/子进程辅件（单独调用直接缺参数或缺共享 IPC 路径退出）**：
   - `tst_cgctl`：cgroup（控制组，Control Group）Shell 辅助工具，需要命令行子命令（`require` / `cleanup`）。
   - `getrusage03_child`：仅限 `getrusage03` 用 `execve` 启动的子进程，第 21–22 行检查 `argc <= 2` 即打印 `argc is %d, expected more than two` 并失败返回。
   - `creat07_child`：仅限 `creat07` 派生并在共享 `LTP_IPC_PATH` 环境变量指向的共享内存完成 IPC 同步的子进程，单独启动调用 `tst_reinit()` 必定报错。
   - 这些辅件（如 `tst_cgctl`、`getrusage03_child`、`creat07_child`）独立启动时缺少前置上下文，很快退出且没有计分摘要，因此继续执行。
4. **必须由外部控制进程发信号、喂标准输入或无终止上限压测的测例（在 `ltp-skips.tsv` 中跳过）**：
   - 部分测试（如 `racer_*`、`iogen`、`mmapstress06`/`07`/`09`、需要外部向进程发送信号的 `controller-*`、无边界的 `freezer` 压测和依赖标准输入的管道测例）依赖上游执行器提供参数、控制进程或输入。单独无参运行时，有些会一直等待，直到监督器发出终止信号，有些会在读到输入结束后报错，来不及输出计分所需的 `Summary:`。
   - 因此，BoarOS 通过 [ltp-hook.sh](../../tests/oscomp/ltp-hook.sh) 与 [ltp-case.sh](../../tests/oscomp/ltp-case.sh) 对照 [ltp-skips.tsv](../../tests/oscomp/ltp-skips.tsv) 跳过此类确定无法计分的项目（详见第 6 节统计清单）。

---

## 4. 制盘构建缺失、过时系统调用与架构 ABI 差异

### 4.1 发布盘制盘环境缺少依赖库导致的构建期降级（非内核问题）

官方测试盘在交叉编译 LTP 时未安装部分第三方开发头文件与静态/动态库，导致测试二进制文件在编译期直接将核心测试路径替换成了“打印不支持提示然后以 `TCONF` 退出”的空壳程序：

| 测例名 | 缺失的构建依赖 | 编译结果与运行时输出 | 说明 |
| :--- | :--- | :--- | :--- |
| `acl1` | POSIX ACL（访问控制列表，Access Control List）开发库 `libacl` | `#ifndef HAVE_LIBACL` 分支输出 `The acl library was missing upon compilation.` 并返回 `TCONF` | `0` 分，非内核缺陷 |
| `io_setup01` | 异步输入输出（Asynchronous Input/Output，AIO）库 `libaio` | 制盘时，LTP 的 `configure` 检查目标平台的 `libaio.h` 和库中的 `io_setup` 符号。缺少依赖时，`HAVE_LIBAIO` 条件分支把程序编译成配置跳过入口，兼容分支以 `published-without-libaio` 跳过该项。 | 恢复此项需要用目标平台的开发库重新编译原程序。直接调用同一内核接口的 `io_setup02` 随 LTP 组运行。 |
| `route-change-netlink-dst.sh`、`route-change-netlink-gw.sh`、`route-change-netlink-if.sh` | 用于构造和解析 Netlink 消息的用户态库 `libmnl` 及其头文件 `libmnl/libmnl.h` | 三个脚本共用辅助程序 `route-change-netlink`。制盘时，构建系统未检测到所需依赖，未定义 `HAVE_LIBMNL`。发布程序只会输出 `TCONF: libmnl library and headers are required`，表示因构建配置缺失而跳过。 | 四组均在准备网络接口后跳过，三项各得 0 分。原定的 10,000 次目的网络、网关或出口接口切换均未执行。需在交叉编译环境中补齐目标架构和 C 库对应的开发包，重新编译辅助程序后制盘。仅在运行时补装共享库无法恢复编译时排除的测试代码。[构建检查](https://github.com/linux-test-project/ltp/blob/20240524/m4/ltp-libmnl.m4) · [辅助程序源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/stress/route/route-change-netlink.c) |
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
   - [BoarOS 的系统调用分派](../../kernel/syscall/dispatch.c#L559-L564)在 RISC-V 和 AArch64 上提供 `getrlimit`（163）与 `setrlimit`（164）。LoongArch 原生接口使用 `prlimit64`（261），例如 `syscall(SYS_prlimit64, 0, resource, NULL, &limit)` 查询本进程的指定资源限额。C 库对应的函数原型如下。
     ```c
     int prlimit(pid_t pid, int resource, const struct rlimit *new_limit, struct rlimit *old_limit);
     ```
   - LTP `20240524` 的 `include/lapi/syscalls/loongarch.in` 列出了 `getrlimit 163` 和 `setrlimit 164`。因此 `getrlimit03` 在 LoongArch 上尝试调用 163 号入口，得到 `ENOSYS`（没有这个系统调用）。
4. **`libc-test` 无 Shebang 入口脚本问题**：
   - 官方发布盘中 `libc-test` 的 `run-static.sh` 与 `run-dynamic.sh` 首行均为 `./runtest.exe -w ...`，**没有 `#!/bin/sh` 解释器头部（Shebang）**。Linux 内核执行 `execve`（`221`）要求可执行脚本以 `#!` 开头，否则返回 `-ENOEXEC`（`-8`）。[启动脚本](../../tests/oscomp/libctest-hook.sh)在 `/tmp` 下生成临时副本，由当前 C 库目录的 BusyBox 显式执行。
   - `clocale_mbfuncs` 在 C 区域设置下检查单字节与宽字符的转换，还要遍历从 0 到 `0x10ffff` 的字符编码。按指令数计时后，原版执行器的默认 5 秒期限可能在检查完成前到达。两架构的临时脚本分别调用 `./runtest.exe -t 30 -w entry-static.exe clocale_mbfuncs` 和 `./runtest.exe -t 30 -w entry-dynamic.exe clocale_mbfuncs`。`-t 30` 让执行器最多等待 30 个客机秒，`-w` 指定承载测试函数的程序。其他子项沿用原有期限。

### 4.3 `sigtimedwait` / `sigwaitinfo` 专项语义说明

`sigwaitinfo()` 和 `sigtimedwait()` 都使用 137 号系统调用。下面的调用对应第一个子项的无限期等待。

```c
long sig = syscall(SYS_rt_sigtimedwait, &uthese, &uinfo, NULL, 8UL);
```

`uthese` 是等待的信号集合，`uinfo` 接收取到的信号信息。第四个参数为 `NULL` 时没有等待期限，传入 `struct timespec` 的地址时则按给定的相对时长等待，超时后报告 `EAGAIN`。最后的 `8UL` 是这两个架构上内核信号集的字节数。

发布盘中的 `sigwaitinfo01` 和 `sigtimedwait01` 都把空信号集交给 C 库，且在第一项测试中以无限等待方式调用。子进程发送 `SIGUSR1`，父进程执行信号处理函数，测例期待 C 库随后以 `EINTR` 返回。musl 的 `sigtimedwait()` 收到 `EINTR` 后再次等待，`sigwaitinfo()` 也使用这层封装。空信号集没有可以消费的信号，重复等待直到测例框架的内部计时器到期。两种架构上的 Linux 和 BoarOS 使用发布盘原版 musl 程序均复现，glibc 对应项目分别通过 9 条和 11 条断言。RISC-V 和 LoongArch 的 musl 组跳过这两项，两架构的 glibc 组继续运行原版测例。 [LTP 信号等待公共代码](https://github.com/linux-test-project/ltp/blob/20240524/libs/libltpsigwait/sigwait.c) [musl 信号等待封装](https://github.com/ifduyue/musl/blob/v1.2.5/src/signal/sigtimedwait.c)

---

## 5. 测试盘缺环境、账户或工具——BoarOS 兼容环境补齐清单

发布程序有时会在目标系统调用之前就退出。例如，权限测试先要查出低权限用户的身份，文件系统测试还要找到格式化工具。兼容分支通过[启动脚本](../../tests/oscomp/init.sh)在可写根盘上补齐缺失的账户记录，从辅助盘只读分区 `/dev/vdb1` 提供工具。需要单独选择命令或解释器的测例见[单项启动脚本](../../tests/oscomp/ltp-case.sh)。

### 5.1 缺失系统账户文件 `/etc/passwd` 与 `/etc/group`

- **问题根源**：发布版 `sdcard-rv.img` 与 `sdcard-la.img` 的 `/etc/` 目录下均缺少 `/etc/passwd` 与 `/etc/group`（内核目录查找返回 `-ENOENT`）。
- **受影响的代表测例与完整调用**：
  - **`umount03`** 要验证低权限进程能否卸载文件系统，先通过 `getpwnam("nobody")` 找到这个账户。缺少账户时，程序在切换身份之前就会退出，根本没有执行到要检查的卸载操作。
  - **`setfsgid03`**：在 `pre-20250615:ltp-full-20240524/testcases/kernel/syscalls/setfsgid/setfsgid03.c` 第 358–360 行循环执行 `gid = 1; while (!getgrgid(gid)) gid++;`，意图在 `/etc/group` 中找到一个存在的非 `0` 组 ID 来测试 `int setfsgid(uid_t fsgid)`（`152`，设置文件系统操作使用的组身份并检查特权降权语义）；缺少 `/etc/group` 时循环会直接扫到溢出或报错。
  - **`linkat02`**：调用 `SAFE_GETPWNAM(cleanup, "nobody")` 查询低特权用户 `nobody` 以切换到非 root 身份测试硬链接权限控制（`int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags)`，使用 `CAP_DAC_READ_SEARCH` 与属主校验）。
- **账户准备。** [启动脚本](../../tests/oscomp/init.sh)为 `/etc/passwd` 补上缺少的 `root`（用户号 0）和 `nobody`（用户号 65534）。如果 `/etc/group` 不存在，脚本建立 `root`、`daemon` 和 `nogroup` 三条记录，组号依次为 0、1 和 65534。

### 5.2 缺失工具、缺失共享库与精简版 BusyBox 命令能力不足

BusyBox 提供了许多基础命令，具体支持哪些选项取决于构建配置。我们用[制盘程序](../../tests/oscomp/local_disks.py)为需要额外选项的测例交叉编译工具。工具放在 `/boaros-tools`，由[单项入口](../../tests/oscomp/ltp-case.sh)为指定测例调整命令搜索路径。

1. **BusyBox `stat` / `df` 缺少 GNU 选项（`df01.sh`）**：
   - 问题：`df01.sh` 依赖 `stat -f $TST_MNTPOINT --printf=...` 读取文件系统块统计（对应 `statfs(43)`），并遍历 `df` 的 `-a/-i/-k/-t/-T/-h/-H/-m/-x/-P/--version` 等选项；精简版 BusyBox 不支持 `--printf` 与 `-T/-x/-P`，导致空间统计全部报错。
   - 补齐：在 `/boaros-tools` 提供静态编译的 **GNU Coreutils 9.5** `stat`、`df`（以及供 `ar01.sh` 解析 `next day` 相对日期的 `date`），仅在运行 `df01.sh` / `ar01.sh` 等对应项时前置 `PATH`。
2. **缺少归档、符号、文件识别、账户管理与套接字诊断工具（`ar01.sh`、`nm01.sh`、`file01.sh`、`add_key05`、`sendfile01.sh`）**：
   - `ar01.sh` 与 `nm01.sh` 依赖 **GNU Binutils 2.43.1**（`ar`、`nm`）、**GNU Awk 5.3.1**（`gensub()` 与词边界正则）与 Coreutils `date`；
   - `file01.sh` 依赖 `readelf` 与 **file 5.45**（含完整格式识别魔数数据库）；
   - `add_key05` 依赖 **Shadow 4.16.0**（`useradd`、`userdel`、`groupdel`）创建临时用户并读取 `/proc/key-users` 验证内核密钥环配额；
   - `sendfile01.sh` 用 **iproute2 6.1.0** 的 `ss -ltp` 通过内核 `NETLINK_SOCK_DIAG` 套接字诊断接口与 `/proc/<pid>/fd` 核对 `testsf_s` 监听进程。
   - 补齐：以上全部由工具分区离线交付，并由 `ltp-case.sh` 按测例名精准注入 `PATH`。
3. **缺少 `ext2`/`ext3`/`ext4` 制盘与调试工具（`mkfs01`、`fanotify22` 等）**：
   - 问题：测试盘缺少 `mke2fs`、`mkfs.ext2/3/4` 与 `debugfs`；其中 `fanotify22` 通过 `debugfs -w` 主动制造磁盘元数据错误，以测试内核文件访问监控接口 `fanotify_init(FAN_CLASS_NOTIF | FAN_REPORT_FID, ...)` 与 `fanotify_mark(..., FAN_MARK_FILESYSTEM, FAN_FS_ERROR, ...)` 能否准确上报 `FAN_FS_ERROR`（文件系统错误事件）。
   - 补齐：离线静态编译 **`e2fsprogs 1.47.2`** 的 `mke2fs`、`mke2fs.conf` 与 `debugfs`，在 `/bin/` 建立软链接并设置 `MKE2FS_CONFIG=/boaros-tools/mke2fs.conf`。
4. **LoongArch 上 LTP 脚本为何打印零秒超时**
   - LTP 公共脚本 `tst_test.sh` 把默认期限存入局部变量 `sec`，再调用 `_tst_multiply_timeout sec`。这里传入的是变量名，计时函数需要从调用者的作用域中取出它的值。发布盘的 BusyBox `hush` 在这一步读到空值，计算出的期限变成了零。
   - 计时辅助程序 `tst_timeout_kill` 随即打印超时提示并调用 `kill(-pid, SIGTERM)`。负号表示向编号为 `pid` 的进程组发信号。脚本进程号与监督器建立的进程组号可能不同。若日志紧接着出现 `No such process`，说明目标进程组不存在，脚本仍可继续执行并输出摘要。
   - [单项入口](../../tests/oscomp/ltp-case.sh)在 LoongArch 上为 184 个脚本名称选择工具分区中的 Dash，覆盖两个 C 库目录的绑定挂载、网络、控制组等脚本。Dash 能正确读取局部变量，默认 300 秒乘以 `LTP_TIMEOUT_MUL=3` 得到 900 秒。外层监督器独立计时，默认在 180 秒时请求终止。
5. **动态展开库、共享测试块设备与仍缺的外部工具**：
   - **`libgcc_s.so.1`**：放入 `/boaros-tools/libgcc_s.so.1`，并在 `glibc` 组运行时追加至 `LD_LIBRARY_PATH`，使 `pthread_cancel` 栈展开不再报错。
   - **共享测试分区 `$LTP_DEV`**。初赛引导配置把辅助盘的第三分区（2 GiB，默认格式为 ext4）交给需要独立测试盘的测例，设置 `LTP_DEV=/dev/vdb3` 和 `LTP_DEV_FS_TYPE=ext4`。测例负责挂载和卸载。收到此分区的释放请求时，`ltp-device.sh` 检查挂载表，确认已经卸载后直接结束释放流程，避免对固定分区执行回环设备解绑。[引导配置](../../tests/oscomp/prepare.py) · [设备释放脚本](../../tests/oscomp/ltp-device.sh)
   - **未注入的缺失工具**：测试盘同时缺少 `quotacheck`（且内核未配置磁盘配额）、`ldd`、`cut` 与 `locale`，依赖这些命令的测例自行检查后以 `TCONF` 退出。

6. **RISC-V 的 musl 浮点返回值为什么会出错**

   发布盘的 `/musl/lib/libc.so` 采用软浮点调用约定，`lftest` 等程序采用双精度硬浮点调用约定。调用约定是应用二进制接口（Application Binary Interface，ABI）的一部分，规定了函数从哪些寄存器接收参数、把结果放到哪里。用 `readelf -h` 查看两份文件的 `Flags` 字段，可以分别看到 `soft-float ABI` 和 `double-float ABI`。

   例如，设置 `LTP_TIMEOUT_MUL=3` 时，测试框架调用 `strtod("3", &end)` 将字符串转换为双精度浮点数。软浮点库把结果放入整数寄存器 `a0`，而硬浮点程序从浮点寄存器 `fa0` 取值。此时 `fa0` 仍保存着先前传入的单精度下限 `0.099`，高 32 位全为 1。测试程序将这 64 位解释为双精度数时，得到的是非数（Not a Number，NaN）。乘以 30 后结果仍是非数，RISC-V 的 `fcvt.wu.s` 指令将它转换为 32 位无符号整数时得到最大值 4,294,967,295。

   用同一份 `lftest` 在 Linux 和 BoarOS 上都能复现异常的 `1193046h 28m 15s`。装载匹配的库后，两边都按 30 秒乘以 3 得到 90 秒。

   初赛启动脚本按程序请求的动态装载器路径选择运行库。`/lib/ld-musl-riscv64.so.1` 指向工具盘中的硬浮点库，`/lib/ld-musl-riscv64-sf.so.1` 继续指向发布盘的软浮点库。可以用 `readelf -l` 查看程序请求的路径。

### 5.3 内核配置查询（`/proc/config.gz`）

启动脚本挂载 `/proc` 后，LTP 可以通过 `zcat /proc/config.gz` 查看这份内核的构建配置。以 [`userns02`](https://github.com/oscomp/testsuits-for-oskernel/blob/4b40ee92e8b594fb20e3957ebc2f79ad43aca538/ltp-full-20240524/testcases/kernel/containers/userns/userns02.c) 为例，`CONFIG_USER_NS=y` 是进入测试的前提。父进程创建处于新用户命名空间的子进程，写入用户和组编号映射，再通知子进程继续执行。子进程分别检查 `geteuid()` 和 `getegid()` 是否返回 100。[进程文件系统](../modules/procfs.md)

### 5.4 IPv4 组播脚本的驱动登记与命令包装

- **内建模块清单**：Linux 网络测例（如 `mcast-group-multiple-socket.sh`）通过检查 `/lib/modules/$(uname -r)/modules.builtin` 确认内核是否编入了虚拟以太网对（Virtual Ethernet Pair，`veth`）驱动。启动脚本在运行时登记已编入内核的 `veth`，避免测例因找不到文件误判内核不支持。
- **`ip` / `sysctl` 精简参数补齐**：测试盘 BusyBox `ip` 会忽略 `ip link add name <接口> type veth peer name <对端>` 中的对端接口名，BusyBox `sysctl` 缺少 `-b`（仅输出裸值）选项；[命令适配脚本](../../tests/oscomp/ltp-net-tools.sh) 补齐这两项参数语义，保证组播与路由测例正常创建对端接口并在清理阶段恢复原系统参数。
- **`ulimit -n 4000` 与组播清理**：`mcast-group-multiple-socket.sh` 启动前要求至少 4,000 个打开文件描述符上限（`RLIMIT_NOFILE`）；BoarOS 已将硬上限提升至 `8192` 并完整支持多套接字组播，因此 `mcast-group-multiple-socket.sh` 与 `mcast-group-same-group.sh` 均按正式流程完整执行（[IPv4 组播实现](../modules/kernel-network.md)）。
- **`mc_commo.sh` 工具参数缺失（非内核问题）**：该脚本调用 `netstat -ng`（`-n` 数字显示、`-g` 组播成员表）与 `ps -w`；发布盘 BusyBox 的 `netstat` 不支持 `-g`、`ps` 不支持 `-w`，在参考 Linux 与 BoarOS 上使用同一发布盘均直接报参数错误并以状态 `1` 退出（无 `Summary:`），归为发布盘工具限制（[测例源码](https://github.com/linux-test-project/ltp/blob/20240524/testcases/network/multicast/mc_commo/mc_commo.sh)）。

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
- 调度、进程和并发回归 7 项。`memcg_test_3`、`inotify09`、`starvation`、`fork14`、`keyctl02`、`cve-2016-7117`、`timerfd_settime02`。它们使用长循环、大规模映射或并发压力验证回归。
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

### 6.1 跳过表预编译、事件驱动等待与孤儿清理机制

- **按架构和 C 库预编译跳过分支（`ltp-hook.sh`）**：每组开始时，兼容脚本按当前架构和 C 库一次性把 `ltp-skips.tsv` 生成为按完整文件名匹配的 Shell `case` 分支，免去每项重复调用 `awk` 的开销；原遍历循环仍按官方格式输出开始与结束标记。
- **等待退出与摘要输出**。单项限时启用且进程文件描述符可用时，正常运行和超时后的宽限期都通过该描述符等待退出通知。这样测例一退出，监督器就可以回收进程，无需等下一轮定时检查。单项期限到达时，监督器先发 `SIGTERM`，给测例最多 **2 秒**执行清理并输出 `Summary:`，仍未退出才发 `SIGKILL`。进程描述符等待不可用时，监督器改为间隔检查退出状态。[单项监督器说明](../modules/oscomp-compat.md#32-最小化临时脚本适配与基于-pidfd-的单项监督器)
- **后台进程的影响**。组播和路由重定向脚本退出后留下的后台进程可能继续占用资源，拖慢后续测例。兼容入口为这类脚本启用孤儿进程接管与清理。[单项监督器说明](../modules/oscomp-compat.md#32-最小化临时脚本适配与基于-pidfd-的单项监督器)

---

## 7. `final-2026` 阶段测例与判分细节说明

我们使用 2026 年全国赛线上决赛的公开镜像验证兼容性，也用 BuildStorm 的大型 Rust 编译任务定位性能问题。比如 Cargo 反复查询依赖文件时，内核会多次经过相同的目录前缀。我们沿着这些查询检查目录项复用，又通过编译器读取映射文件时的缺页记录检查相邻页能否成批装入。[路径查找与缓存](../performance.md#四虚拟文件系统virtual-file-systemvfs与-ext4-优化)

准备 LoongArch 运行环境时，我们还用[独立的随机数启动测试](../../tests/userland/rng.py)检查了没有固件种子的情形。早期装载程序时，内核可能漏掉辅助向量中的 `AT_RANDOM` 条目，glibc 在进入 `main()` 前读取它指向的 16 字节时访问了空地址。原版 BuildStorm 运行时保留了固件种子，故障是在这个独立测试中复现的。修复提交 `f16982fd` 修改了[各架构共用的程序装载代码](../../kernel/elf_image.c)，每次装载都提供这 16 字节，同时保留 `getrandom()` 对可信熵的等待条件。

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

---

## 8. 面向官方评测环境与测例套件的改进参考汇总

下面按影响列出建议。能通过更新脚本解决的问题、需要重编发布程序的问题和需要调整计分口径的问题，可以分别处理。

| 所属范围 | 发现的具体问题 | 对评测准确性的影响 | 可行的完善建议 |
| :--- | :--- | :--- | :--- |
| **`basic` 的 `brk`** | 发布程序自带的包装函数用 `int` 返回 64 位堆顶地址，丢失高 32 位 | BoarOS 初赛四组各得 1/3 分，合计稳定丢失 8 分 | 用上游 `a9acdc21` 修正后的包装函数重新构建，并按指针宽度打印堆顶地址 |
| **`BusyBox` 判分清单** | `judge_busybox-glibc.py` 内置 `kill 10` 与 `busybox_cmd.txt` 的 `sh -c 'sleep 5' & ./busybox kill $!` 字符串不匹配 | 实际 `kill` 测试已通过并记 1 分，判分器仍额外生成一条 0 分的 `busybox kill 10` | 将判分器内置清单与 `busybox_cmd.txt` 保持同步 |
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
