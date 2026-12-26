# 比赛评测环境与启动流程

全国大学生计算机系统能力大赛操作系统内核赛道（OS Kernel Competition，OSComp）初赛由平台提供测试盘，参赛项目交付内核镜像和辅助盘。以 RISC-V 64 为例，`make all` 生成 `kernel-rv` 与 `disk.img`。平台另行挂入 `sdcard-rv.img`。内核将测试盘 `/dev/vda` 上的 ext4 挂载为可写根文件系统，测试程序从这里启动。辅助盘 `/dev/vdb` 提供启动种子、用户态工具和可供测例重新格式化的分区。

下文按启动顺序说明根盘上做了哪些准备、哪些组调整了运行参数，以及单项监督器如何处理超时。各组具体检查什么、判分程序如何解读输出，见[测例分析与改进建议](../learning/oscomp-test-issues.md)。

---

## 一、初赛交付物与双盘物理布局

在 `oscomp-compat` 分支执行 `make all`，构建系统按 RISC-V 64 与 LoongArch 64 分别编译内核、启动配置与只读工具集，并将四份交付产物写入仓库根目录。初赛官方容器 `zhouzhouyi/os-contest:20260510` 中的离线构建命令见[分支首页](../../README.md#构建与评测复现)。

| 目标架构 | 参赛项目交付 | 平台提供测试盘 |
| :--- | :--- | :--- |
| **RISC-V 64** | `kernel-rv`、`disk.img` | `sdcard-rv.img` |
| **LoongArch 64** | `kernel-la`、`disk-la.img` | `sdcard-la.img` |

平台启动参数先挂接测试盘、再挂接辅助盘，设备探测顺序直接决定客机块设备命名。[制盘程序](../../tests/oscomp/local_disks.py)每次运行都会重新构建工具集并生成带有全新一次性熵种子的 2,304 MiB 辅助盘（分区表与保留区布局定义于[制盘配置](../../tests/oscomp/inputs.json)）：

| 客机块设备 | 起始偏移与容量 | 所有者与设计用途 |
| :--- | :--- | :--- |
| `/dev/vda` | 整张官方测试盘 | 内核将其上的 ext4 挂载为可写根文件系统 `/`，原样保留 `/glibc`、`/musl`、BusyBox 与各组测例 |
| `/dev/vdb` 保留区 | 偏移 4,096 字节，长 4,096 字节 | 存放带 `BOARSEED` 标记的启动种子记录。客机读出种子后，先将槽位写零并同步，再将种子交给内核 |
| `/dev/vdb1` | 1 MiB 处，128 MiB | 只读挂载至 `/boaros-tools`，提供 `seed`、单项监督器 `case` 及标准 GNU/e2fsprogs/iproute2 工具 |
| `/dev/vdb2` | 129 MiB 处，64 MiB | 文件分配表文件系统（32-bit File Allocation Table，FAT32），启动脚本建立 `/dev/vda2` 软链接以兼容按该设备名访问的测例 |
| `/dev/vdb3` | 193 MiB 处，2,048 MiB | 独立 2 GiB 文件系统测试分区（初始为 ext4），供 `LTP` 文件系统测例执行格式化、挂载与卸载 |

### 客机的计时与宿主机的磁盘操作

初赛使用系统模拟器（Quick Emulator，QEMU）的指令计时模式。两个架构的启动命令都包含以下参数。

```sh
-icount shift=1,align=off,sleep=off -rtc base=utc,clock=vm
```

处理器连续运行时，每条客机指令使虚拟时间前进 2 纳秒。客机运行时，模拟器允许虚拟时间与宿主时间分开推进。若所有虚拟处理器都已休眠，`sleep=off` 允许模拟器直接推进到下一次计时器到期的时刻。例如，测例请求睡眠一秒，客机时钟仍会走过这一秒，宿主机却可能只用了很短时间。客机内的单项监督器按客机时钟计时，外层评测程序按宿主机实际经过的时间限制整轮运行。

磁盘操作由宿主机完成。假设写线程提交请求后休眠，客机没有别的任务可执行，下一次定时器恰好是驱动设置的 30 秒超时。虚拟时间可以在宿主机完成写入之前就到达这个期限。如果驱动据此复位设备，其他正在读写该设备的任务也会收到输入输出错误。

因此，兼容分支的单核内核在块设备中断启用后，等待设备发布完成记录，再按实际返回状态处理读、写和刷新请求。设备中断通常会唤醒等待者。若请求仍在设备中，每过约 1 毫秒客机时间，等待者也会复查一次完成队列。在这段等待期间，如果没有其他任务可运行，空闲线程会保持中断开启，最多轮询到本次复查期限。任务需要调度时，空闲线程提前结束轮询。这样做会占用一部分宿主处理器时间，同时减少客机反复跳到下一个定时事件、提前触发用户程序超时的机会。驱动在取得完成记录前保留请求及其数据缓冲区。启动早期采用轮询时仍检查 30 秒期限。若中断启用后设备一直没有响应，等待会持续到设备报告故障或外层评测程序结束虚拟机。

---

## 二、从内核引导到第一条测例：启动时序与安全熵注入

[构建脚本](../../tests/oscomp/prepare.py)把各架构的动态装载器路径、设备节点、测试组和单项时限填入 [`init.sh` 模板](../../tests/oscomp/init.sh)，生成编入内核的启动配置。内核挂载根盘后启动第一个用户进程 `/musl/busybox`，参数相当于 `/musl/busybox sh -c "$startup"`。其中 `startup` 是构建时生成的脚本文本。

1. **准备命令与设备。** BusyBox 把内置命令链接到 `/bin`，建立动态装载器链接和 `/dev/console`、`/dev/zero`、`/dev/random` 等节点。程序通过节点访问设备，实际读写由内核驱动处理。
2. **挂载运行时文件系统。** 脚本在 `/proc`、`/sys` 和 `/dev/shm` 上分别挂载进程文件系统、系统文件系统和临时文件系统。挂载后，程序可以查询进程状态、内核配置与块设备属性。
3. **准备工具和随机数。** 脚本给两份 `basic/run-all.sh` 补上执行权限，只读挂载 `/dev/vdb1` 到 `/boaros-tools`，再运行 `seed`。
4. **准备测试账户与网络工具。** 启用 Linux 测试项目（Linux Test Project，LTP）组时，脚本补齐缺失的账户记录，登记已编入内核的虚拟以太网驱动，并为 `ip` 和 `sysctl` 建立命令入口。
5. **按组运行。** 每组先在 `/glibc` 后在 `/musl` 中用独立的命令解释器运行，分别设置命令和共享库的搜索路径。两组共用可写根盘，后续组可以看到前面写入的文件。

### 为什么每次制盘都要生成新种子

初赛的 QEMU 配置缺少虚拟随机数设备 `virtio-rng`。启动时，BoarOS 的随机数生成器需要积累 256 位可信熵才能满足普通请求。程序若在就绪前调用 `getrandom(buf, 32, 0)` 会等待。改用 `getrandom(buf, 32, GRND_NONBLOCK)` 时，C 库返回 −1 并设置 `errno = EAGAIN`，程序可以稍后重试。

为了让启动早期的程序就能取得随机字节，初赛使用辅助盘传递一次性种子。

1. [制盘程序](../../tests/oscomp/local_disks.py)调用宿主机的 `os.getrandom()` 取得 64 字节，把种子、格式版本、架构编号、长度和校验值写入辅助盘保留区。每次制盘独立取种。
2. 客机的 [`seed.c`](../../tests/oscomp/seed.c) 核对设备、分区布局和种子记录。它把种子复制到内存，用 4,096 个零字节覆盖原槽位，再调用 `fsync(raw)` 等待虚拟块设备确认同步。如果这一步失败，程序停止，不向内核申报熵。
3. 同步成功后，程序打开 `/dev/random`，用 `ioctl(fd, RNDADDENTROPY, &entropy)` 混入 64 字节并申报 256 位熵，清除临时缓冲区，再用 `ioctl(fd, RNDGETENTCNT, &bits)` 检查计数。最后用 `getrandom(&byte, 1, GRND_NONBLOCK)` 确认能读到一个字节。

写零只改变客机当前使用的磁盘镜像。若从启动前的快照恢复，原来的种子也会随之恢复。因此再次运行要生成新的辅助盘。内核怎样区分混入的材料和可信熵，见[内核随机数与可信熵](../learning/random-source.md)。

---

## 三、各组的运行参数和工具依赖

IOzone 和 lmbench 都由当前 C 库目录的 BusyBox 直接执行测试盘上的脚本。下表列出各组运行时需要的环境。

| 适用范围 | 兼容层处理方式 | 客观原因与语义依据 |
| :--- | :--- | :--- |
| **`iozone`** | 测试进程继承启动进程的调度策略 | 四个写进程的计速窗口可能不同。判分器取单进程最大值，整组完成时间还取决于最后退出的进程。[调度与计速分析](../learning/oscomp-test-issues.md#14-iozone-计速窗口与调度配置) |
| **`libc-test`** | [兼容脚本](../../tests/oscomp/libctest-hook.sh)让 BusyBox 直接解释盘上的 `run-static.sh` 和 `run-dynamic.sh`，保留两份脚本里的原始命令 | 两份脚本缺少 `#!` 解释器声明。改用 `shift=1` 后，`clocale_mbfuncs` 在默认 5 秒内即可完成检查。[计时原因与复测结果](../learning/oscomp-test-issues.md#24-libc-test-的执行环境与字符转换测试超时) |
| **`lmbench`** | 将 `/code/lmbench_src/bin/build/lmbench_all` 链接到当前 C 库目录下的 `lmbench_all` | 测试盘上的 `hello` 脚本用这个绝对路径调用 `lmbench_all hello "$@"`。采样窗口和轮数由原程序决定。[采样机制](../learning/oscomp-test-issues.md#15-lmbench-测量内容与采样设置) |
| **`ltp`** | 把 `$LTPROOT/testcases/bin` 放在当前 C 库目录之前，按测例选择附加工具或解释器 | 避免 Lua 目录里的同名 `test.sh` 覆盖 LTP 的公共函数 |
| **LoongArch musl 动态程序** | 通过 `LD_PRELOAD=/boaros-tools/linux-sched.so` 装入四个调度函数 | 盘内 musl 的这四个入口直接报告 `ENOSYS`。[包装函数](../../tests/oscomp/sched_compat.c)通过 `syscall()` 转发给内核，由内核检查权限和参数。例如 `sched_setscheduler(pid, policy, param)` 对应 `syscall(119L, (long)pid, (long)policy, param)` |

### 工具分区提供什么

[制盘程序](../../tests/oscomp/local_disks.py)将交叉编译的命令行工具和交叉工具链提供的运行库放入只读分区 `/boaros-tools`。[单项启动脚本](../../tests/oscomp/ltp-case.sh)按需调整命令搜索路径，动态链接程序则通过启动时建立的装载器链接找到对应的运行库。

| 上游组件与版本 | 交付产物 | 服务的官方测试场景 |
| :--- | :--- | :--- |
| **e2fsprogs 1.47.2** | `mke2fs`、`mkfs.ext2/3/4`、`mke2fs.conf`、`debugfs` | 弥补测试盘缺格式化与调试工具的缺口（`mkfs01`、`fanotify22` 等，移植补丁处理版本探测与设备名后置 `-R` 选项） |
| **GNU Coreutils 9.5** | `stat`、`df`、`date` | 弥补精简版 BusyBox 缺失 `--printf`、`-T/-x/-P` 与相对日期解析的缺口（`df01.sh`、`ar01.sh`） |
| **Dash 0.5.12** | `/boaros-tools/dash` | LoongArch 为 184 个脚本名称配置 Dash，让 LTP 计时函数读到正确的超时参数。跳过规则仍优先执行 |
| **Binutils 2.43.1、GNU Awk 5.3.1、file 5.45** | `ar`、`nm`、`readelf`、`gawk`、`file` 与魔数库 | `ar01.sh`、`nm01.sh`、`file01.sh` 的归档、符号与格式识别验证 |
| **Shadow 4.16.0** | `useradd`、`userdel`、`groupdel` | `add_key05` 临时账户创建、密钥环配额验证与清理 |
| **iproute2 6.1.0** | `ss` | `sendfile01.sh` 经 `NETLINK_SOCK_DIAG` 核对监听套接字与 `/proc/<pid>/fd` |
| **RISC-V musl 交叉工具链** | `ld-musl-riscv64.so.1` | 为双精度硬浮点程序提供匹配的动态装载器和 C 库，避免[浮点返回值传递错误](../learning/oscomp-test-issues.md#risc-v-上的异常超长时限来自浮点调用约定) |
| **glibc 区域设置数据** | `C.utf8/` | 供调用 `setlocale(LC_CTYPE, "C.UTF-8")` 的程序加载字符转换规则。[原盘缺少数据时的计时问题](../learning/oscomp-test-issues.md#25-libcbench-缺少字符编码数据时仍会打印耗时) |
| **工具链运行库** | `libgcc_s.so.1` | 补齐发布盘 `/glibc/lib/` 缺省导致的 `pthread_cancel` 栈展开失败 |

<a id="32-最小化临时脚本适配与基于-pidfd-的单项监督器"></a>

### 基于 `pidfd` 的单项超时监督与孤儿清理

初赛遍历脚本逐一处理 `ltp/testcases/bin/` 中的普通文件。[脚本生成器](../../tests/oscomp/ltp-hook.sh)在每个 C 库组开始时读取一次[跳过表](../../tests/oscomp/ltp-skips.tsv)，生成按完整文件名匹配的 `case` 分支，省去逐项启动 `awk` 查表的开销。命中规则时输出 `BOAROS-CASE SKIP` 和原因，其他文件交给[单项监督器](../../tests/oscomp/case.c)。

每个测例的子进程通过 `syscall(SYS_clone, CLONE_NEWNS | SIGCHLD, NULL, NULL, 0, NULL)` 启动。`CLONE_NEWNS` 让它继承一份独立的挂载树，`SIGCHLD` 让父进程在它退出时收到通知。格式化测试共用辅助盘上的 `/dev/vdb3`。如果一个程序在卸载前被终止，最后一个持有该挂载命名空间的进程退出后，内核可以回收这份挂载树。下一个程序从监督器原有的挂载树开始。分区上的数据仍由测例自行格式化和写入。

初赛脚本进入 LTP 组后设置 `LTP_TIMEOUT_MUL=3`。采用 LTP 公共测试框架的 C 程序会把默认的 30 秒超时余量放宽到 90 秒，再加上测例声明的运行时长。采用 `tst_test.sh` 的脚本也会读取这个变量，默认的 300 秒内部期限会变为 900 秒。监督器按客机单调时钟限制整个测例的运行时间。默认上限为 180 秒，只有需要完成 100 轮接口切换和回显检查的 [`if-mtu-change.sh`](../learning/oscomp-test-issues.md#6-ltp-跳过表与分类统计) 使用 2700 秒。将 `OSCOMP_CASE_TIMEOUT` 设为其他值时，所有测例统一使用指定值。

1. **进程组隔离与孤儿接管。** 监督器为被测子进程创建独立进程组，待自己退回原组后经管道放行子进程，使其可自由调用 `setsid()`；针对组播与路由重定向脚本，监督器另负责接管并清理脱离进程组的孤儿进程，避免残余后台流量干扰后续测试。
2. **等待退出。** 默认单项期限为 **180 秒客机单调时钟时间**。这段时间包括建立挂载命名空间、执行测例和等待子进程退出。监督器通过 `pidfd_open(child, 0)` 取得进程描述符，调用 `syscall(SYS_ppoll, &exit_poll, 1, &timeout, NULL, 0)` 等待退出通知或期限到达。`timeout` 是剩余等待时间。子进程退出后，监督器就可以调用 `wait4()` 回收它。若无法打开进程描述符，或等待接口发生无法重试的错误，才改为每隔 20 毫秒检查一次。
3. **超时处理。** 到期后先发送 `SIGTERM`，给测例最多 **2 秒**清理并打印摘要。仍未退出时再发送 `SIGKILL`。监督器对超时返回 124，对准备或计时失败返回 125。`BOAROS-CASE START` 中的 `monotonic_ms` 是启动时刻，`BOAROS-CASE END` 中的 `elapsed_ms` 包括准备、执行、等待和清理。[部分摘要怎样计分](../learning/oscomp-test-issues.md#怎样读-ltp-日志)

---

## 四、复现初赛（`pre-20250615`）与决赛（`final-2026`）

官方测试盘镜像存放在由 Git 忽略的 `sdcard/` 目录中（镜像来源与参考仓库详见[公开测例仓库](https://github.com/oscomp/testsuits-for-oskernel)）：

| 竞赛阶段 | 本地镜像目录 | 两种架构文件名 | 对应的参考验证目录 |
| :--- | :--- | :--- | :--- |
| **[初赛](https://github.com/oscomp/testsuits-for-oskernel/releases/tag/pre-20250615)** | `sdcard/pre-20250615/` | `sdcard-rv.img`、`sdcard-la.img` | `references/oscomp-autotest/` |
| **[决赛公开镜像](https://github.com/oscomp/testsuits-for-oskernel/tree/final-2026)** | `sdcard/final-2026/` | `sdcard-rv-pub.img`、`sdcard-la-pub.img` | `references/oscomp-testsuits/`（`final-2026` 分支） |

### 常用一键验证入口

```sh
make test-oscomp-host     # 宿主机单元测试（双盘布局、脚本生成、监督器与采集解析）
make test-oscomp-compat   # 使用当前工作区代码对双架构运行初赛诊断
make test-oscomp-pre      # 使用当前 Git 提交在官方初赛容器内完整构建并复现
make test-oscomp-final    # 使用 8 核 / 8 GiB 复现决赛公开镜像（CAgent 与 BuildStorm）
```

- **初赛单组快速定位**：若仅复查 LoongArch 的 LTP 组，可执行以下诊断命令（使用同一套制盘逻辑生成可写副本）：
  ```sh
  python3 -B tests/oscomp/run.py --arch loongarch --groups ltp --output build/oscomp-la-ltp-check
  ```
- **初赛官方容器完整复现（`pre.py`）**：[`pre.py`](../../tests/oscomp/pre.py) 经 `git archive HEAD` 打包当前提交在离线容器内执行 `make all`（未提交改动不会混入），将官方盘作为只读底盘配合 QEMU 写时复制镜像（QCOW2）层运行。依据仓库固定的[本地框架配置](https://github.com/oscomp/autotest-for-oskernel/blob/d1bb3a3c4b27274e196a2648518525c1a304e339/kernel/judge/config.json)，单台虚拟机分配单核、1 GiB 内存及 **3,600 秒**整机预算（线上平台通常设为 7,200 秒）。验收时须核对组结束标记、`BOAROS-EVAL COMPLETE`、内核关机日志与 QEMU 退出原因；既有运行目录可通过 `python3 -B tests/oscomp/pre.py --collect-existing <运行目录>` 重新解析报告。
- **决赛八核大型负载复现（`final.py`）**：[`final.py`](../../tests/oscomp/final.py) 构建 8 核内核（`build/riscv-user-smp8/kernel-rv` 与 `build/loongarch-smp8/kernel-la`），配置 **8 GiB 内存**、Debian 根盘副本、`virtio-rng` 与网卡，经[`final-2026-init.sh`](../../tests/oscomp/final-2026-init.sh) 原生执行 **CAgent** 与 **BuildStorm**，并在运行结束关机后自动调用 `e2fsck -fn` 检查根盘一致性：
  ```sh
  # 示例：仅运行 RISC-V 的 BuildStorm 编译压测（另一题用 --groups cagent）
  python3 -B tests/oscomp/final.py --arch riscv --groups buildstorm
  ```
  需要绑核消减宿主抖动时，可成对传入 `--host-vcpu-cpus`（8 个互不相同的宿主核）与 `--host-io-cpu`（QEMU 主线程与 I/O 线程）；排障可用 `--diagnostic-timeout` 与 `--keep-disks`。两道题目的计时窗口与判分细节见[决赛测例与判分说明](../learning/oscomp-test-issues.md#7-final-2026-阶段测例与判分细节说明)。
