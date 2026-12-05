# 时钟、高精度定时器与 vDSO 时间加速

时间管理子系统为操作系统调度、文件时间戳、网络超时与用户态高精度计时提供统一的时间基准。BoarOS 在 `kernel/time.c`、`vdso/time.c`、`kernel/sched/posix_timer.c`、`kernel/sched/cpu_clock.c` 与 `fs/event_fd.c` 中实现了完整的 Linux 多时钟域模型、用户态无陷入快速读时钟（vDSO）、高精度睡眠、POSIX 定时器与时钟频率校时（`adjtimex`）。

---

## 一、源码组织与多时钟域

| 源码路径 | 核心职责 |
| :--- | :--- |
| `kernel/time.c`、`kernel/syscall/time.c` | 全局时钟纪元（`time_epoch`）、`clock_gettime` / `clock_settime` / `adjtimex` 与高精度睡眠 |
| `vdso/time.c`、`include/kernel/vdso.h` | 映射到用户空间的只读时钟数据页（`__boaros_vvar`）与无锁序列读（Seqlock）快路径 |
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
| **`CLOCK_TAI`（11）** | 国际原子时（UTC 叠加闰秒偏移，可通过 `adjtimex` 动态调整 TAI 偏移） | 系统调用 |
| **`PROCESS_CPUTIME_ID` / `THREAD_CPUTIME_ID` 及动态编码时钟** | 统计指定进程组或线程实际消耗的 CPU 执行时间 | 系统调用 |

---

## 二、vDSO 用户态无锁时钟快路径

高频日志、数据库事务和性能采样每秒可能调用数十万次 `clock_gettime`。为了省去“陷入内核 → 保存现场 → 恢复返回”的开销，BoarOS 将一块内核只读共享页（`vVAR`）与内嵌代码页（`vDSO`）自动映射进每个用户进程的地址空间：

```mermaid
flowchart LR
    Call["用户态调用 clock_gettime(clk_id, ts)"]
    Check{"clk_id 是否属于<br/>0/1/4/5/6/7？"}
    Fallback["回退至系统调用<br/>（TAI / ALARM / CPU 时钟）"]
    SeqBegin["1. 原子读 __boaros_vvar.sequence<br/>（若为奇数说明内核正在更新，自旋等待）"]
    FastPath{"是否为 COARSE 或<br/>未校频直算模式？"}
    ReadCoarse["直接读取 coarse_monotonic_ns<br/>（无需访存硬件计时器）"]
    ReadFast["读取硬件计数器 counter()<br/>用 Q32 定点乘法换算纳秒"]
    ReadCalib["经 adjtimex 校频模式：<br/>按 kernel_clock_epoch 分段线性换算"]
    SeqEnd["2. 再次校验 sequence 未变化<br/>一致则直接返回用户态，零陷入完成！"]

    Call --> Check
    Check -- "否" --> Fallback
    Check -- "是" --> SeqBegin --> FastPath
    FastPath -- "COARSE" --> ReadCoarse --> SeqEnd
    FastPath -- "直算" --> ReadFast --> SeqEnd
    FastPath -- "已校频" --> ReadCalib --> SeqEnd
```

- **无锁序列同步（Seqlock）**：内核更新系统滴答或执行 `adjtimex` 校时时，先将 `__boaros_vvar.sequence` 递增为奇数，写完新纪元后再递增为偶数；用户态读者完全无需加锁，仅在读前后比对版本号即可保证读到一致快照。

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

- **时钟驯服与 vDSO 一致性**：`tests/userland/clock-discipline.c`、`tests/diff-abi/`（coarse clock 与时间边界用例）。
- **POSIX 定时器、`timerfd` 与信号超时**：`tests/workloads/event/`、`tests/userland/ipc-fds.py`。
- **CPU 记账与定时器迟到测量**：详见 [CPU 记账测量](../learning/cpu-accounting-cost.md)。

</details>
