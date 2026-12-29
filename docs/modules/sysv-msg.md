# System V 消息队列（SysV MSG）

**System V 消息队列（System V Message Queue，SysV MSG）**是一种面向**带类型离散消息**的内核缓冲通道：发送方把带有正 64 位整数类型标签（`mtype`）和定长正文的消息投入队列，接收方既可以按**先进先出（First In, First Out，FIFO）**顺序取队首，也可以按精确类型、排除类型或最小类型优先级筛选消费。本文基于 `include/kernel/msg.h` 与 `kernel/msg.c` 的实际代码，介绍 BoarOS 消息队列的并发架构、自适应类型索引、直达交付与 `MSG_COPY` 快照机制。

---

## 一、源码组织

| 源码路径 | 核心职责 |
| :--- | :--- |
| `include/kernel/ipc.h` | 通用 `struct kernel_ipc64_perm`（48 字节）、进程间通信（Inter-Process Communication，IPC）常量与基于有效身份和创建者身份的权限规则 |
| `include/kernel/msg.h` | `kernel_msqid64_ds`（120 字节）、`kernel_msginfo`（32 字节）布局、限额宏与内核接口 |
| `kernel/msg.c` | AVL 命名空间索引、每队列独立自旋锁、自适应消息类型索引、直接交付（pipelined send）、`MSG_COPY` 与 `/proc/sysvipc/msg` 枚举 |
| `kernel/syscall/dispatch.c` | 原生 Linux 系统调用号分派：`msgget(186)`、`msgctl(187)`、`msgrcv(188)`、`msgsnd(189)` |

---

## 二、执行模型、数据结构与默认限额

BoarOS 的 SysV 消息队列全路径在**调用核本地执行**，无需 CPU0 业务转发。锁层级严格遵循 `命名空间索引锁 (rank 25) -> 队列状态锁 (rank 30) -> 调度器/PID 域锁 (rank 40)`：

```mermaid
flowchart LR
    NSTable["命名空间表 (struct kernel_msg_table, rank 25)"]
    Queue["消息队列对象 (struct msg_queue, rank 30)"]
    FIFO["全局插入顺序双向链 (head/tail)"]
    TypeIdx["自适应类型 AVL 索引 (struct msg_type_block)"]
    WaitQ["发送者/接收者等待链 (send_head / recv_head)"]

    NSTable -- "slots/keys 双 AVL 树 + 32768 槽代次" --> Queue
    Queue --> FIFO
    Queue -- "消息数 >= 64 按需建树" --> TypeIdx
    Queue --> WaitQ
```

- **标识编码与统计**：队列标识采用 `id = (seq << 15) | slot`；每个命名空间以原子计数实时维护总消息数与总字节数，`MSG_INFO` 直接读取无需遍历全部队列。
- **默认限额**（定义于 `include/kernel/msg.h`）：
  - `KERNEL_MSGMNI = 32,000`：单命名空间最大队列数；
  - `KERNEL_MSGMAX = 8,192`：单条消息正文最大字节数（不含 8 字节 `mtype`）；
  - `KERNEL_MSGMNB = 16,384` 是新队列初始容量的默认字节数。

管理员可在每个进程间通信命名空间的 `/proc/sys/kernel/` 下调整这三个值。`msgmni` 的范围为 0 至 32768，限制并存的队列数。内核在发布新队列前检查计数，用当时的 `msgmnb` 初始化 `msg_qbytes`，调整默认值不会改变已有队列。通过 `IPC_SET` 请求的容量超过当前 `msgmnb` 时，调用者须具有 `CAP_SYS_RESOURCE`。`msgmax` 约束每次发送的正文大小。`IPC_INFO` 和 `MSG_INFO` 均返回调用者所在命名空间的当前限额。

---

## 三、消息选择策略与自适应类型索引

### 3.1 五种接收筛选模式

`msgrcv(188)` 根据 `msgtyp` 与标志位决定如何挑选目标消息：

| 条件 | 筛选规则 |
| :--- | :--- |
| `msgtyp == 0` | 取队列中最早到达的消息（纯 FIFO） |
| `msgtyp > 0`（默认） | 取类型等于 `msgtyp` 的最早消息 |
| `msgtyp > 0` 且带 `MSG_EXCEPT` | 取类型**不等于** `msgtyp` 的最早消息 |
| `msgtyp < 0` | 取所有 `type <= |msgtyp|` 消息中**类型值最小**者的最早消息（`LONG_MIN` 按 `LONG_MAX` 上限处理） |
| 带 `MSG_COPY`（必须配 `IPC_NOWAIT`，禁配 `MSG_EXCEPT`） | 非破坏性地按从 0 开始的队列序号复制指定消息，不摘链、不改元数据 |

若选中的消息正文长度大于调用者缓冲区：默认返回 `-E2BIG` 并保留消息在队中；若指定 `MSG_NOERROR` 则截断为缓冲区长度并消费整条消息（`MSG_COPY` 模式下若无法完整复制仍返回 `-EINVAL`）。若当前无匹配消息，带 `IPC_NOWAIT` 时返回 `-ENOMSG`，否则入队阻塞等待。

### 3.2 大队列自适应类型索引

当队列积压大量不同类型消息时，每次按类型接收都从队首线性扫描会退化为 O(N)。`kernel/msg.c` 内置了一套**按需构建、自动退化的平衡树索引**：
- **触发阈值与增量构建**：当队列中消息数达到 `MSG_TYPE_INDEX_START`（64 条），且调用者发起按相同类型或最小类型接收（且队首未能直接命中）时，接收者在队列锁外分配 `struct msg_type_block`（每块含 `MSG_TYPE_BLOCK_NODES = 96` 个类型节点），随后在单次持锁期间沿插入顺序最多补建 `MSG_TYPE_INDEX_STEP`（64 条）消息到 AVL 树中；每个类型节点下挂该类型的环形 FIFO 链。
- **混合查询与弹性退化**：按相同类型查找直接命中已建前缀的首条消息，未命中再扫描剩余未索引尾部；按最小类型查找则将 AVL 树最小键与未索引尾部联合取小。若内存紧张导致索引块分配失败，自动退回线性扫描而不阻塞正常业务。
- **自动回收**：当队列消息数降至 `MSG_TYPE_INDEX_STOP`（32 条）、队列被 `IPC_RMID` 删除，或连续完成 `MSG_TYPE_INDEX_FIFO_IDLE`（64 次）纯 FIFO（`msgtyp == 0`）接收后，摘下全部索引块并在锁外释放。

---

## 四、容量记账、直接交付与安全拷贝

1. **双重容量约束**：`fits(q, size)` 同时校验两项条件——总字节数 `q->bytes + size <= q->limit` 且总条数 `q->count < q->limit`。因此即使发送 0 字节空正文消息，每条也占用 1 条配额，防止无界堆积。
2. **发送直接交付（Pipelined Send）**：
   - `msgsnd` 在队列锁外先从用户态读取 `mtype`（必须大于 0）并完整导入不可变消息体 `struct msg_message`，确保输入地址异常时不向队列发布残缺消息。
   - 满足容量条件后，先遍历当前阻塞中的接收者：若某接收者类型匹配但缓冲区过小（且未设 `MSG_NOERROR`），直接以 `-E2BIG` 完成该接收者并继续向后寻找；找到合适接收者则直接将消息转交给其请求并唤醒，更新收发时间与 PID 而不增加队列驻留计数。按 Linux 原生语义，直接交付记录接收线程的 **TID**，普通摘队接收记录 **TGID**，发送一律记录 **TGID**。
   - 若无匹配接收者，消息入队尾并递增字节与条数计数。
3. **短消息存储的复用**。每个 IPC 命名空间的消息队列表分别保留至多一个 64 字节和一个 128 字节的空闲缓冲区，大小包含内核消息头。接收请求归还最后一个消息引用时，才可以把这块存储交给备用槽。若还有 `MSG_COPY` 读取者，存储仍归当前消息所有。队列的最后一个引用释放时，内核一并清空两个备用槽。
   - 若类型与正文位于同一用户页，且备用槽中有相应大小的缓冲区，发送请求可以独占取走缓冲区，重置队列链接和引用计数，一次复制类型与正文。发送者须在完整导入后查找队列，再检查权限与容量。跨页消息仍先读取并校验类型，再导入正文。
4. **锁外复制与 `MSG_COPY` 准备**。
   - 普通接收在队列锁内摘下消息并把所有权转给接收请求。释放队列锁后，读取者可将位于同一用户页的类型和正文合并写入。跨页时，`kernel_uaccess_write_cursor` 依次校验并写入 8 字节的类型和正文。若正文复制失败，用户缓冲区保留已写入的类型，调用返回 `EFAULT`（用户地址访问失败），这条消息已经消费。
   - `MSG_COPY` 在查询队列前按用户缓冲区长度和当前 `msgmax` 的较小值分配准备缓冲并探测用户输出区域，再取得目标消息的不可变引用并在锁外复制。即使复制期间队列被并发删除或消息被其他接收者取走，持有引用的读取仍能完成。

---

## 五、等待唤醒、控制命令与退出回收

- **等待与唤醒**。容量不足时，发送请求挂入 `send_head`。普通接收摘下消息或 `IPC_SET` 成功更新队列属性后，`wake_senders()` 通知当前容量可以容纳的发送者。发送者恢复运行后重新检查权限和容量。直接交付不改变队列容量。`IPC_SET` 还会唤醒等待中的接收者重检读权限。信号中断等待时，调用返回 `EINTR`（等待受到信号中断），即使设置了 `SA_RESTART` 也不会自动重启。已经完成交付的结果优先于并发信号。
- **高效 PID 身份缓存**：队列直接持有 `spid`/`rpid` 的规范内核 PID 引用，只要同一发送者或接收者连续操作同一队列，直接比较指针即可跳过全局 PID 域锁；身份变更时将旧引用移交当前请求，在调用结束或退出清理时于锁外归还。
- **消息和请求的寿命**。调用 `msgsnd()` 或 `msgrcv()` 时，当前线程的内核栈保存等待和清理所需的请求记录。发送成功后消息可以留在队列里，因此正文独立分配。执行 `msgctl(msqid, IPC_RMID, NULL)` 会摘除队列并唤醒等待者，等待者得到 `EIDRM`（队列已删除）。若线程在等待或复制数据期间被强制终止，回收者先调用 `kernel_msg_abort()` 摘除等待项并归还请求持有的引用，随后才能释放该线程的内核栈。
- **控制命令与 procfs**：`msgctl(187)` 原生 64 位直通命令字（不剥离 `IPC_64`），支持 `IPC_SET/STAT/RMID/INFO` 与 `MSG_STAT/INFO/STAT_ANY`，其中 `IPC_SET` 对 `msg_qbytes` 沿用 Linux 的有符号 32 位转换逻辑。`/proc/sysvipc/msg` 通过 `kernel_msg_proc_next()` 逐槽快照，命名空间隔离语义见 [IPC 命名空间](ipc-namespace.md) 与 [procfs 模块](procfs.md)。

---

<details>
<summary>展开查看：通知时序与定向验证入口</summary>

### 唤醒通知与锁序安全

- `request_complete()` 在队列自旋锁内摘链、写回结果并调用 `kernel_wait_notify()` 更新任务调度状态；跨核中断（IPI）延迟至最外层自旋锁释放后投递。
- 因为等待者苏醒读取结果以及任务强制终止（`kernel_msg_abort`）都必须先获取同一个队列锁，所以在通知返回前请求与任务存储必然有效，无需额外通知借用链表。
- 所有堆分配、最后引用释放与用户内存拷贝均严格位于自旋锁之外。

### 定向验证入口

```sh
# 宿主 4/16 KiB 页配置 + ASan/UBSan 并发、容量等待、E2BIG 接力、RMID 与 32,000 队列配额回归
sh tests/host/msg.sh

# 4 核用户态 ABI、消息筛选顺序、MSG_COPY、跨进程与非特权 UID 1001 权限验证
python3 tests/userland/run.py --workload sysv_msg --only boaros --cpus 4 --memory 512M \
  --kernel /path/to/kernel-rv --output build/msg-rv4
```

- 真实用户态源码：`tests/workloads/network/sysv_msg.c`、`tests/workloads/ipc/proc_sysvipc.c`。

</details>
