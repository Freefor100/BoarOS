# 信号投递与处理

本页说明 BoarOS 在信号发送、阻塞掩码控制、信号动作注册、备用信号栈与用户态上下文恢复方面的 12 个系统调用（编号分布于 `129..139` 与 `240`）。

BoarOS 仅使用标准 Linux `64` 位信号位图（`sigset_t` 固定占用 `8` 字节，覆盖 `1..64` 号信号，其中 `1..31` 为传统不可排队标准信号，`32..64` 为按 `RLIMIT_SIGPENDING` 排队的实时信号），所有相关系统调用的 `sigsetsize` 参数在 64 位 ABI 下**必须严格等于 `8`**，否则返回 `-EINVAL`。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，详见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。信号投递与内核栈帧构造规则另见 [系统调用索引](../syscalls.md) 与 [信号模块说明](../modules/kernel-signal.md)。

---

## `kill`

- **编号与原型**：RV64 / LA64 / AArch64 `129`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)及 [kernel/sched/signal.c](../../kernel/sched/signal.c)）
  ```c
  int kill(pid_t pid, int sig);
  ```
- **参数与宏解析**：
  - `pid`：目标进程选择规约：
    - `pid > 0`：发送给当前活动 PID 命名空间内 PID 等于 `pid` 的进程（线程组）。
    - `pid == 0`：广播发送给与调用者同属一个进程组（PGID）的所有当前可见进程。
    - `pid == -1`：广播发送给当前活动 PID 命名空间内除调用进程与 `PID 1`（`init`）以外的全部存活进程。
    - `pid < -1`：发送给进程组号等于 `-pid` 的全部进程（若 `pid == INT32_MIN` 则越界失败）。
  - `sig`：信号编号 `0..64`。传 `0`（空信号）不入队任何信号，仅验证目标是否存在与调用者是否具备发送权限（相同真实/保存用户 ID 或具备 `CAP_KILL`；`SIGCONT` 允许同一会话内跨用户发送）。
- **BoarOS 支持范围与限制**：
  - 超出 `0..64` 返回 `-EINVAL`；目标不存在返回 `-ESRCH`；所有匹配目标均因权限不足被拒时返回 `-EPERM`。向同组广播时至少有一个权限允许的目标即成功返回 `0`。

## `tkill`

- **编号与原型**：RV64 / LA64 / AArch64 `130`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  long ret = syscall(SYS_tkill, tid, sig);
  ```
- **参数与宏解析**：
  - `tid`：目标线程 ID（必须 `tid > 0`）。
  - `sig`：`0..64`。
- **BoarOS 支持范围与限制**：
  - 这是早期的单线程定向信号接口（新代码推荐使用带进程组校验的 `tgkill`）。`tid <= 0` 或 `sig < 0 || sig > 64` 返回 `-EINVAL`；不存在返 `-ESRCH`；无权发送返 `-EPERM`。

## `tgkill`

- **编号与原型**：RV64 / LA64 / AArch64 `131`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  long ret = syscall(SYS_tgkill, tgid, tid, sig);
  ```
- **参数与宏解析**：
  - `tgid`：目标线程所在线程组 ID（即进程 PID，须 `> 0`）。
  - `tid`：目标线程自身的 TID（须 `> 0`）。
  - `sig`：`0..64`。
- **BoarOS 支持范围与限制**：
  - 内核强制校验 `tid` 必须隶属于 `tgid` 线程组（防止 TID 回收复用误发给别的进程）；任意 ID `<= 0` 或 `sig > 64` 返回 `-EINVAL`。`glibc`/`musl` 的 `pthread_kill`、`raise`、`abort` 底层均通过本接口投递信号。

## `sigaltstack`

- **编号与原型**：RV64 / LA64 / AArch64 `132`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)及 [kernel/signal_stack.c](../../kernel/signal_stack.c)）
  ```c
  int sigaltstack(const stack_t *ss, stack_t *old_ss);
  ```
- **参数与宏解析**：
  - `ss`（可空）：要安装的新备用信号栈描述（`{ void *ss_sp; int ss_flags; size_t ss_size; }`）。
  - `old_ss`（可空）：返回此前配置的备用栈与当前状态标记：
    - `SS_ONSTACK(1)`（输出只读）：表示调用者当前正处于备用信号栈中执行。
    - `SS_DISABLE(2)`：停用备用栈（安装时置此标志可忽略 `ss_sp` 与 `ss_size`）。
    - `SS_AUTODISARM(0x80000000)`：进入信号处理器时自动清零/解除当前备用栈（便于结合用户态协程切换 `swapcontext` 使用）。
- **BoarOS 支持范围与限制**：
  - 当正在备用栈上执行时尝试替换配置返回 `-EPERM`；含除 `SS_DISABLE`/`SS_AUTODISARM` 以外的模式位返回 `-EINVAL`；启用状态下 `ss_size` 小于架构最小约束（**RV64 `MINSIGSTKSZ = 2048` 字节，LA64 `MINSIGSTKSZ = 4096` 字节，AArch64 `MINSIGSTKSZ = 5120` 字节**）时返回 `-ENOMEM`。

## `rt_sigsuspend`

- **编号与原型**：RV64 / LA64 / AArch64 `133`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)及 [kernel/sched/signal.c](../../kernel/sched/signal.c)）
  ```c
  int rt_sigsuspend(const sigset_t *mask, size_t sigsetsize);
  ```
- **参数与宏解析**：
  - `mask`：休眠期间临时生效的新信号阻塞集（内核静默剔除不可阻塞的 `SIGKILL(9)` 与 `SIGSTOP(19)`）。
  - `sigsetsize`：必须等于 `8`。
- **BoarOS 支持范围与限制**：
  - 原子安装临时掩码并让当前线程进入可中断休眠，直至任一未阻塞信号投递或进程终止；若该信号触发用户态处理器，`sigreturn` 帧返回时自动恢复原信号掩码（若仅因未安装处理器的事件唤醒但未打断框架则由内核路径直接还原），正常信号中断始终返回 **`-EINTR`**。

## `rt_sigaction`

- **编号与原型**：RV64 / LA64 / AArch64 `134`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c) 及 [kernel/sched/signal.c](../../kernel/sched/signal.c)）
  ```c
  /* RV64 / LA64 原始 ABI 为 24 字节（无 sa_restorer）；AArch64 为 32 字节（含 sa_restorer） */
  long ret = syscall(SYS_rt_sigaction, signum, &kact, &koldact, 8UL);
  ```
- **参数与宏解析**：
  - `signum`：`1..64`（禁止修改 `SIGKILL(9)` 与 `SIGSTOP(19)`）。
  - 内核态结构布局：RV64 / LA64 为 `24` 字节 `{ uint64_t handler; uint64_t flags; uint64_t mask; }`；AArch64 为 `32` 字节 `{ uint64_t handler; uint64_t flags; uint64_t restorer; uint64_t mask; }`，其中 `handler` 可设为 `SIG_DFL(0)`、`SIG_IGN(1)` 或用户态处理函数地址。
  - **支持的 `sa_flags` 标志**：
    - `SA_NOCLDSTOP(0x1)`：子进程被停止/继续时不向父进程发送 `SIGCHLD`。
    - `SA_NOCLDWAIT(0x2)`：子进程退出后直接收割不留僵尸进程（等待调用返回 `-ECHILD`）。
    - `SA_SIGINFO(0x4)`：表明处理器期望三参数 `(sig, siginfo_t *, ucontext_t *)` 签名。
    - `SA_EXPOSE_TAGBITS(0x800)` 允许保留故障地址中的架构标签位。三种架构均接受该标志，AArch64 上带标签的指针会影响信号处理函数看到的故障地址。
    - `SA_RESTORER(0x04000000)`（AArch64）：指示用户传入自定义 `sa_restorer` 返回跳板（否则由内核使用 vDSO 跳板）。
    - `SA_ONSTACK(0x08000000)`：若已启用则切换至 `sigaltstack` 执行处理器。
    - `SA_RESTART(0x10000000)`：对可重启系统调用返回 `-ERESTARTSYS` 时自动重启。
    - `SA_NODEFER(0x40000000)`：执行处理器期间不自动把当前信号加入阻塞掩码。
    - `SA_RESETHAND(0x80000000)`：触发一次后将处理器复位为 `SIG_DFL`（并忽略当前次 `SA_NODEFER` 外掩码保留规则）。
- **BoarOS 支持范围与限制**：
  - 在 RV64 与 LA64 原生 ABI 下，**内核固定采用内部 vDSO（虚拟动态共享对象，Virtual Dynamic Shared Object）内的 `sigreturn` 跳板作为返回地址，不接收 `sa_restorer` 字段**；AArch64 接受 32 字节布局中的 `sa_restorer` 并按需回退 vDSO 跳板。投递信号时无论是否显式携带 `SA_SIGINFO` 均完整填充三参数用户信号帧（[arch/riscv/signal.c](../../arch/riscv/signal.c)、[arch/loongarch/signal.c](../../arch/loongarch/signal.c)、[arch/aarch64/signal.c](../../arch/aarch64/signal.c)）。
  - 只想查询时可调用 `syscall(SYS_rt_sigaction, SIGKILL, NULL, &koldact, 8UL)`。内核返回默认处理方式。把第三个参数换成有效的新处理方式指针，就会收到 `EINVAL`，因为应用不能改变 `SIGKILL` 的处理方式。`SIGSTOP` 也遵守这一规则。
  - 应用探测新标志时，可以在安装处理函数时同时设置 `SA_UNSUPPORTED`（0x400）和待探测的标志，再查询刚安装的处理方式。内核在保存时清除 `SA_UNSUPPORTED` 和不认识的位，读回的掩码中只保留该架构支持的标志。
  - 内核先检查信号集长度是否为 8 字节，再读取新处理方式，随后校验信号编号。新处理方式的地址不可读时返回 `EFAULT`。如果只是最后写回旧处理方式时发生地址故障，新设置已经生效。

## `rt_sigprocmask`

- **编号与原型**：RV64 / LA64 / AArch64 `135`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  int rt_sigprocmask(int how, const sigset_t *set, sigset_t *oldset, size_t sigsetsize);
  ```
- **参数与宏解析**：
  - `how`（仅当 `set != NULL` 时校验）：
    - `SIG_BLOCK(0)`：将 `*set` 并入当前阻塞集（`blocked |= *set`）。
    - `SIG_UNBLOCK(1)`：从当前阻塞集移除 `*set`（`blocked &= ~*set`）。
    - `SIG_SETMASK(2)`：将阻塞集直接替换为 `*set`（`blocked = *set`）。
  - `set`（可空）：新操作位图，传入 `NULL` 时仅将当前阻塞集拷贝至 `oldset` 而不改动掩码。
  - `oldset`（可空）：接收修改前的阻塞信号位图。
  - `sigsetsize`：必须等于 `8`。
- **BoarOS 支持范围与限制**：
  - 自动剥离 `SIGKILL`/`SIGSTOP`；解除阻塞后立即检查本线程与线程组共享待决信号，并按需重新路由或唤醒等待执行的 POSIX 定时器通知。无效 `how` 或 `sigsetsize != 8` 返回 `-EINVAL`。

## `rt_sigpending`

- **编号与原型**：RV64 / LA64 / AArch64 `136`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  int rt_sigpending(sigset_t *set, size_t sigsetsize);
  ```
- **参数与宏解析**：
  - `set`：输出当前挂起且被阻塞的信号集合：`((thread_pending | group_pending) & blocked)`。
  - `sigsetsize`：必须等于 `8`。
- **BoarOS 支持范围与限制**：
  - 完整合并当前线程与共享线程组的挂起信号集；指针无效返 `-EFAULT`。

## `rt_sigtimedwait`

- **编号与原型**：RV64 / LA64 / AArch64 `137`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  int rt_sigtimedwait(const sigset_t *uthese, siginfo_t *uinfo,
                      const struct __kernel_timespec *uts, size_t sigsetsize);
  ```
- **参数与宏解析**：
  - `uthese`：欲同步接收并消费的信号集合（`SIGKILL`/`SIGSTOP` 自动忽略）。
  - `uinfo`（可空）：若非空，输出命中信号的完整 `128` 字节 `siginfo_t`。
  - `uts`（可空）：等待相对单调时间上限：传 `NULL` 表示无限阻塞等待（即 POSIX `sigwaitinfo` 语义）；传 `{0, 0}` 表示非阻塞立即轮询。
  - `sigsetsize`：必须等于 `8`。
- **BoarOS 支持范围与限制**：
  - 成功取走一个挂起信号并返回其正整数信号编号；若超时未到信号则返回 `-EAGAIN`；等待期间若被未阻塞信号或 `ptrace` 唤醒中断则返回 `-EINTR`；`uts->tv_sec < 0` 或 `tv_nsec >= 10^9` 返回 `-EINVAL`。

## `rt_sigqueueinfo`

- **编号与原型**：RV64 / LA64 / AArch64 `138`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  long ret = syscall(SYS_rt_sigqueueinfo, pid, sig, &uinfo);
  ```
- **参数与宏解析**：
  - `pid`：目标进程 PID（`<= 0` 返回 `-ESRCH`）。
  - `sig`：`0..64`（`sig == 0` 只查存在与权限）。
  - `uinfo`：用户提交的 `128` 字节 `siginfo_t`，包含载荷 `si_value` 与 `si_code`。
- **BoarOS 支持范围与限制**：
  - **严格仿效 Linux 安全校验**：导入前 48 字节并检查已知 `si_code` 尾零规范（否则 `-E2BIG`）；当发往非本线程时，若 `si_code >= 0`（伪造内核/POSIX.1b 特殊码）或等于 `SI_TKILL(-6)`，一律拒绝并返回 **`-EPERM`**（用户态通常应设 `SI_QUEUE(-1)`）。实时信号（`32..64`）受 `RLIMIT_SIGPENDING` 队列上限控制，满额时对非零用户码返 `-EAGAIN`。

## `rt_sigreturn`

- **编号与原型**：RV64 / LA64 / AArch64 `139`（实现于 [arch/riscv/signal.c](../../arch/riscv/signal.c)、[arch/loongarch/signal.c](../../arch/loongarch/signal.c) 及 [arch/aarch64/signal.c](../../arch/aarch64/signal.c)）
  ```c
  /* 无显式参数；从当前用户态栈指针 sp 恢复被信号打断的帧 */
  int rt_sigreturn(void);
  ```
- **核心语义**：
  - 仅应由信号返回跳板在信号处理器退出后执行，负责恢复全部通用寄存器、浮点及向量/矩阵扩展上下文（RV64 `Vector` 扩展记录；LA64 FPU/`LSX`/`LASX` 扩展记录；AArch64 FP/SIMD、`SVE`/`SME`、`FPMR` 与 `GCS` 控制栈令牌）、被保存的信号阻塞掩码与备用栈状态，并清除被中断调用的重启标记。
- **BoarOS 支持范围与限制**：
  - 遵循 Linux 容错行为：信号帧内附带非法 `sigaltstack` 配置时予以忽略而不报错，但若用户栈上的帧结构不可读取、魔数/长度损坏或指针越界，内核立即以 `SIGSEGV`（`11`）终止整个线程组。

## `rt_tgsigqueueinfo`

- **编号与原型**：RV64 / LA64 / AArch64 `240`（实现于 [kernel/syscall/signal.c](../../kernel/syscall/signal.c)）
  ```c
  long ret = syscall(SYS_rt_tgsigqueueinfo, tgid, tid, sig, &uinfo);
  ```
- **参数与宏解析**：
  - `tgid` / `tid`：联合标识目标进程与特定线程（两者必须均 `> 0`，否则 `-EINVAL`）。
  - `sig`、`uinfo`：同 `rt_sigqueueinfo`，向指定线程投递带附加载荷的信号（`libc` 的 `pthread_sigqueue` 依赖本调用）。
- **BoarOS 支持范围与限制**：
  - 检验 `(tgid, tid)` 匹配、发送权限、`si_code` 合法性（禁止伪造内核码跨线程投递）及实时信号队列上限，完全对齐 Linux ABI。
