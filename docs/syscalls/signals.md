# 信号投递与处理

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-signal.md)。该子系统的一项专题测试可用 `make test-signal-wait-abi-riscv` 运行。

## kill

`syscall(SYS_kill, pid, sig)`

原始参数为 `pid_t pid, int sig`。

向 pid 选定的进程或进程组发送信号。sig 为 0 时只做目标和权限检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L704) · [Linux kill(2)](https://man7.org/linux/man-pages/man2/kill.2.html)

## tkill

`syscall(SYS_tkill, tid, sig)`

原始参数为 `pid_t pid, int sig`。

向编号为 tid 的线程定向发送信号。权限检查和信号编号校验仍适用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L704) · [Linux tkill(2)](https://man7.org/linux/man-pages/man2/tkill.2.html)

## tgkill

`syscall(SYS_tgkill, tgid, tid, sig)`

原始参数为 `pid_t tgid, pid_t pid, int sig`。

向指定线程组内的 tid 定向发送信号，线程需同时匹配两个编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L704) · [Linux tgkill(2)](https://man7.org/linux/man-pages/man2/tgkill.2.html)

## sigaltstack

`syscall(SYS_sigaltstack, &new_stack, &old_stack)`

原始参数为 `const struct sigaltstack *uss, struct sigaltstack *uoss`。

设置或查询备用信号栈。stack_t 给出地址、大小和标志，任一指针可为空以省略相应动作。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L713) · [Linux sigaltstack(2)](https://man7.org/linux/man-pages/man2/sigaltstack.2.html)

## rt_sigsuspend

`syscall(SYS_rt_sigsuspend, mask, sizeof(uint64_t))`

原始参数为 `sigset_t *unewset, size_t sigsetsize`。

临时替换当前线程的信号掩码并休眠。mask 指向内核位集合，信号处理后恢复原掩码。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L747) · [Linux rt_sigsuspend(2)](https://man7.org/linux/man-pages/man2/rt_sigsuspend.2.html)

## rt_sigaction

`syscall(SYS_rt_sigaction, signum, &act, &oldact, sizeof(uint64_t))`

原始参数为 `int, const struct sigaction *, struct sigaction *, size_t`。

设置或查询指定信号的处理方式。act 和 oldact 可分别省略，第四槽是内核信号集的字节数。原始结构随架构布局。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L721) · [Linux rt_sigaction(2)](https://man7.org/linux/man-pages/man2/rt_sigaction.2.html)

## rt_sigprocmask

`syscall(SYS_rt_sigprocmask, SIG_BLOCK, &set, &oldset, sizeof(uint64_t))`

原始参数为 `int how, sigset_t *set, sigset_t *oset, size_t sigsetsize`。

将 set 加入当前线程的阻塞掩码。SIG_UNBLOCK 移除指定信号，SIG_SETMASK 替换整个集合。oldset 可接收旧掩码。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L728) · [Linux rt_sigprocmask(2)](https://man7.org/linux/man-pages/man2/rt_sigprocmask.2.html)

## rt_sigpending

`syscall(SYS_rt_sigpending, &set, sizeof(uint64_t))`

原始参数为 `sigset_t *set, size_t sigsetsize`。

读取等待交付的信号与当前阻塞掩码的交集，写入内核布局的信号集合。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L735) · [Linux rt_sigpending(2)](https://man7.org/linux/man-pages/man2/rt_sigpending.2.html)

## rt_sigtimedwait

`syscall(SYS_rt_sigtimedwait, &set, &info, &timeout, sizeof(uint64_t))`

原始参数为 `const sigset_t *uthese, siginfo_t *uinfo, const struct __kernel_timespec *uts, size_t sigsetsize`。

同步等待集合中的信号。info 可接收来源，timeout 为相对时长或空指针，返回已取出的信号编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L742) · [Linux rt_sigtimedwait(2)](https://man7.org/linux/man-pages/man2/rt_sigtimedwait.2.html)

## rt_sigqueueinfo

`syscall(SYS_rt_sigqueueinfo, pid, sig, &info)`

原始参数为 `pid_t pid, int sig, siginfo_t *uinfo`。

向目标进程投递信号并携带 siginfo，按发送者身份和可用信息类型检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L717) · [Linux rt_sigqueueinfo(2)](https://man7.org/linux/man-pages/man2/rt_sigqueueinfo.2.html)

## rt_sigreturn

`syscall(SYS_rt_sigreturn)`

该入口只接收调用编号。

从用户信号帧恢复寄存器、信号掩码和执行位置，通常由 C 库或内核提供的信号返回代码调用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L754) · [Linux rt_sigreturn(2)](https://man7.org/linux/man-pages/man2/rt_sigreturn.2.html)

## rt_tgsigqueueinfo

`syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, &info)`

原始参数为 `pid_t tgid, pid_t pid, int sig, siginfo_t *uinfo`。

向指定线程组中的指定线程投递带 siginfo 的信号，线程需匹配两个身份编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L717) · [Linux rt_tgsigqueueinfo(2)](https://man7.org/linux/man-pages/man2/rt_tgsigqueueinfo.2.html)
