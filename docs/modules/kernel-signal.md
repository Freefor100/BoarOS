# POSIX 信号机制

POSIX 信号是操作系统向进程或线程异步通知异常（如非法访存 `SIGSEGV`、算术异常 `SIGFPE`）、作业控制（停止/继续）以及外部事件的经典机制。BoarOS 在 `kernel/sched/signal.c`、`kernel/signal_pending.c`、`kernel/signal_stack.c` 与双架构陷入层中，完整实现了标准信号与实时信号队列、信号屏蔽掩码、专用信号栈、虚拟动态共享对象（vDSO）返回蹦床以及系统调用自动重启协议。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/sched/signal.c`、`kernel/syscall/signal.c` | 信号发送、处置动作表（`sigaction`）、屏蔽掩码、作业控制停止/继续与自动重启决策 |
| `kernel/signal_pending.c` | 经典信号位图合并、实时信号队列（`slots[64]`）与按 UID 计费的 `RLIMIT_SIGPENDING` |
| `kernel/signal_stack.c` | 线程专用信号栈（`sigaltstack`，`SS_ONSTACK` / `SS_DISABLE` / `SS_AUTODISARM`） |
| `arch/riscv/signal.c`、`arch/loongarch/signal.c` | 用户态信号帧（`siginfo_t` + `ucontext_t` + 浮点/向量扩展上下文）构造与 `rt_sigreturn` 恢复 |
| `vdso/sigreturn.S` | 内嵌于 vDSO 的统一用户态信号返回蹦床（`__vdso_rt_sigreturn`） |

---

## 二、信号排队、屏蔽掩码与投递优先级

### 2.1 标准信号与实时信号队列

内核为每个线程维护私有待处理集合（`signal_pending`），为整个线程组维护进程共享待处理集合（`group_pending`），统一支持 1～64 号信号：

- **标准信号（1～31）**。同一队列已存在相同编号的标准信号时，后续发送合并为一次待处理事件。以单线程进程调用 `kill(getpid(), SIGUSR1)` 为例，内核在调用者所在的进程号命名空间解析目标，检查权限、信号处置方式与队列所需的用户额度。若现有存储能保存发送者信息，内核在同一次加锁期间完成入队。即使线程屏蔽了该信号，它仍保留在进程共享队列，解除屏蔽或调用 `sigwaitinfo()` 时可以取走。涉及进程组停止、继续和强制退出的信号仍执行相应的进程控制操作。
- **实时信号（32～64）**。同一编号的实时信号按到达顺序排队，每条记录分别保留发送者和附带数据。内核按接收者的真实用户标识符（User Identifier，UID）累计待处理信号数，并检查接收线程组的 `RLIMIT_SIGPENDING` 软限额。达到限额后，再用 `sigqueue()` 排队发送实时信号会收到 `EAGAIN`。定时器在创建时预留投递额度。
- **队列记录的复用**。接收者取走信号后，内核立即归还其额度和用户账户引用，队列最多保留一份空闲记录。线程向自己发送信号，或单线程进程向自身发送信号时，内核已经知道接收者。若有空闲记录，内核在核对目标身份的同一次加锁中完成入队。若需要新记录，内核先释放锁再分配，重新取得锁后复查目标的退出状态、信号处置方式和队列额度。等待 `signalfd()` 的读取者仍会收到就绪通知。
- **同步异常优先投递**：当返回用户态同时存在多个未决信号时，`signal_first_set()` 优先挑选硬件/同步异常类信号（`SIGILL=4`、`SIGTRAP=5`、`SIGBUS=7`、`SIGFPE=8`、`SIGSEGV=11`、`SIGSYS=31`），防止异步定时器信号掩盖刚刚发生的指令故障。

### 2.2 屏蔽掩码与临时掩码切换

线程调用原始系统调用 `rt_sigtimedwait(set, info, timeout, sigsetsize)`，可以从 `set` 指定的信号中取出一个，并通过 `info` 取得发送者和附带数据。`timeout` 指定最长相对等待时间，传入空指针时可一直等待。`sigsetsize` 表示内核信号集合的字节数，在支持的三种架构上均为 8。

内核先检查线程自己的待处理信号，再检查线程组的共享队列。若已有匹配项，线程直接取走该信号。若没有匹配项且 `timeout` 指向的秒数和纳秒数均为零，内核立即返回 `EAGAIN`，表示当前没有可取的信号。只有调用者允许阻塞时，内核才在同一把锁的保护下登记等待集合，防止信号恰好在检查与登记之间到达而无人唤醒线程。等待结束后，若还有其他线程能接收未取走的共享信号，内核会重新选择接收者。

- 每个线程持有 64 位 `signal_blocked` 屏蔽掩码，但 `SIGKILL(9)` 与 `SIGSTOP(19)` 永远不可阻塞或捕获（由 `KERNEL_SIGNAL_UNBLOCKABLE_MASK` 强制放行）。
- 支持两类原子临时掩码机制：`sigsuspend` 使用 `MASK_RESTORE_ON_HANDLER`（调用信号处理函数后在返回现场自动恢复旧掩码）；`ppoll`、`pselect6`、`epoll_pwait` 与 `io_pgetevents` 使用 `MASK_RESTORE_AFTER_WAIT`（等待返回或进入信号帧时精确恢复原掩码，杜绝“先改掩码再阻塞”的竞态窗口）。

---

## 三、用户态信号帧、专用栈与 vDSO 返回蹦床

当线程从系统调用或异常返回用户态前检测到可递送的捕获型信号，架构层完成**“构帧 → 跳转用户处理函数 → 蹦床触发 `rt_sigreturn` → 完整恢复现场”**闭环：

```mermaid
sequenceDiagram
    participant User as 用户线程原执行流
    participant Trap as 架构陷入返回层（arch/*/signal.c）
    participant VDSO as vDSO 蹦床（__vdso_rt_sigreturn）

    User->>Trap: 系统调用/异常返回前检测到未决捕获信号
    Trap->>Trap: 1. 选择目标栈（普通用户栈或 sigaltstack 专用栈）
    Trap->>Trap: 2. 压入 128B siginfo_t + ucontext_t（含通用寄存器、旧掩码、FPU/向量上下文）
    Trap->>Trap: 3. 修改返回 PC 指向 handler，设置返回地址 ra 指向 vDSO 蹦床
    Trap-->>User: 4. 切换回用户态执行信号处理函数 handler(sig, info, uctx)
    User->>VDSO: 5. handler 执行 return，自动跳转至 __vdso_rt_sigreturn
    VDSO->>Trap: 6. 发起 rt_sigreturn(139) 系统调用
    Trap->>Trap: 7. 校验并恢复原通用寄存器、浮点/向量现场、信号掩码与原栈状态
    Trap-->>User: 8. 无缝回到被中断的原指令继续执行
```

处理函数启动前，内核将被中断的寄存器、信号掩码和备用栈设置写入用户栈。RISC-V 的陷入现场从返回地址寄存器到最后一个通用寄存器的排列与用户信号帧一致，因此内核把程序计数器单独放在首项，其余通用寄存器连续复制。LoongArch 根据实际启用的浮点或向量寄存器宽度组织扩展区。处理函数结束后，`rt_sigreturn()` 从用户帧读取恢复值，先检查扩展记录的格式和可读性，再恢复用户上下文。处理器的特权状态来自内核保存的现场。

- **专用信号栈（`sigaltstack`）**：允许进程为信号处理函数预先注册独立栈区（RISC-V 最小栈要求 `2,048` 字节，LoongArch 最小 `4,096` 字节），即使主线程栈溢出触发 `SIGSEGV`，依然能安全在备用栈上执行崩溃处理；支持 `SS_AUTODISARM` 在进入信号处理时自动解除备用栈激活状态。
- **浮点与向量扩展现场保全**：RISC-V 信号帧保存 F/D 浮点与 `RISCV_VECTOR_MAGIC` 向量状态；LoongArch 信号帧使用标准扩展块魔数分别保存 FPU（`0x46505501`）、LSX（`0x53580001`）与 LASX（`0x41535801`）上下文，确保信号处理函数内使用浮点/SIMD 指令不会破坏主程序计算结果。

---

## 四、系统调用自动重启（`ERESTART*`）与多核执行边界

- **系统调用自动重启**：当阻塞在慢速系统调用（如 `read`、`futex`、`nanosleep`）的线程被信号打断时，系统调用层向陷入边界登记内部重启类型（通用重启 `GENERIC`、无处理函数重启 `NOHAND`、`nanosleep` 重启或带超时 `futex` 重启）。在信号递送决策点，`kernel_signal_restart_decide()` 按以下规则处理：
  - 若触发了带 `SA_RESTART` 的处理函数或未执行用户处理函数（如作业控制停止后恢复），则按类型选择**回退原 `PC` 重试**（`RESTART_RETRY`）或将系统调用号改为 `restart_syscall(128)` 继续等待剩余超时（`RESTART_BLOCK`）；
  - 否则按常规返回 `-EINTR` 并推进 `PC += 4`。
- **多核执行分工（SMP）**：信号队列、屏蔽掩码与动作表受 `kernel_wait_domain` 保护。在 `USER_SMP` 模式下，**普通私有信号选择、用户态信号帧构造与 `rt_sigreturn` 恢复直接在当前执行核本地完成**，无需迁回 CPU0；涉及整个线程组同步的作业控制停止（`SIGSTOP`/`SIGTSTP`）与 `sigsuspend` 协调则沿受控 CPU0 服务域推进。

---

<details>
<summary>展开查看：定向验证入口</summary>

- **Linux 信号专题对照**：`make test-signal-wait-abi-riscv` 检查信号等待，`make test-sigreturn-boundary-riscv` 检查返回帧。
- **专用栈、自动重启与浮点/向量信号现场**：`tests/workloads/signal/`、`tests/userland/riscv-vector.py`。
- **多核并发信号与组停止**：`make test-user-smp-riscv`、`make test-user-smp-composition-riscv`。

</details>
