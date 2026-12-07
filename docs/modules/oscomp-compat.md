# OSComp 双架构评测环境适配

全国大学生计算机系统能力大赛操作系统内核赛（OS Kernel Competition，OSComp）的初赛与决赛各自提供独立的官方发布磁盘镜像与判分流程。本文面向读者与评审，系统说明 BoarOS 在 `oscomp-compat` 分支中如何构造第二辅助盘、离线交叉编译补齐标准 Linux 工具、安全注入启动随机熵、引导用户态测例运行、用单测例监督器约束异常挂死，以及如何采集并判读最终评测报告。

各评测组（`basic`、`BusyBox`、`libc-test`、`IOzone`、`iperf`、`lmbench`、`LTP` 与 `final-2026`）测例自身的问题成因、涉及的 Linux 系统调用原型与宏常量含义，见[OSComp 官方测例问题与兼容说明](../learning/oscomp-test-issues.md)。

---

## 一、原始测试镜像、框架目录与构建隔离

两套官方发布镜像统一解压存放在主工作区下（已被 Git 忽略）的 `sdcard/` 目录中，镜像与判分脚本上游来源均为 [testsuits-for-oskernel](https://github.com/oscomp/testsuits-for-oskernel)：

| 评测阶段 | 上游版本来源 | 本地解压路径 |
| :--- | :--- | :--- |
| **初赛** | [`pre-2025` 分支](https://github.com/oscomp/testsuits-for-oskernel/tree/pre-2025) / [`pre-20250615` 发布](https://github.com/oscomp/testsuits-for-oskernel/releases/tag/pre-20250615) | `sdcard/pre-20250615/sdcard-rv.img`<br>`sdcard/pre-20250615/sdcard-la.img` |
| **决赛** | [`final-2026` 分支](https://github.com/oscomp/testsuits-for-oskernel/tree/final-2026) | `sdcard/final-2026/sdcard-rv-pub.img`<br>`sdcard/final-2026/sdcard-la-pub.img` |

评测框架与判分脚本的本地检出位置约定如下（如镜像位于其他目录，可通过运行脚本参数 `--images-dir` 覆盖）：
- **初赛官方框架**：检出至 `references/oscomp-autotest/`；
- **决赛判分仓库**：检出 `final-2026` 分支至 `references/oscomp-testsuits/`。

### 宿主模板、客机运行盘与双架构独立配置

- **双盘挂载与保护官方原盘**：初赛虚拟机同时挂两块盘——第一块盘（`/dev/vda`）是官方发布盘（作为根文件系统 `/` 挂载），第二块盘（`/dev/vdb`）是我们构建的辅助盘（`disk.img` / `disk-la.img`）。由于客机启动时须在第一块根盘 `/dev/vda` 上补建缺失的 `/etc/passwd`、`/etc/group`，测例也会写入临时文件，为不污染宿主机上的官方原盘：
  - 普通本地诊断（`make test-oscomp-compat` / `run.py`）先复制独立的可写原始副本供本次运行使用；
  - 容器复现（`make test-oscomp-pre`）则把宿主机官方原盘设为只读底盘（backing file），用 `qemu-img create -f qcow2 -b ...` 为第一块根盘 `/dev/vda` 套上一层临时的 **QEMU 写时复制镜像（QEMU Copy-On-Write version 2，QCOW2）**——客机读原盘内容时直接读只读底盘，所有启动补齐与测试写入都留在临时 QCOW2 差分层中，原盘保持完全不变。
- **双架构独立构建配置**：
  - **初赛默认交付（单核）**：`make all` 使用默认单核配置离线生成 `kernel-rv`、`kernel-la`、`disk.img` 与 `disk-la.img`，RISC-V 64 与 LoongArch 64 各自独立编译监督器（`case`）与启动配置 `init.json`。`INIT_CONFIG_RV` 与 `INIT_CONFIG_LA` 可单独覆盖一侧；显式传入 `INIT_CONFIG=config/init.json` 时同时覆盖双侧以恢复通用配置。
  - **决赛独立构建（8 核）**：`make test-oscomp-final` 由 [`final.py`](../../tests/oscomp/final.py) 传入 `SMP=1 USER_SMP=1 SMP_CPUS=8 LA_SMP=1 LA_SMP_CPUS=8 COST_DIAGNOSTICS=0` 及独立的 `INIT_CONFIG_RV`/`INIT_CONFIG_LA`，产物分别输出到 `build/riscv-user-smp8/kernel-rv` 与 `build/loongarch-smp8/kernel-la`，不覆盖默认单核交付物。并发运行多组不同配置测试前，应将内核与构建清单复制到独立目录。

---

## 二、官方双盘布局、离线工具链与启动熵注入

### 2.1 辅助盘几何布局（2,304 MiB MBR）

默认 `make all` 在固定官方容器（`zhouzhouyi/os-contest:20260510`，QEMU 10.0.2）内完全离线生成两块 **2,304 MiB（`2,415,919,104` 字节）**的主引导记录（Master Boot Record，MBR）辅助盘：RISC-V 64 交付 `disk.img`（平台评测中复制为 `disk-rv.img`），LoongArch 64 交付 `disk-la.img`。固定分区几何由 [`tests/oscomp/inputs.json`](../../tests/oscomp/inputs.json) 统一维护：

| 设备节点 | 起始偏移 / 容量 | 文件系统与用途 |
| :--- | :--- | :--- |
| `/dev/vdb` LBA 8（偏移 4,096 B） | 4,096 字节保留槽 | 一次性宿主机启动熵种子记录（魔数 `BOARSEED`），缓存模板镜像中恒为全零 |
| `/dev/vdb1`（MBR 类型 `0x83`） | 1 MiB / 128 MiB | 1 KiB 块大小 ext4，只读挂载至 `/boaros-tools`，存放离线交叉编译的标准工具、脚本与监督器 |
| `/dev/vdb2`（MBR 类型 `0x0c`） | 129 MiB / 64 MiB | FAT32（512 字节簇，由容器内 `dosfstools 4.2` 格式化），启动脚本为其建立 `/dev/vda2` 符号链接供测例使用 |
| `/dev/vdb3`（MBR 类型 `0x83`） | 193 MiB / 2,048 MiB | 4 KiB 块大小 ext4，导出为 `LTP_DEV=/dev/vdb3` 供 Linux 测试项目（Linux Test Project，LTP）反复格式化和挂载 |

### 2.2 离线工具分区（`/boaros-tools`）组件清单

工具分区携带的全部上游源码归档均随仓库保存在 `third_party/sources/`，在无网络环境下用容器内置 `musl` 交叉编译器静态构建（LoongArch 装载段满足 16 KiB 页对齐），**绝不修改官方测试盘镜像内的任何测例文件**：

| 上游组件与版本 | 交付产物 | 解决的评测盘环境缺失问题 |
| :--- | :--- | :--- |
| **`e2fsprogs 1.47.2`** | `mke2fs`（链接为 `mkfs.ext2/3/4`）、`mke2fs.conf`、`debugfs` | 补齐测试盘缺失的 ext 系列格式化与调试工具（供 `mkfs01`、`fanotify22` 等使用）。仅施加两处最小移植补丁：`e2fsprogs-boaros-uname.patch` 避免把 `#1 BoarOS` 误判为早期 Linux 而生成 `revision 0` 镜像；`e2fsprogs-debugfs-options.patch` 让静态 `musl` 版 `debugfs` 的 `getopt_long()` 识别设备名后的 `-R` 选项。 |
| **`GNU Coreutils 9.5`** | `stat`、`df`、`date` | 补齐精简版 BusyBox 缺失的 GNU 选项（如 `stat --printf`、`df -T/-x/-P`、`date -d "next day"`），服务于 `df01.sh` 与 `ar01.sh`。 |
| **`Dash 0.5.12`** | `/boaros-tools/dash` | 替代 LoongArch 发布盘 BusyBox `hush` 解释 11 个 LTP Shell 脚本，避免 `hush` 对 `eval "local timeout=\$$1"` 展开为空导致 LTP 计时器误判为 0 秒立即发 `SIGTERM`（详见[Shell 计时分析](../learning/oscomp-test-issues.md#52-缺失工具缺失共享库与精简版-busybox-命令能力不足)）。 |
| **`GNU Binutils 2.43.1`** | `ar`、`nm`、`readelf` | 补齐归档与 ELF 符号工具，服务于 `ar01.sh`、`nm01.sh`、`file01.sh`。 |
| **`GNU Awk 5.3.1` 与 `file 5.45`** | `gawk`、`file` 及魔数识别库 | 补齐 `nm01.sh` 依赖的 `gensub()`/词边界正则与 `file01.sh` 依赖的文件类型识别数据库。 |
| **`Shadow 4.16.0`** | `useradd`、`userdel`、`groupdel` | 供 `add_key05` 在可写根盘上创建与清理临时账户并核对 `/proc/key-users` 密钥额度。 |
| **`iproute2 6.1.0`** | `ss`（含固定解析器 `iproute2-6.1.0-ssfilter.c`） | 供 `sendfile01.sh` 通过内核 `NETLINK_SOCK_DIAG` 与 `/proc/<pid>/fd` 核对监听进程。 |
| **`libgcc_s.so.1`（容器工具链）** | `/boaros-tools/libgcc_s.so.1` | 补齐官方盘 `/glibc/lib/` 缺失的 GCC 栈展开共享库，使 `glibc` 组 `pthread_cancel` 测例能够通过 `dlopen()` 完成线程栈展开。 |
| **`ltp-net-tools.sh`** | 轻量命令包装（`ip` / `sysctl`） | 补齐测试盘 BusyBox `ip link add ... peer name` 丢失对端名与 `sysctl -b` 选项缺失。 |

> [!TIP]
> **确定性缓存复用**：工具与模板盘缓存存放在 `build/tools/oscomp-local/`（可通过环境变量 `OSCOMP_LOCAL_CACHE` 重定向）。复用前自动核对编译器、C 库、源码、编译参数与产物 SHA-256 哈希；若宿主机缺少对应交叉工具链，准备脚本会以 `--pull=never --network none` 自动拉起固定容器完成构建。

### 2.3 一次性启动熵注入协议（`tests/oscomp/seed.c`）

初赛官方 QEMU 命令行未挂载虚拟随机数设备（`virtio-rng`）。按 Linux 密码学随机数规范，内核熵池未收集满 **256 位**可信熵前，`getrandom(..., GRND_NONBLOCK)` 必须返回 `-EAGAIN`；BoarOS 绝不通过降低安全标准伪造就绪，而是采用**“宿主一次性取种 → 客体读入并覆零落盘 → 特权接口注入熵池”**的严格一次性协议（内核熵池设计见[内核随机数与可信熵](../learning/random-source.md)）：

```mermaid
flowchart LR
    Host["1. 宿主制盘（local_disks.py）<br/>调用宿主 getrandom 取 64 B<br/>写入 LBA 8：BOARSEED + ver=1<br/>+ ELF_ARCH + len=64 + CRC32"]
    GuestCheck["2. 客机 PID 1 启动 /boaros-tools/seed<br/>核对 / (252:0)、/dev/vda、/dev/vdb (2304 MiB)<br/>512 B 扇区、可写状态、MBR 三分区与 CRC32"]
    Erase["3. 覆零并强制落盘<br/>用 4,096 B 全零覆盖 LBA 8 槽<br/>对裸盘 /dev/vdb 执行 fsync()"]
    Credit["4. 特权接口注入 256 位熵<br/>ioctl(/dev/random, RNDADDENTROPY)<br/>校验 RNDGETENTCNT >= 256 与 getrandom 就绪"]
    Scrub["5. 擦除内存临时副本<br/>继续后续挂载与测例执行"]

    Host --> GuestCheck --> Erase --> Credit --> Scrub
```

- 缓存模板中的 LBA 8 槽恒为全零；每次执行 `make all` 或 `tests/oscomp/local_disks.py` 生成运行盘时，宿主都会按架构独立重新获取 64 字节新种子。
- 已消费过种子的辅助盘不能作为新盘二次启动（即使上次启动中途失败也须重新准备辅助盘）；`seed` 在任一校验、覆零、落盘或注入失败时均打印失败阶段与 `errno`，并以退出码 `125` 立即中止启动。

### 2.4 本地运行盘准备与手动 QEMU 启动示例

`make run-riscv`、`make debug-riscv`、`make run-loongarch` 与 `tests/oscomp/run.py` 均共用 `tests/oscomp/local_disks.py`：根盘通过 `cp --reflink=never --sparse=never` 原样复制并 `fsync` 落盘后再启动计时，从不通过宿主 `debugfs` 修改根盘。手动启动 RISC-V 双盘示例：

```sh
make all
python3 -B tests/oscomp/local_disks.py --arch riscv --output build/oscomp-manual-rv
qemu-system-riscv64 -machine virt -bios default -kernel kernel-rv -m 1G -smp 1 -nographic -no-reboot \
  -drive file=build/oscomp-manual-rv/root.img,if=none,format=raw,id=x0 \
  -device virtio-blk-device,drive=x0,bus=virtio-mmio-bus.0 \
  -drive file=build/oscomp-manual-rv/scratch.img,if=none,format=raw,id=x1 \
  -device virtio-blk-device,drive=x1,bus=virtio-mmio-bus.1
```

LoongArch 手动启动改为 `--arch loongarch` 与独立输出目录，QEMU 换用 `-cpu la464 -kernel kernel-la`、去掉 `-bios default`，并将两块盘改为 `virtio-blk-pci`。

---

## 三、初赛用户态引导、最小适配与单项监督器

### 3.1 PID 1 用户态引导流程（`tests/oscomp/init.sh`）

内核挂载官方根盘后，首个用户进程（PID 1）直接执行原盘 `/musl/busybox sh -c`，脚本主体来自 [`tests/oscomp/init.sh`](../../tests/oscomp/init.sh)（由 [`prepare.py`](../../tests/oscomp/prepare.py) 注入架构设备号与解释器链接后编入启动配置）：

1. **基础目录与设备节点**：创建 `/bin` 并 `busybox --install -s /bin`，建立根盘（`252:0`）、辅助盘（`252:16`）、三分区（`252:17..19`）及 `loop` 节点，挂载 `/proc`、`/sys`、`/dev/shm`。
2. **动态链接器路径对齐**：按 `inputs.json` 为双架构的 `glibc` 与 `musl` 创建实际 ELF `PT_INTERP` 解释器符号链接（LoongArch 涵盖 `/lib`、`/lib64`、`/usr/lib64`，RISC-V 涵盖普通与软浮点 `musl` 名称）。
3. **工具分区、内核模块清单与启动熵**：只读挂载 `/dev/vdb1` 至 `/boaros-tools`，运行 `seed` 注入可信熵，建立 `/dev/vda2 -> /dev/vdb2` 别名，并将已编入内核的 `veth` 写入 `/lib/modules/$(uname -r)/modules.builtin` 供网络组播测例检测；导出 `LTP_DEV=/dev/vdb3` 与 `LTP_DEV_FS_TYPE=ext4`。
4. **测试组遍历与环境隔离**：默认按 `basic`、`busybox`、`cyclictest`、`iozone`、`iperf`、`libcbench`、`libctest`、`lmbench`、`lua`、`netperf`、`ltp` 顺序执行，每组先 `glibc` 后 `musl`，分别隔离工作目录与 `LD_LIBRARY_PATH`：
   - 仅对 `basic/run-all.sh` 补齐缺失的执行位（官方盘原为 `0644`）；
   - 对 `lmbench` 建立 `/code/lmbench_src/bin/build/lmbench_all` 指向当前 C 库原二进制，导出 10 毫秒采样窗口（`ENOUGH=10000`）并为适用子项传 `-N 3`（详见[lmbench 测量与采样设置](../learning/oscomp-test-issues.md#15-lmbench-测量内容与采样设置)）；
   - 进入 `ltp` 前在可写根盘补齐缺失的 `/etc/passwd`（`root`、`nobody`）与 `/etc/group`（`root`、`daemon`、`nogroup`），并确保 `$LTPROOT/testcases/bin` 排在 `/$libc` 之前避免与 Lua 同名脚本 `test.sh` 冲突；
   - `ltp-case.sh` 为 6 个依赖特定 GNU 或网络工具的测例将 `/boaros-tools` 放在 `PATH` 最前方，让脚本先找到所需工具。
   - 测例按自己的清理流程卸载 `/dev/vdb3`。上游的设备释放接口也会收到这个固定分区的释放请求。`ltp-device.sh` 按主、次设备号检查调用者的挂载表，确认分区已经卸载后直接返回成功，避免对固定分区执行回环设备解绑。其他设备请求交由上游 `tst_device` 处理。

### 3.2 最小化临时脚本适配与基于 `pidfd` 的单项监督器

- **`libctest` 解释器适配（`tests/oscomp/libctest-hook.sh`）**：官方盘 `run-static.sh` 与 `run-dynamic.sh` 缺少 `#!/bin/sh` 头部，直接执行会触发 `-ENOEXEC`。适配脚本仅在 `/tmp` 临时外层脚本副本中将这两处调用改为显式由当前 C 库自带的 `busybox sh` 执行，要求恰好匹配一处（否则返回 `125`），内层脚本与判分逻辑一字不改；启用状态与脚本哈希均记入报告的 `script_adaptations` 字段。
- **LTP 单项监督器（`tests/oscomp/case.c`）**：静态无库纯系统调用程序，通过 `ltp-hook.sh` 在临时脚本副本的单项执行点接入，职责清晰且零侵入：
  1. **进程组隔离与会话兼容**：监督器以自身 PID 新建测试进程组，子进程 `fork` 继承该组并在管道同步等待监督器切回原进程组后才执行测例。这样既允许直接子进程调用 `setsid()` 建立新会话，又能在超时时同时向测试进程组与尚未回收的直接子进程发送终止信号。
  2. **等待退出与超时终止**。启用单项限时时，监督器通过 `pidfd_open(child, 0)` 获取直接子进程的文件描述符，由 `ppoll()` 等待退出通知或期限到达，再由 `wait4()` 读取退出状态并回收子进程。默认期限为 **90 秒**（`BOAROS_LTP_CASE_TIMEOUT`）。到期后先发 `SIGTERM`，让测例有机会执行清理并输出摘要。随后用同一描述符继续等待退出，最多再等 **2 秒**，仍未退出就发 `SIGKILL`。打开进程描述符失败，或 `ppoll()` 遇到无法继续等待的错误时，改由 `wait4()` 检查退出状态，两次检查之间请求休眠 20 毫秒。诊断时将单项限时设为 `0`，则直接用 `wait4()` 阻塞等待退出。`BOAROS-CASE START` 至 `END` 的 `elapsed_ms` 按单调时钟计量，包含启动、等待和清理。超时返回 **124**，准备或计时错误返回 **125**。
  3. **减轻后台进程对后续测例的干扰**。部分组播和路由重定向脚本会让后台进程进入新会话。主脚本退出后，这些进程仍可能占用处理器或网络资源，并且已离开监督器集中清理的原测试进程组。兼容入口为这类脚本启用孤儿进程接管，由监督器清理主脚本退出后留下的孤儿进程。
  4. **跳过表编译与内核配置自省**：每组开始前 `ltp-hook.sh` 一次性按当前 C 库筛选 [`ltp-skips.tsv`](../../tests/oscomp/ltp-skips.tsv)（共 188 项：glibc 186 项、musl 188 项，逐类依据见[LTP 跳过表与分类统计](../learning/oscomp-test-issues.md#6-ltp-跳过表与分类统计)）；诊断时另支持 `--diagnostic-exclude` 记录 `EXCLUDE`。LTP 还可按标准路径直接通过 `/proc/config.gz` 查询内核构建特性（见[进程文件系统](procfs.md)）。

---

## 四、LoongArch musl 调度环境适配（`linux-sched.so`）

官方初赛盘的 LoongArch `musl` 将 `sched_setparam`、`sched_setscheduler`、`sched_getscheduler` 与 `sched_getparam` 四个库函数硬编码为直接返回 `ENOSYS`（未真正陷入内核）。兼容分支仅在 LoongArch `musl` 子环境中通过轻量动态共享对象（Dynamic Shared Object，DSO）补通系统调用路径：

1. **离线编译装盘**：`make all` 将 [`tests/oscomp/sched_compat.c`](../../tests/oscomp/sched_compat.c) 编译为 LP64D、16 KiB 段对齐的 `linux-sched.so` 并放入 `disk-la.img` 的 `/boaros-tools` 分区。
2. **精准限定作用域**：`prepare.py` 写入环境变量 `BOAROS_LINUX_SCHED_PRELOAD=/boaros-tools/linux-sched.so`；`init.sh` 仅在进入 LoongArch `musl` 测试子环境时将其导出为 `LD_PRELOAD`，其他架构与 `glibc` 子环境一律清除该变量（静态链接程序不受 `LD_PRELOAD` 影响）。
3. **透明转发**：四个包装函数借用进程原有的 `musl` `syscall()` 分别发起编号 `118`、`119`、`120`、`121` 的原生 Linux 系统调用，并按标准约定设置线程局部 `errno`。

---

## 五、`final-2026` 决赛公开镜像入口

`final-2026` 基于公开 Debian 根文件系统评测 **CAgent** 与 **BuildStorm** 两道赛题。入口脚本 [`tests/oscomp/final.py`](../../tests/oscomp/final.py) 与 `make test-oscomp-final` 自动完成 8 核多核内核构建、独立磁盘副本运行、上游判分与一致性检查：

```sh
make test-oscomp-final

# 自定义架构、测试组、镜像目录与宿主绑核
python3 -B tests/oscomp/final.py --arch both \
  --groups all \
  --images-dir /path/to/images \
  --host-vcpu-cpus 8,9,10,11,12,13,14,15 --host-io-cpu 0
```

核心运行特性：
- **8 核 SMP / 8 GiB 独立产物**：通过 `INIT_CONFIG_RV` / `INIT_CONFIG_LA` 独立构建 8 核内核（`build/riscv-user-smp8/kernel-rv` 与 `build/loongarch-smp8/kernel-la`），不覆盖默认单核初赛产物；虚拟机配置 8 核、8 GiB 内存、VirtIO 块设备、VirtIO 随机数设备与用户态网络设备。
- **原生态 Debian 启动（`tests/oscomp/final-2026-init.sh`）**：直接复制公开原盘并由 BoarOS 内核自行重放 ext4 日志；挂载 `/proc`、`/sys`、`/dev/shm`、`/dev/pts` 并拉起回环接口 `lo` 后，直接使用盘内 `/bin/bash` 与 `/bin/sh` 执行原赛题脚本，**不挂载工具分区也不注入任何初赛 DSO**。
- **超时与绑核规则**：双架构串行运行；`--groups cagent` 或 `--groups buildstorm` 可单选一题；提供 `--host-vcpu-cpus` 时须给出 8 颗互不相同的宿主核并与 `--host-io-cpu` 成对使用。默认不施加外层强杀时限，完全尊重原脚本超时（CAgent 单项 20～35 秒，BuildStorm 正式编译 14,400 秒，且前置工具链检查、小工程试编与 `tg-xtask` 预编译不计入该 14,400 秒）；排障时可用 `--diagnostic-timeout` 设外层限时（截断记为 `incomplete`）。
- **产物留存与清理**：原始串口日志、上游判分 JSON、退出状态与构建身份保存在 `build/` 下；正常退出且只读 `e2fsck -fn` 通过后自动回收大体积运行盘副本（传 `--keep-disks` 可保留），失败或未完成的副本自动留存以便排障。

---

## 六、统一验证入口与报告判读

```sh
make all                  # 离线生成双架构交付内核与辅助盘
make test-oscomp-host     # 宿主单元测试（引导、双盘、脚本适配、容器与报告采集）
make test-oscomp-compat   # 本地 QEMU 双架构初赛诊断
make test-oscomp-pre      # 官方容器 + QCOW2 写时复制层完整初赛复现
make test-oscomp-final    # 8 核 / 8 GiB 决赛公开镜像复现
```

单架构单组快速诊断示例：

```sh
python3 -B tests/oscomp/run.py --arch loongarch --groups ltp \
  --output build/oscomp-la-ltp-check
```

### 报告采集与状态判读要点

- **容器快照隔离**：`make test-oscomp-pre` 通过 `git archive HEAD` 打包已提交代码进入官方容器，工作区未提交的临时修改不会混入正式复现。本地固定初赛配置为每台虚拟机单核、1 GiB 内存、**3,600 秒**单机总时限（90 秒 LTP 单项上限从测例启动计时，3,600 秒整机预算从虚拟机开机连续计时）。
- **核对完整结束证据**：汇总报告同时记录上游原始判分、各组状态、单项退出码、脚本适配哈希与虚拟机生命周期停止原因（`qemu-exit`、`total-budget-timeout`、`guest-boot-error`、`kernel-runtime-error`、`unknown-lifecycle`）。外层退出码为 `0` 或打印 `BOAROS-EVAL COMPLETE` 仅表示脚本遍历完成，还需结合内核关机收口标记与资源释放检查确认正常退出。
- **离线重算报告**：若采集解析逻辑更新，无需重跑虚拟机，可直接从既有运行目录重算报告：

```sh
python3 -B tests/oscomp/pre.py --collect-existing build/<某次运行目录>
```
