# 时钟、高精度定时器与 vDSO 时间加速

应用调用 `clock_gettime(CLOCK_MONOTONIC, &ts)` 测量一段操作的耗时时，通常只需要读取硬件计数器和内核维护的换算参数。为此，BoarOS 在进程地址空间中映射虚拟动态共享对象（Virtual Dynamic Shared Object，vDSO）。C 库可以直接调用其中的读时钟函数。设置时间、等待指定期限或查询线程执行时间时，内核还需要检查权限或访问调度状态，这些操作由系统调用处理。


---

## 一、源码组织与多时钟域

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/time.c`、`kernel/syscall/time.c` | 全局时钟纪元（`time_epoch`）、`clock_gettime` / `clock_settime` / `adjtimex` 与高精度睡眠 |
| `vdso/time.c`、`include/kernel/vdso.h` | 映射到用户空间的只读时钟数据页（`__boaros_vvar`）与无锁序列读（Seqlock）快路径 |
| `vdso/services.c` | 处理器编号、RISC-V 硬件能力与指令缓存同步、短随机数请求 |
| `kernel/sched/posix_timer.c` | POSIX 进程/线程定时器（`timer_create` ～ `timer_delete`）、墙钟/TAI/CPU 定时器平衡树 |
| `kernel/sched/cpu_clock.c` | 进程与线程级动态 CPU 时间时钟编码与高精度 CPU 睡眠 |
| `fs/event_fd.c` | 面向事件循环的定时器文件描述符（`timerfd_create` / `settime` / `gettime`） |
| `fs/rtc_device.c` | 实时时钟（Real-Time Clock，RTC）设备的日历读取、设时、闹钟与更新通知 |

LoongArch 的调度期限和周期滴答共用一个硬件定时器。内核取两者中较早的期限来编程定时器。当调度期限改变、实际最近的事件保持相同时，内核只更新调度记录。定时器中断到来时，内核清除本次到期事件并设置新的最近期限。

`/dev/rtc0` 的设时命令实际写入平台设备。`clock_settime()` 管理系统墙钟，两条路径各自维护时间。RTC 闹钟与秒更新共用一个最近期限。RISC-V 的 QEMU `virt` 使用 Goldfish 实时时钟比较中断，AArch64 的 QEMU `virt` 使用 PL031 比较中断。LoongArch 使用现有调度定时器在期限到来时重新读取 LS7A 实时时钟。到期时，共用设备层累加事件计数供 `read()` 读取，并唤醒 `poll()` 和 `epoll()` 的等待者。关闭设备文件时取消重复更新通知，保留已设置的一次性闹钟。

PL031 使用 32 位秒计数器，日期范围从 Unix 纪元到协调世界时（Coordinated Universal Time，UTC）2106 年 2 月 7 日 06:28:15。设时或设置闹钟的日期超出该范围时返回 `ERANGE`。驱动把未来的最近期限写入比较寄存器，已到期或在写入时跨过比较时刻的期限交给调度定时器。关机时驱动屏蔽设备中断、清除待处理中断并交还中断绑定。

`make test-rtc-aarch64` 用同一个客户机程序在固定版本的 Linux 与 BoarOS 上对照。单核和双核均检查启动墙钟、设备独立设时、日期越界、跨年闹钟、秒更新、已到期闹钟和撤销。闹钟挂起期间程序还验证块设备读写、同步和随机数读取，关机后检查中断计数及根文件系统一致性。

### 支持的时钟源一览

| 时钟标识（Clock ID） | 语义说明 | 读取路径 |
| :--- | :--- | :--- |
| **`CLOCK_REALTIME`（0）** | 挂钟时间（自 1970-01-01 起的 UTC 时间），可被 `clock_settime`/`adjtimex` 校准或跳变 | **vDSO 快路径** |
| **`CLOCK_MONOTONIC`（1）** | 单调递增时钟，永不向后跳变，受频率微调（`adjtimex`）校频 | **vDSO 快路径** |
| **`CLOCK_MONOTONIC_RAW`（4）** | 纯硬件原始恒频计数，不受任何校频影响 | **vDSO 快路径** |
| **`CLOCK_REALTIME_COARSE`（5） / `MONOTONIC_COARSE`（6）** | 粗粒度滴答缓存时钟，无需读硬件计数器，极低延迟 | **vDSO 快路径** |
| **`CLOCK_BOOTTIME`（7）** | 自系统启动以来的单调时间（当前与 `MONOTONIC` 一致） | **vDSO 快路径** |
| **`CLOCK_REALTIME_ALARM`（8） / `BOOTTIME_ALARM`（9）** | 依赖平台硬件实时时钟（RTC）的闹钟域，设置定时需 `CAP_WAKE_ALARM` | 系统调用 |
| **`CLOCK_TAI`（11）** | 国际原子时（International Atomic Time，TAI）。内核把相对实时时钟的秒数偏移计入时间基准 | **vDSO 快路径** |
| **`PROCESS_CPUTIME_ID` / `THREAD_CPUTIME_ID` 及动态编码时钟** | 统计指定进程组或线程实际消耗的 CPU 执行时间 | 系统调用 |

---

## 二、同一个时间查询为什么有两条调用路径

内核装入程序时，把共享代码页的起始地址写入进程辅助向量的 `AT_SYSINFO_EHDR` 项。代码页允许读取和执行，紧随其后的数据页 `[vvar]` 只允许用户读取。C 库按符号名和版本找到入口。RISC-V 和 LoongArch 使用 `__vdso_clock_gettime`，AArch64 使用 `__kernel_clock_gettime`。如果程序直接调用 `syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &ts)`，它会执行同一个时钟的内核查询路径。

```mermaid
flowchart TD
    Call["C 库选择用户态读时钟入口"] --> Kind{"查询哪一种时间？"}
    Kind -->|粗粒度实时时钟或单调时钟| Coarse["读取内核上次发布的完整纳秒值"]
    Kind -->|原始单调时钟| Raw["读取硬件计数器，按启动时确定的比例换算"]
    Kind -->|实时时钟、单调时钟、启动时间或国际原子时| Seq["读到偶数序列号后，读取换算参数与计数器"]
    Seq --> Stable{"序列号仍相同？"}
    Stable -->|否| Seq
    Stable -->|是| Apply["按采样时的时钟速率、校正量与偏移计算时间"]
    Coarse --> Out["写入秒和纳秒字段"]
    Raw --> Out
    Apply --> Out
    Kind -->|闹钟、进程或线程时钟及其他编号| Sys["调用内核，取得结果或错误码"]
```

**读者为什么要核对序列号？** 假设应用正在读国际原子时，另一个进程调用 `adjtimex(&tx)`，其中 `tx.modes = ADJ_TAI`、`tx.constant = 37`，表示国际原子时比实时时钟快 37 秒。内核在更新期间把序列号置为奇数，更新完成后发布新的偶数序列号。读取者若跨过这次更新，就重新采样，避免把两次校时的参数组合在一起。内核预先算好实时时钟与国际原子时各自的偏移，读取者只选取所需的一项。

**哪些读取可以省去重试？** 粗粒度时钟在每次时钟滴答时发布完整的 64 位时间值，调整实时时钟时也会更新相应值。读取者一次就能取得完整样本。原始单调时钟使用启动时确定的硬件计数频率。对于其他高精度时钟，只有校频或渐进校时生效时才读取完整的校时参数。

**直接进入内核时执行什么？** `clock_gettime`、`clock_getres` 和 `gettimeofday` 在系统调用过滤与跟踪入口之后直接分派到时间处理函数。内核通过通用用户内存复制路径写回结果。目标跨越两页而后一页无法写入时，调用返回 `EFAULT`，已经写入前一页的内容保留。

### 其他用户态入口

| 调用 | 如何取得结果 |
|---|---|
| `__vdso_getcpu(&cpu, &node, NULL)` | LoongArch 在每个核启动时把逻辑核编号写入定时器标识寄存器，用户态用 `rdtime.d` 读取。RISC-V 单核直接返回 0，多核通过系统调用取得当前核编号。 |
| `__vdso_riscv_hwprobe(pairs, count, 0, NULL, 0)` | RISC-V 在所有启动核上线后，按内核的硬件能力查询规则汇总编号 0 至 10 的结果。请求包含处理器集合、筛选标志，或快照尚未就绪时，转交内核查询。 |
| `__vdso_flush_icache(start, end, flags)` | RISC-V 单核对有效标志执行 `fence.i`，让后续取指看到更新后的代码。多核由内核记录地址空间的指令更新代次，并根据 `flags` 决定同步范围。 |
| `__vdso_getrandom` 或 AArch64 的 `__kernel_getrandom` | 每个线程使用单独的可回收状态区。短请求复用内核生成的随机字节，详见[随机数接口](../syscalls/security.md#getrandom)。 |

---

## 三、高精度睡眠、POSIX 定时器与时钟校时

### 3.1 `nanosleep` 与 `clock_nanosleep`

- `nanosleep(101)` 与 `clock_nanosleep(115)` 由 `syscall_handle_sleep_for()` 统一处理：相对时间的 `REALTIME` 睡眠按单调时钟计时以防挂钟跳变引发早醒或长睡；绝对时间则精确锚定对应时钟域，并挂入调度器的全局期限 AVL 树等待到期；
- 若睡眠期间被可捕获信号打断，内核精确计算并写回剩余时间 `rem`，并登记 `KERNEL_SYSCALL_RESTART_NANOSLEEP` 重启块，配合信号系统支持透明续睡；对进程/线程 CPU 时钟的睡眠则直接由 `kernel_posix_cpu_sleep()` 接入 CPU 记账引擎。

### 3.2 POSIX 定时器与 `timerfd`

- **进程间隔定时器（`setitimer(ITIMER_REAL)`）**：每个线程组持有一个实时间隔定时器，内核将全系统的活动定时器按单调期限和登记次序排列。少量定时器使用有界链表，达到 33 个时将同一批节点转为高度平衡树，降至 16 个时恢复链表。树中重设、撤销与到期摘除的代价随活动定时器数的对数增长。调度器原子读取最早期限，周期定时器在信号消费时按原周期计算下一次期限。 当新登记的定时器成为最早到期项时，调度器更新 0 号处理器的硬件定时器期限。使用单次定时器连续安排短间隔的进程由此可以在各自的期限收到信号。
- **POSIX 定时器（`timer_create` ～ `timer_delete`，107～111）**：每个线程组持有 64 桶定时器注册表 `kernel_posix_timer_registry`，分别按挂钟（`wall_root`）、国际原子时（`tai_root`）与 CPU 时间（`cpu_root`）组织平衡树；支持 `SIGEV_NONE`、`SIGEV_SIGNAL` 与 `SIGEV_THREAD_ID` 通知，创建时预留 `RLIMIT_SIGPENDING` 信号队列槽位，并准确统计溢出次数（`overrun`）。
- **恢复被忽略的周期通知**。线程组按信号编号索引当前停放的定时器。修改一个信号的处置方式后，仅检查对应信号的停放链，并重新判断目标线程或进程组的投递资格。初始进程修改信号掩码时，仍按最近停放优先的次序检查全部信号。停放的定时器自身提供索引存储。
- **`timerfd`（85～87）**：支持 `TFD_TIMER_ABSTIME`（绝对期限）与 `TFD_TIMER_CANCEL_ON_SET`（当挂钟被外部显式修改跳变时立即唤醒读者并返回 `-ECANCELED`），可无缝接入 `epoll`/`poll` 事件循环。

### 3.3 实时时钟校时与频率驯服（`adjtimex` / `clock_adjtime`）

`kernel_time_adjust()` 支持 `ADJ_OFFSET`、`ADJ_FREQUENCY`、`ADJ_MAXERROR`、`ADJ_ESTERROR`、`ADJ_TIMECONST`、`ADJ_STATUS`（`PLL`/`FLL`/`FREQHOLD`/`NANO`/`MICRO`）、`ADJ_TAI`、`ADJ_SETOFFSET`、`ADJ_TICK`（`9,000～11,000 µs`）以及渐进校时 `ADJ_OFFSET_SINGLESHOT`（500 µs/s 速率平滑调整）。

每当挂钟跳变、TAI 偏移变化或时钟频率系数更新时，内核在 `clock_control` 与 `vvar_lock` 保护下原子切换 `time_epoch` 与用户态 `vVAR` 页，并同步触发 `reindex_wall_timers()` 重新排定所有受影响的 POSIX 定时器与 `timerfd`，必要时向 CPU0 发送 `ARCH_IPI_DEADLINE` 核间中断提前重装硬件定时器。

---

<details>
<summary>展开查看：定向验证入口</summary>

- [时钟校准检查](../../tests/userland/clock-discipline.c)在改变时钟速率后核对用户态与内核读数。[共享入口检查](../../tests/workloads/resource/vdso_time.c)核对符号版本、处理器迁移、随机数状态隔离、跨页输出和信号返回。
- **POSIX 定时器、`timerfd` 与信号超时**：`tests/workloads/event/`、`tests/userland/ipc-fds.py`。
- **CPU 记账与定时器迟到测量**：详见 [CPU 记账测量](../learning/cpu-accounting-cost.md)。

</details>
