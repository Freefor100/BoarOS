# 虚拟内存与地址同步

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-mm.md)。该子系统的一项专题测试可用 `make test-selected-abi-riscv` 运行。

## futex

`syscall(SYS_futex, uaddr, FUTEX_WAIT_PRIVATE, expected, timeout, NULL, 0)`

原始参数为 `u32 *uaddr, int op, u32 val, const struct __kernel_timespec *utime, u32 *uaddr2, u32 val3`。

检查 uaddr 的对齐 32 位值等于 expected 时登记等待。FUTEX_WAIT_PRIVATE 以调用进程的地址空间作为键，timeout 指向相对时间或为空。其余两个参数对该命令为占位。内存中的值发生变化时返回 `EAGAIN`。超时返回 `ETIMEDOUT`，信号中断可返回 `EINTR`。`FUTEX_WAKE_PRIVATE` 的第三槽是最多唤醒数，返回实际唤醒数。掩码、重排和优先级继承操作按各命令解释参数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L655) · [Linux futex(2)](https://man7.org/linux/man-pages/man2/futex.2.html)

## set_robust_list

`syscall(SYS_set_robust_list, head, len)`

原始参数为 `struct robust_list_head *head, size_t len`。

登记当前线程的稳健快速用户空间互斥锁（Fast Userspace Mutex，futex）链表。head 指向 struct robust_list_head，len 是结构字节数。线程退出时内核据此处理仍持有的锁。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L674) · [Linux set_robust_list(2)](https://man7.org/linux/man-pages/man2/set_robust_list.2.html)

## get_robust_list

`syscall(SYS_get_robust_list, tid, &head, &len)`

原始参数为 `int pid, struct robust_list_head **head_ptr, size_t *len_ptr`。

查询 tid 对应线程的稳健锁链表地址和长度，tid 为 0 查询自身。两个指针分别接收地址和字节数，跨任务查询按权限检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L700) · [Linux get_robust_list(2)](https://man7.org/linux/man-pages/man2/get_robust_list.2.html)

## brk

两架构编号都是 214。原始系统调用接收一个完整的 64 位用户虚拟地址。参数为 0 时，内核返回当前堆末端地址。传入其它地址时，内核尝试把堆末端移到该地址。BoarOS 以字节为单位保存堆末端，在跨页时增加或撤销相应的虚拟内存区域。低于初始堆末端、超出数据段或地址空间限额、与现有映射冲突、无法分配必要内核资源时，内核保留并返回原堆末端。

```c
#define _DEFAULT_SOURCE
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

static int grow_heap_by_64_bytes(void)
{
    uintptr_t old_end = (uintptr_t)syscall(SYS_brk, (void *)0);
    uintptr_t desired_end = old_end + 64;
    uintptr_t actual_end = (uintptr_t)syscall(SYS_brk, (void *)desired_end);
    return actual_end == desired_end ? 0 : -1;
}
```

调用 `syscall(SYS_brk, (void *)desired_end)` 得到的是实际地址。使用 GNU C 库的 `int brk(void *addr)` 时，可以调用 `brk((void *)desired_end)`，库函数把结果转换成成功时的 0 或失败时的 −1，失败时把 `errno` 设为 `ENOMEM`。示例直接操作进程堆，适用于独立的系统调用测试。应用通常交由 C 库的内存分配器维护堆状态。

[BoarOS 系统调用入口](../../kernel/syscall/memory.c#L55) · [堆末端调整](../../mm/mm.c#L5810) · [Linux brk(2)](https://man7.org/linux/man-pages/man2/brk.2.html)

## munmap

`syscall(SYS_munmap, addr, length)`

原始参数为 `unsigned long addr, size_t len`。

解除从页对齐 addr 起覆盖 length 字节的映射。length 按页向上取整，成功返回 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L774) · [Linux munmap(2)](https://man7.org/linux/man-pages/man2/munmap.2.html)

## mremap

`syscall(SYS_mremap, old_addr, old_size, new_size, MREMAP_MAYMOVE, 0UL)`

原始参数为 `unsigned long addr, unsigned long old_len, unsigned long new_len, unsigned long flags, unsigned long new_addr`。

缩放 old_addr 处的映射，大小以字节计。MREMAP_MAYMOVE 允许改变映射地址，成功返回结果地址。最后一槽仅在 MREMAP_FIXED 时接收目标地址。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L779) · [Linux mremap(2)](https://man7.org/linux/man-pages/man2/mremap.2.html)

## mmap

`syscall(SYS_mmap, NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0UL)`

原始参数为 `unsigned long addr, unsigned long len, unsigned long prot, unsigned long flags, unsigned long fd, unsigned long offset`。

创建 length 字节的私有匿名映射，返回映射基址。NULL 让内核选择地址，PROT 指定位权限。该组合无文件后备，描述符为 −1，偏移为 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L784) · [Linux mmap(2)](https://man7.org/linux/man-pages/man2/mmap.2.html)

## mprotect

`syscall(SYS_mprotect, addr, length, PROT_READ)`

原始参数为 `unsigned long start, size_t len, unsigned long prot`。

把覆盖指定范围的映射保护设为只读。地址按页对齐，长度按页取整。与映射最大权限冲突时拒绝改变。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L803) · [Linux mprotect(2)](https://man7.org/linux/man-pages/man2/mprotect.2.html)

## msync

`syscall(SYS_msync, addr, length, MS_SYNC)`

原始参数为 `unsigned long start, size_t len, int flags`。

同步指定共享文件映射的修改。MS_SYNC 等待同步完成，MS_ASYNC 选择异步方式，MS_INVALIDATE 请求处理相应缓存失效条件。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L798) · [Linux msync(2)](https://man7.org/linux/man-pages/man2/msync.2.html)

## mlock

`syscall(SYS_mlock, addr, length)`

原始参数为 `unsigned long start, size_t len`。

锁住与指定字节范围相交的页面，使其保持驻留。内存锁定额度适用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L789) · [Linux mlock(2)](https://man7.org/linux/man-pages/man2/mlock.2.html)

## munlock

`syscall(SYS_munlock, addr, length)`

原始参数为 `unsigned long start, size_t len`。

解除该地址范围的页面锁定。映射继续提供原来的访问权限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L789) · [Linux munlock(2)](https://man7.org/linux/man-pages/man2/munlock.2.html)

## mlockall

`syscall(SYS_mlockall, MCL_CURRENT | MCL_FUTURE)`

原始参数为 `int flags`。

锁定当前映射，并将锁定政策应用于以后的映射。MCL_ONFAULT 可将实际锁定推迟到缺页时。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L789) · [Linux mlockall(2)](https://man7.org/linux/man-pages/man2/mlockall.2.html)

## munlockall

`syscall(SYS_munlockall)`

该入口只接收调用编号。

解除调用进程各映射的锁定和未来锁定策略。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L789) · [Linux munlockall(2)](https://man7.org/linux/man-pages/man2/munlockall.2.html)

## mincore

`syscall(SYS_mincore, addr, length, vec)`

原始参数为 `unsigned long start, size_t len, unsigned char *vec`。

查询从页对齐 addr 起各页的驻留状态。vec 每页占一个字节，最低位为 1 表示已驻留。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L792) · [Linux mincore(2)](https://man7.org/linux/man-pages/man2/mincore.2.html)

## madvise

`syscall(SYS_madvise, addr, length, MADV_DONTNEED)`

原始参数为 `unsigned long start, size_t len, int behavior`。

对地址范围应用 advice 指定的策略。本例提示内核可以撤销相关驻留页，后续访问按映射类型重新取得页面。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L795) · [Linux madvise(2)](https://man7.org/linux/man-pages/man2/madvise.2.html)

## riscv_hwprobe

`syscall(SYS_riscv_hwprobe, pairs, pair_count, cpusetsize, cpus, flags)`

原始参数为 `struct riscv_hwprobe *pairs, size_t pair_count, size_t cpusetsize, unsigned long *cpus, unsigned int flags`。

查询所选处理器的硬件能力。pairs 指向键值数组，pair_count 为数组元素数量，cpusetsize 是处理器位图缓冲区的字节数，`cpus` 指向该位图。传 `cpusetsize=0`、`cpus=NULL`、`flags=0` 查询在线核的共同能力。使用 `RISCV_HWPROBE_WHICH_CPUS` 时按输入键值筛选，并把符合条件的核写回位图。键值和匹配规则见[硬件能力探测](../modules/kernel-syscall.md#26-risc-v-硬件能力探测riscv_hwprobe258)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L911) · [Linux riscv_hwprobe(2)](https://man7.org/linux/man-pages/man2/riscv_hwprobe.2.html)

## riscv_flush_icache

`syscall(SYS_riscv_flush_icache, start, end, flags)`

原始参数为 `uintptr_t start, uintptr_t end, uintptr_t flags`。

通知内核发布可执行内存改动。传 0 同步可能运行同一地址空间的处理器，SYS_RISCV_FLUSH_ICACHE_LOCAL 请求只在调用核同步。当前实现将地址范围按整地址空间处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L236) · [Linux riscv_flush_icache(2)](https://man7.org/linux/man-pages/man2/riscv_flush_icache.2.html)

## process_vm_readv

`syscall(SYS_process_vm_readv, pid, local, liovcnt, remote, riovcnt, 0UL)`

原始参数为 `pid_t pid, const struct iovec *lvec, unsigned long liovcnt, const struct iovec *rvec, unsigned long riovcnt, unsigned long flags`。

从目标进程 pid 的 remote 向量读入调用者的 local 向量。两个计数为各自元素个数，flags 为 0，权限及部分完成按实现处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L612) · [Linux process_vm_readv(2)](https://man7.org/linux/man-pages/man2/process_vm_readv.2.html)

## process_vm_writev

`syscall(SYS_process_vm_writev, pid, local, liovcnt, remote, riovcnt, 0UL)`

原始参数为 `pid_t pid, const struct iovec *lvec, unsigned long liovcnt, const struct iovec *rvec, unsigned long riovcnt, unsigned long flags`。

把调用者 local 向量中的数据写入 pid 的 remote 向量，按目标映射权限处理，返回已搬运字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L612) · [Linux process_vm_writev(2)](https://man7.org/linux/man-pages/man2/process_vm_writev.2.html)

## userfaultfd

`syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY)`

原始参数为 `int flags`。

创建用户态缺页处理描述符。O_CLOEXEC 设置执行关闭，UFFD_USER_MODE_ONLY 选择用户态访问触发的缺页，随后通过描述符控制命令协商和登记范围。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L347) · [Linux userfaultfd(2)](https://man7.org/linux/man-pages/man2/userfaultfd.2.html)

## membarrier

`syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0)`

原始参数为 `int cmd, unsigned int flags, int cpu_id`。

返回已实现命令的位集合。私有加急屏障通过对应登记命令启用，再在适用地址空间内完成同步。示例中 flags 和 cpu_id 为 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L892) · [Linux membarrier(2)](https://man7.org/linux/man-pages/man2/membarrier.2.html)

## mlock2

`syscall(SYS_mlock2, addr, length, MLOCK_ONFAULT)`

原始参数为 `unsigned long start, size_t len, int flags`。

把范围标为锁定，已驻留页立即受保护，其余页在缺页装入时锁定。flags 为 0 时执行普通锁页。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L789) · [Linux mlock2(2)](https://man7.org/linux/man-pages/man2/mlock2.2.html)

## rseq

`syscall(SYS_rseq, &area, sizeof(area), flags, signature)`

原始参数为 `struct rseq *rseq, uint32_t rseq_len, int flags, uint32_t sig`。

为调用线程登记可重启序列区域。area 保存处理器编号和当前临界区描述，size 声明区域大小，signature 用于校验中止处理位置。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L895) · [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L344)

## memfd_secret

`syscall(SYS_memfd_secret, 0U)`

原始参数为 `unsigned int flags`。

创建秘密内存文件并返回描述符。文件按 mmap 规则映射，页面由秘密内存后备管理。flags 使用 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L904) · [Linux memfd_secret(2)](https://man7.org/linux/man-pages/man2/memfd_secret.2.html)

## futex_waitv

`syscall(SYS_futex_waitv, waiters, nr_waiters, 0U, timeout, clockid)`

原始参数为 `struct futex_waitv *waiters, unsigned int nr_futexes, unsigned int flags, struct __kernel_timespec *timeout, clockid_t clockid`。

按数组中指定的地址和值等待多个 32 位字。nr_waiters 是元素数，timeout 为指定时钟的绝对时间或为空，成功返回触发唤醒的下标。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L648) · [Linux futex_waitv(2)](https://man7.org/linux/man-pages/man2/futex_waitv.2.html)
