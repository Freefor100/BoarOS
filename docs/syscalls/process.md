# 进程、线程与调度

本页说明 BoarOS 在进程与线程创建、程序映像加载、等待回收、会话/进程组、CPU 亲和性与调度策略（含 `SCHED_DEADLINE`）、资源限额、`prctl`、`ptrace`、`kcmp` 与 `pidfd` 方面的 **49 个**系统调用。

其中 **`getrlimit(163)` 与 `setrlimit(164)` 存在于 RV64 与 AArch64**（LA64 原生 ABI 统一改用 `prlimit64(261)`）；**`clone(220)` 在 LA64 上末尾两参数与 RV64/AArch64 顺序互换，且均与标准 C 库回调式 `clone(fn, stack, flags, arg, ...)` 签名完全不同**；`getpid(172)`/`getppid(173)`/`gettid(178)`/`prctl(167)` 接入陷入快路径（LA64 与 AArch64 共用未观测身份查询快路径）。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。详见 [调度模块](../modules/kernel-scheduler.md)、[程序加载](../modules/kernel-exec.md) 与 [Ptrace 模块](../modules/kernel-ptrace.md)。

---

## `ioprio_set`

- **编号与原型**：RV64 / LA64 / AArch64 `30`（[kernel/sched/ioprio.c](../../kernel/sched/ioprio.c)）
  ```c
  /* 无标准 C 库包装，需经 syscall(2) 调用 */
  long ret = syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, pid, ioprio);
  ```
- **参数与支持范围**：`which` 支持 `IOPRIO_WHO_PROCESS(1)`、`PGRP(2)`、`USER(3)`；`ioprio` 高 3 位是类别：`NONE(0)`、实时（Real-Time，`RT(1)`，需 `CAP_SYS_ADMIN` 或 `CAP_SYS_NICE`）、尽力服务（Best-Effort，`BE(2)`）、空闲（Idle，`IDLE(3)`）。低 3 位为级别 `0..7`（`NONE` 下须为 `0`），中间 10 位为 I/O 提示。跨凭据操作无 `CAP_SYS_NICE` 返 `-EPERM`。
- **调度边界**：设置的编码保存在任务的 I/O 优先级属性中，可用 `ioprio_get` 查询；当前块设备队列未根据该属性排序。

## `ioprio_get`

- **编号与原型**：RV64 / LA64 / AArch64 `31`（[kernel/sched/ioprio.c](../../kernel/sched/ioprio.c)）
  ```c
  long ioprio = syscall(SYS_ioprio_get, IOPRIO_WHO_PROCESS, pid);
  ```
- **支持范围**：返回匹配进程、进程组或用户范围内任务的最高 I/O 调度优先级编码值。

## `vhangup`

- **编号与原型**：RV64 / LA64 / AArch64 `58`（[fs/tty.c](../../fs/tty.c)）
  ```c
  int vhangup(void);
  ```
- **支持范围与限制**：需 **`CAP_SYS_TTY_CONFIG`**（`-EPERM`）；刷新控制终端世代并唤醒异步等待者，解绑会话终端并向会话首进程投递 `SIGHUP` 与 `SIGCONT`。

## `acct`

- **编号与原型**：RV64 / LA64 / AArch64 `89`（[kernel/sched/process_acct.c](../../kernel/sched/process_acct.c)）
  ```c
  int acct(const char *filename);
  ```
- **支持范围与限制**：需 **`CAP_SYS_PACCT`**（`-EPERM`）；传路径则面向当前活动 PID 命名空间启用写向该文件的 `acct_v3`（64 字节）进程退出记账，传 `NULL` 关闭记账。

## `personality`

- **编号与原型**：RV64 / LA64 / AArch64 `92`（[kernel/syscall/process.c](../../kernel/syscall/process.c)与 [include/kernel/personality.h](../../include/kernel/personality.h)）
  ```c
  int personality(unsigned long persona);
  ```
- 内核只读取参数的低 32 位。`0xffffffff` 查询调用线程当前值，其他值在成功时替换当前设置并返回旧值。低 8 位选择执行域，高 24 位保存兼容标志。新线程和子进程继承创建者当时的值，之后各自修改。
- `PER_SVR4`、`PER_BSD` 等旧执行域及其组合标志可以设置和查询。RISC-V 上的 `PER_LINUX32` 还会使 `uname` 报告 `riscv32`。AArch64 要求所有在线处理器都能在用户态执行 32 位指令，否则设置 `PER_LINUX32` 返回 `-EINVAL` 并保留原值。切换执行域后，三个架构仍使用原生 64 位系统调用和程序加载器。
- `UNAME26` 使 `uname` 报告兼容版本号。`STICKY_TIMEOUTS` 抑制 `pselect6` 和 `ppoll` 的剩余超时写回。`READ_IMPLIES_EXEC` 在映射允许执行时为读权限附加执行权限。`ADDR_NO_RANDOMIZE` 和 `ADDR_COMPAT_LAYOUT` 在下次成功加载程序时分别关闭地址随机化、将自动映射的搜索方向改为从低地址到高地址。BoarOS 保留 `MMAP_PAGE_ZERO` 的位值，仍禁止映射虚拟地址零所在的页面。
- 执行文件的设置用户或组身份位生效时，内核清除上述两项地址布局标志、`READ_IMPLIES_EXEC` 和 `MMAP_PAGE_ZERO`。原生程序加载时各架构对执行域的处理见[程序加载](../modules/kernel-exec.md)。

## `exit`

- **编号与原型**：RV64 / LA64 / AArch64 `93`（[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  _Noreturn void _exit_thread(int status);
  ```
- **支持范围**：仅结束调用线程本身（低 8 位状态码 `status & 0xff`），同组其余线程继续运行；触发 `robust_list` 清理与 `clear_child_tid` 唤醒。

## `exit_group`

- **编号与原型**：RV64 / LA64 / AArch64 `94`（[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  _Noreturn void exit_group(int status);
  ```
- **支持范围**：终止整个线程组全部成员，保存 `status & 0xff` 供父进程等待读取并递送 `SIGCHLD`。

## `waitid`

- **编号与原型**：RV64 / LA64 / AArch64 `95`（[kernel/sched/process.c](../../kernel/sched/process.c)）
  ```c
  int waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options,
             ... /* struct rusage *rusage */);
  ```
- **支持范围**：`idtype` 支持 `P_ALL(0)`、`P_PID(1)`、`P_PGID(2)`、`P_PIDFD(3)`；`options` 须含 `WEXITED(4)`、`WSTOPPED(2)`、`WCONTINUED(8)` 至少其一，并支持 `WNOHANG(1)`、`WNOWAIT(0x01000000)`、`__WNOTHREAD`、`__WALL`、`__WCLONE`。配合非阻塞 `pidfd` 无结果返 `-EAGAIN`。

## `set_tid_address`

- **编号与原型**：RV64 / LA64 / AArch64 `96`（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  pid_t set_tid_address(int *tidptr);
  ```
- **支持范围**：登记 `clear_child_tid` 并返回当前活动 PID 命名空间 TID；线程退出时若内存地址空间仍有他线程共享，自动向 `*tidptr` 写入 `0` 并 `futex` 唤醒 1 个等待者。

## `ptrace`

- **编号与原型**：RV64 / LA64 / AArch64 `117`（[kernel/sched/ptrace.c](../../kernel/sched/ptrace.c)、[arch/riscv/ptrace.c](../../arch/riscv/ptrace.c)、[arch/loongarch/ptrace.c](../../arch/loongarch/ptrace.c)、[arch/aarch64/ptrace.c](../../arch/aarch64/ptrace.c)）
  ```c
  long ptrace(enum __ptrace_request request, pid_t pid, void *addr, void *data);
  ```
- **支持与不支持**：支持 `TRACEME(0)`、`PEEKTEXT/DATA(1/2)`、`POKETEXT/DATA(4/5)`、`PEEKUSER/POKEUSER(3/6，**仅 LA64 支持 `index <= 34`，RV64/AArch64 固定返 `-EIO`**)`、`CONT(7)`、`KILL(8)`、`ATTACH(16)`、`DETACH(17)`、`SYSCALL(24)`、`SETOPTIONS(0x4200，支持 EXITKILL 与全部 8 项 0xff 跟踪事件位)`、`GETEVENTMSG(0x4201)`、`GET/SETSIGINFO(0x4202/4203)`、`GET/SETREGSET(0x4204/4205)`、`SEIZE(0x4206)`、`INTERRUPT(0x4207)`、`LISTEN(0x4208)`、`GET/SETSIGMASK(0x420a/420b)` 与 `GET_SYSCALL_INFO(0x420e)`。
  - **架构扩展**：RV64 寄存器集支持 GPR/FP/Vector；LA64 支持 GPR/FP；**AArch64 另支持硬件指令单步 `PTRACE_SINGLESTEP(9)`、`PTRACE_PEEKMTETAGS`/`PTRACE_POKEMTETAGS` 以及 14 项 `NT_ARM_*` 寄存器集**（含 `TLS`、`FPMR`、`HW_BREAK`/`HW_WATCH`、`SVE`/`SSVE`/`ZA`/`ZT`、`TAGGED_ADDR_CTRL`、`GCS`、`PAC_*`）。RV64 / LA64 的 `SINGLESTEP(9)` 以及三架构的 `SYSEMU(31/32)` 返回 `-EIO`。

## `sched_setparam`

- **编号与原型**：RV64 / LA64 / AArch64 `118`（[kernel/syscall/sched.c](../../kernel/syscall/sched.c) 与 [kernel/sched/policy.c](../../kernel/sched/policy.c)）
  ```c
  int sched_setparam(pid_t pid, const struct sched_param *param);
  ```
- **支持范围**：保持当前调度策略不变，更新目标线程实时静态优先级（`FIFO/RR` 为 `1..99`；公平/Idle/Batch 须为 `0`；`SCHED_DEADLINE` 禁设 `-EINVAL`）。

## `sched_setscheduler`

- **编号与原型**：RV64 / LA64 / AArch64 `119`（[kernel/sched/policy.c](../../kernel/sched/policy.c)）
  ```c
  int sched_setscheduler(pid_t pid, int policy, const struct sched_param *param);
  ```
- **支持与不支持**：支持 **`SCHED_OTHER(0)`、`SCHED_FIFO(1)`、`SCHED_RR(2)`、`SCHED_BATCH(3)`、`SCHED_IDLE(5)`** 及 **`SCHED_RESET_ON_FORK(0x40000000)`**（实时策略需 `CAP_SYS_NICE` 或 `RLIMIT_RTPRIO`）。**不支持 `SCHED_DEADLINE(6)` 与 `SCHED_EXT(7)`（返 `-EINVAL`；前者请使用 `sched_setattr`）**。

## `sched_getscheduler`

- **编号与原型**：RV64 / LA64 / AArch64 `120`
  ```c
  int sched_getscheduler(pid_t pid);
  ```
- **支持范围**：返回目标线程（`pid == 0` 自身）当前调度策略编号及 `SCHED_RESET_ON_FORK` 标志位。

## `sched_getparam`

- **编号与原型**：RV64 / LA64 / AArch64 `121`
  ```c
  int sched_getparam(pid_t pid, struct sched_param *param);
  ```
- **支持范围**：向 `param` 输出目标线程当前静态实时优先级（普通策略为 `0`）。

## `sched_setaffinity`

- **编号与原型**：RV64 / LA64 / AArch64 `122`
  ```c
  int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t *mask);
  ```
- **支持范围**：用 64 位处理器掩码限制线程可运行核集合（与在线核掩码取交集，非空方有效，否则 `-EINVAL`）。

## `sched_getaffinity`

- **编号与原型**：RV64 / LA64 / AArch64 `123`
  ```c
  int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask);
  ```
- **支持范围**：要求 `cpusetsize >= 8` 且为 8 字节倍数，写入有效在线掩码并返回写入字节数 `8`。

## `sched_yield`

- **编号与原型**：RV64 / LA64 / AArch64 `124`
  ```c
  int sched_yield(void);
  ```
- **支持范围**：当前线程主动让出本时间片并触发调度重排。

## `sched_get_priority_max`

- **编号与原型**：RV64 / LA64 / AArch64 `125`
  ```c
  int sched_get_priority_max(int policy);
  ```
- **支持范围**：`SCHED_FIFO(1)` / `SCHED_RR(2)` 返回 `99`；`OTHER(0)`/`BATCH(3)`/`IDLE(5)`/`DEADLINE(6)`/`EXT(7)` 返回 `0`；其它值返 `-EINVAL`。

## `sched_get_priority_min`

- **编号与原型**：RV64 / LA64 / AArch64 `126`
  ```c
  int sched_get_priority_min(int policy);
  ```
- **支持范围**：`SCHED_FIFO(1)` / `SCHED_RR(2)` 返回 `1`；其余支持策略返回 `0`；无效值返 `-EINVAL`。

## `sched_rr_get_interval`

- **编号与原型**：RV64 / LA64 / AArch64 `127`
  ```c
  int sched_rr_get_interval(pid_t pid, struct __kernel_timespec *tp);
  ```
- **支持范围**：`FIFO`/`DEADLINE` 返回 `0`；`RR` 返回当前轮转时间片（默认 `100ms`，受 `/proc/sys/kernel/sched_rr_timeslice_ms` 控制）；公平类策略返回 `10ms`。

## `restart_syscall`

- **编号与原型**：RV64 / LA64 / AArch64 `128`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  long restart_syscall(void);
  ```
- **支持范围**：例如线程在限时等待期间收到停止信号，随后又收到继续信号。内核根据线程保存的重启记录继续 `futex` 限时等待、`nanosleep` 或 `clock_nanosleep`，按原时钟的截止时间计算剩余等待时间。当前线程没有待恢复的调用时，直接调用 `restart_syscall()` 返回 `-EINTR`（调用被中断）。

## `setpriority`

- **编号与原型**：RV64 / LA64 / AArch64 `140`
  ```c
  int setpriority(int which, id_t who, int prio);
  ```
- **支持范围**：`which` 支持 `PRIO_PROCESS(0)`、`PRIO_PGRP(1)` 与 `PRIO_USER(2)`；`prio` 截断到 `[-20, 19]`（提升优先或操作跨用户目标受 `CAP_SYS_NICE` / `RLIMIT_NICE` 检验）。

## `getpriority`

- **编号与原型**：RV64 / LA64 / AArch64 `141`
  ```c
  int getpriority(int which, id_t who);
  ```
- **支持范围**：返回范围内匹配任务的最高优先级偏置值 `20 - nice`（范围 `1..40`，`40` 对应 nice `-20`）。

## `reboot`

- **编号与原型**：RV64 / LA64 / AArch64 `142`（[kernel/reboot.c](../../kernel/reboot.c)）
  ```c
  int reboot(int magic1, int magic2, int cmd, void *arg);
  ```
- **支持与不支持**：需 **`CAP_SYS_BOOT`** 及魔数验证（`0xfee1dead` 与 4 组 Linus 生日魔数）；支持 `RESTART`、`HALT`、`POWER_OFF`、`RESTART2`、`CAD_ON`、`CAD_OFF` 及子 PID 命名空间关停；**`SW_SUSPEND` 与 `KEXEC` 返 `-EINVAL`**。

## `times`

- **编号与原型**：RV64 / LA64 / AArch64 `153`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  clock_t times(struct tms *buf);
  ```
- **支持范围**：填充 `{ tms_utime, tms_stime, tms_cutime, tms_cstime }`（可传 `NULL`），返回系统启动滴答数（单位 `KERNEL_TICKS_PER_SECOND`）。

## `setpgid`

- **编号与原型**：RV64 / LA64 / AArch64 `154`（[kernel/sched/process.c](../../kernel/sched/process.c)）
  ```c
  int setpgid(pid_t pid, pid_t pgid);
  ```
- **支持范围**：在同一会话内设置或迁移目标进程组（`pid=0` 指自身，`pgid=0` 等同于使用目标 `pid`）。

## `getpgid`

- **编号与原型**：RV64 / LA64 / AArch64 `155`
  ```c
  pid_t getpgid(pid_t pid);
  ```
- **支持范围**：返回目标在活动命名空间内的进程组 ID（`pid == 0` 查询自身）。

## `getsid`

- **编号与原型**：RV64 / LA64 / AArch64 `156`
  ```c
  pid_t getsid(pid_t pid);
  ```
- **支持范围**：返回目标所在会话领导进程在活动命名空间内的 PID（`pid == 0` 查询自身）。

## `setsid`

- **编号与原型**：RV64 / LA64 / AArch64 `157`
  ```c
  pid_t setsid(void);
  ```
- **支持范围**：若调用者当前并非进程组长，则创建新会话与同名新进程组，清除控制终端并返回新会话 ID（已是组长返 `-EPERM`）。

## `getrlimit`

- **编号与原型**：**RV64 / AArch64 `163`** / LA64 无编号（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  int getrlimit(int resource, struct rlimit *rlim);
  ```
- **支持范围**：读取当前线程组 `0..15` 号全套 Linux 标准资源限额（`CPU`、`FSIZE`、`DATA`、`STACK`、`CORE`、`RSS`、`NPROC`、`NOFILE`、`MEMLOCK`、`AS`、`LOCKS`、`SIGPENDING`、`MSGQUEUE`、`NICE`、`RTPRIO`、`RTTIME`）；`>= 16` 返 `-EINVAL`。

## `setrlimit`

- **编号与原型**：**RV64 / AArch64 `164`** / LA64 无编号（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  int setrlimit(int resource, const struct rlimit *rlim);
  ```
- **支持范围与限制**：设置当前线程组 `0..15` 号资源软硬限额（`rlim_cur > rlim_max` 返 `-EINVAL`，提升硬限额需 `CAP_SYS_RESOURCE`；其中 `RLIMIT_NOFILE(7)` 默认软限额为 `1024`，默认硬限额及内核上限为 `8192`。请求的硬限额超过 `8192` 时返回 `-EPERM`）。

## `getrusage`

- **编号与原型**：RV64 / LA64 / AArch64 `165`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int getrusage(int who, struct rusage *usage);
  ```
- **支持范围**：`who` 支持 `RUSAGE_SELF(0)`、`RUSAGE_CHILDREN(-1)` 与 `RUSAGE_THREAD(1)`，填满时间、最大常驻集 KiB、缺页、切换及块 I/O 字段。

## `prctl`

- **编号与原型**：RV64 / LA64 / AArch64 `167`（快路径，[kernel/syscall/process.c](../../kernel/syscall/process.c) 与 [kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int prctl(int option, ... /* unsigned long arg2..arg5 */);
  ```
- **支持选项全集**（其余一切选项返 `-EINVAL`）：
  - **三架构公共选项**：`PR_SET/GET_PDEATHSIG(1/2)`、`GET/SET_DUMPABLE(3/4，仅 0/1)`、`GET/SET_KEEPCAPS(7/8)`、`SET/GET_NAME(15/16)`、`GET/SET_SECCOMP(21/22)`、`CAPBSET_READ/DROP(23/24)`、`GET/SET_SECUREBITS(27/28)`、`SET/GET_TIMERSLACK(29/30，RV64 极速陷入路径)`、`SET/GET_CHILD_SUBREAPER(36/37)`、`SET/GET_NO_NEW_PRIVS(38/39)`、`SET/GET_THP_DISABLE(41/42)`、`CAP_AMBIENT(47)`。
  - **RV64 专属**：向量扩展控制 `PR_RISCV_V_SET/GET_CONTROL(69/70)`。
  - **AArch64 专属**：可伸缩向量/矩阵长度 `PR_SVE_SET/GET_VL(50/51)`、`PR_SME_SET/GET_VL(63/64)`；指针认证密钥控制 `PR_PAC_RESET_KEYS(54)`、`PR_PAC_SET/GET_ENABLED_KEYS(60/61)`；带标签地址与 MTE 控制 `PR_SET/GET_TAGGED_ADDR_CTRL(55/56)`；受保护控制栈模式 `PR_GET/SET/LOCK_SHADOW_STACK_STATUS(74/75/76)`（详见[AArch64 扩展手册](../modules/aarch64-extensions.md)）。

## `getcpu`

- **编号与原型**：RV64 / LA64 / AArch64 `168`（[kernel/syscall/sched.c](../../kernel/syscall/sched.c)）
  ```c
  int getcpu(unsigned *cpu, unsigned *node, void *tcache);
  ```
- **支持范围**：分别写入当前逻辑 CPU 编号与固定节点 `0`（两输出指针均允许为 `NULL`，`tcache` 忽略）。

## `getpid`

- **编号与原型**：RV64 / LA64 / AArch64 `172`（极速陷入与共用快路径）
  ```c
  pid_t getpid(void);
  ```
- **返回值。** 同一进程的线程共享线程组标识符（Thread Group Identifier，TGID）。`getpid()` 返回当前进程号命名空间中可见的这个编号。调用 `unshare(CLONE_NEWPID)` 后，调用者仍在原命名空间，返回值保持不变。在新命名空间中创建的第一个子进程调用 `getpid()` 则会得到 1。

## `getppid`

- **编号与原型**：RV64 / LA64 / AArch64 `173`（快路径）
  ```c
  pid_t getppid(void);
  ```
- **支持范围**：返回父进程在当前命名空间内可见的 TGID（跨父命名空间不可见返回 `0`）。

## `gettid`

- **编号与原型**：RV64 / LA64 / AArch64 `178`（快路径）
  ```c
  pid_t tid = (pid_t)syscall(SYS_gettid);
  ```
- **返回值。** `gettid()` 返回当前进程号命名空间内调用线程自己的线程标识符（Thread Identifier，TID）。同一进程的不同线程调用 `getpid()` 得到相同结果，调用 `gettid()` 得到各自的编号。

## `clone`

- **编号与原型**：RV64 / LA64 / AArch64 `220`（[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)、[arch/riscv/trap.c](../../arch/riscv/trap.c)、[arch/loongarch/trap.c](../../arch/loongarch/trap.c) 与 [arch/aarch64/trap.c](../../arch/aarch64/trap.c)）
  ```c
  /* 内核原始陷入（LA64 第 4、第 5 参数槽与 RV64/AArch64 相反；切勿混同于 C 库 clone() 签名） */
  /* RV64 / AArch64: */ long pid = syscall(SYS_clone, flags, stack, parent_tid, tls, child_tid);
  /* LA64:           */ long pid = syscall(SYS_clone, flags, stack, parent_tid, child_tid, tls);
  /* 对照标准 C 库回调式封装：int clone(int (*fn)(void *), void *stack, int flags, void *arg, ...); */
  ```
- **返回位置**。标准 C 库的 `clone()` 包装函数让新任务在新栈上执行 `fn(arg)`。使用原始系统调用时，两个任务从同一条陷入指令之后继续运行。调用者得到新任务的编号，新任务得到 `0`。
- **谁负责回收**。假设进程甲创建了乙，乙再调用 `syscall(SYS_clone, CLONE_PARENT | SIGCHLD, 0, 0, 0, 0)` 创建丙。甲可以等待乙和丙，乙无法用 `waitpid()` 回收丙。丙从乙继承进程组、会话和退出通知信号。进程标识符（Process Identifier，PID）命名空间中的初始进程不能用 `CLONE_PARENT` 创建同级进程，内核返回 `EINVAL`。
- **线程与退出信号**。调用者使用 `CLONE_VM | CLONE_SIGHAND | CLONE_THREAD` 创建同一进程内的线程。即便传统 `clone()` 在标志低八位指定了 `SIGCHLD`，单个线程退出时也不会向父进程发送该信号。使用 `CLONE_CHILD_CLEARTID` 时，内核在线程退出时将 `child_tid` 指向的整数清零并唤醒等待该地址的线程。
- **其他标志**。支持 `CLONE_VFORK`、`CLONE_FS`、`CLONE_FILES`、`CLONE_PIDFD`、`CLONE_SETTLS`、`CLONE_PARENT_SETTID`、`CLONE_CHILD_SETTID` 和命名空间标志（含 `CLONE_NEWUSER`、`CLONE_NEWCGROUP`）。传统 `clone()` 的 `CLONE_PIDFD` 与 `CLONE_PARENT_SETTID` 都要使用第三个参数写回结果，不能同时设置。

## `execve`

- **编号与原型**：RV64 / LA64 / AArch64 `221`（[kernel/exec.c](../../kernel/exec.c)）
  ```c
  int execve(const char *pathname, char *const argv[], char *const envp[]);
  ```
- **支持范围**：加载 ELF64（支持动态链接解释器 `PT_INTERP`）与 `#!` 脚本，处理 setuid/setgid、文件能力、`no_new_privs`、`FD_CLOEXEC` 及 `RLIMIT_STACK` 参数长度限制。

## `wait4`

- **编号与原型**：RV64 / LA64 / AArch64 `260`（[kernel/sched/process.c](../../kernel/sched/process.c)）
  ```c
  pid_t wait4(pid_t pid, int *wstatus, int options, struct rusage *rusage);
  ```
- **支持范围**：`pid` 支持 `> 0`、`0`、`-1`、`< -1`；`options` 支持 `WNOHANG(1)`、`WUNTRACED(2)`、`WCONTINUED(8)`、`__WNOTHREAD`、`__WALL`、`__WCLONE`（未知位 `-EINVAL`）；可选输出 `wstatus` 与 `struct rusage`。

## `prlimit64`

- **编号与原型**：RV64 / LA64 / AArch64 `261`（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  int prlimit64(pid_t pid, int resource,
                const struct rlimit64 *new_limit, struct rlimit64 *old_limit);
  ```
- **支持范围**：三架构通用原子读写目标进程（`0` 指自己）的 `0..15` 号全套 64 位资源限额（`RLIMIT_NOFILE` 默认软限 `1024`、默认硬限与内核上限均为 `8192`，提升硬上限需 `CAP_SYS_RESOURCE`）。

例如，`prlimit64(0, RLIMIT_NOFILE, &next, &previous)` 修改调用进程可打开的文件描述符上限，并在 `previous` 中返回修改前的值。内核先读入 `next`，再在调用核上检查权限、保存旧值并更新线程组共享的限额。若读入新值时发生地址故障，限额保持原值。若写回 `previous` 时才发生故障，调用返回错误且 `errno` 为 `EFAULT`，已经生效的新限额仍然保留。将任一指针设为 `NULL`，就省去对应的设置或查询。修改处理器时间上限 `RLIMIT_CPU` 后，内核还会通知负责定时器的处理器重新检查到期时间。

## `kcmp`

- **编号与原型**：RV64 / LA64 / AArch64 `272`（[kernel/sched/kcmp.c](../../kernel/sched/kcmp.c)）
  ```c
  long cmp = syscall(SYS_kcmp, pid1, pid2, KCMP_FILE, fd1, fd2);
  ```
内核先核实调用者是否有权检查这两个进程。两个描述符指向同一份打开文件描述时，`KCMP_FILE` 返回 0。返回 1 或 2 说明对象不同，交换两侧参数后顺序相反。还可比较地址空间（`KCMP_VM`）、描述符表（`KCMP_FILES`）、文件系统上下文（`KCMP_FS`）、信号处理表（`KCMP_SIGHAND`）、输入输出上下文（`KCMP_IO`）和信号量撤销记录（`KCMP_SYSVSEM`）。

`KCMP_EPOLL_TFD` 用于判断第一个进程的文件是否正由第二个进程的 `epoll` 实例监听。例如，第二个进程以描述符 5 登记管道读端，保留它的副本后关闭 5。即使随后另一个套接字也拿到 5 并登记到同一实例，旧管道的监听仍然有效。

```c
struct kcmp_epoll_slot slot = { .efd = epfd, .tfd = 5, .toff = 0 };
long cmp = syscall(SYS_kcmp, pid1, pid2, KCMP_EPOLL_TFD, fd1, &slot);
```

`efd` 是第二个进程的监听实例描述符，`tfd` 是登记时使用的号码，`toff` 是相同号码下从零开始的序号。遍历这些登记项时，比较结果为 0 的那一项指向 `fd1` 所引用的对象。没有该序号时返回 `ENOENT`，实例描述符指向普通文件时返回 `EINVAL`，任一待查询的描述符无效时返回 `EBADF`。

## `sched_setattr`

- **编号与原型**：RV64 / LA64 / AArch64 `274`（[kernel/sched/policy.c](../../kernel/sched/policy.c) 与 [kernel/sched/scheduling.c](../../kernel/sched/scheduling.c)）
  ```c
  long ret = syscall(SYS_sched_setattr, pid, &attr, 0U);
  ```
- **支持与不支持**：支持全部普通与实时策略及 **`SCHED_DEADLINE(6)`** EDF 准入控制（需 `CAP_SYS_NICE`，带宽过载 `-EBUSY`）；支持 `RESET_ON_FORK(1)`、`KEEP_POLICY(8)`、`KEEP_PARAMS(16)`；**`RECLAIM`/`DL_OVERRUN`/`UTIL_CLAMP_*` 与 `SCHED_EXT(7)` 返回 `-ENOTSUP`**。

## `sched_getattr`

- **编号与原型**：RV64 / LA64 / AArch64 `275`（[kernel/syscall/sched.c](../../kernel/syscall/sched.c)）
  ```c
  long ret = syscall(SYS_sched_getattr, pid, &attr, sizeof(attr), 0U);
  ```
- **支持范围**：向 `attr` 输出当前 56 字节完整调度属性（`size` 须 `>= 48` 且 `flags == 0`）。

## `execveat`

- **编号与原型**：RV64 / LA64 / AArch64 `281`（[kernel/exec.c](../../kernel/exec.c)）
  ```c
  int execveat(int dirfd, const char *pathname, char *const argv[],
               char *const envp[], int flags);
  ```
- **支持范围**：按 `dirfd` 或直接对描述符自身执行程序；`flags` 支持 `AT_EMPTY_PATH(0x1000)` 与 `AT_SYMLINK_NOFOLLOW(0x100)`（其它位返 `-EINVAL`）。

## `pidfd_send_signal`

- **编号与原型**：RV64 / LA64 / AArch64 `424`（[kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  long ret = syscall(SYS_pidfd_send_signal, pidfd, SIGTERM, NULL, 0U);
  ```
- **支持范围**：支持 `pidfd`、`/proc/<pid>` 目录 FD 与 `PIDFD_SELF_THREAD(-10000)`/`PIDFD_SELF_THREAD_GROUP(-10001)`；`flags` 支持 `0` 或互斥单一的 `PIDFD_SIGNAL_THREAD(1)`/`PIDFD_SIGNAL_THREAD_GROUP(2)`/`PIDFD_SIGNAL_PROCESS_GROUP(4)`；校验 `info->si_signo == sig` 及禁止伪造正码跨发。

## `pidfd_open`

- **编号与原型**：RV64 / LA64 / AArch64 `434`（[kernel/sched/pidfd.c](../../kernel/sched/pidfd.c)）
  ```c
  long pidfd = syscall(SYS_pidfd_open, pid, 0U /* 或 PIDFD_NONBLOCK | PIDFD_THREAD */);
  ```
- **支持范围**：`pid > 0`，`flags` 支持 `PIDFD_THREAD(0200)`（允许指向非组长线程）与 `PIDFD_NONBLOCK(04000)`；始终置 `FD_CLOEXEC`。

## `clone3`

- **编号与原型**：RV64 / LA64 / AArch64 `435`（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  /* 无标准 C 库包装，通过 syscall(2) 直接提交 struct clone_args */
  struct clone_args args = { .flags = CLONE_PIDFD, .pidfd = (uintptr_t)&pidfd, .exit_signal = SIGCHLD };
  long pid = syscall(SYS_clone3, &args, sizeof(args));
  ```
- **参数范围**。`size` 取值为 `[64, PAGE_SIZE]`，超出内核已知结构的尾部必须全为零。支持 `CLONE_CLEAR_SIGHAND`、`CLONE_INTO_CGROUP`（`size >= 88`）与 `set_tid` 多层 PID 指定。`CLONE_NEWCGROUP` 与 `CLONE_INTO_CGROUP` 同时使用时，以目标控制组为新命名空间根。`CLONE_NEWTIME` 尚待接入。
- **退出信号**。`clone3()` 使用独立的 `exit_signal` 字段。`CLONE_PARENT` 沿用调用者所在进程的退出信号，`CLONE_THREAD` 创建的线程没有独立退出信号。因此只要指定这两个标志之一，`exit_signal` 就必须为零。传入非零值或设置 `CLONE_DETACHED` 都会得到 `EINVAL`。

## `pidfd_getfd`

- **编号与原型**：RV64 / LA64 / AArch64 `438`（[kernel/sched/pidfd.c](../../kernel/sched/pidfd.c)）
  ```c
  long newfd = syscall(SYS_pidfd_getfd, pidfd, targetfd, 0U);
  ```
- **支持范围**：`flags` 须为 `0`；校验 ptrace 权限后复制 `pidfd` 目标进程打开文件描述至调用者表，新 FD 默认置 `FD_CLOEXEC`。
