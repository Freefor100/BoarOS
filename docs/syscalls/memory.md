# 虚拟内存与地址同步

本页说明 BoarOS 在虚拟内存区间管理、内存映射与保护、物理锁定与驻留探查、跨进程内存建议与拷贝、用户态同步原语（`futex` / `futex2` / `rseq` / `membarrier`）、`userfaultfd`、秘密内存、AArch64 受保护控制栈（Guarded Control Stack，GCS）以及 RISC-V 专用探测和指令缓存同步接口方面的 **32 个**系统调用。

另见 [内存管理模块](../modules/kernel-mm.md)、[虚拟内存区域（Virtual Memory Area，VMA）与缺页](../modules/kernel-vma.md)、[AArch64 扩展手册](../modules/aarch64-extensions.md) 与 [系统调用索引](../syscalls.md)。其中 `riscv_hwprobe(258)` 与 `riscv_flush_icache(259)` 为 **RV64 独有**，`map_shadow_stack(453)` 为 **AArch64 独有**。下文 `-EINVAL` 等负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（例如多数返回 `-1` 并置 `errno`，`mmap` 返回 `MAP_FAILED`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

---

## AArch64 带标签地址

处理器配置了最高字节忽略（Top Byte Ignore，TBI），用户态访存可以在地址的第 63 至 56 位携带标签。`mprotect`、`munmap`、`madvise`、`msync`、`mincore`、`mlock`、`mlock2`、`munlock` 以及 `mremap` 的源地址也接受带标签的地址，内核按去掉标签的地址处理现有映射。`brk` 的新堆顶、`mmap` 的固定地址和 `mremap` 的固定目的地址须用无标签地址。`mincore` 的结果缓冲区仍按普通用户缓冲区校验。

系统调用缓冲区的标签由线程级应用二进制接口（Application Binary Interface，ABI）控制。线程可用 `prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0, 0, 0)` 启用，用 `PR_GET_TAGGED_ADDR_CTRL` 查询。新线程和子进程继承调用线程当时的设置，执行新程序后恢复关闭。`/proc/sys/abi/tagged_addr_disabled` 设为 `1` 时禁止再次启用，已启用的线程仍可继续使用。调试器可通过 `NT_ARM_TAGGED_ADDR_CTRL` 读取和恢复该设置，核心转储也保存相同状态。

线程启用后，内核在访问缓冲区时检查去掉标签后的地址。异步输入输出在导入缓冲区时完成检查，文件工作线程可直接使用已导入的地址。`process_vm_readv` 和 `process_vm_writev` 按调用线程的设置校验本地向量，远端向量按目标地址空间的无标签地址解析。`userfaultfd` 接受带标签的 `ioctl` 参数结构指针。结构中的故障范围与 `UFFDIO_COPY` 的源、目标地址须用无标签值。

## AArch64 内存标记扩展

内存标记扩展（Memory Tagging Extension，MTE）为物理内存的每个 16 字节单元保存一个 4 位分配标签。应用可用 `getauxval(AT_HWCAP2)` 检查 `HWCAP2_MTE`。硬件可用时，应用可用 `mmap` 或 `mprotect` 的 `PROT_MTE` 在匿名映射和支持标记的内存文件映射上启用标签。首次映射时分配标签清零，共享映射共享标签，私有写时复制保留原有标签。为已有映射启用 MTE 后，后续 `mprotect` 仍会保留该属性。硬件未提供此能力时，`mmap` 忽略 `PROT_MTE`，`mprotect` 返回 `EINVAL`。

`PR_SET_TAGGED_ADDR_CTRL` 接受 `PR_MTE_TCF_NONE`、`PR_MTE_TCF_SYNC` 和 `PR_MTE_TCF_ASYNC`。同步错误阻止该次访问，并发送 `SIGSEGV` 和 `SEGV_MTESERR`。异步错误允许该次访问完成，稍后发送 `SIGSEGV` 和 `SEGV_MTEAERR`，其 `si_addr` 为零。支持第三版内存标记的处理器还可执行非对称检查，读错误同步交付，写错误异步交付。

线程同时请求同步和异步时，内核按执行核的偏好选择模式。系统文件系统（sysfs）的 `/sys/devices/system/cpu/cpu<N>/mte_tcf_preferred` 可读取该核的偏好。具有文件写权限的进程可写入 `async`、`sync` 或 `asymm`，默认值为 `async`。写入新偏好后，内核在调度线程或线程重新设置控制字时应用该偏好。硬件只支持第二版内存标记时写入 `asymm` 返回 `EINVAL`。只申请一种检查模式的线程继续使用其申请的模式。`PR_GET_TAGGED_ADDR_CTRL` 始终返回线程申请的模式位。

`PR_MTE_TAG_MASK` 指定 `IRG` 可以生成的标签。`fork` 和 `clone` 继承线程设置，`exec` 恢复默认设置。信号处理函数进入时会启用标签检查，信号返回恢复被中断时的标签检查覆盖状态。

内核直接通过用户虚拟地址执行需要同步检查的拷贝时，使用指针的逻辑标签，检查失败返回 `EFAULT`。同步模式检查读写，非对称模式只检查读。通过内核物理页借用或异步工作线程执行的拷贝仍按各自的访问路径工作。调试器和核心转储可以读取线程控制字，调试器也可恢复它。

### 调试器和核心转储

调试器可对已经停驻且有权访问的线程调用 `ptrace(request, tid, addr, &iov)`。请求 `PTRACE_PEEKMTETAGS` 读取分配标签，`PTRACE_POKEMTETAGS` 写入分配标签。内核将目标地址 `addr` 向下对齐到 16 字节。调试器的 `iov_base` 缓冲区每字节存一个标签，写入时使用低四位。成功时，`iov_len` 更新为实际转移的标签数，跨页访问遇到不可访问的范围时可以只完成前缀。尚未转移任何标签时，目标范围不可访问或未启用标记返回 `EIO`，调试器缓冲区不可访问返回 `EFAULT`。私有映射需要写时复制时，目标线程先取得私有页，再修改标签。

核心转储使用可执行与可链接格式（Executable and Linkable Format，ELF）的 `PT_AARCH64_MEMTAG_MTE` 程序段记录标签。每个带标记的内存段关联一个标签段，标签段继承该段的转储筛选结果。两个相邻标签依次写入同一字节的低四位和高四位，4 KiB 数据页对应 128 字节标签。未驻留的页按零标签表示。被 `MADV_DONTDUMP` 排除的段仍有头部，标签数据长度为零。

## `futex`

- **编号与原型**：RV64 / LA64 / AArch64 `98`（[kernel/sched/futex.c](../../kernel/sched/futex.c)与 [kernel/sched/futex_pi.c](../../kernel/sched/futex_pi.c)）
  ```c
  /* 无通用 C 库封装，用户态通过 syscall(2) 发起 */
  long ret = syscall(SYS_futex, uaddr, FUTEX_WAIT | FUTEX_PRIVATE_FLAG, expected, &ts, NULL, 0);
  ```
- **参数与支持范围**：
  - 修饰位：`FUTEX_PRIVATE_FLAG(128)`（进程内私有，支持所有操作）；`FUTEX_CLOCK_REALTIME(256)`（切换绝对超时为 `CLOCK_REALTIME`，**仅允许配合 `FUTEX_WAIT_BITSET(9)` 与 `FUTEX_LOCK_PI2(13)`**，其余命令携带返 **`-ENOSYS`**）。
  - 支持操作码 `op & ~(128|256)`：`WAIT(0)`、`WAKE(1)`、`REQUEUE(3)`、`CMP_REQUEUE(4)`、`WAKE_OP(5，支持 op 0..4、cmp 0..5，超出返 -ENOSYS)`、`LOCK_PI(6)`、`UNLOCK_PI(7)`、`TRYLOCK_PI(8)`、`WAIT_BITSET(9)`、`WAKE_BITSET(10)`、`WAIT_REQUEUE_PI(11)`、`CMP_REQUEUE_PI(12)`、`LOCK_PI2(13)`。PI 路径支持死锁环检测（深度上限 1024 返 `-EDEADLK`）。
  - **不支持**：过时 `FUTEX_FD(2)` 与 `> 13` 返回 **`-ENOSYS`**；非 4 字节对齐返 `-EINVAL`。

## `set_robust_list`

- **编号与原型**：RV64 / LA64 / AArch64 `99`（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  long set_robust_list(struct robust_list_head *head, size_t len);
  ```
- **支持范围与限制**：64 位 ABI 强制要求 `len == 24`（`3 * sizeof(uint64_t)`，否则 `-EINVAL`）。线程退出时内核沿链表扫描至多 `2048` 项，自动置 `FUTEX_OWNER_DIED` 并唤醒普通或 PI 锁等待者。

## `get_robust_list`

- **编号与原型**：RV64 / LA64 / AArch64 `100`（[kernel/syscall/process.c](../../kernel/syscall/process.c)）
  ```c
  long get_robust_list(int pid, struct robust_list_head **head_ptr, size_t *len_ptr);
  ```
- **支持范围与限制**：`pid == 0` 查询自身，`pid > 0` 按活动命名空间查找并校验 ptrace 权限（无权 `-EPERM`，未找到 `-ESRCH`），固定向 `*len_ptr` 写回 `24`。

## `brk`

- **编号与原型**：RV64 / LA64 / AArch64 `214`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  /* 原始系统调用：成功或失败均返回当前 64 位堆顶虚地址（非 0/-1） */
  unsigned long cur = (unsigned long)syscall(SYS_brk, 0);
  unsigned long next = (unsigned long)syscall(SYS_brk, cur + 4096);
  /* 区别于标准 C 库封装：int brk(void *addr); 成功返回 0，失败返回 -1 并置 errno=ENOMEM */
  ```
- **支持范围与限制**：按字节维护 `current_brk`，仅跨页变更时增删 `KERNEL_VMA_ROLE_HEAP` 匿名零页 VMA；若 `addr < start_brk`、超 `brk_limit`、超 `RLIMIT_DATA`/`RLIMIT_AS`/`RLIMIT_MEMLOCK` 或撞到已有 VMA 则保持原值不变并返回当前 `brk`（区别于部分旧测例或包装层将其截断为 `int` 后丢失高 32 位的错误用法）。

## `munmap`

- **编号与原型**：RV64 / LA64 / AArch64 `215`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  int munmap(void *addr, size_t length);
  ```
- **支持范围与限制**：`addr` 须页对齐、`length > 0` 且区间不超出用户虚拟地址上限（否则 `-EINVAL`）；允许跨越未映射空洞或裁剪已有 VMA 边界。

## `mremap`

- **编号与原型**：RV64 / LA64 / AArch64 `216`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  void *mremap(void *old_address, size_t old_size, size_t new_size,
               int flags, ... /* void *new_address */);
  ```
- **参数与限制**：`flags`（合法位 `0..7`）支持 `MREMAP_MAYMOVE(1)`、`FIXED(2，须配合 MAYMOVE)` 与 `DONTUNMAP(4，须等长且配合 MAYMOVE)`。**仅限 `MMAP`、`HUGETLB_FILE` 与特定 `SYSV_SHM` 区域**；**不支持多 VMA 组合的等长 `MREMAP_FIXED` 搬移与 `ELF_PRIVATE` VMA（返回 `-EOPNOTSUPP`）**；搬移后目的地清除 `userfaultfd` 注册。

## `mmap`

- **编号与原型**：RV64 / LA64 / AArch64 `222`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  void *mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
  ```
- **参数与支持范围**：
  - `prot`：`PROT_NONE(0)` 或 `PROT_READ(1)`、`WRITE(2)`、`EXEC(4)` 组合；AArch64 另支持 `PROT_BTI(0x10)`（分支目标识别）与 `PROT_MTE(0x20)`（内存标记扩展）（含其它位 `-EINVAL`；遵循 `READ_IMPLIES_EXEC` 人格）。
  - `flags` 类型：`MAP_SHARED(1)`、`PRIVATE(2)`、`SHARED_VALIDATE(3，禁匿名、未知修饰位返 -EOPNOTSUPP)`；修饰位：`FIXED(0x10)`、`FIXED_NOREPLACE(0x100000)`、`ANONYMOUS(0x20)`、`GROWSDOWN(0x100)`、`DENYWRITE(0x800)`、`EXECUTABLE(0x1000)`、`LOCKED(0x2000)`、`NORESERVE(0x4000)`、`POPULATE(0x8000)`、`NONBLOCK(0x10000)`、`STACK(0x20000)` 与 `HUGETLB(0x40000，仅 0 或默认大页阶)`。
  - `mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_DROPPABLE | MAP_ANONYMOUS, -1, 0)` 申请可丢弃的私有匿名内存。`MAP_DROPPABLE`（0x08）是独立的映射类型。内存紧张时，内核可以收回未锁定且没有其他人持有的页，再次访问时得到零页。子进程继承地址范围并从零页开始。这些页排除在核心转储之外。与 `MAP_LOCKED`、`MAP_HUGETLB` 或 `MAP_GROWSDOWN` 组合，以及对该范围请求 `MADV_KEEPONFORK` 或 `MADV_DODUMP` 都会返回 `EINVAL`。
  - `fd` 后备支持常规文件、`/dev/zero`、大页文件、`memfd_secret`、`io_uring`、`bpf` 数组与 `AF_PACKET` 环形区（其它类型返 `-ENODEV`；特殊对象需 `MAP_SHARED` 且除 `secretmem` 外禁用 `PROT_EXEC`）。

## `map_shadow_stack`

- **编号与原型**：**仅 AArch64 `453`**（[kernel/syscall/memory.c](../../kernel/syscall/memory.c) 与 [arch/aarch64/gcs.c](../../arch/aarch64/gcs.c)）
  ```c
  /* 无标准 C 库封装；返回受保护控制栈（GCS）私有映射首地址，可用 munmap 释放 */
  void *stack = (void *)syscall(SYS_map_shadow_stack, addr, size, flags);
  ```
- **参数与支持范围**：
  - `addr` 为 `0` 时由内核自动选址，并在低地址一侧保留 1 页未映射保护页；非零地址须页对齐，区间已有映射返回 `-EEXIST`。
  - `size` 以字节计，至少 `16` 且须为 `8` 的倍数；映射长度向上取整至页，溢出返回 `-EOVERFLOW`，超出用户地址空间返回 `-ENOMEM`。
  - `flags`：`SHADOW_STACK_SET_TOKEN(1)` 在距请求末端 `8` 字节处初始化栈切换令牌；同时指定 `SHADOW_STACK_SET_MARKER(2)` 时令牌移至距末端 `16` 字节处且末 `8` 字节清零；仅指定标记时全页清零。未知标志、未对齐地址或无效长度返回 `-EINVAL`。
  - 专用页允许普通读但拒绝普通写与跨进程普通写；可用 `mprotect(PROT_NONE)` 撤权，请求执行权返回 `-EINVAL`；处理器缺少受保护控制栈（Guarded Control Stack，GCS）扩展时返回 `-EOPNOTSUPP`。
- **线程启用与调试**：映射与启用解耦——线程经 `prctl` 的 `PR_SET_SHADOW_STACK_STATUS(75)`、`PR_GET_SHADOW_STACK_STATUS(74)` 与 `PR_LOCK_SHADOW_STACK_STATUS(76)` 管理控制栈模式（改动已锁定位返回 `-EBUSY`，关闭后再次启用返回 `-EINVAL`）。详见 [Linux AArch64 控制栈接口](https://docs.kernel.org/arch/arm64/gcs.html)。

### 控制栈调试与核心转储

有跟踪权限的调试器可对停驻线程调用 `ptrace(PTRACE_GETREGSET / PTRACE_SETREGSET, tid, NT_ARM_GCS, &iov)`。`NT_ARM_GCS(0x410)` 依次传输 3 个 64 位字段（启用位、锁定位、控制栈指针 `GCSPR_EL0`），缓冲区以 8 字节为单位、成功时 `iov_len` 截断至至多 24 字节；锁定位保留低 32 位。核心转储为每个线程写入同格式记录；缺少 GCS 的处理器调试请求返回 `-EINVAL` 且核心转储省略该记录。

## `mprotect`

- **编号与原型**：RV64 / LA64 / AArch64 `226`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c) 与 [mm/mm.c](../../mm/mm.c)）
  ```c
  int mprotect(void *addr, size_t len, int prot);
  ```
- **支持范围与限制**：支持 `PROT_NONE(0)`、`READ(1)`、`WRITE(2)`、`EXEC(4)` 与 `PROT_GROWSDOWN(0x01000000，需目标 VMA 具备 GROWSDOWN)`；AArch64 另支持 `PROT_BTI(0x10)`（分支目标识别）与 `PROT_MTE(0x20)`（内存标记扩展）。`PROT_GROWSUP` 等未知位返 `-EINVAL`，越过最大权限返 `-EACCES`，含空洞返 `-ENOMEM`。

## `msync`

- **编号与原型**：RV64 / LA64 / AArch64 `227`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  int msync(void *addr, size_t length, int flags);
  ```
- **支持范围与限制**：支持 `MS_ASYNC(1)`、`MS_INVALIDATE(2)` 与 `MS_SYNC(4)`（互斥 `ASYNC | SYNC` 返 `-EINVAL`）；`MS_INVALIDATE` 遇锁定页返 `-EBUSY`，范围含未映射空洞返 `-ENOMEM`。

## `mlock`

- **编号与原型**：RV64 / LA64 / AArch64 `228`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  int mlock(const void *addr, size_t len);
  ```
- **支持范围与限制**：将区间内所有覆盖页面立即缺页装入并物理锁定；受 `RLIMIT_MEMLOCK` 配额约束（为 `0` 且无 `CAP_IPC_LOCK` 返 `-EPERM`，超额返 `-ENOMEM`）。

## `munlock`

- **编号与原型**：RV64 / LA64 / AArch64 `229`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)）
  ```c
  int munlock(const void *addr, size_t len);
  ```
- **支持范围与限制**：解除区间内存物理锁定标记并释放对应 `RLIMIT_MEMLOCK` 记账。

## `mlockall`

- **编号与原型**：RV64 / LA64 / AArch64 `230`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)）
  ```c
  int mlockall(int flags);
  ```
- **支持范围与限制**：`flags` 须非零且仅包含 `MCL_CURRENT(1)`、`MCL_FUTURE(2)`、`MCL_ONFAULT(4)`（并至少置入 `CURRENT` 或 `FUTURE`），否则 `-EINVAL`；受 `RLIMIT_MEMLOCK` 限制。

## `munlockall`

- **编号与原型**：RV64 / LA64 / AArch64 `231`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)）
  ```c
  int munlockall(void);
  ```
- **支持范围与限制**：清除进程全部已锁定区域与未来锁定标志。

## `mincore`

- **编号与原型**：RV64 / LA64 / AArch64 `232`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)）
  ```c
  int mincore(void *addr, size_t length, unsigned char *vec);
  ```
调用 `mincore(addr, length, vec)` 时，`addr` 必须按页对齐。内核为每个基页写入一个字节，最低位为 1 表示查询时数据驻留。内核检查页表、大页、内存对象、文件缓存和交换缓存。即使当前进程尚未重新建立页表项，只要对应页仍在交换缓存中，也可以报告驻留。查询不会为了检查而从磁盘读入该页。范围内有未映射的空洞时返回 `ENOMEM`。

## `swapon`

三架构编号均为 224。调用 `int swapon(const char *path, int flags)` 时，内核要求调用者具备系统管理能力 `CAP_SYS_ADMIN`，再按调用者的挂载视图查找设备。例如，若 `/dev/vdb` 是已经用 `mkswap` 初始化的专用交换盘，`swapon("/dev/vdb", 0)` 会独占设备并读取第一页。内核检查第 1 版格式的 `SWAPSPACE2` 标记、末页编号与坏页表。制盘页大小须与内核基页大小一致。页头与坏页均从容量中扣除。

管理员也可以在 ext2、ext3、ext4 或 FAT32 上使用普通文件。例如，先为 `/swapfile` 分配实际磁盘空间、限制文件访问权限并写入交换区头，再调用 `swapon("/swapfile", SWAP_FLAG_PREFER | 7)`。其中 `SWAP_FLAG_PREFER` 表示由调用者指定优先级，低 15 位给出优先级数值。内核优先使用数值较高且有空槽的交换区。成功返回 0，设备或文件的路径、容量、已用量和优先级可从 `/proc/swaps` 读取。

- 交换区最多同时启用 31 个，超过上限返回 `EPERM`。同一个文件即使通过另一个硬链接再次启用，也返回 `EBUSY`。
- 检查文件布局时，内核拒绝含空洞的稀疏文件。只用 `ftruncate()` 增大文件长度并不能为每一页准备磁盘块。文件系统缺少磁盘映射、交换区头无效或没有可用槽时返回 `EINVAL`。
- 当前要求在启用前关闭其他写入者并解除已有文件映射，否则返回 `EBUSY`。启用后，内核阻止新的写打开、截断、删除和改名。设备丢弃提示 `SWAP_FLAG_DISCARD` 及其两个子选项尚未实现，返回 `EOPNOTSUPP`。

## `swapoff`

三架构编号均为 225。`int swapoff(const char *path)` 同样要求 `CAP_SYS_ADMIN`。例如，`swapoff("/swapfile")` 停止分配该文件的交换槽，将有效页面读回各自的地址空间。其他交换区仍可使用。全部槽归还后，内核释放对文件和挂载的引用，或者解除对专用设备的独占，随后返回 0。

指定对象没有启用交换时返回 `EINVAL`。设备正在换出或另一调用正在停用该交换区时返回 `EBUSY`。若内存不足或设备读取失败，内核恢复该交换区的使用，已经读回的页留在内存中，未读回的页仍由原交换槽保存。

## `madvise`

- **编号与原型**：RV64 / LA64 / AArch64 `233`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)与 [mm/mm.c](../../mm/mm.c)）
  ```c
  int madvise(void *addr, size_t length, int advice);
  ```

起始地址须按基页对齐，长度向上取整到基页边界。范围包含未映射的空洞时，内核仍会处理空洞两侧的映射，最后返回 `ENOMEM`。建议编号无效、起始地址未对齐或区间溢出时返回 `EINVAL`。长度为零时仍检查编号和起始地址。

| 建议的用途 | 支持的 `MADV_` 常量及编号 |
| --- | --- |
| 访问模式与预读 | `NORMAL(0)`、`RANDOM(1)`、`SEQUENTIAL(2)`、`WILLNEED(3)` |
| 撤销驻留页或打洞 | `DONTNEED(4)`、`FREE(8)`、`REMOVE(9)`、`DONTNEED_LOCKED(24)` |
| 子进程继承和核心转储 | `DONTFORK(10)`、`DOFORK(11)`、`DONTDUMP(16)`、`DODUMP(17)`、`WIPEONFORK(18)`、`KEEPONFORK(19)` |
| 透明大页 | `HUGEPAGE(14)`、`NOHUGEPAGE(15)`、`COLLAPSE(25)` |
| 优先回收和换出 | `COLD(20)`、`PAGEOUT(21)` |
| 预先建立页表项 | `POPULATE_READ(22)`、`POPULATE_WRITE(23)` |

`MADV_COLD` 告知内核应用近期不打算使用这些页面。内核保留映射和数据，调整[后续回收顺序](../modules/kernel-mm.md#冷页和主动换出)。`MADV_PAGEOUT` 则在启用交换区后尝试直接换出私有匿名页、共享匿名页和 System V 共享内存的基页。两条建议遇到锁定区域或原生大页都返回 `EINVAL`。应用可通过 `mincore()` 检查建议范围内各页是否仍然驻留。

`MADV_DONTNEED_LOCKED` 允许应用在已锁定的区域上执行 `MADV_DONTNEED`，保留区域的锁定属性和锁页额度。丢弃私有匿名页后，再次访问会得到零页。共享映射保留后备对象的数据。原生大页要求起点按大页对齐，只处理范围内的完整大页。

`MADV_MERGEABLE(12)`、`MADV_UNMERGEABLE(13)`、`MADV_HWPOISON(100)` 和 `MADV_SOFT_OFFLINE(101)` 暂不支持，返回 `EINVAL`。

## `process_madvise`

RISC-V、LoongArch 和 AArch64 均使用系统调用号 `440`。[系统调用入口](../../kernel/syscall/process_vm.c)导入调用者提供的地址向量，按顺序向同一个目标地址空间提交内存建议。

```c
ssize_t process_madvise(int pidfd, const struct iovec *vec, size_t vlen,
                        int advice, unsigned int flags);
```

进程文件描述符（Process File Descriptor，pidfd）由 [`pidfd_open`](process.md#pidfd_open) 等接口取得。`PIDFD_SELF_THREAD`（−10000）指定调用线程，`PIDFD_SELF_THREAD_GROUP`（−10001）指定其线程组。`flags` 必须为零，向量元素数 `vlen` 最多为 1024。无效描述符返回 `EBADF`，目标已退出或没有可用地址空间时返回 `ESRCH`。

- 目标与调用者共享地址空间时，支持上表中的全部建议。
- 目标地址空间不同时，内核先按调用者的文件系统凭据检查读取权限。拥有 `CAP_PERFMON` 或 `CAP_SYS_ADMIN` 能力也可通过此检查。读取权限不足返回 `EACCES`。只允许 `MADV_COLD`、`MADV_PAGEOUT`、`MADV_WILLNEED` 和 `MADV_COLLAPSE`，其他建议返回 `EINVAL`。调用者还须在初始用户命名空间具有 `CAP_SYS_NICE` 能力，否则返回 `EPERM`。

内核先校验整个向量的长度和用户地址范围，再按各元素处理目标映射。向量不可读或地址超出用户空间范围时返回 `EFAULT`。返回值累计完整处理的元素字节数，按导入后的长度计算，不计入页面对齐产生的额外字节。若第一段长度为 3 字节且成功，第二段起点未对齐，调用返回 3。尚未完成任何字节时直接返回错误。空向量仍须通过目标身份、建议和权限检查。

## `riscv_hwprobe`

- **编号与原型**：**仅 RV64 `258`** / LA64 无编号（[arch/riscv/hwprobe.c](../../arch/riscv/hwprobe.c)）
  ```c
  struct riscv_hwprobe pairs[] = { { RISCV_HWPROBE_KEY_IMA_EXT_0, 0 } };
  long ret = syscall(SYS_riscv_hwprobe, pairs, 1, 0, NULL, 0U);
  ```
- **支持范围与限制**：支持 `flags = 0` 与 `RISCV_HWPROBE_WHICH_CPUS(1)`；支持键 `0..10`（`MVENDORID`/`MARCHID`/`MIMPID`、`BASE_BEHAVIOR`、`IMA_EXT_0(FD/C/V/Zba/Zbb/Zbs/Zicboz)`、`CPUPERF_0`、`ZICBOZ_BLOCK_SIZE(64)`、`HIGHEST_VIRT_ADDRESS`、`TIME_CSR_FREQ`、`MISALIGNED_SCALAR_PERF` 与 `MISALIGNED_VECTOR_PERF`）；其余未知键返回 `key = -1`。

## `riscv_flush_icache`

- **编号与原型**：**仅 RV64 `259`** / LA64 无编号（[mm/mm.c](../../mm/mm.c)）
  ```c
  long ret = syscall(SYS_riscv_flush_icache, start, end, 0UL /* 或 SYS_RISCV_FLUSH_ICACHE_LOCAL */);
  ```
- **支持范围与限制**：`flags` 支持 `0`（向同地址空间核发核间同步）或 `SYS_RISCV_FLUSH_ICACHE_LOCAL(1)`（仅刷本核并推进代次惰性同步其余核），其余位返 `-EINVAL`；当前忽略 `start`/`end` 始终刷新全地址空间。

## `process_vm_readv`

- **编号与原型**：RV64 / LA64 / AArch64 `270`（[kernel/syscall/process_vm.c](../../kernel/syscall/process_vm.c)）
  ```c
  ssize_t process_vm_readv(pid_t pid, const struct iovec *local_iov, unsigned long liovcnt,
                           const struct iovec *remote_iov, unsigned long riovcnt, unsigned long flags);
  ```
- **支持范围与限制**：`flags` 须为 `0`，两侧向量各至多 `1024` 项，执行 ptrace 权限检查，跨地址空间逐页安全拷贝并返回已完成字节数。

## `process_vm_writev`

- **编号与原型**：RV64 / LA64 / AArch64 `271`（[kernel/syscall/process_vm.c](../../kernel/syscall/process_vm.c)）
  ```c
  ssize_t process_vm_writev(pid_t pid, const struct iovec *local_iov, unsigned long liovcnt,
                            const struct iovec *remote_iov, unsigned long riovcnt, unsigned long flags);
  ```
- **支持范围与限制**：`flags` 须为 `0`，校验 ptrace 权限并按目标页写入权限/写时复制安全写入。

## `userfaultfd`

- **编号与原型**：RV64 / LA64 / AArch64 `282`（[mm/userfaultfd.c](../../mm/userfaultfd.c)）
  ```c
  long uffd = syscall(SYS_userfaultfd, O_CLOEXEC | O_NONBLOCK | UFFD_USER_MODE_ONLY);
  ```
- **支持范围与限制**：`flags` 支持 `UFFD_USER_MODE_ONLY(1)`（省略时需 `CAP_SYS_PTRACE`）、`O_NONBLOCK`、`O_CLOEXEC`。`ioctl` 仅支持 `UFFDIO_API`（`features` 须为 `0`）、`REGISTER`（仅 **`UFFDIO_REGISTER_MODE_MISSING`**）、`UNREGISTER`、`WAKE`、`COPY` 与 `ZEROPAGE`；不支持写保护（WP）、Minor 与 Continue，事件流仅产出 `UFFD_EVENT_PAGEFAULT`。

## `membarrier`

- **编号与原型**：RV64 / LA64 / AArch64 `283`（[kernel/syscall/membarrier.c](../../kernel/syscall/membarrier.c)）
  ```c
  long mask = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0U, 0);
  long ret  = syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0U, 0);
  ```
- **支持范围与限制**：`QUERY(0)` 返回位图 `0x39f`：支持 `GLOBAL(1)`、`GLOBAL_EXPEDITED(2)`/`REGISTER(4)`、`PRIVATE_EXPEDITED(8)`/`REGISTER(16)`、`PRIVATE_EXPEDITED_RSEQ(128)`/`REGISTER(256)` 与 `GET_REGISTRATIONS(512)`（`FLAG_CPU(1)` 仅配合 `RSEQ`）。**不支持 `SYNC_CORE(32/64)`（返 `-EINVAL`）**；未预先注册私有屏障执行返 `-EPERM`。

## `mlock2`

- **编号与原型**：RV64 / LA64 / AArch64 `284`（[kernel/syscall/memory.c](../../kernel/syscall/memory.c)）
  ```c
  int mlock2(const void *addr, size_t len, unsigned int flags);
  ```
- **支持范围与限制**：`flags` 仅支持 `0`（等价 `mlock`）与 `MLOCK_ONFAULT(1)`（仅标记而不立即预填充未驻留页），未知位返 `-EINVAL`。

## `rseq`

- **编号与原型**：RV64 / LA64 / AArch64 `293`（[kernel/syscall/rseq.c](../../kernel/syscall/rseq.c)）
  ```c
  long ret = syscall(SYS_rseq, rseq_ptr, 32U, 0 /* 或 RSEQ_FLAG_UNREGISTER */, sig);
  ```
- **支持范围与限制**：仅支持固定 `32` 字节对齐 `struct rseq`（`rseq_len == 32`，不支持扩展尺寸）与 `flags = 0 / RSEQ_FLAG_UNREGISTER(1)`，自动在核切换/信号投递时更新 `cpu_id`/`cpu_id_start` 并检验 `rseq_cs` 中止签名 `sig`。

## `memfd_secret`

- **编号与原型**：RV64 / LA64 / AArch64 `447`（[mm/secretmem.c](../../mm/secretmem.c)）
  ```c
  /* 无标准 C 库包装；flags 接收文件打开标志 O_CLOEXEC(02000000)，而非描述符标志 FD_CLOEXEC(1) */
  long fd = syscall(SYS_memfd_secret, O_CLOEXEC);
  ```
- **支持范围与限制**：`flags` 仅接受 `0` 或 **`O_CLOEXEC`（八进制 `02000000`）**，内核据此在安装描述符时置位 `FD_CLOEXEC`；若误传 `FD_CLOEXEC(1)` 或其它位则返回 **`-EINVAL`**。若直映隔离支持未激活返回 **`-ENOSYS`**；页面从内核线性直映移除、受 `RLIMIT_MEMLOCK` 配额管控、释放清零且仅允许 `MAP_SHARED` 映射（允许 `PROT_EXEC`）。

## `futex_waitv`

- **编号与原型**：RV64 / LA64 / AArch64 `449`（[kernel/sched/futex_waitv.c](../../kernel/sched/futex_waitv.c)）
  ```c
  /* 同时支持进程间共享等待（FUTEX_32）与进程内私有等待（FUTEX_32 | FUTEX_PRIVATE_FLAG） */
  struct futex_waitv w = { .val = expected, .uaddr = (uintptr_t)addr, .flags = FUTEX_32 /* 可选 | FUTEX_PRIVATE_FLAG */, .__reserved = 0 };
  long idx = syscall(SYS_futex_waitv, &w, 1U, 0U, &abs_ts, CLOCK_MONOTONIC);
  ```
- **支持范围与限制**：允许同时等待 `1..128` 项（`flags` 须为 `0`，可选 `CLOCK_REALTIME(0)` 或 `CLOCK_MONOTONIC(1)` 绝对超时）。每一项 `struct futex_waitv` 必须以 `FUTEX_32(2)` 指定 32 位字宽（`__reserved == 0`），并可按需附加 **`FUTEX_PRIVATE_FLAG(0x80)`**：**内核同时支持共享（不置 `FUTEX_PRIVATE_FLAG`）与私有（置 `FUTEX_PRIVATE_FLAG`）的 32 位等待**；非 32 位字宽或未定义位返回 `-EINVAL`，NUMA/MPOL 扩展位（`0x0c`）返回 **`-EOPNOTSUPP`**。

## `futex_wake`

- **编号与原型**：RV64 / LA64 / AArch64 `454`（[kernel/sched/futex.c](../../kernel/sched/futex.c)）
  ```c
  long woken = syscall(SYS_futex_wake, uaddr, mask, nr, flags);
  ```
- **支持范围与限制**：唤醒登记掩码与 `mask` 相交的等待者并返回实际唤醒数；先校验 `uaddr` 等待键，`nr == 0` 返回 `0`。地址须 4 字节对齐，掩码须为非零 32 位值。

## `futex_wait`

- **编号与原型**：RV64 / LA64 / AArch64 `455`（[kernel/sched/futex.c](../../kernel/sched/futex.c)）
  ```c
  long ret = syscall(SYS_futex_wait, uaddr, val, mask, flags, timeout, clockid);
  ```
- **支持范围与限制**：原子比较 32 位字是否等于 `val` 并登记掩码等待，不等返回 `-EAGAIN`；可选传入 `CLOCK_MONOTONIC` 或 `CLOCK_REALTIME` 绝对期限（超时返回 `-ETIMEDOUT`），信号中断返回 `-EINTR`（带 `SA_RESTART` 时重启并重比）。地址须 4 字节对齐，`val` 须落在 32 位范围，掩码须为非零 32 位值。

## `futex_requeue`

- **编号与原型**：RV64 / LA64 / AArch64 `456`（[kernel/sched/futex.c](../../kernel/sched/futex.c)）
  ```c
  /* waiters[0] 为源字描述符，waiters[1] 为目标字描述符 */
  long total = syscall(SYS_futex_requeue, waiters, 0U, nr_wake, nr_requeue);
  ```
- **支持范围与限制**：两项 `struct futex_waitv` 标志须一致且保留位为零；源字不等于 `waiters[0].val` 返回 `-EAGAIN`；成功返回实际唤醒与转移的总等待者数，两数量均须非负。
- **三个 `futex2` 入口的公共标志**：均支持 `FUTEX2_SIZE_U32(2)`（32 位字宽）与可选 `FUTEX2_PRIVATE(0x80)`（进程内私有等待键；不设时跨进程共享）；其它字宽或未知位返回 `-EINVAL`。
  - `FUTEX2_NUMA`：使用相邻两个 32 位字段（值 + 节点号，须 8 字节对齐）；BoarOS 当前仅节点 `0`，节点为 `-1` 时回写 `0`，其它非零节点返回 `-EINVAL`，访问故障返回 `-EFAULT`。
  - `FUTEX2_MPOL`：按单节点默认内存放置策略处理，单独使用时沿用 4 字节对齐，与 `FUTEX2_NUMA` 合用时未指定节点按节点 `0` 处理。
