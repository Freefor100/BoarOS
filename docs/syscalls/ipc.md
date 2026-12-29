# 消息队列、信号量与进程间共享内存

本页说明 BoarOS 在进程间通信（Inter-Process Communication，IPC）子系统提供的全部 18 个系统调用：POSIX 消息队列（`180..185`）、System V 消息队列（`186..189`）、System V 信号量（`190..193`）及 System V 共享内存（`194..197`）。

两类 IPC 资源均按进程当前的 **IPC 命名空间（`CLONE_NEWIPC`）** 互相隔离，详见 [系统调用索引](../syscalls.md)、[POSIX 消息队列模块](../modules/posix-mqueue.md)、[System V 模块说明](../modules/sysv-msg.md) 与 [IPC 命名空间](../modules/ipc-namespace.md)。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

---

## POSIX 消息队列（`180..185`）

实现位于 [kernel/syscall/mqueue.c](../../kernel/syscall/mqueue.c) 与 [kernel/mqueue.c](../../kernel/mqueue.c)。

### `mq_open`

- **编号与原型**：RV64 / LA64 / AArch64 `180`
  ```c
  mqd_t mq_open(const char *name, int oflag, umode_t mode, struct mq_attr *attr);
  ```
- **参数与宏解析**：
  - `name`：队列名（内核约定与 Linux `mq_open` 系统调用一致，glibc 通常剥除开头 `/` 后传入，非空且 `<= 255` 字节，禁止包含 `/` 或为 `.` / `..`，否则返回 `-ENAMETOOLONG` / `-EACCES`）。
  - `oflag`：
    - 访问模式：`O_RDONLY(0)`、`O_WRONLY(1)`、`O_RDWR(2)`（传 `3` 返回 `-EINVAL`）；
    - 创建/行为标志：`O_CREAT(0100)`、`O_EXCL(0200)`、`O_NONBLOCK(04000)`。
  - 新建队列时，`mode` 指定权限，`attr` 指定队列容量。例如 `mq_open("/jobs", O_CREAT | O_RDWR, 0600, NULL)` 未指定属性，内核从当前命名空间的 `/proc/sys/fs/mqueue/` 读取 `msg_default` 和 `msgsize_default`（初始值为 10 条和 8,192 字节），分别与 `msg_max` 和 `msgsize_max` 取较小值。
- **BoarOS 支持范围与限制**：
  - 每个 IPC 命名空间的 `/proc/sys/fs/mqueue/queues_max` 限制存活队列总数，默认值为 `256`。普通调用者达到上限后新建队列返回 `-ENOSPC`，具有 `CAP_SYS_RESOURCE` 的调用者可以越过该上限。已删除名称但仍由打开文件持有的队列继续计数，直至最后一个引用释放。
  - 显式指定属性时，两项都必须为正。普通调用者设定的数值不能超过 `msg_max` 和 `msgsize_max`（初始值为 10 条和 8,192 字节）。具有 `CAP_SYS_RESOURCE` 能力时，上限为 65,536 条和 16,777,216 字节。参数超限返回 `EINVAL`，创建者的[队列字节配额](../modules/posix-mqueue.md#22-容量上限与-rlimit_msgqueue-计费)不足返回 `EMFILE`，内核分配内存失败返回 `ENOMEM`。返回的文件描述符自动携带 `FD_CLOEXEC`。

### `mq_unlink`

- **编号与原型**：RV64 / LA64 / AArch64 `181`
  ```c
  int mq_unlink(const char *name);
  ```
- **支持范围与限制**：
  - 从当前 IPC 命名空间摘除指定队列名（不存在返回 `-ENOENT`；受 sticky 位或权限保护时校验属主或 `CAP_FOWNER`）。已由其他进程打开的描述符可继续读写至全关闭后销毁资源。

### `mq_timedsend`

- **编号与原型**：RV64 / LA64 / AArch64 `182`
  ```c
  int mq_timedsend(mqd_t mqdes, const char *msg_ptr, size_t msg_len,
                   unsigned int msg_prio, const struct __kernel_timespec *abs_timeout);
  ```
- **参数与宏解析**：
  - `msg_prio`：无符号消息优先级，须 `< MQ_PRIO_MAX(32768)`（否则 `-EINVAL`）。
  - `msg_len`：不得超过队列的 `mq_msgsize` 属性（否则 `-EMSGSIZE`）。
  - `abs_timeout`（可空）：当队列已满且描述符未设 `O_NONBLOCK` 时使用的 **`CLOCK_REALTIME` 绝对时间**（超时返回 `-ETIMEDOUT`；信号打断触发可重启时返 `-ERESTARTSYS`）。
- **BoarOS 支持范围与限制**：
  - 描述符须具备写权限（否则 `-EBADF`）；支持 `0` 长度消息负载；成功唤醒空队通知或阻塞接收者。

### `mq_timedreceive`

- **编号与原型**：RV64 / LA64 / AArch64 `183`
  ```c
  ssize_t mq_timedreceive(mqd_t mqdes, char *msg_ptr, size_t msg_len,
                          unsigned int *msg_prio, const struct __kernel_timespec *abs_timeout);
  ```
- **参数与宏解析**：
  - `msg_len`：接收缓冲区字节数，必须 `>=` 队列 `mq_msgsize`（否则 `-EMSGSIZE`）。
  - `msg_prio`（可空）：输出取出消息的优先级。
  - `abs_timeout`（可空）：队列空时使用的 `CLOCK_REALTIME` 绝对超时期限。
- **BoarOS 支持范围与限制**：
  - 始终优先返回当前队列中**优先级最高、同优先级按先入先出（FIFO）最靠前**的一条消息；需要可读打开方式。

### `mq_notify`

- **编号与原型**：RV64 / LA64 / AArch64 `184`
  ```c
  int mq_notify(mqd_t mqdes, const struct sigevent *sevp);
  ```
- **参数与宏解析**：
  - `sevp`：传 `NULL` 注销呼叫者自己在此队列上登记的通知；非空时支持三种 `sigev_notify` 类型：
    - `SIGEV_SIGNAL(0)`：队列由空转非空时向调用进程发送 `sigev_signo`（`1..64`）并附带 `sigev_value`。
    - `SIGEV_NONE(1)`：占坑登记但不投递具体事件。
    - `SIGEV_THREAD(2)`：按 Linux ABI 实现——`sigev_signo` 须为有效的 `AF_NETLINK` 套接字描述符，`sigev_value.sival_ptr` 指向用户态 32 字节载荷缓冲区（通过 `kernel_socket_mqueue_cookie_prepare` 备妥唤醒包，供 glibc 通知辅助线程收取）。
- **BoarOS 支持范围与限制**：
  - 每个队列同时只允许存在一个通知注册者（已被他人占用时返回 `-EBUSY`）；收到消息后一次性自动消费注销。其他 `sigev_notify` 类型返回 `-EINVAL`。

### `mq_getsetattr`

- **编号与原型**：RV64 / LA64 / AArch64 `185`
  ```c
  /* 内核原始接口对应 C 库的 mq_getattr(3) 与 mq_setattr(3) */
  long ret = syscall(SYS_mq_getsetattr, mqdes, &newattr, &oldattr);
  ```
- **支持范围与限制**：
  - 分别可选写入旧队列属性 `oldattr` 并更新 `mqdes` 的状态标志；遵循 POSIX 规范，修改时**仅允许修改 `newattr->mq_flags` 中的 `O_NONBLOCK(04000)` 位**（`newattr->mq_flags` 携带其他非零位返回 `-EINVAL`，`mq_maxmsg`/`mq_msgsize`/`mq_curmsgs` 在创建后只读）。

---

## System V 消息队列（`186..189`）

每个 IPC 命名空间通过 `/proc/sys/kernel/msgmni` 设置队列数上限，默认 32000。`msgmax` 限制单条消息的正文字节数，默认 8192。`msgmnb` 指定新队列的初始容量，默认 16384 字节，修改后已有队列的 `msg_qbytes` 保持不变。`msgctl` 的 `IPC_INFO` 和 `MSG_INFO` 返回当前命名空间的配置。

### `msgget`

- **编号与原型**：RV64 / LA64 / AArch64 `186`（实现于 [kernel/syscall/msg.c](../../kernel/syscall/msg.c) 与 [kernel/msg.c](../../kernel/msg.c)）
  ```c
  int msgget(key_t key, int msgflg);
  ```
- **参数与宏解析**：
  - `key`：全局键值或 `IPC_PRIVATE(0)`（总是新建私有队列）。
  - `msgflg`：低 9 位 `0777` 为访问权限，可组合 `IPC_CREAT(01000)`（不存在则建）与 `IPC_EXCL(02000)`（合用 `IPC_CREAT` 时若已存在返 `-EEXIST`）。
- **BoarOS 支持范围与限制**：
  - 返回由序列号与槽位号打包而成的 `msqid`（`(seq << 15) | slot`）；权限不足返 `-EACCES`，不存在且未传 `IPC_CREAT` 返 `-ENOENT`。

### `msgctl`

- **编号与原型**：RV64 / LA64 / AArch64 `187`（实现于 [kernel/msg.c](../../kernel/msg.c)）
  ```c
  int msgctl(int msqid, int cmd, struct msqid_ds *buf);
  ```
- **支持的 `cmd` 与权限规则**：
  - `IPC_RMID(0)`：立即删除队列并唤醒所有阻塞收发者（返 `-EIDRM`），需属主/创建者或 `CAP_SYS_ADMIN`。
  - `IPC_SET(1)` 修改 `uid`、`gid`、`mode` 与队列容量 `msg_qbytes`。请求的容量超过当前 `msgmnb` 时需要 `CAP_SYS_RESOURCE`，否则返回 `-EPERM`。
  - `IPC_STAT(2)`、`MSG_STAT(11)`、`MSG_STAT_ANY(13)`：输出队列统计信息 `msqid64_ds`（后两者按内部槽位索引遍历并支持非读权限信息查询）。
  - `IPC_INFO(3)`、`MSG_INFO(12)`：向 `struct msginfo` 输出全局 `MSGMNI`/`MSGMAX`/`MSGMNB` 限额及当前活跃计数。
- **BoarOS 支持范围与限制**：
  - 原生 64 位 ABI 入口直接按 `cmd` 原值分派（**未剥离旧 32 位 `IPC_64(0x0100)` 标志位**，C 库在 64 位架构默认传原生命令值）。其他命令返回 `-EINVAL`。

### `msgrcv`

- **编号与原型**：RV64 / LA64 / AArch64 `188`
  ```c
  ssize_t msgrcv(int msqid, void *msgp, size_t msgsz, long msgtyp, int msgflg);
  ```
- **参数与宏解析**：
  - `msgtyp`（前 `sizeof(long)` 字节 `mtype` 匹配规则）：
    - `msgtyp == 0`：取队列中最早的一条消息；
    - `msgtyp > 0`：默认取第一条 `mtype == msgtyp` 的消息；若带 `MSG_EXCEPT(020000)` 则改为取第一条 `mtype != msgtyp` 的消息；
    - `msgtyp < 0`：取满足 `mtype <= |msgtyp|` 且 `mtype` 最小的最早消息。
  - `msgflg`：`IPC_NOWAIT(04000)`（无匹配立即返 `-ENOMSG`）、`MSG_NOERROR(010000)`（正文大于 `msgsz` 时静默截断，不设则返 `-E2BIG`）、`MSG_EXCEPT(020000)`、`MSG_COPY(040000)`（非破坏性复制第 `msgtyp` 条消息，按 Linux 语义**必须**同时指定 `IPC_NOWAIT` 且不能指定 `MSG_EXCEPT`，否则 `-EINVAL`）。
- **BoarOS 支持范围与限制**：
  - 完整支持上述四种 `msgflg` 与负/零/正 `msgtyp` 筛选；成功返回实际拷入 `mtext` 的正文字节数。

### `msgsnd`

- **编号与原型**：RV64 / LA64 / AArch64 `189`
  ```c
  int msgsnd(int msqid, const void *msgp, size_t msgsz, int msgflg);
  ```
- **BoarOS 支持范围与限制**：
  - 消息首部须满足 `mtype >= 1`，正文大小须满足 `msgsz <= msgmax`，否则返回 `-EINVAL`。入队后字节数或消息条数将超过 `msg_qbytes` 时，指定 `IPC_NOWAIT(04000)` 返回 `-EAGAIN`，否则阻塞等待，等待期间队列被删除则返回 `-EIDRM`。

---

## System V 信号量（`190..193`）

每个 IPC 命名空间的 `/proc/sys/kernel/sem` 依次列出单个集合的信号量上限 `SEMMSL`、所有集合的信号量总数上限 `SEMMNS`、单次操作数上限 `SEMOPM`、集合数上限 `SEMMNI`。默认值依次为 `32000 1024000000 500 32000`。`semctl` 的 `IPC_INFO` 和 `SEM_INFO` 返回当前配置。单个信号量的值仍以 32767 为上限。

### `semget`

- **编号与原型**：RV64 / LA64 / AArch64 `190`（实现于 [kernel/syscall/sem.c](../../kernel/syscall/sem.c) 与 [kernel/sem.c](../../kernel/sem.c)）
  ```c
  int semget(key_t key, int nsems, int semflg);
  ```
- **支持范围与限制**：
  - 创建集合时要求 `1 <= nsems <= SEMMSL`，超出范围返回 `-EINVAL`。创建后将超过 `SEMMNS` 或 `SEMMNI` 时返回 `-ENOSPC`。查找已有集合可传 `0`，但不得超过 `SEMMSL` 或已有集合的实际大小。支持 `IPC_PRIVATE`、`IPC_CREAT`、`IPC_EXCL` 与低 9 位权限。

### `semctl`

- **编号与原型**：RV64 / LA64 / AArch64 `191`
  ```c
  int semctl(int semid, int semnum, int cmd, ... /* union semun arg */);
  ```
- **支持的 `cmd`**：
  - 集合控制：`IPC_RMID(0)`、`IPC_SET(1)`、`IPC_STAT(2)`、`IPC_INFO(3)`、`SEM_STAT(18)`、`SEM_INFO(19)`、`SEM_STAT_ANY(20)`；
  - 成员操作：`GETPID(11)`（返回最后修改该信号的进程 PID）、`GETVAL(12)`、`GETALL(13)`、`GETNCNT(14)`（等待增加的阻塞任务数）、`GETZCNT(15)`（等待变零的阻塞任务数）、`SETVAL(16)`（清除对应信号量 `undo` 并设置 `0..32767` 新值）、`SETALL(17)`（批量设置）。
- **BoarOS 支持范围与限制**：
  - 自动剥离可能混入的 `IPC_64(0x0100)` 标志；越界 `semnum` 或 `val > 32767` 返回 `-EINVAL` / `-ERANGE`。

### `semtimedop`

- **编号与原型**：RV64 / LA64 / AArch64 `192`
  ```c
  int semtimedop(int semid, struct sembuf *sops, size_t nsops,
                 const struct __kernel_timespec *timeout);
  ```
- **参数与宏解析**：
  - `sops` 指向 `nsops` 个 `{ uint16_t sem_num; int16_t sem_op; int16_t sem_flg; }`。`nsops` 为零时返回 `-EINVAL`，超过 `SEMOPM` 时返回 `-E2BIG`。
  - `sem_op`：`> 0` 增加信号值并唤醒等待者；`== 0` 等待信号值变为 `0`；`< 0` 尝试减去 `|sem_op|`，不足则阻塞（除非带有 `IPC_NOWAIT(04000)` 立即返 `-EAGAIN`）。
  - `sem_flg`：`IPC_NOWAIT(04000)` 与 `SEM_UNDO(0x1000)`（在进程退出时按净偏移原子反向回滚，防止异常死亡导致死锁）。
  - `timeout`（可空）：相对单调时钟超时上限（超时返 `-EAGAIN`）。
- **BoarOS 支持范围与限制**：
  - 整批 `sops` 原子的“全有或全无”提交；写或等零会分别校验对象读/改权限，并在集合被 `IPC_RMID` 删除时唤醒返回 `-EIDRM`。

### `semop`

- **编号与原型**：RV64 / LA64 / AArch64 `193`
  ```c
  int semop(int semid, struct sembuf *sops, size_t nsops);
  ```
- **BoarOS 支持范围与限制**：
  - 与 `semtimedop` 完全等价于 `timeout == NULL`（无超时阻塞），共用内核实现路径。

---

## System V 共享内存（`194..197`）

以下四个接口在三种架构上使用相同的编号。下文给出 C 库调用方式，错误用 `errno` 的符号名表示。共享段的页面如何换出、读回和释放，见[System V 共享内存](../modules/sysv-shm.md)。

### `shmget`

系统调用号 194。成功返回非负的段标识符，失败返回 `-1`。

```c
int shmget(key_t key, size_t size, int shmflg);
```

- `shmget(IPC_PRIVATE, size, 0600)` 每次创建新段。使用非零键时，`IPC_CREAT` 允许在键不存在时创建，配合 `IPC_EXCL` 可在键已存在时得到 `EEXIST`。未指定 `IPC_CREAT` 且键不存在时返回 `ENOENT`。权限取 `shmflg` 的低九位。
- 新段的 `size` 以字节为单位，须在 1 与当前命名空间的 `shmmax` 之间。查找已有段可传 0，传入超过原段长度的值会得到 `EINVAL`。新建段超出段数上限 `shmmni` 或基页总数上限 `shmall` 时返回 `ENOSPC`。[运行时限额](../modules/sysv-shm.md#运行时限额)列出了默认值和配置路径。
- `SHM_HUGETLB`（八进制 `04000`）请求原生大页，要求调用者具备 `CAP_IPC_LOCK` 或属于 0 号组。从第 26 位（`SHM_HUGE_SHIFT`）开始的六位可填 0 或当前架构的原生大页尺寸编码。`SHM_NORESERVE`（八进制 `010000`）让大页段跳过大页池的预留，段数和总页数仍在创建时计入限额。

### `shmctl`

系统调用号 195。内核按 `cmd` 选择 `buf` 的结构和读写方向，识别命令时会去掉兼容标志 `IPC_64`（`0x0100`）。失败返回 `-1`，例如所需的用户缓冲区无法读写时，错误码为 `EFAULT`。

```c
int shmctl(int shmid, int cmd, struct shmid_ds *buf);
```

下表中的 `ds`、`limits` 和 `info` 分别声明为 `struct shmid_ds`、`struct shminfo` 和 `struct shm_info`。`slot` 是当前命名空间的段表槽号。

| 调用 | 参数含义与成功结果 |
| --- | --- |
| `shmctl(shmid, IPC_STAT, &ds)`（2） | 按完整标识符查询段属性，写入 `ds` 并返回 0 |
| `shmctl(slot, SHM_STAT, &ds)`（13）或 `shmctl(slot, SHM_STAT_ANY, &ds)`（15） | 取参数低 15 位选择槽位，写入 `ds` 并返回当前完整标识符。`IPC_STAT` 与 `SHM_STAT` 要求读权限或 `CAP_IPC_OWNER`，`SHM_STAT_ANY` 允许在当前命名空间内免读权限枚举 |
| `shmctl(shmid, IPC_SET, &ds)`（1） | 从 `ds.shm_perm` 读取属主、属组和权限低九位，成功返回 0。段已标记删除时返回 `EIDRM` |
| `shmctl(shmid, IPC_RMID, NULL)`（0） | 标记删除并返回 0。命名段的键立即失效。映射和正在进行的附加仍持有段，最后一个引用归还后才销毁 |
| `shmctl(0, IPC_INFO, (struct shmid_ds *)&limits)`（3） | 写入当前命名空间的配置上限，返回最高活跃槽号，空表返回 0 |
| `shmctl(0, SHM_INFO, (struct shmid_ds *)&info)`（14） | 写入当前命名空间的段数、总页数、驻留页数和换出页数，返回值同 `IPC_INFO`。详见[统计口径](../modules/sysv-shm.md#怎样读懂统计数字) |
| `shmctl(shmid, SHM_LOCK, NULL)`（11）或 `shmctl(shmid, SHM_UNLOCK, NULL)`（12） | 保护普通段免于后续换出，或解除该保护，成功返回 0。加锁不会主动分配未访问的页或读回已换出的页 |

`IPC_SET` 和 `IPC_RMID` 要求调用者是所有者、创建者或具有 `CAP_SYS_ADMIN`。`SHM_LOCK` 和 `SHM_UNLOCK` 要求调用者是所有者、创建者或具有 `CAP_IPC_LOCK`。权限不足返回 `EPERM`。没有 `CAP_IPC_LOCK` 时，加锁还要检查调用者的 `RLIMIT_MEMLOCK` 软上限。上限为零时返回 `EPERM`，首次锁定普通段使账户累计用量超限时返回 `ENOMEM`。

### `shmat`

系统调用号 196。成功返回本次附加的起始地址，失败返回 `(void *)-1`。

```c
void *shmat(int shmid, const void *shmaddr, int shmflg);
```

`shmat(shmid, NULL, 0)` 由内核选择空闲地址并请求读写权限。`SHM_RDONLY`（八进制 `010000`）改为只读，`SHM_EXEC`（`0100000`）额外请求执行权限。内核按请求检查段的权限位，缺少所需权限且没有 `CAP_IPC_OWNER` 时返回 `EACCES`。

指定地址时，`SHM_RND`（`020000`）将地址按基页向下取整，大页段的最终地址还须按大页对齐。`SHM_REMAP`（`040000`）允许替换指定区间已有的映射，要求 `shmaddr` 非空。地址对齐不符合要求，或区间已被占用且未指定 `SHM_REMAP` 时返回 `EINVAL`。

### `shmdt`

系统调用号 197。成功返回 0，失败返回 `-1`。

```c
int shmdt(const void *shmaddr);
```

传入 `shmat()` 返回的起始地址。内核解除这次附加仍然存在的全部片段。同一进程在另一个地址附加的同一段仍然有效。地址未按页对齐或找不到对应附加时返回 `EINVAL`。段在解除附加后能否继续使用，取决于[删除标记和剩余引用](../modules/sysv-shm.md#四解除附加与最终释放)。
