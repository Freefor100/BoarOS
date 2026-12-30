# 进程文件系统（procfs）

**进程文件系统（Process Filesystem，procfs）**是 Linux 将内核运行状态、进程与线程视图、内存映射和运行时调优参数以虚拟文件树形式暴露给用户空间的核心接口。用户工具（如 `ps`、`top`、`mount`、`sysctl`、容器运行时与调试器）均依赖 `/proc` 读取或调整内核状态。本文基于 `fs/procfs.c` 的实际代码，梳理 BoarOS `procfs` 的完整目录树、PID 命名空间挂载视图、快照与控制文件语义以及逐页内存观测能力。

---

## 一、源码组织与目录全景

`fs/procfs.c` 将 `procfs` 实现为可动态创建与多实例挂载的 VFS 后端（文件系统魔数 `PROC_SUPER_MAGIC = 0x9fa0`），其完整节点树如下：

| 路径 | 类型 / 权限 | 核心内容与语义 |
| :--- | :--- | :--- |
| `/proc/cpuinfo` | 只读快照（`0444`） | 按逻辑处理器编号列出当前在线处理器。RISC-V 64、LoongArch 64 与 AArch64 分别输出对应架构的标准字段（AArch64 含 `Features` 公共能力交集）。 |
| `/proc/config.gz` | 只读文件（`0444`） | 以 gzip 格式公开当前内核的构建配置。`zcat /proc/config.gz` 可查看构建目标、处理器容量、页大小和编入的功能。 |
| `/proc/stat` | 只读快照（`0444`） | 汇总及逐核处理器时间、中断总数、上下文切换、启动时间、累计创建任务数，以及当前可运行和等待块设备输入输出的任务数。 |
| `/proc/diskstats` | 只读快照（`0444`） | 按块设备列出已完成的读、写和缓存刷新请求，包含传输扇区数、累计耗时和在途请求数。字段顺序与 `/sys/block/*/stat` 一致。 |
| `/proc/sys/vm/min_free_kbytes` | 只读水位 | 以 1024 字节为单位，报告内核在空闲内存不足时停止匿名页批量预分配的水位。换入预读还要为整批页面留出空间。 |
| `/proc/swaps` | 只读快照（`0444`） | 交换文件或设备路径、类型、容量、已用量和优先级。容量和已用量以 1024 字节为单位。 |
| `/proc/meminfo`、`/proc/uptime` | 只读快照（`0444`） | 物理内存快照（KiB：`MemTotal/Free/Available/Buffers/Cached/Shmem/Dirty/Writeback/SwapTotal/SwapFree/SwapCached` 等）与系统运行/空闲时长 |
| `/proc/filesystems`、`/proc/mounts` | 只读快照 / 符号链接 | 已注册文件系统类型表（非块设备带 `nodev`）；`/proc/mounts` 指向 `self/mounts` |
| `/proc/self`、`/proc/thread-self` | 动态符号链接 | 每次解析动态返回调用者的 `<TGID>` 或 `<TGID>/task/<TID>`（在当前挂载的 PID 命名空间不可见时返回 `-ENOENT`） |
| `/proc/kpageflags` | 二进制只读（属主可读） | 按物理页帧号（PFN × 8）查询 `KPF_DIRTY`、`KPF_WRITEBACK`、`KPF_BUDDY` 三项真实标志 |
| `/proc/sysvipc/{shm,sem,msg}` | 只读快照（`0444`） | 打开时捕获当前 IPC 与 PID 命名空间，按槽位枚举共享内存、信号量与消息队列元数据。共享段的 `rss` 和 `swap` 列分别以字节报告驻留量和换出量，见[共享段统计示例](sysv-shm.md#怎样读懂统计数字) |
| `/proc/net/route` | 只读快照（`0444`） | 当前网络接口的默认路由与直连子网路由表 |
| `/proc/sys/kernel/*` | 控制文件（`0644`） | `sched_rt_period_us`、`sched_rt_runtime_us`、`sched_rr_timeslice_ms`、`unprivileged_bpf_disabled`、`hostname`、`domainname` |
| `/proc/sys/kernel/{pid_max,threads-max}` | 只读快照（`0444`） | `pid_max` 是进程号的排他上界。每个线程都须占用初始命名空间中的一个非零编号，因此 `threads-max` 取该编号表的容量，即 `pid_max - 1`。当前可创建的线程数还受已用编号、内存和账户额度限制。 |
| `/proc/sys/kernel/{msgmni,msgmax,msgmnb,sem}` | 控制文件（`0644`） | 前三项设置 System V 消息队列数、单条消息正文字节数和新队列的默认容量。`sem` 从左到右设置每个集合的信号量数、信号量总数、单次操作数、集合数的上限。 |
| `/proc/sys/fs/mqueue/` | 五个控制文件（`0644`） | 可移植操作系统接口（Portable Operating System Interface，POSIX）消息队列按进程间通信命名空间分别配置。`queues_max` 限制存活队列总数。`msg_max` 和 `msgsize_max` 限制单队列消息条数和单条消息字节数。`msg_default` 和 `msgsize_default` 指定创建时未提供属性的[队列容量](posix-mqueue.md#22-容量上限与-rlimit_msgqueue-计费)。 |
| `/proc/sys/kernel/{shmmax,shmall,shmmni}` | 控制文件（`0644`） | 当前进程间通信命名空间的 System V 共享内存单段字节数、总基础页面数与段数上限。打开的文件描述符保留原配置，命名空间销毁后访问返回 `ENOENT`。 |
| `/proc/sys/kernel/keys/{maxkeys,maxbytes,root_maxkeys,root_maxbytes}` | 控制文件（`0644`） | 按真实用户标识执行的密钥数量和计费字节上限，分别配置普通用户和用户标识为 0 的账户。 |
| `/proc/key-users` | 只读快照（`0444`） | 按用户标识列出账户引用数、密钥总数与已实例化数、计入额度的密钥数和字节数及各自上限。数据分批从密钥服务的额度账本复制，格式化在锁外完成。 |
| `/proc/sys/vm/*` | `compact_memory` 和 `drop_caches` 仅允许根用户写入（`0200`），`min_free_kbytes` 和 `overcommit_memory` 只读（`0444`），其余为 `0644` | 向 `compact_memory` 写入 `1` 触发[物理内存规整](physical-pages.md#32-规整碎片腾出连续物理内存)。`nr_hugepages` 调整持久大页池容量，`nr_overcommit_hugepages` 限制[按需临时增加的大页数](hugepages.md#31-持久大页和临时增加的大页)。`drop_caches` 的值 1 回收干净页缓存，2 回收目录项与后端元数据，3 同时回收两类缓存。`vfs_cache_pressure` 默认值为 100，设为 0 停用自动元数据回收。 |
| `/proc/sys/fs/*` | 控制文件（`aio-nr` `0444`、`aio-max-nr` `0644`） | 异步 I/O 全局在途请求计数与上限控制 |
| `/proc/sys/fs/{pipe-max-size,pipe-user-pages-soft,pipe-user-pages-hard}` | 控制文件（`0644`） | 首项按字节限制单条管道容量，后两项按基础页限制同一真实用户创建的全部管道容量。软、硬限额设为零时分别停用该项检查。 |
| `/proc/sys/fs/inotify/` | 三个可读控制文件，管理员可写（`0644`） | [文件通知限额](../syscalls/events.md#inotify_init1)中的 `max_user_instances` 和 `max_user_watches` 限制同一用户新建实例和监视项。`max_queued_events` 指定新实例最多积压多少条事件。 |
| `/proc/sys/fs/fanotify/` | 三个控制文件（`0644`） | `max_user_groups` 和 `max_user_marks` 限制初始用户命名空间内每个有效用户的监视组和标记数。`max_queued_events` 设定以后创建的每个组可以积压的事件数。 |
| `/proc/sys/user/` | 两个控制文件（`0644`） | `max_fanotify_groups` 和 `max_fanotify_marks` 控制本用户命名空间的额度。写入需要该命名空间内的 `CAP_SYS_RESOURCE` 能力。文件打开时确定所属命名空间，子空间调高自己的上限后，祖先的额度仍然生效。 |
| `/proc/<pid>/*` | 进程目录与子项 | `stat`（前 41 个标准字段）、`status`、`comm`、`maps`、`smaps`、`io`、`pagemap`、`mounts`、`mountinfo`、`cgroup`、`coredump_filter`、对象链接 `exe`/`cwd`/`root`、目录 `fd/`、`fdinfo/`、`ns/`、`task/` |
| `/proc/<pid>/task/<tid>/*` | 线程目录与子项 | 除 `task/` 与 `coredump_filter` 外与进程目录一致，所有统计与资源精确绑定目标线程 `TID` |
| `/proc/sys/abi/*`（AArch64） | 控制文件（`0644`） | `sve_default_vector_length`、`sme_default_vector_length`（控制后续 `execve` 默认 SVE/SME 向量长度）与 `tagged_addr_disabled` |
| `/proc/boaros_*`（仅诊断构建） | 只读 / 控制文件 | 开启 `BOAROS_COST_DIAGNOSTICS` 时提供 `boaros_cost`、`boaros_cost_control`、`boaros_net_stats`、`boaros_mem_stats`（详见[成本观测模块](kernel-cost.md)） |

用户态分配器可以读取 `/proc/sys/vm/overcommit_memory` 判断是否允许内存过量承诺。BoarOS 只读报告 `1`。普通私有匿名映射默认按需分配物理页，建立映射时不按区域长度预留等量的物理内存或交换空间，指定 `MAP_NORESERVE` 时也一样。进程仍受地址空间和数据段限额约束。缺页时能否取得物理页还取决于可用内存和控制组上限。显式使用 `MAP_HUGETLB` 的映射另按[原生大页池的预留规则](hugepages.md)处理。

### 1.1 `/proc/config.gz` 与构建配置导出

[`config/default.mk`](../../config/default.mk) 集中列出常用构建选项的默认值。运行 `make` 时可用命令行参数覆盖这些值。[配置生成器](../../tools/proc-config.py)将实际采用的构建选项和已编入的功能写为 `CONFIG_*` 格式，再将 gzip 数据链接进内核的只读数据段。

| 配置类别 | 示例 | 查询方式 |
| :--- | :--- | :--- |
| 内核架构和编译选项 | 基础页大小、多处理器支持、用户任务多核调度、锁调试和性能诊断 | `/proc/config.gz`。多处理器支持通过 `CONFIG_SMP` 表示，编译上限通过 `CONFIG_NR_CPUS` 表示。单核构建关闭 `CONFIG_SMP`，处理器上限为 1。 |
| 已编入的用户态接口 | 进程文件系统、用户命名空间、事件计数、原生异步输入输出 | `/proc/config.gz` 使用用户态工具可识别的功能名，如 `CONFIG_USER_NS`。 |
| 启动输入和部署参数 | 初始进程的命令、参数和环境，网卡的缺省地址和子网掩码 | 初始进程配置来自 `INIT_CONFIG` 指定的文件。编译时的缺省地址来自 `NET_IPV4` 和 `NET_NETMASK`，当前地址通过 `ip addr` 查询。 |
| 虚拟机硬件和运行状态 | QEMU 提供的处理器型号、虚拟处理器数量、内存容量、固件和外设 | 查启动命令。客户机启动后的在线处理器由 `/proc/cpuinfo` 报告，内存用量由 `/proc/meminfo` 报告。 |

交叉编译器路径、宿主工具路径、输出目录以及回归测试选项服务于构建和验证流程。内核对外公布的是二进制镜像的功能和编译选项。

---

## 二、PID 命名空间挂载视图与防复用编码

在容器与多命名空间场景下，同一个进程在不同 **PID 命名空间**中拥有不同的本地编号。BoarOS 让每个 `procfs` 挂载实例在创建时（`fsopen("proc")` 或传统 `mount`）固定捕获创建者的活跃 PID 命名空间视图 `procfs_mount.pid_view`，后续挂载传播、绑定挂载或文件描述符继承均不改变该视图。

每个实例同时持有进程可见性配置。`hidepid=0` 保留默认可见性。`hidepid=1` 保留目录枚举，限制检查其他进程。`hidepid=2` 同时隐藏无权检查的进程目录。`hidepid=4` 以跟踪访问检查决定可见性。`gid` 为模式 1 和 2 指定例外组，使用调用者当前的组成员身份。`subset=pid` 仅保留进程相关入口。修改 `hidepid` 或 `gid` 时，各绑定视图继续共享同一实例和进程编号视图。

```mermaid
flowchart LR
    Path["用户查找 /proc/<local_pid>/..."]
    View["挂载 PID 视图 (pid_view)"]
    Inode["64 位动态 inode 编码: identity(34b) | kind(4b) | fd(10b) | root_pid(16b)"]
    Check["查询与打开复核: PID 代次 + 凭据 + dumpable + MM 身份"]

    Path -- "本地号转规范 root_pid 与全局代次" --> View
    View --> Inode
    Inode -- "进程退出或 PID 复用即失效 (ESRCH / ENOENT)" --> Check
```

- **动态 `inode` 编入分配代次**：路径解析立即把挂载视图内的本地 PID/TID 转换为全局规范编号和单调递增的分配代次（`identity`），编码进 64 位 `inode` 编号的高位；根目录与 `task/` 目录直接沿该命名空间的 PID 位图跳过空槽枚举，以本地号作为目录续读 `cookie`，不扫描全局任务表。
- **彻底杜绝 PID 复用误命中**：一旦目标进程退出并被 `wait` 回收，即使新进程复用了相同的整数 PID，旧的已打开目录或文件节点因代次不匹配会自动失效（已打开的旧进程目录继续查找返回 `-ESRCH`，旧线程目录返回 `-ENOENT`），绝不会误读或篡改新进程的资源。
- **跨命名空间与追踪者展示**：`stat`/`status` 在身份锁内原子捕获 `PID/TGID/PPID/PGID/SID` 与 `TracerPid`，在当前挂载视图不可见的外层进程显示为 `0`；`NSpid`/`NStgid`/`NSpgid`/`NSsid` 从挂载所在层向下展开至目标活跃层。`pidfd` 的 `fdinfo` 按同一挂载视图输出 `Pid` 与 `NSpid`（跨兄弟命名空间输出 `0`，已消亡输出 `-1`）。

---

## 三、两类虚拟文件模型：快照生成与动态控制

查找 `/proc/<pid>/status` 时，调用线程在当前核沿挂载实例对应的进程视图解析路径。读取时，内核核对进程身份及其代次，取得状态快照，再将字段排成文本。如果原进程已经退出，同一编号下的新进程不会接替旧文件提供内容。挂载列表、进程状态和处理器统计各自有保护其数据来源的锁或引用，读取它们无需先把调用线程迁移到 0 号核。依赖设备服务的诊断文件仍在服务核上采样。

`procfs` 不进入磁盘页缓存，而是将虚拟文件明确分为**生成式快照文件**与**动态控制文件**两类语义：

| 文件类型 | 代表节点 | 读取与寻址（`lseek`）语义 | 写入与并发锁策略 |
| :--- | :--- | :--- | :--- |
| **生成式快照文件**（`seq_file` 语义） | `cpuinfo`、`meminfo`、`stat`、`status`、`maps`、`smaps`、`mounts`、`mountinfo`、`io`、`sysvipc/*` | 首次非空顺序读或非零 `lseek` 时生成堆缓冲并归属于当前 OFD；后续连续短读、`readv`/`pread` 直接复用快照；`lseek` 回 0 后释放并在下次读取重新采样；`SEEK_END` 返回 `-EINVAL`；`fstat` 报告 `st_size == 0` | 所有内核元数据在短锁内抓取后立即释放锁，文本格式化、堆分配与用户空间拷贝均在锁外执行，不持锁睡眠 |
| **动态控制文件**（`generated_control`） | `sched_rt_*`、`sched_rr_timeslice_ms`、`hostname`、`domainname`、`nr_hugepages`、`drop_caches`、`vfs_cache_pressure`、`aio-max-nr`、`unprivileged_bpf_disabled`、`comm`、`coredump_filter` | 不缓存 OFD 快照；数值型 sysctl 在偏移 0 实时读出当前值，非零偏移直接 EOF；字符串型（`hostname`/`domainname`）按当前偏移续读；`lseek` 采用 Linux `default_llseek`（`SEEK_END` 以 0 为基准，`SEEK_DATA/HOLE` 返回 `-ENXIO`） | 先在锁外完整拷贝用户数据，再在原子 setter 或短锁内校验并发布；`drop_caches` 校验权限后先释放 proc 重配置锁再遍历各挂载回收；`hostname`/`domainname` 按每次操作实时取调用者 UTS 命名空间且仅 `euid == 0` 可写 |

`cpuinfo` 依据已上线的处理器记录生成快照，枚举范围与读取线程的处理器亲和性无关。RISC-V 的 `hart` 为硬件线程编号，`isa` 列出各在线硬件线程共同支持且内核已探测的指令集架构（Instruction Set Architecture，ISA）扩展，`hart isa` 列出当前记录的扩展。`mmu` 显示 Sv39 分页模式，固件能提供厂商、架构和实现编号时才输出对应字段。LoongArch 输出逻辑编号、硬件编号 `global_id` 和指令集架构 `loongarch64`。

`/proc/stat` 从每个在线处理器的执行记账取得用户态、正 nice 值的用户态、内核态、空闲和硬件中断处理时间，再转换为每秒 100 个用户节拍。处理器时间同时计入当前尚未切换的执行片段。设备等待任务数取实际阻塞在块请求完成路径上的任务。输入输出等待时间、软件中断、虚拟机被抢占和客体执行时间目前输出零。中断行提供总数。

`/proc/diskstats` 先从块层登记表取得设备引用，释放登记表保护后采样各设备计数并格式化。读写扇区数以 512 字节为单位，耗时以毫秒为单位。合并请求和丢弃请求的字段当前为零。块层与 `sysfs` 共用字段转换。

`sysfs` 的 `/sys/block` 随块设备登记变化。整盘目录包含队列属性和分区目录，`/sys/class/block/<设备名>` 与 `/sys/dev/block/<主号>:<次号>` 提供相应链接。设备或分区可查询设备号、容量、只读状态、事件字段和输入输出统计。分区提供编号和起始扇区，队列属性位于对应整盘下。打开的属性保存原登记代次，移除设备后不能通过该描述符读取接替设备的属性。

---

## 四、进程观测、对象链接与逐页查询

### 4.1 进程与线程的完整元数据视图

要观察同一进程的编译线程分别在哪个核上执行，可以读取 `/proc/<pid>/task/<tid>/stat` 的第 39 个字段 `processor`。它记录目标线程最近一次获得执行权的逻辑核编号。线程睡眠期间保留上次的编号。读取 `/proc/<pid>/stat` 时，这个字段描述线程组组长。两次采样之间，线程可能迁往其他核又返回原核，统计每次迁移需要结合调度切换记录。

- **`stat` 与 `status`**：进程与线程共用统一快照路径。`stat` 输出前 41 个标准字段（含 `utime`/`stime`/`cutime`/`cstime` 100 Hz 节拍计数、`minflt`/`majflt` 缺页计数、真实 `priority`/`rt_priority`/`policy`、主 ELF 代码段边界 `start_code`/`end_code` 与初始栈 `start_stack`、`tty_nr`/`tpgid` 及 `wchan`）；`status` 输出 `Name`、`State`、`Tgid`、`Pid`、`PPid`、`Threads`、`VmSize`、`VmRSS`、`VmSwap`（无 swap 恒为 0）、`SigQ`、五组 64 位信号掩码、四组 `Uid`/`Gid`、`Groups`、五组能力集与 `NoNewPrivs`。
- **`maps` 内存映射表**：在地址空间门控（MM gate）内一次性捕获所有 VMA 元数据与后备 OFD 引用，随后在门控外渲染路径与文件标识；自动标注 `[heap]`、`[stack]`、`[vdso]` 与已删除文件的 `(deleted)` 后缀，换行转义为 `\012`。
- **`smaps` 逐映射统计**。进程目录和线程目录都提供此文件。每段以 `maps` 的地址范围、权限和后备来源开头，以 `VmFlags` 结束。只有读取 `smaps` 才需要遍历页表和交换槽。内核在同一次地址空间快照中读取区域属性和页面状态，读取统计不会换入页面。
  - `Size` 表示虚拟地址范围长度。`KernelPageSize` 和 `MMUPageSize` 分别表示内核和内存管理单元（Memory Management Unit，MMU）在该映射中使用的页大小。原生大页映射报告大页大小，普通映射按基页报告。
  - 驻留集大小（Resident Set Size，`Rss`）统计该映射中已建立页表项的页面，包含暂时禁止访问的页，排除共享零页和原生大页。`AnonHugePages` 统计匿名透明大页，`LazyFree` 统计仍可按 `MADV_FREE` 建议回收的页面。`Anonymous` 统计私有匿名页和私有文件映射的写时复制页。程序装载段的边界页可能混合文件内容和零填充，无法逐页辨认来源时省略该字段。
  - `Swap` 按映射统计换出字节数。私有映射按虚拟页所引用的交换槽计数，共享匿名映射和 System V 共享内存按后备对象在该区间内的已换出页计数。两个映射若覆盖同一交换槽，各自的 `Swap` 都包含它，控制组的 `memory.swap.current` 只对该槽计费一次。上述容量字段以 1024 字节为单位，沿用 Linux 的 `kB` 标记。
  - 按映射次数分摊的驻留集大小（Proportional Set Size，`Pss`）把每张驻留页的大小除以映射它的页表项数，再按区域累加。`Pss_Dirty` 只累加其中的脏页。父子进程共享一张已经写过的 4096 字节匿名页时，各自的 `Rss` 为 4096 字节，`Pss` 为 2048 字节。子进程首次写入触发写时复制后，父子各自独占一张页，`Pss` 都变成 4096 字节。
  - `Shared_Clean`、`Shared_Dirty`、`Private_Clean` 和 `Private_Dirty` 按整页大小统计。只有一处映射的页归入私有类，有多处映射的页归入共享类，包括同一进程把同一页映射到不同地址的情况。内核借用、页缓存和多个线程持有同一套页表都不会增加映射次数。磁盘文件页随页缓存写回更新脏状态。共享内存文件经映射写入后，写入侧的页表项先记录修改，撤销该映射时把脏状态交给后备页。
  - 共享同一张页表的线程只算一次。内核先找出目标进程映射的物理页，再查看其他地址空间中有多少映射指向这些页，最后按目标进程的虚拟内存区域汇总。遍历时，找到连续区间的首个页表项就能顺着末级页表取得后续物理页号，无须逐页从根页表重新查找。一次持锁最多读取 32 个叶子项，遇到空洞则跳过，遇到大页则按它实际覆盖的字节数计入。
  - 两个进程通过 `fork()` 共享私有匿名页时，父子地址空间保留同一个来源编号。子进程执行 `execve()` 换入新程序后，新地址空间取得独立的编号。此后查询父进程的 `smaps` 时，内核可以跳过子进程的私有匿名堆、栈和普通私有匿名映射。子进程仍可能通过继承的文件描述符再次映射同一文件，因此文件映射、共享内存和特殊区域仍要核对。遇到正在修改的区域表时，统计程序继续遍历页表，避免持有目标进程的写锁去等待另一个进程。
  - 统计时，同一张物理页可能从多张页表中被找到。内核先记下最大的连续物理内存区间。页地址落在其中时，用区间起始地址和起始页号直接算出计数位置，其他页仍按实际内存布局查找。RISC-V 对连续且标志相同的页表项复用首次检查的权限结果，LoongArch 遇到连续空表项时成组跳过。每处映射仍各计一次。
  - 进程首次读取尚未写入的私有匿名区域时，可以共用只读零页。统计时跳过零页。如果地址空间内没有通过 `madvise(addr, length, MADV_FREE)` 声明可以丢弃的页，内核可以把同一批普通匿名页一起计入脏页。独占页按页数求和，共享页仍逐页按映射次数分摊。当前仍允许丢弃的页单独计入 `LazyFree`。
  - 目标地址空间在统计期间保持稳定。其他进程可以在两批读取之间建立或撤销映射，各进程的分摊量因此可能对应不同采样时刻。用于计数的内存按目标进程涉及的物理页范围分块申请，读取结束后归还。
  - `VmFlags` 根据当前权限、允许的最大权限和映射属性列出相应标志。例如 `rd` 表示当前可读，`mw` 表示允许改为可写，`lo` 表示已设置锁页属性，`dd` 表示不纳入核心转储。
- **`io` 输入输出记账**：进程目录汇总整个线程组（含已退出成员与已回收子进程），线程目录仅报告单线程，涵盖 `rchar`、`wchar`、`syscr`、`syscw`、`read_bytes`、`write_bytes` 与截断撤脏记账 `cancelled_write_bytes`。
- **`mounts` 与 `mountinfo`**：共享单次挂载拓扑快照，捕获目标进程根目录与挂载命名空间顶点的路径引用后无锁格式化；`mountinfo` 输出挂载 ID、父 ID、设备号、`bind` 根路径、相对挂载点及 `shared`/`master`/`propagate_from`/`unbindable` 真实传播属性，自动裁剪目标 `chroot` 根之外的挂载项。
- **对象链接（`exe`、`cwd`、`root`、`fd/`、`ns/`）**：
  - `exe`、`cwd`、`root` 在路径跟随时直接返回活 VFS 路径引用，即使原文件已被 `unlink` 仍可经链接重新打开原对象，`readlink` 仅用于展示并在已删除时追加 `(deleted)`。
  - `fd/` 按活文件表枚举 0 ～ 1023；普通文件与命名/匿名管道链接重新打开会建立独立 OFD（或新管道端点），套接字、`epoll`、`pidfd` 与 `fsopen`/`fspick` 配置描述符（`anon_inode:[fscontext]`）支持 `readlink` 但重新打开返回 `-ENXIO`。
  - `ns/{mnt,uts,ipc,pid,pid_for_children,net,user}` 打开后返回真实的命名空间文件描述符。该描述符保活打开时取得的命名空间，进程随后切换命名空间或退出都不改变其指向。工具可用 `NS_GET_NSTYPE` 查询类型，`NS_GET_USERNS` 打开所属用户命名空间。进程目录的 `uid_map`、`gid_map` 和 `setgroups` 在打开时取得实际用户命名空间的引用。对非用户命名空间调用 `NS_GET_OWNER_UID` 返回 `EINVAL`，对以 `O_PATH` 打开的描述符调用该命令返回 `EBADF`。
  - `/proc/self/ns/net` 观察进程目录对应任务的网络命名空间，`/proc/thread-self/ns/net` 观察调用线程当前的网络命名空间。用进程文件描述符调用 `setns()` 可以一次取得目标的多类命名空间，所有准备完成后才交换调用线程的引用。将命名空间链接绑定挂载到现有文件时，命名空间文件系统（namespace filesystem，nsfs）的挂载实例持有同一对象。原进程退出后仍能用这个文件进入对应命名空间，已打开的描述符也可在挂载摘除后继续使用。

### 4.2 逐页内存观测（`pagemap` 与 `kpageflags`）

进程页表和共享段统计回答的问题不同。假设两个进程都映射了同一段。一个进程换入某页后，`/proc/sysvipc/shm` 会把该页计入段的 `rss`。另一个进程的页表项可能仍然缺失，直到它再次访问这个地址。将两个进程的驻留量相加也会重复计算已经共同映射的物理页。

为了支持调试器、性能分析工具和内存管理测试观察虚拟页与物理页帧的真实映射状态，BoarOS 实现了两个 8 字节对齐的二进制逐页查询接口：
- **`/proc/<pid>/pagemap`**（及线程 `task/<tid>/pagemap`）：字节偏移为 `虚拟页号 × 8`，分批检查页表项而不触发缺页，正确反映 `PROT_NONE` 已驻留页、大页内各基页真实偏移、文件/共享页标志（私有文件页经写时复制后清除文件页标志）。打开时校验跨进程观察权限并获取目标 MM 弱引用，换出页的第 62 位置一，第 63 位清零。只有打开者具备 `CAP_SYS_ADMIN` 时才显示物理页帧号或交换槽编号（从第 5 位开始，低 5 位为交换区编号）；目标地址空间释放后读取返回 EOF，不会随 `exec` 或 PID 复用切换目标。
- **`/proc/kpageflags`**：字节偏移为 `PFN × 8`，输出物理页的 `KPF_DIRTY`（页缓存存在未写回修改）、`KPF_WRITEBACK`（正在写回）与 `KPF_BUDDY`（伙伴分配器空闲块首），物理空洞返回 0，越过最高受管页帧返回 EOF。

---

<details>
<summary>展开查看：跨进程访问控制细节与定向验证入口</summary>

### 跨进程权限校验与特殊规则

- **进程观察权限**：敏感的 `maps`、`smaps`、`io`、`pagemap` 以及 `exe`/`cwd`/`root`/`fd`/`fdinfo`/`ns` 链接复用跨任务访问校验（与 `get_robust_list` 同源）：同线程组直接放行，跨进程按调用者文件系统凭据（`fsuid`/`fsgid`）、目标三组凭据、可转储状态（`dumpable`）与能力集裁决；不可转储进程的非 `0555` 节点动态归属 `root`。获取对象前与获取后双次复核 PID 代次、凭据与执行安全状态，防止把 `exec` 前的权限沿用到新映像。
- **`/proc/<pid>/comm` 写入规则**：与 `prctl(PR_SET_NAME / PR_GET_NAME)` 共享 16 字节线程名（最多 15 字节 + 终止 NUL），仅允许同线程组写入，每次取前 15 字节（超长部分不访存但计入返回长度），定位写返回 `-ESPIPE`。
- **`/proc/sysvipc/*` 命名空间捕获**：普通 `open` 固定打开者当时的 IPC 与 PID 命名空间，后续 `unshare`/`setns` 不影响旧 FD 观察范围；`O_PATH` 不建立该引用。
- **已知边界**：`mounts`/`mountinfo` 当前在快照生成时读取目标实时根目录，尚未像 Linux 那样在 FD 打开时冻结根目录；`pagemap` 的软脏位、独占映射计数与 `ioctl` 扫描尚待实现。

### 定向验证入口

```sh
# 宿主三层/兄弟 PID 命名空间、pidfd、信号快照与 maps 索引回归
make test-proc-index-host
make test-proc-maps-host

# RISC-V 的 procfs 系统调用专题对照
make build/diff-abi/proc-rv
python3 -B tests/diff-abi/harness.py --kernel kernel-rv --program build/diff-abi/proc-rv \
  --case-manifest tests/diff-abi/proc-cases.txt
```

- 相关源码与专项测试：`tests/diff-abi/proc.c`、`tests/diff-abi/rt_controls.c`、`tests/diff-abi/sched_stat.c`、`tests/host/proc_sysvipc.c`、`tests/workloads/ipc/proc_sysvipc.c`、`tests/riscv/sched-bandwidth.sh`；控制文件设计分析见 [proc 控制文件](../learning/proc-controls.md)。
- `python3 -B tests/userland/api8.py --program proc_system_stats` 核对在线核、处理器时间、线程创建与切换、根设备读写扇区数。

</details>
