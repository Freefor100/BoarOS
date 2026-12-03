# 消息队列、信号量与进程间共享内存

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/ipc-namespace.md)。该子系统的一项专题测试可用 `make test-proc-sysvipc-host` 运行。

## mq_open

`syscall(SYS_mq_open, name, O_CREAT | O_RDWR, 0600, &attr)`

原始参数为 `const char *name, int oflag, umode_t mode, struct mq_attr *attr`。

按 name 打开或创建消息队列，返回描述符。mode 指定创建权限，attr 请求最大消息数和单条消息大小。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_open(2)](https://man7.org/linux/man-pages/man2/mq_open.2.html)

## mq_unlink

`syscall(SYS_mq_unlink, name)`

原始参数为 `const char *name`。

撤下名字对应的消息队列。仍有打开描述符时队列继续为这些引用提供服务。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_unlink(2)](https://man7.org/linux/man-pages/man2/mq_unlink.2.html)

## mq_timedsend

`syscall(SYS_mq_timedsend, mqdes, msg, len, prio, abs_timeout)`

原始参数为 `mqd_t mqdes, const char *msg_ptr, size_t msg_len, unsigned int msg_prio, const struct __kernel_timespec *abs_timeout`。

发送 len 字节消息及优先级 prio。队列空间不足时可以等待至实时时钟绝对期限，具体等待还取决于描述符的非阻塞标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_timedsend(2)](https://man7.org/linux/man-pages/man2/mq_timedsend.2.html)

## mq_timedreceive

`syscall(SYS_mq_timedreceive, mqdes, buf, len, &prio, abs_timeout)`

原始参数为 `mqd_t mqdes, char *msg_ptr, size_t msg_len, unsigned int *msg_prio, const struct __kernel_timespec *abs_timeout`。

接收最高优先级的消息。len 为字节容量，prio 可接收优先级，abs_timeout 指定可选的绝对期限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_timedreceive(2)](https://man7.org/linux/man-pages/man2/mq_timedreceive.2.html)

## mq_notify

`syscall(SYS_mq_notify, mqdes, &notification)`

原始参数为 `mqd_t mqdes, const struct sigevent *notification`。

登记消息到达通知。sigevent 选择通知方式，传空指针撤销由调用者持有的登记。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_notify(2)](https://man7.org/linux/man-pages/man2/mq_notify.2.html)

## mq_getsetattr

`syscall(SYS_mq_getsetattr, mqdes, &new_attr, &old_attr)`

原始参数为 `mqd_t mqdes, const struct mq_attr *mqstat, struct mq_attr *omqstat`。

查询或改变队列描述符属性。支持设置的状态由 new_attr 提供，传空指针只查询。old_attr 接收原状态及队列属性。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L254) · [Linux mq_getsetattr(2)](https://man7.org/linux/man-pages/man2/mq_getsetattr.2.html)

## msgget

`syscall(SYS_msgget, key, IPC_CREAT | 0600)`

原始参数为 `key_t key, int msgflg`。

按 key 查找或建立系统 V 消息队列。IPC_CREAT 允许创建，低位 0600 指定初始权限，返回队列编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L257) · [Linux msgget(2)](https://man7.org/linux/man-pages/man2/msgget.2.html)

## msgctl

`syscall(SYS_msgctl, msqid, IPC_STAT, &buf)`

原始参数为 `int msqid, int cmd, struct msqid_ds *buf`。

控制编号为 msqid 的消息队列。IPC_STAT 查询属性到 struct msqid_ds，IPC_SET 更新权限及队列限制，IPC_RMID 删除队列。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L257) · [Linux msgctl(2)](https://man7.org/linux/man-pages/man2/msgctl.2.html)

## msgrcv

`syscall(SYS_msgrcv, msqid, msgp, msgsz, msgtyp, IPC_NOWAIT)`

原始参数为 `int msqid, struct msgbuf *msgp, size_t msgsz, long msgtyp, int msgflg`。

按有符号 msgtyp 选择消息，msgsz 是正文容量。IPC_NOWAIT 让无匹配消息时立即失败，返回实际复制的正文长度。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L257) · [Linux msgrcv(2)](https://man7.org/linux/man-pages/man2/msgrcv.2.html)

## msgsnd

`syscall(SYS_msgsnd, msqid, msgp, msgsz, IPC_NOWAIT)`

原始参数为 `int msqid, struct msgbuf *msgp, size_t msgsz, int msgflg`。

提交 msgp 中的正数类型和 msgsz 字节正文。IPC_NOWAIT 让无法接纳时立即返回相应错误。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L257) · [Linux msgsnd(2)](https://man7.org/linux/man-pages/man2/msgsnd.2.html)

## semget

`syscall(SYS_semget, key, nsems, IPC_CREAT | 0600)`

原始参数为 `key_t key, int nsems, int semflg`。

查找或建立系统 V 信号量集合。nsems 是元素数量，返回集合编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L260) · [Linux semget(2)](https://man7.org/linux/man-pages/man2/semget.2.html)

## semctl

`syscall(SYS_semctl, semid, semnum, GETVAL, 0UL)`

原始参数为 `int semid, int semnum, int cmd, unsigned long arg`。

对集合执行控制命令。本例取得编号 semnum 的元素值，第四槽占位。SETVAL 传值，IPC_STAT 等传由命令规定的指针。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L260) · [Linux semctl(2)](https://man7.org/linux/man-pages/man2/semctl.2.html)

## semtimedop

`syscall(SYS_semtimedop, semid, ops, nsops, &timeout)`

原始参数为 `int semid, struct sembuf *sops, unsigned nsops, const struct __kernel_timespec *timeout`。

按 ops 数组提交 nsops 个信号量操作，原子应用或等待。timeout 指定相对时长，也可为空。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L260) · [Linux semtimedop(2)](https://man7.org/linux/man-pages/man2/semtimedop.2.html)

## semop

`syscall(SYS_semop, semid, ops, nsops)`

原始参数为 `int semid, struct sembuf *sops, unsigned nsops`。

按数组提交 nsops 个信号量增减或等零操作。各 sembuf 可指定 IPC_NOWAIT 或 SEM_UNDO。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L260) · [Linux semop(2)](https://man7.org/linux/man-pages/man2/semop.2.html)

## shmget

`syscall(SYS_shmget, key, size, IPC_CREAT | 0600)`

原始参数为 `key_t key, size_t size, int flag`。

查找或建立系统 V 共享内存段。size 为字节数，创建标志及权限由 shmflg 设置，返回段编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L263) · [Linux shmget(2)](https://man7.org/linux/man-pages/man2/shmget.2.html)

## shmctl

`syscall(SYS_shmctl, shmid, IPC_STAT, &buf)`

原始参数为 `int shmid, int cmd, struct shmid_ds *buf`。

查询共享内存段属性。本例把属性写入 shmid_ds，IPC_SET 和 IPC_RMID 分别更新属性和撤销段编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L268) · [Linux shmctl(2)](https://man7.org/linux/man-pages/man2/shmctl.2.html)

## shmat

`syscall(SYS_shmat, shmid, NULL, SHM_RDONLY)`

原始参数为 `int shmid, char *shmaddr, int shmflg`。

把共享内存段映射到调用进程。NULL 让内核选择地址，SHM_RDONLY 请求只读，返回映射地址。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L273) · [Linux shmat(2)](https://man7.org/linux/man-pages/man2/shmat.2.html)

## shmdt

`syscall(SYS_shmdt, shmaddr)`

原始参数为 `char *shmaddr`。

解除以 shmaddr 为返回地址的共享内存附着，归还该映射持有的引用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L278) · [Linux shmdt(2)](https://man7.org/linux/man-pages/man2/shmdt.2.html)
