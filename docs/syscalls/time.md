# 时钟与定时器

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-time.md)。该子系统的一项专题测试可用 `make test-itimer-abi-riscv` 运行。

## timerfd_create

`syscall(SYS_timerfd_create, CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK)`

原始参数为 `int clockid, int flags`。

创建以单调时钟计时的定时器描述符。两个标志分别设置执行关闭和非阻塞读取，读取返回累计到期次数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L338) · [Linux timerfd_create(2)](https://man7.org/linux/man-pages/man2/timerfd_create.2.html)

## timerfd_settime

`syscall(SYS_timerfd_settime, fd, TFD_TIMER_ABSTIME, &new_value, &old_value)`

原始参数为 `int ufd, int flags, const struct __kernel_itimerspec *utmr, struct __kernel_itimerspec *otmr`。

按 itimerspec 设置下一次到期和周期。TFD_TIMER_ABSTIME 把到期值解释为绝对时刻。old_value 可为空，非空则接收旧值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L338) · [Linux timerfd_settime(2)](https://man7.org/linux/man-pages/man2/timerfd_settime.2.html)

## timerfd_gettime

`syscall(SYS_timerfd_gettime, fd, &value)`

原始参数为 `int ufd, struct __kernel_itimerspec *otmr`。

查询描述符定时器的剩余时间和周期，写入 struct itimerspec。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L338) · [Linux timerfd_gettime(2)](https://man7.org/linux/man-pages/man2/timerfd_gettime.2.html)

## nanosleep

`syscall(SYS_nanosleep, &req, &rem)`

原始参数为 `struct __kernel_timespec *rqtp, struct __kernel_timespec *rmtp`。

休眠 req 指定的相对时间，秒和纳秒分别记录在 timespec 两个字段。被信号打断时可通过 rem 接收剩余时间。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L871) · [Linux nanosleep(2)](https://man7.org/linux/man-pages/man2/nanosleep.2.html)

## getitimer

`syscall(SYS_getitimer, ITIMER_REAL, &value)`

原始参数为 `int which, struct __kernel_old_itimerval *value`。

查询进程的指定间隔定时器。ITIMER_REAL 使用墙钟经过的时间，value 接收剩余时间和周期。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L435) · [Linux getitimer(2)](https://man7.org/linux/man-pages/man2/getitimer.2.html)

## setitimer

`syscall(SYS_setitimer, ITIMER_REAL, &new_value, &old_value)`

原始参数为 `int which, struct __kernel_old_itimerval *value, struct __kernel_old_itimerval *ovalue`。

设置进程间隔定时器，value 和 interval 使用秒及微秒。到期触发对应信号，old_value 可为空。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L435) · [Linux setitimer(2)](https://man7.org/linux/man-pages/man2/setitimer.2.html)

## timer_create

`syscall(SYS_timer_create, clockid, &sevp, &timerid)`

原始参数为 `clockid_t which_clock, struct sigevent *timer_event_spec, timer_t *created_timer_id`。

创建指定时钟的进程定时器。sigevent 选择通知方式和接收目标，timerid 接收内核编号，供其它 timer 调用使用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L335) · [Linux timer_create(2)](https://man7.org/linux/man-pages/man2/timer_create.2.html)

## timer_gettime

`syscall(SYS_timer_gettime, timerid, &value)`

原始参数为 `timer_t timer_id, struct __kernel_itimerspec *setting`。

查询进程定时器的剩余时间和周期，写入 struct itimerspec。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L335) · [Linux timer_gettime(2)](https://man7.org/linux/man-pages/man2/timer_gettime.2.html)

## timer_getoverrun

`syscall(SYS_timer_getoverrun, timerid)`

原始参数为 `timer_t timer_id`。

返回上一次定时器通知交付时的超期次数，即在通知尚未处理期间累计的额外到期次数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L335) · [Linux timer_getoverrun(2)](https://man7.org/linux/man-pages/man2/timer_getoverrun.2.html)

## timer_settime

`syscall(SYS_timer_settime, timerid, TIMER_ABSTIME, &new_value, &old_value)`

原始参数为 `timer_t timer_id, int flags, const struct __kernel_itimerspec *new_setting, struct __kernel_itimerspec *old_setting`。

装设进程定时器。TIMER_ABSTIME 使用时钟的绝对到期值，传 0 使用相对时长，初值 0 停止定时器。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L335) · [Linux timer_settime(2)](https://man7.org/linux/man-pages/man2/timer_settime.2.html)

## timer_delete

`syscall(SYS_timer_delete, timerid)`

原始参数为 `timer_t timer_id`。

删除进程定时器，取消其未来到期计划并归还编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L335) · [Linux timer_delete(2)](https://man7.org/linux/man-pages/man2/timer_delete.2.html)

## clock_settime

`syscall(SYS_clock_settime, CLOCK_REALTIME, &value)`

原始参数为 `clockid_t which_clock, const struct __kernel_timespec *tp`。

由具备 CAP_SYS_TIME 的调用者把实时时钟设置为给定的秒和纳秒。改变后按新时间重新处理受影响的绝对定时。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L848) · [Linux clock_settime(2)](https://man7.org/linux/man-pages/man2/clock_settime.2.html)

## clock_gettime

`syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &value)`

原始参数为 `clockid_t which_clock, struct __kernel_timespec *tp`。

读取指定时钟。CLOCK_MONOTONIC 返回单调经过时间，value 接收秒和纳秒。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L851) · [Linux clock_gettime(2)](https://man7.org/linux/man-pages/man2/clock_gettime.2.html)

## clock_getres

`syscall(SYS_clock_getres, CLOCK_MONOTONIC, &resolution)`

原始参数为 `clockid_t which_clock, struct __kernel_timespec *tp`。

查询时钟分辨率，向 timespec 写入时间粒度。也可传空指针查询该时钟是否可用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L856) · [Linux clock_getres(2)](https://man7.org/linux/man-pages/man2/clock_getres.2.html)

## clock_nanosleep

`syscall(SYS_clock_nanosleep, CLOCK_MONOTONIC, TIMER_ABSTIME, &deadline, NULL)`

原始参数为 `clockid_t which_clock, int flags, const struct __kernel_timespec *rqtp, struct __kernel_timespec *rmtp`。

睡到指定的绝对单调时间。flags 为 0 时休眠相对时长，第四参数可接收相对睡眠被中断后的剩余时间。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L880) · [Linux clock_nanosleep(2)](https://man7.org/linux/man-pages/man2/clock_nanosleep.2.html)

## gettimeofday

`syscall(SYS_gettimeofday, &tv, NULL)`

原始参数为 `struct __kernel_old_timeval *tv, struct timezone *tz`。

读取以秒和微秒表示的墙钟时间到 struct timeval。第二参数是旧时区结构，可传空指针。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L861) · [Linux gettimeofday(2)](https://man7.org/linux/man-pages/man2/gettimeofday.2.html)

## settimeofday

`syscall(SYS_settimeofday, &tv, NULL)`

原始参数为 `struct __kernel_old_timeval *tv, struct timezone *tz`。

由具备 CAP_SYS_TIME 的调用者以秒和微秒设置墙钟时间。第二参数是旧时区请求，本例省略。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L848) · [Linux settimeofday(2)](https://man7.org/linux/man-pages/man2/settimeofday.2.html)

## adjtimex

`syscall(SYS_adjtimex, &tx)`

原始参数为 `struct __kernel_timex *txc_p`。

按 struct timex 的 modes 读取或改变实时时钟调校参数，tx 同时接收状态。modes 为 0 时只查询，写模式检查 CAP_SYS_TIME。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L901) · [Linux adjtimex(2)](https://man7.org/linux/man-pages/man2/adjtimex.2.html)

## clock_adjtime

`syscall(SYS_clock_adjtime, CLOCK_REALTIME, &tx)`

原始参数为 `clockid_t which_clock, struct __kernel_timex *tx`。

对指定时钟调校。本例选择系统实时时钟，tx 同时携带模式及请求值并接收状态。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L901) · [Linux clock_adjtime(2)](https://man7.org/linux/man-pages/man2/clock_adjtime.2.html)
