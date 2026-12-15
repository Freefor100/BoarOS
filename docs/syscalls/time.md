# 时钟与定时器

本页说明 BoarOS 在 POSIX 时钟查询与校准、休眠等待、传统进程间隔定时器、`timerfd` 文件描述符定时器与 POSIX 进程定时器方面的 19 个系统调用。底层硬件定时器、`vDSO`（虚拟动态共享对象）直读与 `adjtimex` 调频模型见 [时间子系统文档](../modules/kernel-time.md)。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数则按各自接口约定返回错误（例如 `clock_nanosleep(2)` 失败时直接返回正错误号而不修改 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

## 全局支持的 `clockid_t` 时钟域

- **`CLOCK_REALTIME(0)`**：系统实时墙钟（可受 `clock_settime`/`settimeofday`/`adjtimex` 跳变或调速）。
- **`CLOCK_MONOTONIC(1)`**：自开机起的单调递增时钟（受频率调校影响，不向后跳变）。
- **`CLOCK_PROCESS_CPUTIME_ID(2)`** / **`CLOCK_THREAD_CPUTIME_ID(3)`**：调用进程或调用线程消耗的 CPU 时间。
- **`CLOCK_MONOTONIC_RAW(4)`**：未经 NTP/调频修正的原始硬件单调时钟。
- **`CLOCK_REALTIME_COARSE(5)`** / **`CLOCK_MONOTONIC_COARSE(6)`**：按内核时钟滴答（`KERNEL_TICKS_PER_SECOND`）刷新的快速低分辨率时钟。
- **`CLOCK_BOOTTIME(7)`**：系统开机单调时间（含休眠统计基准，当前在 BoarOS 语义等同单调增量）。
- **`CLOCK_REALTIME_ALARM(8)`** / **`CLOCK_BOOTTIME_ALARM(9)`**：带唤醒告警能力时钟（依赖底层实时时钟硬件 RTC，创建/休眠需 **`CAP_WAKE_ALARM`**）。
- **`CLOCK_TAI(11)`**：国际原子时（International Atomic Time，TAI），由实时时钟加上内核维护的秒数偏移得到。`clock_gettime` 和 `clock_getres` 可通过[虚拟动态共享对象](../modules/kernel-time.md)在用户态取得结果。
- **动态负值 CPU 时钟**：按 Linux ABI 将目标 `PID`/`TID` 与时钟域编码入负值 `clockid_t`（低 2 位 `(id & 3) != 3`；`-1` 等非法 ID 返回 `-EINVAL`）。

---

## `timerfd_create`

- **编号与原型**：RV64 / LA64 / AArch64 `85`（[fs/event_fd.c](../../fs/event_fd.c)）
  ```c
  int timerfd_create(int clockid, int flags);
  ```
- **参数与宏解析**：
  - `clockid`：`CLOCK_REALTIME(0)`、`CLOCK_MONOTONIC(1)`、`CLOCK_BOOTTIME(7)`；以及 **`CLOCK_REALTIME_ALARM(8)`**、**`CLOCK_BOOTTIME_ALARM(9)`**（需具备 **`CAP_WAKE_ALARM`** 能力，否则 `-EPERM`）。
  - `flags`：`0` 或按位组合 `TFD_NONBLOCK(04000)`（`read` 无到期时非阻塞返 `-EAGAIN`）与 `TFD_CLOEXEC(02000000)`（`execve` 时自动关闭）。
- **支持范围与限制**：其余时钟（如 `MONOTONIC_RAW`、`*_CPUTIME_ID`、`*_COARSE`、`TAI`）或未知 `flags` 返回 `-EINVAL`。通过 `read()` 每次读取 `8` 字节无符号 `uint64_t` 累计到期次数，支持 `epoll`/`poll`/`select`。

## `timerfd_settime`

- **编号与原型**：RV64 / LA64 / AArch64 `86`（[fs/event_fd.c](../../fs/event_fd.c)）
  ```c
  int timerfd_settime(int fd, int flags,
                      const struct itimerspec *new_value,
                      struct itimerspec *old_value);
  ```
- **参数与宏解析**：
  - `flags`：`0`（相对时间）、`TFD_TIMER_ABSTIME(1)`（`it_value` 为绝对时刻）与 `TFD_TIMER_CANCEL_ON_SET(2)`（仅针对 `REALTIME`/`REALTIME_ALARM`：当墙钟被 `clock_settime`/`settimeofday` 显式改动时唤醒等待者，后续 `read` 返回 `-ECANCELED`）。
  - `new_value`：`it_value` 为全零停止定时器；非零时 `tv_sec >= 0 && 0 <= tv_nsec < 10^9`。`old_value` 可传 `NULL`。
- **支持范围与限制**：未知 `flags` 位或非 `timerfd` 返回 `-EINVAL`/`-EBADF`。

## `timerfd_gettime`

- **编号与原型**：RV64 / LA64 / AArch64 `87`（[fs/event_fd.c](../../fs/event_fd.c)）
  ```c
  int timerfd_gettime(int fd, struct itimerspec *curr_value);
  ```
- **支持范围与限制**：返回距离下一次到期的相对剩余时间与重复周期间隔；已停止定时器 `it_value` 为 `{0, 0}`。

## `nanosleep`

- **编号与原型**：RV64 / LA64 / AArch64 `101`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int nanosleep(const struct __kernel_timespec *req, struct __kernel_timespec *rem);
  ```
- **参数与支持范围**：挂起当前线程相对时长 `*req`（内部转换为单调时钟，不随调时缩短）；`tv_sec < 0` 或 `tv_nsec >= 10^9` 返回 `-EINVAL`。被信号打断且 `rem != NULL` 时回填未睡完剩余时间，并通过重启块向支持 `SA_RESTART` 的信号返回 **`-ERESTARTSYS`** 接续等待。

## `getitimer`

- **编号与原型**：RV64 / LA64 / AArch64 `102`（[kernel/syscall/time.c](../../kernel/syscall/time.c)与 [kernel/sched/signal.c](../../kernel/sched/signal.c)）
  ```c
  int getitimer(int which, struct itimerval *curr_value);
  ```
- **参数与支持范围**：`which` 支持 `ITIMER_REAL(0)`（墙钟单调定时，`SIGALRM`）、`ITIMER_VIRTUAL(1)`（仅用户态 CPU 时间，`SIGVTALRM`）与 `ITIMER_PROF(2)`（用户+内核态 CPU 时间，`SIGPROF`）。查询线程组对应定时器的微秒级剩余值与重装周期；其它 `which` 值返 `-EINVAL`。

## `setitimer`

- **编号与原型**：RV64 / LA64 / AArch64 `103`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int setitimer(int which, const struct itimerval *new_value,
                struct itimerval *old_value);
  ```
- **参数与支持范围**：装设或撤除线程组级间隔定时器（`new_value->it_value` 为 `{0, 0}` 表示停用；`old_value` 可选回填旧状态）。微秒字段必须在 `[0, 999999]` 内且非负，否则 `-EINVAL`。

## `timer_create`

- **编号与原型**：RV64 / LA64 / AArch64 `107`（[kernel/sched/posix_timer.c](../../kernel/sched/posix_timer.c)）
  ```c
  int timer_create(clockid_t clockid, struct sigevent *sevp, timer_t *timerid);
  ```
- **参数与宏解析**：
  - `clockid`：支持 `CLOCK_REALTIME(0)`、`MONOTONIC(1)`、`PROCESS_CPUTIME_ID(2)`、`THREAD_CPUTIME_ID(3)`、`BOOTTIME(7)`、`REALTIME_ALARM(8)`、`BOOTTIME_ALARM(9)`、`TAI(11)` 与合法负值动态 CPU 时钟；**`MONOTONIC_RAW(4)`、`REALTIME_COARSE(5)`、`MONOTONIC_COARSE(6)` 返 `-EOPNOTSUPP`**，非法 ID 返 `-EINVAL`。
  - `sevp`（`NULL` 默认 `{ SIGEV_SIGNAL, SIGALRM, timerid }`）：`SIGEV_SIGNAL(0)`（线程组信号）、`SIGEV_NONE(1)`（仅计数不发信号）、`SIGEV_THREAD(2)`（内核等同信号通知）与 `SIGEV_THREAD_ID(4)`（定向至同线程组 `_tid`）。
- **支持范围与限制**：`*_ALARM` 需 `CAP_WAKE_ALARM` 且有 RTC 硬件（缺权限 `-EPERM`、无硬件 `-EOPNOTSUPP`）；创建时向 `RLIMIT_SIGPENDING` 预占 1 条信号额度（满额返 `-EAGAIN`）。

## `timer_gettime`

- **编号与原型**：RV64 / LA64 / AArch64 `108`（[kernel/sched/posix_timer.c](../../kernel/sched/posix_timer.c)）
  ```c
  int timer_gettime(timer_t timerid, struct itimerspec *curr_value);
  ```
- **支持范围与限制**：查询同一线程组内 `timerid` 距离下一次触发的相对剩余时间与重复周期；无效 `timerid` 返 `-EINVAL`。

## `timer_getoverrun`

- **编号与原型**：RV64 / LA64 / AArch64 `109`（[kernel/sched/posix_timer.c](../../kernel/sched/posix_timer.c)）
  ```c
  int timer_getoverrun(timer_t timerid);
  ```
- **支持范围与限制**：返回指定 POSIX 定时器上一次信号递送时累计错过的额外到期次数（受溢出上限钳位）。

## `timer_settime`

- **编号与原型**：RV64 / LA64 / AArch64 `110`（[kernel/sched/posix_timer.c](../../kernel/sched/posix_timer.c)）
  ```c
  int timer_settime(timer_t timerid, int flags,
                    const struct itimerspec *new_value, struct itimerspec *old_value);
  ```
- **参数与支持范围**：`flags` 支持 `0`（相对）或 `TIMER_ABSTIME(1)`（绝对触发时刻）；`new_value->it_value` 为 `{0, 0}` 时停用定时器；`old_value` 可传 `NULL`。

## `timer_delete`

- **编号与原型**：RV64 / LA64 / AArch64 `111`（[kernel/sched/posix_timer.c](../../kernel/sched/posix_timer.c)）
  ```c
  int timer_delete(timer_t timerid);
  ```
- **支持范围与限制**：撤销定时器后续调度并归还所占 `timerid` 与预留信号配额。

## `clock_settime`

- **编号与原型**：RV64 / LA64 / AArch64 `112`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int clock_settime(clockid_t clockid, const struct __kernel_timespec *tp);
  ```
- **支持范围与限制**：**仅支持修改 `CLOCK_REALTIME(0)`**（其它一切 `clockid` 返 `-EINVAL`）；必须具备 **`CAP_SYS_TIME`**（`-EPERM`），约束 `0 <= tv_sec < 8277292036ULL` 且 `0 <= tv_nsec < 10^9`。成功后自动触发相关 `timerfd`（含 `CANCEL_ON_SET` 取消）、POSIX 定时器与绝对睡眠重索引。

## `clock_gettime`

- **编号与原型**：RV64 / LA64 / AArch64 `113`（[kernel/syscall/time.c](../../kernel/syscall/time.c)与 [kernel/sched/cpu_clock.c](../../kernel/sched/cpu_clock.c)）
  ```c
  int clock_gettime(clockid_t clockid, struct __kernel_timespec *tp);
  ```
- **支持范围与限制**：完整支持 `REALTIME(0)`、`MONOTONIC(1)`、`PROCESS_CPUTIME_ID(2)`、`THREAD_CPUTIME_ID(3)`、`MONOTONIC_RAW(4)`、`REALTIME_COARSE(5)`、`MONOTONIC_COARSE(6)`、`BOOTTIME(7)`、`TAI(11)` 与合法负值动态 CPU 时钟；`REALTIME_ALARM(8)` 与 `BOOTTIME_ALARM(9)` **仅当存在 RTC 硬件（`kernel_time_has_rtc()`）时成功**，否则返回 `-EINVAL`。

## `clock_getres`

- **编号与原型**：RV64 / LA64 / AArch64 `114`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int clock_getres(clockid_t clockid, struct __kernel_timespec *res);
  ```
- **支持范围与限制**：支持集合与 `clock_gettime` 完全一致；`res == NULL` 合法并只做时钟合法性检查；高精度及调度器统计时钟返回 `1 ns`，粗粒度时钟（`*_COARSE`）与滴答计费 CPU 时钟返回 `10^9 / KERNEL_TICKS_PER_SECOND` ns。

## `clock_nanosleep`

- **编号与原型**：RV64 / LA64 / AArch64 `115`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int clock_nanosleep(clockid_t clockid, int flags,
                      const struct __kernel_timespec *request,
                      struct __kernel_timespec *remain);
  ```
- **参数与支持范围**：`flags` 为 `0`（相对）或 `TIMER_ABSTIME(1)`（绝对）。支持 `CLOCK_REALTIME(0)`、`MONOTONIC(1)`、`PROCESS_CPUTIME_ID(2)`、`BOOTTIME(7)`、`TAI(11)`、`*_ALARM(8/9，需 CAP_WAKE_ALARM 且无 RTC 返 -EOPNOTSUPP)` 与他线程动态负值 CPU 时钟；按规则**`THREAD_CPUTIME_ID(3)`、`MONOTONIC_RAW(4)`、`REALTIME_COARSE(5)`、`MONOTONIC_COARSE(6)` 返回 `-EOPNOTSUPP`**，非法时钟或睡自身线程动态时钟返 `-EINVAL`。注意：内核陷入返回 `-errno`（经 `syscall(SYS_clock_nanosleep, ...)` 返回 `-1` 并置 `errno`），而具名 C 库函数 `clock_nanosleep()` 按 POSIX 约定在失败时**直接返回正错误号**（如 `EINTR`、`EINVAL`、`EOPNOTSUPP`）而不设置 `errno`。

## `gettimeofday`

- **编号与原型**：RV64 / LA64 / AArch64 `169`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int gettimeofday(struct timeval *tv, struct timezone *tz);
  ```
- **支持范围与限制**：可选写入当前墙钟微秒时间 `tv` 与内核维护时区 `tz`（任一均可为 `NULL`）。

## `settimeofday`

- **编号与原型**：RV64 / LA64 / AArch64 `170`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int settimeofday(const struct timeval *tv, const struct timezone *tz);
  ```
- **支持范围与限制**：需 **`CAP_SYS_TIME`**（`-EPERM`）；要求 `tv_usec < 1000000` 及 `-900 <= tz_minuteswest <= 900`（否则 `-EINVAL`）。若首次配置时区且 `tv == NULL`，执行 Linux 标准首次时区跃迁（Warp）语义。

## `adjtimex`

- **编号与原型**：RV64 / LA64 / AArch64 `171`（[kernel/syscall/time.c](../../kernel/syscall/time.c)与 [kernel/time.c](../../kernel/time.c)）
  ```c
  int adjtimex(struct __kernel_timex *tx);
  ```
- **参数与支持范围**：
  - `tx->modes == 0` 仅只读查询当前调校状态；带修改标志需 **`CAP_SYS_TIME`**（`-EPERM`）。
  - 支持 `ADJ_OFFSET(1)`、`FREQUENCY(2)`、`MAXERROR(4)`、`ESTERROR(8)`、`STATUS(16)`、`TIMECONST(32)`、`TAI(128，0..100000)`、`SETOFFSET(256)`、`MICRO(4096)`、`NANO(8192)`、`TICK(16384，9000..11000us)`、`ADJTIME(32768，须配 OFFSET)`、`SINGLESHOT(32769)` 与 `OFFSET_SS_READ(40961)`。
  - **不支持闰秒插删标志 `STA_INS(16)` 与 `STA_DEL(32)`**（写操作带之返 **`-EOPNOTSUPP`**）；PPS 硬件字段恒为 `0`。返回 `TIME_OK(0)` 或 `TIME_ERROR(5)`。

## `clock_adjtime`

- **编号与原型**：RV64 / LA64 / AArch64 `266`（[kernel/syscall/time.c](../../kernel/syscall/time.c)）
  ```c
  int clock_adjtime(clockid_t clockid, struct __kernel_timex *tx);
  /* 原始陷入示例 */
  long state = syscall(SYS_clock_adjtime, CLOCK_REALTIME, &tx);
  ```
- **支持范围与限制**：**仅 `clockid == CLOCK_REALTIME(0)` 支持调校**（与 `adjtimex` 共享实现）；对其余合法静态时钟（`1..9`、`11`）及有效动态时钟返回 **`-EOPNOTSUPP`**，非法 `clockid` 返回 `-EINVAL`。
