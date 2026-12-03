# 事件通知、跟踪与异步输入输出

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-syscall.md)。该子系统的一项专题测试可用 `make test-event-fd-host` 运行。

## io_setup

`syscall(SYS_io_setup, nr_events, &ctx)`

原始参数为 `unsigned nr_reqs, aio_context_t *ctx`。

建立原生异步输入输出上下文。nr_events 请求事件容量，ctx 初始为 0，成功时写入上下文编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_setup(2)](https://man7.org/linux/man-pages/man2/io_setup.2.html)

## io_destroy

`syscall(SYS_io_destroy, ctx)`

原始参数为 `aio_context_t ctx`。

销毁异步输入输出上下文。内核处理在途请求及资源归还，ctx 是 io_setup 返回的编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_destroy(2)](https://man7.org/linux/man-pages/man2/io_destroy.2.html)

## io_submit

`syscall(SYS_io_submit, ctx, nr, iocbs)`

原始参数为 `aio_context_t, long, struct iocb **`。

提交指针数组 iocbs 中的 nr 个控制块，返回已接纳的请求数。每个控制块描述操作、描述符、数据缓冲区和用户标识。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_submit(2)](https://man7.org/linux/man-pages/man2/io_submit.2.html)

## io_cancel

`syscall(SYS_io_cancel, ctx, iocb, &result)`

原始参数为 `aio_context_t ctx_id, struct iocb *iocb, struct io_event *result`。

尝试取消由 iocb 标识的请求，result 用于交付取消的完成记录。已经进入执行的工作按取消规则处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_cancel(2)](https://man7.org/linux/man-pages/man2/io_cancel.2.html)

## io_getevents

`syscall(SYS_io_getevents, ctx, min_nr, nr, events, timeout)`

原始参数为 `aio_context_t ctx_id, long min_nr, long nr, struct io_event *events, struct __kernel_timespec *timeout`。

收取完成记录，最多 nr 条。min_nr 指定等待门槛，events 是输出数组，timeout 为相对时长或空指针。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_getevents(2)](https://man7.org/linux/man-pages/man2/io_getevents.2.html)

## eventfd2

`syscall(SYS_eventfd2, initval, EFD_CLOEXEC | EFD_NONBLOCK)`

原始参数为 `unsigned int count, int flags`。

创建带初始 32 位值 initval 的 64 位事件计数器。描述符以八字节整数读写，EFD_SEMAPHORE 让每次读取减一。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L350) · [Linux eventfd2(2)](https://man7.org/linux/man-pages/man2/eventfd2.2.html)

## epoll_create1

`syscall(SYS_epoll_create1, EPOLL_CLOEXEC)`

原始参数为 `int flags`。

创建就绪事件集合。EPOLL_CLOEXEC 设置描述符的执行关闭标志，传 0 时使用默认描述符状态。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L353) · [Linux epoll_create1(2)](https://man7.org/linux/man-pages/man2/epoll_create1.2.html)

## epoll_ctl

`syscall(SYS_epoll_ctl, epfd, EPOLL_CTL_ADD, fd, &event)`

原始参数为 `int epfd, int op, int fd, struct epoll_event *event`。

将 fd 登记到 epfd。event.events 选择就绪事件，event.data 在交付时原样返回。EPOLL_CTL_MOD 更新登记，EPOLL_CTL_DEL 删除登记。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L358) · [Linux epoll_ctl(2)](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)

## epoll_pwait

`syscall(SYS_epoll_pwait, epfd, events, maxevents, timeout_ms, NULL, sizeof(uint64_t))`

原始参数为 `int epfd, struct epoll_event *events, int maxevents, int timeout, const sigset_t *sigmask, size_t sigsetsize`。

从集合取得最多 maxevents 条就绪记录。timeout_ms 以毫秒计，−1 允许无限等待，0 立即查询。第五个参数可指向临时信号掩码，第六个是内核掩码字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L363) · [Linux epoll_pwait(2)](https://man7.org/linux/man-pages/man2/epoll_pwait.2.html)

## inotify_init1

`syscall(SYS_inotify_init1, IN_NONBLOCK | IN_CLOEXEC)`

原始参数为 `int flags`。

创建文件系统事件监听实例。两个标志分别设置非阻塞读取和执行关闭，成功返回实例描述符。文件事件名、监视队列及对象范围见[文件系统事件监控](../modules/kernel-files.md#六文件系统事件监控inotify-与-fanotify)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L341) · [Linux inotify_init1(2)](https://man7.org/linux/man-pages/man2/inotify_init1.2.html)

## inotify_add_watch

`syscall(SYS_inotify_add_watch, fd, pathname, IN_MODIFY | IN_CLOSE_WRITE)`

原始参数为 `int fd, const char *path, u32 mask`。

在 fd 指定的实例内登记路径改动与写入关闭事件。mask 还可选择符号链接查找及标记更新行为，成功返回监视编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L341) · [Linux inotify_add_watch(2)](https://man7.org/linux/man-pages/man2/inotify_add_watch.2.html)

## inotify_rm_watch

`syscall(SYS_inotify_rm_watch, fd, wd)`

原始参数为 `int fd, __s32 wd`。

从实例 fd 删除编号为 wd 的监视项，内核可交付 IN_IGNORED 事件作为结束标记。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L341) · [Linux inotify_rm_watch(2)](https://man7.org/linux/man-pages/man2/inotify_rm_watch.2.html)

## pselect6

`syscall(SYS_pselect6, nfds, readfds, writefds, exceptfds, timeout, sigarg)`

原始参数为 `int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct __kernel_timespec *timeout, void *sigarg`。

等待编号小于 nfds 的描述符。三个 fd_set 在返回时改写为已就绪集合。timeout 是高精度相对时长，第六个参数指向包含掩码指针和字节数的内核结构。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L630) · [Linux pselect6(2)](https://man7.org/linux/man-pages/man2/pselect6.2.html)

## ppoll

`syscall(SYS_ppoll, fds, nfds, timeout, NULL, sizeof(uint64_t))`

原始参数为 `struct pollfd *, unsigned int, struct __kernel_timespec *, const sigset_t *, size_t`。

等待或查询 fds 中 nfds 个描述符。每个 pollfd 的 events 是输入，revents 是输出。timeout 为相对时间或空指针，第五个参数给出内核信号掩码字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L635) · [Linux ppoll(2)](https://man7.org/linux/man-pages/man2/ppoll.2.html)

## signalfd4

`syscall(SYS_signalfd4, -1, &mask, sizeof(mask), SFD_CLOEXEC)`

原始参数为 `int ufd, sigset_t *user_mask, size_t sizemask, int flags`。

创建用来读取所选信号的描述符。第一个参数为已有编号时更新实例，mask 是内核布局的信号位集合。SFD_NONBLOCK 可设置非阻塞读取。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L330) · [Linux signalfd4(2)](https://man7.org/linux/man-pages/man2/signalfd4.2.html)

## perf_event_open

`syscall(SYS_perf_event_open, &attr, pid, cpu, group_fd, PERF_FLAG_FD_CLOEXEC)`

原始参数为 `struct perf_event_attr *attr_uptr, pid_t pid, int cpu, int group_fd, unsigned long flags`。

按 perf_event_attr 中的 type、config、size 等字段建立计数或采样对象。pid 和 cpu 选定观察对象，group_fd 为 −1 时独立打开；exec 时关闭由示例标志选择。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L223) · [Linux perf_event_open(2)](https://man7.org/linux/man-pages/man2/perf_event_open.2.html)

## fanotify_init

`syscall(SYS_fanotify_init, FAN_CLASS_NOTIF | FAN_REPORT_FID, O_RDONLY | O_CLOEXEC)`

原始参数为 `unsigned int flags, unsigned int event_f_flags`。

创建文件访问通知组。首个参数选择通知组模式及文件句柄载荷，第二个参数指定交付事件文件时采用的打开标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L344) · [Linux fanotify_init(2)](https://man7.org/linux/man-pages/man2/fanotify_init.2.html)

## fanotify_mark

`syscall(SYS_fanotify_mark, fan_fd, FAN_MARK_ADD, FAN_OPEN | FAN_CLOSE, dirfd, pathname)`

原始参数为 `int fanotify_fd, unsigned int flags, u64 mask, int fd, const char *pathname`。

为通知组增加路径标记。第二参数 `FAN_MARK_ADD` 增加或扩展标记，`FAN_MARK_REMOVE` 撤销选定掩码，`FAN_MARK_FLUSH` 清除同类型标记。第三参数是 64 位事件位图，`FAN_OPEN` 选择打开事件，`FAN_CLOSE` 选择写入与非写入关闭。最后两槽使用目录描述符和路径定位标记，挂载或文件系统范围由相应类型位选择。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L344) · [Linux fanotify_mark(2)](https://man7.org/linux/man-pages/man2/fanotify_mark.2.html)

## io_pgetevents

`syscall(SYS_io_pgetevents, ctx, min_nr, nr, events, timeout, sigarg)`

原始参数为 `aio_context_t ctx_id, long min_nr, long nr, struct io_event *events, struct __kernel_timespec *timeout, const struct __aio_sigset *sig`。

收取异步完成事件。第六参数可在等待期间提供临时信号掩码及其内核字节数，其余字段与 io_getevents 相同。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L907) · [Linux io_getevents(2)](https://man7.org/linux/man-pages/man2/io_getevents.2.html)

## io_uring_setup

`syscall(SYS_io_uring_setup, entries, &params)`

原始参数为 `u32 entries, struct io_uring_params *p`。

创建提交和完成环。entries 请求队列深度，params 中的 flags、尺寸及队列字段用于配置，内核回写实际容量、功能位和映射偏移。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L986) · [Linux io_uring_setup(2)](https://man7.org/linux/man-pages/man2/io_uring_setup.2.html)

## io_uring_enter

`syscall(SYS_io_uring_enter, ring_fd, to_submit, min_complete, IORING_ENTER_GETEVENTS, arg, argsz)`

原始参数为 `unsigned int fd, u32 to_submit, u32 min_complete, u32 flags, const void *argp, size_t argsz`。

通知内核消费提交环中的 to_submit 项，并按指定门槛等待完成。最后两槽传信号掩码或扩展参数及其字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L986) · [Linux io_uring_enter(2)](https://man7.org/linux/man-pages/man2/io_uring_enter.2.html)

## io_uring_register

`syscall(SYS_io_uring_register, ring_fd, IORING_REGISTER_FILES, files, nr)`

原始参数为 `unsigned int fd, unsigned int op, void *arg, unsigned int nr_args`。

由 opcode 选择环的资源登记或控制操作。本例登记 nr 个文件描述符，files 指向 int 数组。其它操作由 `opcode` 决定参数类型。以 `IORING_REGISTER_BUFFERS` 登记缓冲区时，第三槽指向 `struct iovec`，第四槽给出数组元素数。当前接入的环控制项、提交操作和限制见[共享提交与完成环](../modules/kernel-syscall.md#22-共享提交与完成环io_uring)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L986) · [Linux io_uring_register(2)](https://man7.org/linux/man-pages/man2/io_uring_register.2.html)

## epoll_pwait2

`syscall(SYS_epoll_pwait2, epfd, events, maxevents, timeout, NULL, sizeof(uint64_t))`

原始参数为 `int epfd, struct epoll_event *events, int maxevents, const struct __kernel_timespec *timeout, const sigset_t *sigmask, size_t sigsetsize`。

等待集合事件。timeout 指向纳秒精度的相对时间结构或为空，掩码、事件缓冲区和返回规则与 epoll_pwait 相同。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L363) · [Linux epoll_pwait2(2)](https://man7.org/linux/man-pages/man2/epoll_pwait2.2.html)
