# 进程、线程与调度

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-scheduler.md)。该子系统的一项专题测试可用 `make test-waitid-abi-riscv` 运行。

## ioprio_set

`syscall(SYS_ioprio_set, IOPRIO_WHO_PROCESS, who, ioprio)`

原始参数为 `int which, int who, int ioprio`。

设置目标的输入输出优先级。which 选择进程、进程组或用户，who 为目标或 0，ioprio 编码类别和级别。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L250) · [Linux ioprio_set(2)](https://man7.org/linux/man-pages/man2/ioprio_set.2.html)

## ioprio_get

`syscall(SYS_ioprio_get, IOPRIO_WHO_PROCESS, who)`

原始参数为 `int which, int who`。

查询目标的输入输出优先级，返回编码后的类别和级别。which 及 who 的选择与设置接口相同。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L250) · [Linux ioprio_get(2)](https://man7.org/linux/man-pages/man2/ioprio_get.2.html)

## vhangup

`syscall(SYS_vhangup)`

该入口只接收调用编号。

使当前控制终端进入挂断状态，使旧终端引用观察到挂断。调用者需具备 CAP_SYS_TTY_CONFIG。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L515) · [Linux vhangup(2)](https://man7.org/linux/man-pages/man2/vhangup.2.html)

## acct

`syscall(SYS_acct, path)`

原始参数为 `const char *name`。

启用进程退出记账并写入 path 所指的文件，传空指针关闭记账。调用者需具备 CAP_SYS_PACCT。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L414) · [Linux acct(2)](https://man7.org/linux/man-pages/man2/acct.2.html)

## personality

`syscall(SYS_personality, 0xffffffffUL)`

原始参数为 `unsigned int personality`。

查询当前进程执行人格。传入实际 personality 值时更新执行域与支持的兼容标志，返回旧值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L606) · [Linux personality(2)](https://man7.org/linux/man-pages/man2/personality.2.html)

## exit

`syscall(SYS_exit, status)`

原始参数为 `int error_code`。

结束当前线程。status 的低八位用于进程终止状态，正常执行时调用无返回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L640) · [Linux exit(2)](https://man7.org/linux/man-pages/man2/exit.2.html)

## exit_group

`syscall(SYS_exit_group, status)`

原始参数为 `int error_code`。

结束整个线程组。status 的低八位作为可等待的退出值，正常执行时调用无返回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L640) · [Linux exit_group(2)](https://man7.org/linux/man-pages/man2/exit_group.2.html)

## waitid

`syscall(SYS_waitid, P_PID, child, &info, WEXITED, &usage)`

原始参数为 `int which, pid_t pid, struct siginfo *infop, int options, struct rusage *ru`。

按 idtype 和 id 选择子任务。WEXITED 请求退出事件，info 接收信号信息，原始调用第五槽可接收 struct rusage。WNOWAIT 保留事件供以后回收。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L835) · [Linux waitid(2)](https://man7.org/linux/man-pages/man2/waitid.2.html)

## set_tid_address

`syscall(SYS_set_tid_address, tidptr)`

原始参数为 `int *tidptr`。

登记线程退出时清零并通知的用户地址，返回当前线程编号。可传空指针撤销。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L667) · [Linux set_tid_address(2)](https://man7.org/linux/man-pages/man2/set_tid_address.2.html)

## ptrace

`syscall(SYS_ptrace, PTRACE_CONT, pid, 0UL, signal)`

原始参数为 `long request, long pid, unsigned long addr, unsigned long data`。

按 request 对目标任务执行跟踪操作。PTRACE_CONT 恢复已停止目标，第四槽传要投递的信号或 0，第三槽占位。寄存器和地址访问的参数随命令变化。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L609) · [Linux ptrace(2)](https://man7.org/linux/man-pages/man2/ptrace.2.html)

## sched_setparam

`syscall(SYS_sched_setparam, pid, &param)`

原始参数为 `pid_t pid, struct sched_param *param`。

设置 pid 所指线程的调度参数，param 通过 sched_priority 指定实时优先级。pid 为 0 指当前线程。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_setparam(2)](https://man7.org/linux/man-pages/man2/sched_setparam.2.html)

## sched_setscheduler

`syscall(SYS_sched_setscheduler, pid, SCHED_RR, &param)`

原始参数为 `pid_t pid, int policy, struct sched_param *param`。

为目标线程应用轮转实时调度策略及优先级，权限和优先级范围按策略检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_setscheduler(2)](https://man7.org/linux/man-pages/man2/sched_setscheduler.2.html)

## sched_getscheduler

`syscall(SYS_sched_getscheduler, pid)`

原始参数为 `pid_t pid`。

返回目标线程当前的调度策略编号。pid 为 0 指当前线程。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_getscheduler(2)](https://man7.org/linux/man-pages/man2/sched_getscheduler.2.html)

## sched_getparam

`syscall(SYS_sched_getparam, pid, &param)`

原始参数为 `pid_t pid, struct sched_param *param`。

查询目标线程的调度参数，将优先级写入 struct sched_param。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_getparam(2)](https://man7.org/linux/man-pages/man2/sched_getparam.2.html)

## sched_setaffinity

`syscall(SYS_sched_setaffinity, pid, len, mask)`

原始参数为 `pid_t pid, unsigned int len, unsigned long *user_mask_ptr`。

将目标线程可运行的处理器限制为位图 mask，len 为位图字节数。有效结果还受在线处理器和现有调度约束限制。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_setaffinity(2)](https://man7.org/linux/man-pages/man2/sched_setaffinity.2.html)

## sched_getaffinity

`syscall(SYS_sched_getaffinity, pid, len, mask)`

原始参数为 `pid_t pid, unsigned int len, unsigned long *user_mask_ptr`。

把目标线程有效的处理器亲和性写入 mask。len 为缓冲区字节数，原始调用返回所用字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_getaffinity(2)](https://man7.org/linux/man-pages/man2/sched_getaffinity.2.html)

## sched_yield

`syscall(SYS_sched_yield)`

该入口只接收调用编号。

让当前线程让出本轮调度机会。是否切换取决于当前策略和就绪任务。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L838) · [Linux sched_yield(2)](https://man7.org/linux/man-pages/man2/sched_yield.2.html)

## sched_get_priority_max

`syscall(SYS_sched_get_priority_max, SCHED_RR)`

原始参数为 `int policy`。

返回指定调度策略允许的最高静态优先级。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_get_priority_max(2)](https://man7.org/linux/man-pages/man2/sched_get_priority_max.2.html)

## sched_get_priority_min

`syscall(SYS_sched_get_priority_min, SCHED_RR)`

原始参数为 `int policy`。

返回指定调度策略允许的最低静态优先级。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_get_priority_min(2)](https://man7.org/linux/man-pages/man2/sched_get_priority_min.2.html)

## sched_rr_get_interval

`syscall(SYS_sched_rr_get_interval, pid, &interval)`

原始参数为 `pid_t pid, struct __kernel_timespec *interval`。

查询目标线程的轮转时间片，interval 以秒及纳秒接收结果。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_rr_get_interval(2)](https://man7.org/linux/man-pages/man2/sched_rr_get_interval.2.html)

## restart_syscall

`syscall(SYS_restart_syscall)`

该入口只接收调用编号。

按当前线程保存的重启记录继续被中断的系统调用，由内核信号返回路径进入。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L757) · [Linux restart_syscall(2)](https://man7.org/linux/man-pages/man2/restart_syscall.2.html)

## setpriority

`syscall(SYS_setpriority, PRIO_PROCESS, who, nice_value)`

原始参数为 `int which, int who, int niceval`。

设置指定目标的普通调度优先级。which 可选择进程、组或用户，who 为 0 选择相应的当前对象。nice 值在 −20 至 19 之间。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux setpriority(2)](https://man7.org/linux/man-pages/man2/setpriority.2.html)

## getpriority

`syscall(SYS_getpriority, PRIO_PROCESS, who)`

原始参数为 `int which, int who`。

查询目标的普通调度优先级。原始调用返回 20 − nice，C 库再解码为 nice 值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux getpriority(2)](https://man7.org/linux/man-pages/man2/getpriority.2.html)

## reboot

`syscall(SYS_reboot, magic1, magic2, command, arg)`

原始参数为 `int magic1, int magic2, unsigned int cmd, void *arg`。

按经校验的魔数和命令执行关机或重启。调用者需具备 CAP_SYS_BOOT。带字符串的命令从 arg 读取参数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L513) · [Linux reboot(2)](https://man7.org/linux/man-pages/man2/reboot.2.html)

## times

`syscall(SYS_times, &tms)`

原始参数为 `struct tms *tbuf`。

读取本进程及已回收子进程的用户态和内核态处理器时间，写入 struct tms，单位为时钟滴答。系统调用另返回经过时间。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L866) · [Linux times(2)](https://man7.org/linux/man-pages/man2/times.2.html)

## setpgid

`syscall(SYS_setpgid, pid, pgid)`

原始参数为 `pid_t pid, pid_t pgid`。

设置进程所属的进程组。pid 为 0 选择自己，pgid 为 0 使用目标进程的编号。会话关系限制可选组。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L684) · [Linux setpgid(2)](https://man7.org/linux/man-pages/man2/setpgid.2.html)

## getpgid

`syscall(SYS_getpgid, pid)`

原始参数为 `pid_t pid`。

返回目标进程的进程组编号，pid 为 0 查询自己。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L688) · [Linux getpgid(2)](https://man7.org/linux/man-pages/man2/getpgid.2.html)

## getsid

`syscall(SYS_getsid, pid)`

原始参数为 `pid_t pid`。

返回目标进程的会话编号，pid 为 0 查询自己。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L692) · [Linux getsid(2)](https://man7.org/linux/man-pages/man2/getsid.2.html)

## setsid

`syscall(SYS_setsid)`

该入口只接收调用编号。

创建新会话和同编号的新进程组，返回会话编号。已经是进程组组长时返回 EPERM。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L696) · [Linux setsid(2)](https://man7.org/linux/man-pages/man2/setsid.2.html)

## getrlimit

`syscall(SYS_getrlimit, RLIMIT_NOFILE, &limit)`

原始参数为 `unsigned int resource, struct rlimit *rlim`。

查询当前进程的描述符个数限额，在 struct rlimit 回填软、硬两个值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L616) · [Linux getrlimit(2)](https://man7.org/linux/man-pages/man2/getrlimit.2.html)

## setrlimit

`syscall(SYS_setrlimit, RLIMIT_NOFILE, &limit)`

原始参数为 `unsigned int resource, struct rlimit *rlim`。

设置当前进程的描述符个数限额。抬高硬限额需要相应能力，软限额不能大于硬限额。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L616) · [Linux setrlimit(2)](https://man7.org/linux/man-pages/man2/setrlimit.2.html)

## getrusage

`syscall(SYS_getrusage, RUSAGE_SELF, &usage)`

原始参数为 `int who, struct rusage *ru`。

查询指定归属的资源用量。RUSAGE_SELF 为当前进程，RUSAGE_CHILDREN 为已回收子进程，RUSAGE_THREAD 为当前线程。usage 接收 CPU 时间、缺页等字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L432) · [Linux getrusage(2)](https://man7.org/linux/man-pages/man2/getrusage.2.html)

## prctl

`syscall(SYS_prctl, PR_SET_TIMERSLACK, slack_ns, 0UL, 0UL, 0UL)`

原始参数为 `int option, unsigned long arg2, unsigned long arg3, unsigned long arg4, unsigned long arg5`。

按 option 控制调用进程或线程属性。本例将定时器容差设为 slack_ns 纳秒，0 恢复默认。其它槽由命令决定，未使用槽传 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L984) · [Linux prctl(2)](https://man7.org/linux/man-pages/man2/prctl.2.html)

## getcpu

`syscall(SYS_getcpu, &cpu, &node, NULL)`

原始参数为 `unsigned *cpu, unsigned *node, void *cache`。

查询当前逻辑处理器及节点编号，前两个输出可按需省略，第三槽是历史缓存参数，传空指针。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux getcpu(2)](https://man7.org/linux/man-pages/man2/getcpu.2.html)

## getpid

`syscall(SYS_getpid)`

该入口只接收调用编号。

返回调用线程所属线程组的进程编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L958) · [Linux getpid(2)](https://man7.org/linux/man-pages/man2/getpid.2.html)

## getppid

`syscall(SYS_getppid)`

该入口只接收调用编号。

返回调用进程的父进程编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L964) · [Linux getppid(2)](https://man7.org/linux/man-pages/man2/getppid.2.html)

## gettid

`syscall(SYS_gettid)`

该入口只接收调用编号。

返回调用线程独有的线程编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L970) · [Linux gettid(2)](https://man7.org/linux/man-pages/man2/gettid.2.html)

## clone

```c
/* RISC-V */
syscall(SYS_clone, flags, stack, parent_tid, tls, child_tid);
/* LoongArch */
syscall(SYS_clone, flags, stack, parent_tid, child_tid, tls);
```

`flags` 是无符号长整数的低 32 位，低八位可指定子任务退出时的信号，`CLONE_VM`、`CLONE_FILES` 等位分别选择共享地址空间和文件表。`stack` 是子任务的用户栈指针。`CLONE_PARENT_SETTID` 使用 `int *parent_tid` 向父进程写入新线程编号。`CLONE_CHILD_SETTID` 和 `CLONE_CHILD_CLEARTID` 分别使用 `int *child_tid` 写入或在退出时清零子线程编号。`CLONE_SETTLS` 使用 `unsigned long tls` 初始化线程局部存储基址。父任务成功时得到子任务编号，子任务得到 0。标志组合或退出信号无效时返回 `EINVAL`。两架构的第四、第五个参数顺序如上，C 库的回调式 `clone(fn, stack, flags, arg, ...)` 还负责安排子任务调用 `fn(arg)`。

[参数组合检查](../../kernel/syscall/process.c#L357) · [RISC-V 陷入入口](../../arch/riscv/trap.c#L249) · [LoongArch 陷入入口](../../arch/loongarch/trap.c#L94) · [Linux clone(2)](https://man7.org/linux/man-pages/man2/clone.2.html)

## execve

`syscall(SYS_execve, path, argv, envp)`

原始参数为 `const char *filename, const char *const  *argv, const char *const  *envp`。

用 path 所指程序替换当前进程映像。argv 与 envp 为以空指针结束的字符串指针数组。成功后从新程序入口继续执行。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L808) · [Linux execve(2)](https://man7.org/linux/man-pages/man2/execve.2.html)

## wait4

`syscall(SYS_wait4, pid, &status, 0, &usage)`

原始参数为 `pid_t pid, int *stat_addr, int options, struct rusage *ru`。

等待选定的子进程状态，返回子进程编号。status 接收编码状态，usage 可接收资源用量，WNOHANG 允许立即返回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L832) · [Linux wait4(2)](https://man7.org/linux/man-pages/man2/wait4.2.html)

## prlimit64

`syscall(SYS_prlimit64, pid, RLIMIT_NOFILE, NULL, &old_limit)`

原始参数为 `pid_t pid, unsigned int resource, const struct rlimit64 *new_rlim, struct rlimit64 *old_rlim`。

读取或改变目标进程的限额。pid 为 0 选择自己。第三个参数非空时提供新软硬限额，第四个参数非空时接收旧值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L620) · [Linux prlimit64(2)](https://man7.org/linux/man-pages/man2/prlimit64.2.html)

## kcmp

`syscall(SYS_kcmp, pid1, pid2, KCMP_FILE, fd1, fd2)`

原始参数为 `pid_t pid1, pid_t pid2, int type, unsigned long idx1, unsigned long idx2`。

比较两个进程是否引用同一内核资源。本例比较文件描述符的打开文件身份，相同返回 0。检查对两个目标的访问权限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L317) · [Linux kcmp(2)](https://man7.org/linux/man-pages/man2/kcmp.2.html)

## sched_setattr

`syscall(SYS_sched_setattr, pid, &attr, 0U)`

原始参数为 `pid_t pid, struct sched_attr *attr, unsigned int flags`。

按 struct sched_attr 设置目标线程的策略、普通优先级或实时优先级等属性。attr.size 给出结构长度，系统调用第三个参数传 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_setattr(2)](https://man7.org/linux/man-pages/man2/sched_setattr.2.html)

## sched_getattr

`syscall(SYS_sched_getattr, pid, &attr, sizeof(attr), 0U)`

原始参数为 `pid_t pid, struct sched_attr *attr, unsigned int size, unsigned int flags`。

读取目标线程的调度属性。第三个参数为输出缓冲区长度，第四个参数传 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L678) · [Linux sched_getattr(2)](https://man7.org/linux/man-pages/man2/sched_getattr.2.html)

## execveat

`syscall(SYS_execveat, fd, "", argv, envp, AT_EMPTY_PATH)`

原始参数为 `int dfd, const char *filename, const char *const  *argv, const char *const  *envp, int flags`。

按描述符执行新程序。AT_EMPTY_PATH 让空路径选中 fd 本身，其余加载规则与 execve 相同。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L808) · [Linux execveat(2)](https://man7.org/linux/man-pages/man2/execveat.2.html)

## pidfd_send_signal

`syscall(SYS_pidfd_send_signal, pidfd, sig, NULL, 0U)`

原始参数为 `int pidfd, int sig, siginfo_t *info, unsigned int flags`。

通过进程描述符投递信号。sig 为 0 时检查可投递性，第三槽可以提交信号信息，标志按目标类别解释。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L328) · [Linux pidfd_send_signal(2)](https://man7.org/linux/man-pages/man2/pidfd_send_signal.2.html)

## pidfd_open

`syscall(SYS_pidfd_open, pid, 0U)`

原始参数为 `pid_t pid, unsigned int flags`。

取得 pid 的稳定进程描述符，传 0 使用默认行为。目标退出或编号重用后，描述符仍绑定原对象。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L322) · [Linux pidfd_open(2)](https://man7.org/linux/man-pages/man2/pidfd_open.2.html)

## clone3

`syscall(SYS_clone3, &args, sizeof(args))`

原始参数为 `struct clone_args *uargs, size_t size`。

通过 struct clone_args 创建子任务。结构分别描述标志、栈及尺寸、线程局部存储、编号输出、退出信号等，第二槽给出结构字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L827) · [Linux clone3(2)](https://man7.org/linux/man-pages/man2/clone3.2.html)

## pidfd_getfd

`syscall(SYS_pidfd_getfd, pidfd, targetfd, 0U)`

原始参数为 `int pidfd, int fd, unsigned int flags`。

复制目标进程的 targetfd 到当前文件表。pidfd 固定目标身份，flags 用 0。跨进程访问依权限检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L322) · [Linux pidfd_getfd(2)](https://man7.org/linux/man-pages/man2/pidfd_getfd.2.html)
