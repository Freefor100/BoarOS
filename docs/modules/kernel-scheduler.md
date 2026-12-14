# 进程模型、SMP 调度与同步原语

BoarOS 的调度与同步子系统在 **RISC-V 64、LoongArch 64 与 AArch64** 上共享同一套实现，负责管理任务生命周期、1～8 核对称多处理（Symmetric Multiprocessing，SMP）就绪队列、公平/实时/截止期限调度策略、底层等待与锁原语、快速用户空间互斥锁（Fast Userspace Mutex，Futex）、进程身份与权限凭据、内核密钥环以及控制组第二版（cgroup v2）。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `include/kernel/task_state.h`、`kernel/sched/private.h` | `struct kernel_task` 统一任务布局、调度器全局状态与队列成员定义 |
| `kernel/sched/core.c`、`lifetime.c` | 任务创建、上下文切换入口、带保护页的内核栈缓存与安全延迟回收 |
| `kernel/sched/policy.c`、`runqueue.c` | 调度策略状态机、40 档 `nice` 权重表、公平虚拟运行时间平衡树与实时优先级桶 |
| `kernel/sched/scheduling.c`、`kernel/syscall/sched.c` | 运行时间记账、跨核窃取与负载均衡、CPU0 服务交接、策略与亲和性系统调用 |
| `kernel/sched/process.c`、`exec.c` | `fork`/`clone`/`clone3`、线程组/父子树、`wait4`/`waitid`、退出与 `exec` 提交 |
| `kernel/sched/park.c`、`wait.c` | 代次原子等待令牌、本地/全局阻塞提交、期限平衡树与退役游标 |
| `kernel/raw_lock.c`、`kernel/sched/sync.c` | 静态分层原始自旋锁（`kernel_raw_lock`）与自适应自旋可睡眠读写锁（`kernel_rwlock`） |
| `kernel/sched/futex.c`、`futex_waitv.c`、`futex_pi.c` | 256 桶 Futex、多地址等待（`futex_waitv`）、健壮锁退出清理与优先级继承（PI） |
| `kernel/pid.c`、`kernel/sched/identity.c` | 统一 `kernel_pid` 身份对象、四类角色挂接与多级 PID 命名空间绑定 |
| `kernel/credentials.c`、`kernel/rlimit.c`、`kernel/syscall/keys.c` | 不可变用户凭据、能力集（Capabilities）、按 UID 计费的资源限额与内核密钥环 |
| `kernel/sched/cgroup.c`、`fs/cgroupfs.c`、`pidfd.c`、`process_acct.c`、`coredump.c` | 控制组第二版（`pids`/`cpu`/`memory`）、进程描述符（`pidfd`）、进程退出记账（`acct`）与核心转储 |
| `include/arch/task.h`、`arch/{riscv,loongarch,aarch64}/` | 构建期绑定的三架构上下文切换、异常帧初始化与中断屏蔽接口 |

---

## 二、任务模型、状态流转与内核栈缓存

### 2.1 任务控制块与状态机

内核中每个线程（以及单线程进程）由一个占据单张基页的 `struct kernel_task` 描述，架构寄存器上下文位于结构体偏移 0，紧接着存放当前处理器编号（供陷入汇编快速定位）。任务在其生命周期内沿 9 种状态（`enum kernel_thread_state`）严格流转：

```mermaid
stateDiagram-v2
    [*] --> NEW: 分配任务页与内核栈（尚未发布）
    NEW --> READY: 发布身份并入队
    READY --> RUNNING: 被本核或空闲核选中（取得 on_cpu 所有权）
    RUNNING --> READY: 时间片耗尽 / yield / 被更高优先级抢占
    RUNNING --> BLOCKED: 等待 I/O、锁、Futex 或定时器
    BLOCKED --> READY: 唤醒 / 超时 / 信号中断（旧栈归还后入队）
    RUNNING --> STOPPED: 收到作业控制停止信号或 ptrace 暂停
    STOPPED --> READY: 收到 SIGCONT 或 ptrace 恢复
    RUNNING --> EXITED: 线程主动退出或被致命信号终止
    EXITED --> ZOMBIE: 进程组长退出，等待父进程 wait 回收
    EXITED --> GROUP_DEAD: 非组长线程退出或被释放，交由回收线程清理
    ZOMBIE --> [*]: 父进程 wait4 / waitid 消费并归还最后引用
    GROUP_DEAD --> [*]: 确认旧栈与存储借用归零后释放
```

**旧执行栈的安全交接**。处理器切换内核栈后，`kernel_scheduler_switch_finish()` 在调度保护内结算旧任务的处理器时间，再清除旧栈的执行资格 `on_cpu`。切栈前记录任务是主动阻塞还是被抢占，因此切栈期间收到的唤醒仍按原切换原因记账。先到的唤醒由新栈完成点发布就绪资格。AArch64 启用任务级性能监测单元（Performance Monitoring Unit，PMU）时，在切栈前交接硬件计数器及旧任务的计数存储。

普通任务在本核交接时，旧任务与本核统计共用同一次处理器计数快照。等待线程恢复后仍持有本次等待的代次。若唤醒者已经摘除等待节点，恢复线程只等待尚未归还的借用，再结束这次等待。RISC-V 在陷入和返回时用同一条屏障保证更新序号先于时钟采样和计数写入。远端读取者据此识别正在更新的执行片段。

### 2.2 带防溢出保护页的每核内核栈缓存

每个用户任务的内核栈占 2 个连续物理页（`KERNEL_STACK_ORDER = 1`），映射在一个 3 页宽的虚拟槽位（`ARCH_KERNEL_STACK_SLOT_SIZE`）中——底部 1 页刻意保持未映射作为**硬件防溢出保护页（Guard Page）**，栈底还写入哨兵校验值 `KERNEL_STACK_CANARY`（`0x535441434b4f4b21`）。同时，虚拟槽位分配采用页缓存别名着色公式分散槽位地址，减轻相同组相联缓存行冲突。

高频创建与销毁线程时，反复建立/撤销内核栈页表并广播跨核转换后备缓冲器（Translation Lookaside Buffer，TLB）失效代价很高。为此，BoarOS 在 `kernel/sched/core.c` 中维护了每核 1 项的栈缓存 `kernel_stack_cache[BOAROS_MAX_CPUS]`：
- 用户任务彻底退出且旧执行权、等待节点借用全部归零后，回收路径将该栈的物理地址与曾经触及过的最小脏区起点存入栈顶元数据，通过原子交换发布到当前核的栈缓存中；
- 下次创建用户线程调用 `allocate_task_pages()` 时，原子取出缓存栈并仅清零可能被写过的区间，完全省去页表编辑与跨核 TLB 同步；
- 当物理内存紧张时，`kernel_stack_cache_reclaim()` 可由分配器压力钩子调用，安全撤除缓存映射、完成 TLB 确认后归还物理页。

---

## 三、每核独立就绪队列与调度策略

每个处理器核拥有独立的就绪队列 `struct kernel_sched_runqueue`（受本核 `Rank 42` 运行队列锁保护）。每个就绪任务仅持有一个内嵌节点 `ready_node`，按策略进入实时链表、公平平衡树或截止期限索引。`ready_cpu` 唯一标识节点所属的队列。

```mermaid
flowchart TD
    Pick["本核调度器选核决策（持本核 Rank 42 运行队列锁）"]
    CheckDL{"有仍具预算的截止期限任务？"}
    PickDL["领取绝对截止时间最早的任务"]
    CheckRT{"本核实时优先级桶（1..99）<br/>是否有就绪任务且未触发实时带宽节流？"}
    PickRT["O(1) 取出最高优先级桶队首<br/>（SCHED_FIFO 一直运行；SCHED_RR 按 100 ms 片轮转）"]
    CheckPI{"是否触发实时节流但存在<br/>优先级继承（PI）提升的持锁者？"}
    PickPI["豁免节流，优先运行被提升持锁者以尽快释放锁"]
    CheckAging{"普通就绪队列较短（< 10 个任务）且<br/>某 nice 档队首等待已满 2 ms？"}
    PickAging["优先领取该档等待最久的 SCHED_OTHER 用户线程<br/>（避免交互式线程饥饿）"]
    PickFair["从虚拟运行时间 AVL 树（fair_root）<br/>选取 min_vruntime 最小的任务"]
    Idle["队列为空：尝试跨核窃取，仍无候选则进入 IDLE"]

    Pick --> CheckDL
    CheckDL -- "是" --> PickDL
    CheckDL -- "否" --> CheckRT
    CheckRT -- "是" --> PickRT
    CheckRT -- "否（被节流）" --> CheckPI
    CheckPI -- "是" --> PickPI
    CheckPI -- "否" --> CheckAging
    CheckRT -- "无实时任务" --> CheckAging
    CheckAging -- "是" --> PickAging
    CheckAging -- "否" --> PickFair
    PickFair -. "树空" .-> Idle
```

### 3.1 普通任务的公平调度（`SCHED_OTHER` / `SCHED_BATCH` / `SCHED_IDLE`）

- **虚拟运行时间（Virtual Runtime，vruntime）**：内核将所有普通就绪任务按 `vruntime` 组织在每核的 AVL 平衡树 `fair_root` 中。系统沿用 Linux 40 档 `nice`（`-20` 至 `+19`）静态权重表（`nice -20` 权重为 `88761`，`nice 0` 为 `1024`，`nice +19` 为 `15`；后台空闲策略 `SCHED_IDLE` 固定权重为 `3`）。任务实际占用 CPU 的纳秒数按 `Δt × 1024 / weight` 折算为 `vruntime` 增量（保留除法余数避免精度漂移），从而使高权重任务获得成比例的更多 CPU 份额。
- **单调基准与阻塞后的进度**。每核维护单调递增的 `min_vruntime`。任务迁移或经由第 0 号处理器的服务队列往返时，按源队列与目标队列的基准平移进度。普通任务实际阻塞时，调度器先结算运行时间，并记录该任务离开队列计算前的基准。被唤醒时，任务保留阻塞前已有的虚拟运行时间领先量，上限为默认时间片 10 毫秒。其他任务在该期间推进队列基准，调度器使用新基准恢复这个领先量。
- **请求时间片与唤醒抢占**。普通线程默认请求量子为 `KERNEL_SCHED_FAIR_NS = 10 ms`，可通过 `sched_setattr()` 的 `runtime` 字段在 0.1 至 100 毫秒之间设置。虚拟运行时间领先超过 `KERNEL_SCHED_WAKE_NS = 1 ms` 的 `SCHED_OTHER` 任务可以请求唤醒抢占。短队列中，同一 `nice` 档的普通线程共用这一规则，包括网络等在内核中以 `SCHED_OTHER` 执行的工作线程。当前线程先获得一段连续执行时间，上限取 1 毫秒与请求时间片中的较小值。线程阻塞或主动让出处理器时立即交接。不同 `nice` 档及实时优先级沿各自的抢占规则，`SCHED_BATCH` 任务在唤醒时排队。
- **短队列的等待期限**。每核按 40 个 `nice` 档维护就绪 `SCHED_OTHER` 线程的先入先出链表 `ready_wait_first[40]`。本核就绪队列少于 10 项时，某档队首等待满 2 毫秒可优先领取执行权。运行线程主动进入阻塞时，若同档队首与虚拟运行时间最小的候选差距不超过 1 毫秒，且队首的实际等待时间已达到这段虚拟时间差，就按入队顺序交接。定时抢占仍使用上述等待期限和当前线程的最短执行片段。多核的临时内核服务执行上下文沿自身的调度资格处理。虚拟运行时间继续按实际运行量计费，链表入队、摘队及同档队首查询均为常数时间。
- **单个同档线程被唤醒**。多核调度器在本核队列锁内核对候选资格。如果只有一个同档普通线程等待，并且把上次记账以来的整段墙钟全部算给当前线程也达不到最短执行时间，本次只计算下一次调度期限。实际时间在下一次完整调度决定或切栈时结算。遇到主动让出、更高优先级任务或控制组限额时走完整选择流程。
- **长队列的阻塞交接**。本核有至少 10 个就绪任务时，运行线程进入阻塞，调度器可以把执行权交给同一 `nice` 档中等待满默认时间片的队首。队首与按虚拟运行时间选出的候选均须采用 `SCHED_OTHER`，虚拟运行时间的差距须在一个默认时间片内。反复短睡眠的线程重新就绪时排入同档链表末尾，久等线程由此能在已有的交接点获得执行机会。调度定时器仍按时间片和外部期限工作。
- **单核本地套接字交接**。本地域流式套接字向空接收队列发布小消息时，唯一的直接等待者可在唤醒时收到交接提示。消息正文和内核记录合计至多 256 字节。调度器在安全的返回点检查短队列中原有的就绪候选。两方都须是同一 `nice` 档的 `SCHED_OTHER` 用户线程，候选的虚拟运行时间也不能领先于当前线程。线程摘下就绪队列时清除提示。运行时间照常计费，原有等待期限和高优先级线程继续参与选择。

### 3.2 实时调度（`SCHED_FIFO` / `SCHED_RR`）与带宽限流

- **常数时间优先级桶**：支持 1～99 级实时优先级（数值越大越优先），就绪队列使用 `heads[100]` / `tails[100]` 维护各优先级双向链表，同级插入、删除与最高级选取均在 O(1) 内完成。
  - `SCHED_FIFO`（先入先出实时策略）不因时钟滴答主动让出同级处理器，仅在阻塞、退出、主动 `sched_yield` 或被更高优先级抢占时离开；
  - `SCHED_RR`（轮转实时策略）按实际在 CPU 上运行的纳秒数扣减时间片（默认 `100 ms`，可通过 `/proc/sys/kernel/sched_rr_timeslice_ms` 动态调整），被高优先级抢占或中途阻塞不重新赠送剩余时间片，耗尽后才重装并排到同级队尾。
- **实时带宽限流**：为防止失控的实时死循环饿死普通系统服务，全局实时带宽默认配置为 `period_ns = 1 s`、`runtime_ns = 950 ms`（可通过 `/proc/sys/kernel/sched_rt_period_us` 与 `sched_rt_runtime_us` 调整，写 `-1` 关闭节流）。各核独立记录本周期的实时消费量，耗尽后本核节流，只允许普通任务或空闲任务运行，直到下一周期自动补充。若本核存在经优先级继承临时提升的持锁者（`boosted > 0`），自动豁免节流以防死锁。

### 3.3 截止期限调度（`SCHED_DEADLINE`）

`sched_setattr()` 用 `runtime` 指定任务每次预约的处理器时间，用 `deadline` 和 `period` 分别指定相对截止时间和周期。`sched_getattr()` 返回这三个预约参数。在准入时，内核为任务选择一个符合亲和性的处理器核，并使用执行时间与相对截止时间之比核算该核的预约额度。申请超过可用额度时，系统调用返回 `EBUSY`。修改亲和性使现有归属核变得不可用时，内核先确认目标核有额度，再转移原有预约和剩余预算。

每核使用最早截止时间优先调度（Earliest Deadline First，EDF）选择仍具预算的任务。内核按实际执行时间扣减预算，任务用完预算后以同一个队列节点进入按补充时刻排序的索引。调度定时器取当前任务的预算耗尽时刻和队首的补充时刻，无需遍历普通任务。任务换策略或退出时归还预约额度。只有使用这一策略的任务需要分配预约状态。

当前采用每核预约，亲和性迁移受目标核额度约束。互斥锁的优先级继承复用已有的实时优先级提升，暂未传递截止期限和剩余预算。`SCHED_FLAG_RECLAIM` 和预算超限信号未接入。

### 3.4 多核亲和性感知窃取与负载均衡

负载平均值统计可运行任务与不可中断睡眠的任务。状态转换发生时，由执行该转换的处理器记录计数增量。约每 5 秒，CPU0 汇总各处理器的增量并更新平均值。采样工作量随在线核数变化，与任务表长度无关。

- **O(log N) 亲和性剪枝窃取**：多核编译时，普通任务 AVL 树的每个节点同时记录自身 `fair_affinity` 与整棵子树的按位或汇总 `fair_subtree_affinity`；实时可迁移索引树 `rt_remote` 则维护 32 位三通道资格位图（普通迁移掩码、内核线程掩码、PI 豁免节流掩码）。当空闲核或低优先级核跨核窃取任务时，若整棵子树与当前核无交集则直接剪枝跳过，无需线性扫描对方队列。
- **空闲核领取任务**。源队列和目标队列按处理器编号取锁。第一把锁若已经确认来源没有可领取任务，或目标应当先执行本核就绪任务，本次领取尝试就结束。实际迁移仍在两把锁都持有时交接执行权。
- **周期性公平负载均衡（`balance_ordinary`）**：在 `USER_SMP` 模式下，每个来源核每 `20 ms`（`FAIR_BALANCE_NS`）最多迁移一个已经归还旧栈的就绪普通任务。系统从允许跨核迁移的候选链表中每轮取出至多 8 个候选（`FAIR_BALANCE_BATCH = 8`），按处理器编号顺序锁定源/目标队列，仅当迁移能使两核加权负载差**至少缩小 25%** 时才执行迁移，避免任务在多核间无意义抖动。

---

## 四、等待原语、两级锁与 Futex 同步

### 4.1 基于原子代次令牌的等待机制（`park.c` / `wait.c`）

没有期限的普通任务在本核提交睡眠时，已持有本核运行队列锁。队列上有本地候选时，调度器在这次保护内直接选定后继。队列为空时，调度器按原有的跨核领取规则查找候选。确定阻塞线程将交出处理器且就绪队列已有普通后继时，旧线程的公平运行时间由旧栈交接集中计入。控制组带宽需要参与选择时，先结算再选任务。

在并发内核中，睡眠原语必须解决经典的“丢失唤醒”竞态（线程检查条件不满足后、尚未挂入睡眠状态前，唤醒方就已经发出通知）。BoarOS 采用 **`prepare → 复查条件 → park → finish`** 四步协议，并在多核构建中将 57 位全局唯一代次（`generation`）、2 位等待阶段、2 位唤醒原因、2 位可中断标志及 1 位期限标志写入 `struct kernel_wait_record::state` 的同一个原子字。各核从全局计数器领取最多 64 个连续代次，在本核关中断期间依次发放。带期限的等待提交后，唤醒方从该状态直接确定要先取得共同调度锁，随后在目标核运行队列锁下撤销期限并交接执行权。

```mermaid
flowchart LR
    Prep["1. kernel_wait_prepare()<br/>分配单调代次，置 PREPARED 并绑定等待队列"]
    Recheck["2. 业务层复查条件<br/>（若已满足直接跳至 finish）"]
    FastCheck{"3. kernel_wait_park()<br/>原子读 state 是否已变为 NOTIFIED？"}
    FastRet["无锁快路径直接返回<br/>（跳过调度锁与上下文切换）"]
    LocalCheck{"无超时且为普通本地等待？"}
    LocalPark["本核快速提交：<br/>仅持本核 Rank 42 运行队列锁<br/>CAS PREPARED→COMMITTED 并切走"]
    GlobalPark["全局路径（带超时/特殊资格）：<br/>持 Rank 40 调度锁插入期限 AVL 树并切走"]
    Finish["4. kernel_wait_finish()<br/>摘除节点、等待借用归零并置 FINISHED"]

    Prep --> Recheck --> FastCheck
    FastCheck -- "是（提前唤醒已到达）" --> FastRet --> Finish
    FastCheck -- "否" --> LocalCheck
    LocalCheck -- "是" --> LocalPark --> Finish
    LocalCheck -- "否" --> GlobalPark --> Finish
```

- **单次仲裁与旧代次免疫**。唤醒、超时到期与信号中断通过原子比较交换（Compare-And-Swap，CAS）竞争唯一完成原因。不同等待的代次不会重复，迟到的通知即使碰到复用后的任务地址也无法匹配新等待。
- **按事件跳过无关通知**。队列只有一项固定的轮询等待时，可以发布该等待者关心的事件位。生产者根据这些位跳过无关通知，例如接收线程等待可读时，发送额度归还触发的可写通知无需取得这条等待队列的锁。多个等待者或可修改的回调事件仍在队列保护内匹配。
- **有界退役游标**：并发遍历等待队列执行回调时，被摘除的节点保留带引用计数的退役后继指针，确保锁外执行回调不访问悬空内存；归还操作（`put_batch_locked`）每次加锁最多迭代释放 **16 项**，避免长队列回收拉长关中断时间。

### 4.2 静态分层原始锁与自适应可睡眠读写锁

- **原始自旋锁（`kernel_raw_lock` / `kernel_raw_rwlock`）**。常用等级包括 `HEAP=10`、`MM=15`、`CACHE_INDEX=18`、`PAGE=20`、`TASK_FILES=25`、`OBJECT=30`、`DIRECTORY_NAMES=31`、`FILE_MAPPING=35`、`SCHEDULER=40`、`RUNQUEUE=42` 和 `WAIT_QUEUE=45`。嵌套取得原始锁时先按等级排序，`kernel_raw_lock` 在同等级再按锁地址排序。单核构建通过关闭抢占或本地中断实现互斥。RISC-V 和 LoongArch 设为 `LOCK_DEBUG=1` 时检查加锁次序和持锁状态。
- **任务级可睡眠读写锁（`kernel_rwlock` / `kernel_mutex`）**：
  - 内部由一把 `Rank 30` 原始锁保护状态与先入先出等待链表，严格防止读者无限插队饿死写者；
  - **多核自适应自旋（`queued_spin_budget`）**。队首等待者可以短暂轮询。后续写者只有在前驱少于四个且前驱数加二不超过在线核数时，才考虑轮询。如果持锁写者正在远核运行，或锁已经交给上一名写者且该写者在空闲远核上就绪，等待者可以在内部原始锁之外轮询最多 **1 毫秒**。其余情况下，队首等待者最多轮询 **50 微秒**。等待者在轮询时恢复调用前的中断状态。锁仍按队列顺序交接，预算耗尽后仍在队列中的任务登记休眠。
  - **休眠登记**。多核构建先把竞争者放入锁的等待队列。当释放者在轮询期间交接锁时，等待者读到已授予的资格后继续执行。准备休眠的线程先在原始锁内重查资格，再登记休眠，以便释放者把通知交给正确的任务。
  - **分段先入先出交接**：释放写锁唤醒一批连续读者时，先授予资格再通知，每段最多授予 **16 个**等待者并释放一次内部原始锁，保留中断响应窗口，由 `handoff_owner` 覆盖分段间隙防止新来者破坏公平顺序。

### 4.3 快速用户空间互斥锁（Futex）

`kernel/sched/futex*.c` 实现标准 Linux `futex` 及其扩展语义，为 `glibc` / `musl` 的 `pthread_mutex`、`pthread_cond` 与 `pthread_rwlock` 提供底层支撑：

- **两级散列结构**。全局维护 **256 个桶**和 **1,024 条等待队列**。桶锁保证比较用户字与登记等待者之间的原子性。多核下，普通唤醒只请求一名等待者，且对应队列至多登记 16 项时，唤醒者在桶锁内摘下匹配项并取得任务引用，释放桶锁后再发布就绪通知。涉及优先级继承或较长队列时，使用通用扫描。单地址等待在恢复运行后使用同一次本核保护收尾，通知方归还借用后才清除令牌。
- **单地址阻塞等待**。内核在同一个桶的保护下比较用户字并登记等待者。对没有超时的私有等待，如果当前处理器已经安装调用者的地址空间、转换代次一致且允许读取，内核可直接读取对齐的 32 位用户字。读取失败时回到软件页表查询。需要装页时先释放桶锁，装页后重新比较。
- **两个核上的线程交替唤醒**。线程甲在一个私有地址上唤醒远端线程乙，随即又在同一地址等待。此时乙可能很快就会回复。如果甲所在的核没有其他就绪任务，且甲仍处于同一次调度、使用普通优先级并且没有设置超时，甲可以先登记等待，再释放锁，短暂检查是否已经收到回复。轮询预算为 12 微秒，出现调度请求或其他就绪任务就提前结束。收到通知时沿正常等待流程取回结果，未收到通知时仍进入阻塞。
- **多地址复合等待（`futex_waitv`）**。单次调用登记最多 **128 个** 32 位 Futex 地址。唤醒者发布请求级标记，各项继续保存自己的已消费状态。登记期间只检查请求标记，待在途通知和队列节点清理后，按原序选择最小已消费下标。
- **多目标进程等待**。阻塞式全体子进程或进程组等待先登记通知，再扫描当前可报告状态。扫描后的新事件由等待令牌接收。指定单个进程标识时沿直接身份查找路径。
- **优先级继承（Priority Inheritance，PI）**：实现 `FUTEX_LOCK_PI` / `UNLOCK_PI` / `TRYLOCK_PI` / `LOCK_PI2` 及 `WAIT_REQUEUE_PI` / `CMP_REQUEUE_PI`。当高优先级线程阻塞在低优先级线程持有的 PI 锁上时，`kernel_futex_pi_recalculate_locked()` 沿锁依赖链（最大深度 1,024，成环立即返回 `EDEADLK`）向上传递最高有效优先级，防止优先级反转；多核下 PI 队首等待者在持锁者活跃运行于远核时同样支持最长 `50 µs` 短自旋。
- **健壮互斥锁（Robust List）退出清理**：线程退出时，`kernel_futex_release_robust()` 自动遍历用户态登记的健壮锁链表（上限 2,048 项），为尚未释放的普通锁写入 `FUTEX_OWNER_DIED` 标志并唤醒等待者，为 PI 锁安全移交所有权，防止持锁线程意外崩溃导致其他线程永久死锁。

### 4.4 定时器宽限

`prctl(PR_SET_TIMERSLACK)` 设置调用线程的当前定时器宽限，写入零恢复默认值。新线程继承创建者的当前值作为自己的当前值和默认值，映像替换保留两者。管理员可以通过 `/proc/<pid>/timerslack_ns` 查看或修改。

可合并的睡眠、轮询和快速用户空间互斥锁（Fast Userspace Mutex，Futex）等待在许可区间内选择实际唤醒时刻。信号中断、剩余时间和重启仍使用原请求期限。实时线程使用精确期限。

---

## 五、统一 PID 身份对象与不可变用户凭据

### 5.1 统一 PID 身份对象（`struct kernel_pid`）

Linux 中进程号（TGID）、线程号（TID）、进程组号（PGID）与会话号（SID）共享同一编号空间。BoarOS 使用单一的 **`struct kernel_pid`** 对象（RV64 上紧凑对齐为 **64 字节**）统一承载这四类角色，支持上限 `32,768` 个编号与最多 32 层 PID 命名空间嵌套（详见 [PID 命名空间](pid-namespace.md)）：

`setpgid(0, …)` 在身份锁内复用已经借用的线程组身份。进程组成员关系改变后，调用者在锁外处理旧身份的回收。

- **四态生命周期**：`0`（私有预留）→ `1`（已发布索引，挂入 256 桶哈希表）→ `2`（已撤号，编号归还位图但存储仍被 `pidfd`/定时器/排队信号引用保活）→ `3`（退休等待锁外释放）。
- **防复用错认（62 位代次）**：每个 `kernel_pid` 携带不可回退的 62 位单调代次。即使旧进程退出后同一数字编号被新进程复用，旧的 `/proc/<pid>` 节点或 `pidfd` 也能凭对象与代次精准区分，绝不会把信号或操作误发给新进程。

### 5.2 不可变用户凭据与按 UID 账户计费

每个线程持有指向不可变 `struct kernel_credentials` 的引用，记录四组用户/组标识（real / effective / saved / filesystem UID & GID）、排序后的补充组数组（上限 65,536 项）、五组 41 位 Linux 能力集掩码（Effective / Permitted / Inheritable / Bounding / Ambient）以及 `securebits`。

- **无锁本核读取与原子发布**：凭据发布后永不原地修改；调用 `setuid` / `capset` 等修改权限时，先在锁外构造完整新对象，再在调度锁内原子替换 `task->credentials`（权限提升或身份变化时同步清除 `parent_death_signal` 并将 `dumpable` 置零以保护敏感内存），旧对象在锁外释放。
- **统一 UID 账户资源计费**：`struct kernel_uid_account` 按真实用户标识集中统计并限制用户线程数 **`RLIMIT_NPROC`**（默认软/硬限额 4,096）与排队信号数 **`RLIMIT_SIGPENDING`**（默认 4,096）；`setuid` 切换真实用户时原子转移账户占用，超限时按 Linux 规则延迟至下一次 `exec` 复查拒绝。

### 5.3 内核密钥环与进程记账

`add_key`、`request_key` 和 `keyctl` 提供线程、进程、会话和真实用户范围的密钥环。密钥按序列号索引，环内索引按类型与描述查询。内部引用跟随凭据和环之间的链接。访问同时受密钥权限、可搜索路径和实际凭据约束。仅在使用密钥功能时分配对象。支持 `keyring`、`user`、`logon` 和内核内查找。

`/proc/sys/kernel/keys/` 提供运行时密钥配额。普通用户的默认上限为 200 项和 20,000 字节，由 `maxkeys`、`maxbytes` 控制。用户标识为 0 的账户默认可使用 1,000,000 项和 25,000,000 字节，由 `root_maxkeys`、`root_maxbytes` 控制。管理员可写入 1 至 2,147,483,647 的整数。配额发布和资源接纳受同一密钥锁保护，写入完成后，新增密钥、扩大载荷和为密钥环增加链接等操作按新限额计费。降低限额保留已有密钥，超额的新增计费请求返回 `EDQUOT`。

`acct(89)` 为进程编号命名空间设置记账文件。线程组退出时，清理执行者汇总同组线程的用户态时间、内核态时间和缺页次数，按目标命名空间的可见身份写出 Linux v3 记录。未启用记账时不分配记录也不执行文件写入。文件空间压力采用 2% 暂停、4% 恢复的阈值，检查间隔为 30 秒。

### 5.4 控制组第二版的任务数限制

控制组第二版（Control Group version 2，cgroup v2）通过 `pids` 控制器限制一组服务可以同时占用的任务编号。向父组的 `cgroup.subtree_control` 写入 `+pids` 后，直接子组获得 `pids.max`、`pids.current`、`pids.peak`、`pids.events` 和 `pids.events.local`。账户按线程计数，`pids.current` 和 `pids.peak` 覆盖本组及后代组。根组公布可用控制器，配额设在非根组。

创建任务时，调度器在发布新任务前检查目标组及其祖先的有效限额。普通创建使用继承组，`clone3(CLONE_INTO_CGROUP)` 使用调用者指定的组。超额返回 `EAGAIN`，拒绝计入实际触及上限的组及其祖先。若仅需读取本组实际触发的次数，可读取 `pids.events.local`。管理员迁移线程组或调低限额后，现有任务可以暂时超过新上限。迁移只调整源组和目标组在最近公共祖先以下的计数。

线程组成员离开运行时，调度器先更新可见的成员列表。任务号仍处于等待回收状态时，控制器保留其配额，直到任务从活动索引摘除。这个过程沿用现有调度保护，根组任务直接走已有的创建和退出路径。显式线程化子控制组与控制文件变化通知尚未接入。

### 5.5 控制组命名空间与子树委派

`unshare(CLONE_NEWCGROUP)` 将调用线程当时所在的控制组固定为命名空间的根。`clone3()` 同时使用 `CLONE_NEWCGROUP` 与 `CLONE_INTO_CGROUP` 时，子进程实际加入的目标组成为新根。随后迁移任务时，旧的命名空间根保持原位。调用者可通过 `/proc/<pid>/ns/cgroup` 取得句柄，并在通过用户命名空间权限检查后使用 `setns(fd, CLONE_NEWCGROUP)` 切换视图。

例如，一个属于 `/services/demo` 的进程创建控制组命名空间后，读取 `/proc/self/cgroup` 得到 `0::/`。在这个命名空间挂载 `cgroup2`，挂载根指向原有层级中的 `/services/demo`，从两个挂载视图访问同一个控制组会看到同一份任务归属和额度。通过 `fsopen("cgroup2", 0)` 创建的挂载上下文记录打开时的命名空间，随后切换命名空间再提交挂载时仍使用原先选定的根。

初始控制组命名空间中的管理员可用 `mount("none", target, "cgroup2", 0, "nsdelegate")` 为整个层级启用命名空间委派。委派方通过目录和控制文件的所有者及模式授予写权限。启用后，子命名空间可在根写入 `cgroup.procs`、`cgroup.threads` 和 `cgroup.subtree_control`，根的 `pids.max` 留给外层管理。迁移任务还要求打开控制文件时的命名空间同时包含源组和目标组，并按打开时的凭据检查共同祖先的写权限。`clone3(CLONE_INTO_CGROUP)` 使用调用线程的命名空间和凭据检查相同边界。

外层限额沿任务实际所属组的祖先链执行。例如，外层设定 `pids.max=2` 后，子组即使设为 `max`，祖先组已有两个任务时，在子组创建第三个任务仍返回 `EAGAIN`。

### 5.6 控制组的处理器时间

父组向 `cgroup.subtree_control` 写入 `+cpu` 后，子组获得 `cpu.weight` 与 `cpu.max`。处理器（Central Processing Unit，CPU）控制器管理公平调度任务。兄弟组在同一处理器上竞争时，调度器根据组权重累计虚拟运行时间。组内仍按任务自身的 nice 权重选择。默认组权重为 100，可设为 1～10000。

向 `cpu.max` 写入 `20000 100000`，表示每 100000 微秒为整个组提供 20000 微秒的累计处理器时间。各核实际运行时间计入同一份额度，也计入祖先组。任一祖先用完额度时，相关任务留在就绪队列中，调度器跳过它们并按下一个补充额度的时间设置定时器。写入 `max` 可取消本组的上限。跨核结算按短间隔检查同一额度，周期边界附近的执行与记账有一个计量间隔的误差。

启用控制器时，公平选择会在就绪任务中检查组权重和祖先额度。关闭控制器时，调度器沿用原有就绪索引。实时轮转、先进先出与期限调度沿用各自的带宽规则。

---

<details>
<summary>展开查看：关键接口契约、资源限额细节与定向验证入口</summary>

### 关键接口边界与行为契约

| 接口 / 机制 | 行为约定与边界 |
| :--- | :--- |
| **`sched_setattr` / `sched_getattr`** | 原生结构 56 字节（兼容 48 字节与 `size=0`），支持 `SCHED_FLAG_RESET_ON_FORK`、`KEEP_POLICY`、`KEEP_PARAMS`；`OTHER`/`BATCH`/`IDLE` 可用 `runtime` 设置请求量子（`0.1 ms ～ 100 ms`）；完整支持 `SCHED_DEADLINE`（EDF 带宽准入控制，见第 3.3 节）；不支持的 `SCHED_EXT` 明确返回 `-ENOTSUP`。 |
| **`setpriority` / `getpriority`** | 维护每线程 `nice`（`-20 ～ 19`），支持按 `PRIO_PROCESS` / `PRIO_PGRP` / `PRIO_USER` 批量查询或设置；降低 `nice` 值检查目标组 `RLIMIT_NICE` 软限额或 `CAP_SYS_NICE`。 |
| **`RLIMIT_RTPRIO` / `RLIMIT_RTTIME`** | 线程组共享限额。普通任务零开销跳过看门狗；有效实时线程按 100 Hz 向上取整统计连续运行微秒数（跨核去重），超软限发 `SIGXCPU` 并步进 1 秒，超硬限发 `SIGKILL`；仅在任务真正以 `BLOCKED`/`STOPPED` 离开 CPU 时清零连续计数。 |
| **`no_new_privs`** | 线程独立标志，置 1 后不可清除，`clone` 继承且 `exec` 保留；不更换凭据对象指针，不影响空路径 `linkat` 的打开凭据身份比对。 |
| **`getcpu`** | 在调用核直接返回逻辑 CPU 编号与单 NUMA 节点号 `0`，输出指针分别拷贝，忽略已废弃的第三参数。 |

### 定向验证入口

- **锁原语与可睡眠读写锁**：`make test-sync-host`、`make test-sleep-lock-host`（覆盖单核/多核与 `LOCK_DEBUG` 组合、1/8/32 争用者、分段授资格与中断恢复）。
- **等待原语与调度交接**：`make test-wait-host test-wait-riscv test-wait-loongarch`、`make test-scheduler-handoff-host`、`make test-sched-policy-host`、`make test-sched-concurrency-host`。
- **PID 身份与实时带宽**：`make test-pid-object-host`、`tests/riscv/sched-bandwidth.sh`、`python3 -B tests/userland/api8.py --program sched_control`。
- **多核实时与公平均衡**：`make test-user-smp-rt-host`、`make test-user-smp-rt-riscv`、`make test-user-smp-fair-host`、`make test-user-smp-fair-riscv`。

</details>
