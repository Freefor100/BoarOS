# 事件通知、跟踪与异步输入输出

本页说明 BoarOS 在 I/O 多路复用、文件/事件/信号通知、性能跟踪、原生异步 I/O（AIO）与 `io_uring` 共享环方面的 **23 个**系统调用。

另见 [系统调用索引](../syscalls.md) 与 [系统调用与快路径设计](../modules/kernel-syscall.md)。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

---

## `io_setup`

- **编号与原型**：RV64 / LA64 / AArch64 `0`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  /* Linux 原生 AIO 无标准 libc 封装，用户态经 syscall(2) 或 libaio 调用 */
  aio_context_t ctx = 0;
  long ret = syscall(SYS_io_setup, 64U, &ctx);
  ```
- **支持范围与限制**：创建共享异步 I/O 上下文与环形队列。要求 `*ctx_idp` 初始必须为 `0` 且 `1 <= nr_events <= 0x400000`（否则 `-EINVAL`），同时受全局 AIO 未回收槽位上限（默认 `65536`）约束（超出返 `-EAGAIN`）。

## `io_destroy`

- **编号与原型**：RV64 / LA64 / AArch64 `1`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  long io_destroy(aio_context_t ctx_id);
  ```
- **支持范围与限制**：停止上下文并排干全部正在进行的后台工作线程后释放映射与结构（无效 `ctx_id` 返 `-EINVAL`）。

## `io_submit`

- **编号与原型**：RV64 / LA64 / AArch64 `2`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  long submitted = syscall(SYS_io_submit, ctx, nr, iocbpp);
  ```
- **参数与支持范围**：批量提交 `iocbpp` 数组中的 `nr` 个请求（上限夹紧至 `ctx->nr`）：
  - **支持 `aio_lio_opcode`**：`IOCB_CMD_PREAD(0)`、`PWRITE(1)`、`PREADV(7)`、`PWRITEV(8)`（限常规文件与块设备，向量 `<= 1024`；对齐且 `<= 64 KiB` 的 `O_DIRECT` 走后台异步，其余同步内联完成）、`FSYNC(2)`/`FDSYNC(3)`（常规/块/目录）与 `POLL(5)`（`aio_buf` 为轮询掩码，自动补 `POLLERR|POLLHUP`，支持 `signalfd`）。
  - **完成通知**：`IOCB_FLAG_RESFD(1)` 在请求完成时通知指定的 `eventfd`。
  - **请求优先级边界**：读写请求设置 `IOCB_FLAG_IOPRIO(2)` 时校验 `aio_reqprio`，非法类别或 `NONE` 类别的非零级别返回 `-EINVAL`，实时（Real-Time，RT）类别需 `CAP_SYS_ADMIN` 或 `CAP_SYS_NICE`。未设置标志，以及 `FSYNC`、`FDSYNC` 和 `POLL` 请求，不读取该字段。对齐且不超过 64 KiB 的 ext4 `O_DIRECT` 读进入后台处理时，请求记录显式优先级；未指定或指定 `NONE` 时，记录提交线程当时的有效 I/O 优先级。该值随实际发往 VirtIO 的块读出现在 `block_rq_issue` 和 `block_rq_complete`。缓冲读写、直接写及直接读的内联回退不传播这份请求优先级。
  - **VirtIO 块读的排队顺序**：同一 VirtIO 队列中，带优先级的单数据段块读遇到容量竞争时，进入该设备队列的优先等待队列；随后登记到同一个等待队列的单段读一起排序。实时读优先于尽力而为（Best Effort，BE）读，空闲（Idle）读排在最后；同级按入队顺序派发，无标签读按 BE4 比较。该等待队列的队首最多被同组其他块读越过 8 次。已有请求在旧路径等候时，带标签的读会给它保留最后一个可用槽和至少三个描述符。无需等待的读，以及没有优先等待队列可加入的普通读，沿用原路径。排序不跨设备队列，不改变多段读、写、刷新或已派发命令的顺序。
  - **不支持**：`IOCB_CMD_NOOP(4)` 与未知操作码返回 **`-EINVAL`**（此前已成功入队项不回滚并返回已完成提交条数）。

## `io_cancel`

- **编号与原型**：RV64 / LA64 / AArch64 `3`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  long io_cancel(aio_context_t ctx_id, struct iocb *iocb, struct io_event *result);
  ```
- **支持范围与限制**：仅支持取消已登记在取消索引表中的 **`IOCB_CMD_POLL(5)`** 请求；按当前实现，校验 `iocb->aio_key == 0` 后**忽略第 3 参 `result` 指针**，成功发起异步取消返回 **`-EINPROGRESS`**，未找到可取消项返回 **`-EINVAL`**。

## `io_getevents`

- **编号与原型**：RV64 / LA64 / AArch64 `4`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  long io_getevents(aio_context_t ctx_id, long min_nr, long nr,
                    struct io_event *events, struct __kernel_timespec *timeout);
  ```
- **支持范围与限制**：收集 `[min_nr, nr]` 条 `io_event` 完成记录（`min_nr < 0 || nr < min_nr` 返 `-EINVAL`）；`timeout` 为相对单调时间（传空无限等待，非正时长非阻塞返回）。无事件时被信号中断返 `-EINTR`。

## `eventfd2`

- **编号与原型**：RV64 / LA64 / AArch64 `19`（[fs/event_fd.c](../../fs/event_fd.c)）
  ```c
  int eventfd2(unsigned int initval, int flags);
  ```
- **参数与支持范围**：将 32 位初始值置入 64 位事件计数；`flags` 仅支持 `0`、`EFD_SEMAPHORE(1)`（每次 `read` 返回 `1` 并减 `1`）、`EFD_NONBLOCK(04000)` 与 `EFD_CLOEXEC(02000000)`（其它位 `-EINVAL`）。`read`/`write` 精确校验 `8` 字节（禁止写入 `UINT64_MAX`）。

## `epoll_create1`

- **编号与原型**：RV64 / LA64 / AArch64 `20`（[fs/files/epoll.c](../../fs/files/epoll.c)）
  ```c
  int epoll_create1(int flags);
  ```
- **支持范围与限制**：`flags` 仅支持 `0` 或 `EPOLL_CLOEXEC(0x80000)`，其它高位返 `-EINVAL`。

## `epoll_ctl`

- **编号与原型**：RV64 / LA64 / AArch64 `21`（[fs/files/epoll.c](../../fs/files/epoll.c)）
  ```c
  int epoll_ctl(int epfd, int op, int fd, struct epoll_event *event);
  ```
- **支持范围与限制**：支持 `EPOLL_CTL_ADD(1)`、`DEL(2)`、`MOD(3)`；监控对象覆盖一切可轮询内核 FD（常规文件/块设备返 `-EPERM`，`O_PATH` 返 `-EBADF`）。完整支持 **`EPOLLET(1U<<31)`**（边缘触发）与 **`EPOLLONESHOT(1U<<30)`**，隐含关注 `EPOLLERR`/`EPOLLHUP`。**最大嵌套 4 层**（自加 `-EINVAL`，成环或超深 `-ELOOP`）。`EPOLLWAKEUP` 尚无电源管理行为。
- **独占唤醒**：`EPOLLEXCLUSIVE` 仅可用于 `ADD` 非 epoll 目标，可与 `IN/OUT/ERR/HUP/ET/WAKEUP` 组合。修改独占登记须先 `DEL` 再 `ADD`，直接 `MOD` 返回 `-EINVAL`。
  同一监听套接字的一次连接通知会唤醒所有普通订阅者，并在同方向的独占订阅者中选出一个正在等待的实例。排在前面但无人等待的实例仍记录就绪；观察该实例的 `poll` 或外层 epoll 不占用这个名额。无方向提示时按读写兴趣分组，混合方向通知和共享信号队列可唤醒多个实例。

## `epoll_pwait`

- **编号与原型**：RV64 / LA64 / AArch64 `22`（[fs/files/epoll.c](../../fs/files/epoll.c)）
  ```c
  int epoll_pwait(int epfd, struct epoll_event *events, int maxevents,
                  int timeout, const sigset_t *sigmask, size_t sigsetsize);
  ```
- **结果数组**：三个架构的 `struct epoll_event` 均占 16 字节，`maxevents` 的有效范围为 `1..134217727`（`INT_MAX / 16`）。内核先校验可选的临时信号掩码，再查找 `epfd`（无效返回 `-EBADF`）。找到后依次检查数组容量（越界返回 `-EINVAL`）、整个数组的用户地址范围（越界返回 `-EFAULT`）和描述符类型（非 epoll 实例返回 `-EINVAL`）。只有交付事件时才写入结果。
- **等待与返回**：`timeout` 以毫秒为单位，负数无限等待，零立即轮询。若 `sigmask != NULL` 则 `sigsetsize` 必为 `8`。信号中断返回 `-EINTR`（无重启）。

## `inotify_init1`

- **编号与原型**：RV64 / LA64 / AArch64 `26`（[fs/inotify.c](../../fs/inotify.c)）
  ```c
  int inotify_init1(int flags);
  ```
- **创建实例**。传入 `0` 时，无事件可读的 `read()` 会等待。设置 `IN_NONBLOCK` 后，空队列上的读取返回 `EAGAIN`（当前无数据）。`IN_CLOEXEC` 使描述符在成功执行新程序时关闭。
- **资源限额**。管理员可在 `/proc/sys/fs/inotify/` 下调整三个限额。内核按创建实例时的有效用户身份计费。默认每个用户可以持有 128 个实例（`max_user_instances`），所有实例合计可以登记 65,536 个监视项（`max_user_watches`）。下调限额不会撤销已有的监视。达到上限后，新建实例返回 `EMFILE`，新增监视项返回 `ENOSPC`。
- **事件丢失**。实例在创建时读取 `max_queued_events`，默认允许积压 16,384 条事件。后续修改只影响新实例。队列满或无法继续分配存储时，内核丢弃新事件，保留一条监视编号为 `-1` 的 `IN_Q_OVERFLOW` 通知。依赖事件维护目录副本的程序读到这条通知后，需要重新扫描目录以找回遗漏的变更。

## `inotify_add_watch`

- **编号与原型**：RV64 / LA64 / AArch64 `27`（[fs/inotify.c](../../fs/inotify.c)）
  ```c
  int inotify_add_watch(int fd, const char *pathname, uint32_t mask);
  ```
- **监视范围**。支持标准 `IN_*` 文件事件（`ACCESS`、`MODIFY`、`ATTRIB`、`CLOSE_*`、`OPEN`、`MOVED_*`、`CREATE`、`DELETE`、`DELETE_SELF`、`MOVE_SELF`）及修饰标志 `ONLYDIR`、`DONT_FOLLOW`、`EXCL_UNLINK`、`MASK_CREATE`（互斥 `MASK_ADD`）、`ONESHOT`。更新同一实例已有监视项的掩码不消耗新名额。`ioctl(fd, FIONREAD, &bytes)` 可以查询待读字节数。

## `inotify_rm_watch`

- **编号与原型**：RV64 / LA64 / AArch64 `28`（[fs/inotify.c](../../fs/inotify.c)）
  ```c
  int inotify_rm_watch(int fd, int wd);
  ```
- **支持范围与限制**：移除指定 `wd`（未知返 `-EINVAL`）并向读取队列投递 `IN_IGNORED(0x8000)` 事件。

## `pselect6`

- **编号与原型**：RV64 / LA64 / AArch64 `72`（[fs/files/poll.c](../../fs/files/poll.c)）
  ```c
  int pselect6(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds,
               const struct __kernel_timespec *timeout, const void *sigmask_argpack);
  ```
- **支持范围与限制**：**`nfds` 限制在 `0..8192`**（与 `RLIMIT_NOFILE` 的内核上限一致，越界返 `-EINVAL`）。超过用户态 C 库固定 `fd_set` 大小的位图须由调用者按 `nfds` 分配；第 6 参按 `16` 字节 `{ sigmask_ptr, sigsetsize }` 解包，非空指针下 `sigsetsize` 须为 `8`。携带正数 `timeout` 时**每次返回均写回剩余时间**（除非开启 `STICKY_TIMEOUTS` 人格）；信号中断返 `-EINTR`。

## `ppoll`

- **编号与原型**：RV64 / LA64 / AArch64 `73`（[fs/files/poll.c](../../fs/files/poll.c)）
  ```c
  int ppoll(struct pollfd *fds, unsigned int nfds, struct __kernel_timespec *tmo_p,
            const sigset_t *sigmask, size_t sigsetsize);
  ```
- **数组长度**：内核先检查超时和临时信号掩码，再将 `nfds` 与调用进程当前的 `RLIMIT_NOFILE` 软限（默认 `1024`，最高 `8192`）比较。超过软限时返回 `-EINVAL`，不读取 `fds`。负描述符也占一个数组位置，但不参与就绪判断。
- **等待与返回**：支持 8 字节临时信号掩码原子切换与 `-EINTR` 中断语义。原始系统调用向 `tmo_p` 写回剩余时间，受 `STICKY_TIMEOUTS` 控制。

## `signalfd4`

- **编号与原型**：RV64 / LA64 / AArch64 `74`（[kernel/syscall/signal.c](../../kernel/syscall/signal.c)与 [fs/signal_fd.c](../../fs/signal_fd.c)）
  ```c
  int signalfd4(int fd, const sigset_t *mask, size_t sigsetsize, int flags);
  ```
- **支持范围与限制**：要求 `sigsetsize == 8`，`flags` 支持 `0`、`SFD_NONBLOCK(04000)` 与 `SFD_CLOEXEC(02000000)`。`fd == -1` 新建；更新已有 `signalfd` 时原子替换掩码（自动剔除 `SIGKILL`/`SIGSTOP`，**但不改动既有的 `NONBLOCK`/`CLOEXEC` 属性**）。`read` 需至少 `128` 字节读取 `signalfd_siginfo`。

## `perf_event_open`

- **编号与原型**：RV64 / LA64 / AArch64 `241`（[kernel/bpf/trace.c](../../kernel/bpf/trace.c)）
  ```c
  /* 无标准 C 库包装，直接通过 syscall(2) 调用 */
  long pfd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, PERF_FLAG_FD_CLOEXEC);
  ```
- **支持与不支持范围**：
  - `group_fd` **须为 `-1`**（事件组传其它有效 FD 返 `-EOPNOTSUPP`）；`flags` 仅允许 `0` 或 `PERF_FLAG_FD_CLOEXEC(8)`（其余 `-EOPNOTSUPP`）。
  - `attr->type` 支持 **`PERF_TYPE_SOFTWARE(1)`**（仅 `SW_CPU_CLOCK(0)`、`SW_TASK_CLOCK(1)`、`SW_DUMMY(9)`、`SW_BPF_OUTPUT(10)`）与 **`PERF_TYPE_TRACEPOINT(2)`**（仅 `1:sys_enter`、`2:sys_exit`、`3:sched_wakeup`、`4:sched_switch`、`5:block_rq_issue`、`6:block_rq_complete`）。**AArch64 另接入 `PERF_TYPE_HARDWARE(0)`（周期/退休指令）、`PERF_TYPE_RAW(4)` 与 `PERF_TYPE_BREAKPOINT(5)`（按线程用户态硬件断点与观察点计数/采样）**（见[eBPF 与硬件性能计数](../modules/kernel-bpf.md#45-aarch64-硬件性能计数)）；RV64 / LA64 的硬件事件及三架构的 `HW_CACHE` 返回 `-ENOENT`。
  - 无 `CAP_PERFMON`/`CAP_SYS_ADMIN` 仅允许 `cpu == -1` 且置 `exclude_kernel` 的非输出软件计数。支持 `read`、`mmap`（`1+2^k` 页环）、`poll` 与 `ioctl`（`ENABLE/DISABLE/RESET/ID/SET_BPF`）。

## `fanotify_init`

- **编号与原型**：RV64 / LA64 / AArch64 `262`（[fs/fanotify.c](../../fs/fanotify.c)）
  ```c
  int fanotify_init(unsigned int flags, unsigned int event_f_flags);
  ```
- **支持范围与限制**：支持通知类别 `NOTIF(0)`、`CONTENT(4)`、`PRE_CONTENT(8)`，控制位 `CLOEXEC`/`NONBLOCK`/`UNLIMITED_QUEUE`/`UNLIMITED_MARKS` 及报告标识 `REPORT_PIDFD`/`TID`/`FID`/`DIR_FID`/`NAME`/`TARGET_FID`（其余未知/扩展标志 `0x40`/`0x2000`/`0x4000` 返 `-EOPNOTSUPP`）；无 `CAP_SYS_ADMIN` 仅可非特权使用 FID 通知。每个通知组在创建时记下队列上限。添加标记时还要检查创建者在各级用户命名空间的[通知额度](../modules/kernel-files.md#六文件系统事件监控inotify-与-fanotify)。

## `fanotify_mark`

- **编号与原型**：RV64 / LA64 / AArch64 `263`（[fs/fanotify.c](../../fs/fanotify.c)）
  ```c
  int fanotify_mark(int fanotify_fd, unsigned int flags, uint64_t mask,
                    int dirfd, const char *pathname);
  ```
- **支持范围与限制**：支持标记操作 `ADD/REMOVE/FLUSH`、位置选择 `DONT_FOLLOW/ONLYDIR/MOUNT/FILESYSTEM/EVICTABLE` 与忽略掩码 `IGNORED_MASK/IGNORED_SURV_MODIFY/IGNORE`（挂载/文件系统标记需 `CAP_SYS_ADMIN`）；监视事件覆盖读写打开关闭、`ATTRIB`/`DELETE_SELF`/`MOVE_SELF`、目录事件与 `FAN_RENAME`、权限裁决 `*_PERM`（向 FD 写入 8 字节 `{ fd, FAN_ALLOW/FAN_DENY }`）及文件系统错误 `FAN_FS_ERROR`。支持 `FIONREAD` 查询可读字节（24 字节/条）。

## `io_pgetevents`

- **编号与原型**：RV64 / LA64 / AArch64 `292`（[kernel/syscall/aio.c](../../kernel/syscall/aio.c)）
  ```c
  long io_pgetevents(aio_context_t ctx_id, long min_nr, long nr,
                     struct io_event *events, struct __kernel_timespec *timeout,
                     const struct __aio_sigset *sig);
  ```
- **支持范围与限制**：与 `io_getevents` 相同，增加等待期间原子切换信号掩码（`sig->sigmask != NULL` 时 `sigsetsize` 必为 `8`）；若 0 事件时被信号打断则登记可重启状态并返回 **`-ERESTARTSYS`**。

## `io_uring_setup`

- **编号与原型**：RV64 / LA64 / AArch64 `425`（快路径，[kernel/syscall/io_uring.c](../../kernel/syscall/io_uring.c)）
  ```c
  /* 无标准 libc 包装，直接通过 syscall(2) 或 liburing 发起 */
  long ring_fd = syscall(SYS_io_uring_setup, 64U, &params);
  ```
- **支持范围与限制**：SQ 上限 `32768`、CQ 上限 `65536`；支持 **`IORING_SETUP_CQSIZE`、`CLAMP`、`R_DISABLED`、`SUBMIT_ALL`、`SQE128`、`CQE32`、`SINGLE_ISSUER`、`DEFER_TASKRUN`、`NO_MMAP`、`NO_SQARRAY`**（输出特性 `SINGLE_MMAP | NODROP | SUBMIT_STABLE | RW_CUR_POS | EXT_ARG | CQE_SKIP`）。**不支持 `SQPOLL`、`IOPOLL`、`COOP_TASKRUN`、`ATTACH_WQ`、`REGISTERED_FD_ONLY`（返 `-EINVAL`）**；返回 FD 自动带 `FD_CLOEXEC`。

## `io_uring_enter`

- **编号与原型**：RV64 / LA64 / AArch64 `426`（快路径，[kernel/syscall/io_uring.c](../../kernel/syscall/io_uring.c)）
  ```c
  long ret = syscall(SYS_io_uring_enter, ring_fd, to_submit, min_complete, IORING_ENTER_GETEVENTS, NULL, 0UL);
  ```
- **支持范围与限制**：`flags` 支持 **`IORING_ENTER_GETEVENTS(1)`、`EXT_ARG(8)`、`ABS_TIMER(32)`**（`SQ_WAKEUP`/`REGISTERED_RING` 等返 `-EINVAL`）。内核已接入 **51 种操作码**（读写/向量/固定缓冲读写、`FSYNC`/`SYNC_FILE_RANGE`、`POLL_*`、`TIMEOUT*`/`LINK_TIMEOUT`、`ASYNC_CANCEL`、`OPENAT*`/`CLOSE`/`STATX`/`FALLOCATE`/`FTRUNCATE`、`RENAMEAT`/`UNLINKAT`/`MKDIRAT`/`SYMLINKAT`/`LINKAT`/`PIPE`、`SET/GET/F*XATTR`、`EPOLL_CTL`、`FADVISE`/`MADVISE`、`SPLICE`/`TEE`、`PROVIDE/REMOVE_BUFFERS`、全部基础套接字 I/O 与连接管理、`FIXED_FD_INSTALL`、`RECV_ZC` 零拷贝接收及 NVMe `URING_CMD`）；其余操作码返 `-EINVAL`。

**一次提交，多次完成。** 应用用同一个 `user_data` 识别同一请求的各个完成条目。条目带 `IORING_CQE_F_MORE` 时请求仍有效，应用无需重新提交。最后一条不带此标志。完成环没有可用槽位时，内核保留本次结果作为最后一条，等待应用释放槽位后交付。

| 操作 | 提交条件和完成结果 |
|---|---|
| `IORING_OP_TIMEOUT` | 在 `timeout_flags` 设置 `IORING_TIMEOUT_MULTISHOT` 并指定相对时间间隔。`off` 表示总到期次数，零表示不限次数。每次到期返回 `-ETIME`，即定时器已到期。与绝对时间标志 `IORING_TIMEOUT_ABS` 同时设置会返回 `-EINVAL`，表示参数无效。 |
| `IORING_OP_ACCEPT` | 在 `ioprio` 设置 `IORING_ACCEPT_MULTISHOT`。每次成功接纳连接后，内核返回提交线程文件描述符表中的新描述符。`accept_flags` 决定新描述符是否在执行新程序时关闭，以及新套接字是否采用非阻塞模式。多次接纳目前不支持直接把结果安装到固定文件槽。 |
| `IORING_OP_RECV` | 先用 `IORING_OP_PROVIDE_BUFFERS` 提供缓冲区，在 `ioprio` 设置 `IORING_RECV_MULTISHOT`，在 `flags` 设置 `IOSQE_BUFFER_SELECT`，并用 `buf_group` 指定组号。每次收到正数字节时，完成条目的 `res` 是接收结果，`flags` 带 `IORING_CQE_F_BUFFER`，高 16 位是本次使用的缓冲区编号。缓冲区耗尽时请求以 `-ENOBUFS` 结束，此次未读取的数据仍在套接字中。接收返回零时请求结束，内核归还未使用的缓冲区。此模式不能与 `MSG_WAITALL` 合用。 |

多次接纳同时指定 `IORING_ACCEPT_POLL_FIRST` 和 `IORING_ACCEPT_DONTWAIT`，或多次接收同时指定 `IORING_RECVSEND_POLL_FIRST` 和 `MSG_DONTWAIT` 时，`POLL_FIRST` 要求跳过首次操作，`DONTWAIT` 禁止等待重试。即使套接字已就绪，请求也会立即以 `-EAGAIN` 结束，连接、数据和缓冲区都保持可用。

应用可以用 `IORING_OP_ASYNC_CANCEL` 按 `user_data` 取消等待中的请求，也可以用 `IORING_OP_TIMEOUT_REMOVE` 撤销定时器。取消操作与原请求分别报告结果。仍在等待的原请求以 `-ECANCELED` 表示已取消。如果取消时内核已接纳连接或读到数据，应用仍要处理这次操作的结果。应用应等原请求的最后一条完成记录到达，再释放其仍可能访问的地址和缓冲区。

应用提交 `IORING_OP_SENDMSG` 或 `IORING_OP_RECVMSG` 时，`sqe.addr` 指向一份 `struct msghdr`。内核从 `msg_iovlen` 读取缓冲区个数，提交项的 `len` 可以为零。对 Unix 域数据报，`IOSQE_ASYNC` 把发送交给工作线程，`IOSQE_IO_DRAIN` 要求此前请求先完成。目标路径按提交进程的根目录和当前目录解析。辅助消息 `SCM_RIGHTS` 传递打开文件引用，`SCM_CREDENTIALS` 传递经权限检查的进程身份。传递环文件本身会返回 `-EINVAL`（参数无效）。

当发送额度用尽或接收队列已满时，设置了 `MSG_DONTWAIT` 或文件状态标志 `O_NONBLOCK` 的发送返回 `-EAGAIN`（暂时没有空间）。阻塞发送等待空位，`SO_SNDTIMEO` 限制等待时间。用 `IORING_OP_ASYNC_CANCEL` 成功取消仍在等待的请求时，取消项返回 0，原发送项返回 `-ECANCELED`（操作已取消）。如果工作线程已开始处理该项，取消操作可能返回 `-EALREADY`（操作正在进行）。

## `io_uring_register`

- **编号与原型**：RV64 / LA64 / AArch64 `427`（快路径，[kernel/syscall/io_uring.c](../../kernel/syscall/io_uring.c)）
  ```c
  long ret = syscall(SYS_io_uring_register, ring_fd, IORING_REGISTER_PROBE, probe_buf, 65U);
  ```
- **支持范围与限制**：支持 `REGISTER_BUFFERS`/`UNREGISTER_BUFFERS`、`REGISTER_FILES`/`FILES2`/`FILES_UPDATE`/`FILES_UPDATE2`/`UNREGISTER_FILES`/`FILE_ALLOC_RANGE`、`REGISTER_EVENTFD`/`EVENTFD_ASYNC`/`UNREGISTER_EVENTFD`、`REGISTER_PROBE`、`REGISTER_PERSONALITY`/`UNREGISTER_PERSONALITY`、`REGISTER_RESTRICTIONS`、`ENABLE_RINGS` 与网卡零拷贝 `REGISTER_ZCRX`/`REGISTER_ZCRX_CTRL`；其余未列 opcode 返 `-EINVAL`。

## `epoll_pwait2`

- **编号与原型**：RV64 / LA64 / AArch64 `441`（[fs/files/epoll.c](../../fs/files/epoll.c)）
  ```c
  int epoll_pwait2(int epfd, struct epoll_event *events, int maxevents,
                   const struct __kernel_timespec *timeout,
                   const sigset_t *sigmask, size_t sigsetsize);
  ```
- **支持范围与限制**：语义与 `epoll_pwait` 一致，并将超时参数由毫秒提升为纳秒精度 `timespec`（验证 `tv_sec >= 0 && 0 <= tv_nsec < 10^9`）；信号中断返 `-EINTR`。
