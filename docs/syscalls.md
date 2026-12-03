# 系统调用覆盖与语义索引

本页按名称和编号查找 BoarOS 在 RISC-V 64 位与 LoongArch 64 位上实现的 Linux 系统调用。每个名称链接到调用形式、参数、返回结果和实现边界。涉及路径解析、进程身份或硬件能力时，语义页标出应用需要满足的条件。

| 表中状态 | 含义 |
| --- | --- |
| 已接入 | 该编号进入 BoarOS 的处理函数。具体参数和行为见对应条目。 |
| 部分支持 | BoarOS 已接入该编号，命令、标志、对象类型或交互方式有明确实现范围。 |
| 尚未接入 | 参考 Linux 为该架构分配了编号，BoarOS 分派返回 `ENOSYS`。 |
| Linux 保留旧编号 | 参考表保留名字和编号，入口为 `sys_ni_syscall`，调用返回 `ENOSYS`。 |
| 无编号 | 参考 Linux 的该架构原生表未分配该入口。程序可能通过 C 库改用其它原生调用，例如 LoongArch 的资源限额接口使用 `prlimit64`。 |
| BoarOS 旧入口 | BoarOS 继续接纳旧号 `renameat(38)`。当前固定 Linux 的两架构原生构建选用 `renameat2(276)`。 |

**接入编号计数为 RISC-V 286 个、LoongArch 282 个**，包括 BoarOS 保留的 `renameat(38)`。同一个编号的多个命令只计一次。计数包含两架构的陷入快路径与共用分派器。RISC-V 额外接入 `getrlimit(163)`、`setrlimit(164)`、`riscv_hwprobe(258)` 和 `riscv_flush_icache(259)`。

编号按仓库固定 Linux 源码的 `common,64` 和各架构附加原生分类核对。应用侧的调用形式参考 Linux 手册，复合接口参考 Linux 内核用户空间文档。BoarOS 的状态以当前源码为依据。 [固定参考版本](../references/sources.tsv) · [Linux 编号表](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl) · [Linux man-pages](https://www.kernel.org/doc/man-pages/) · [Linux 内核用户空间接口](https://docs.kernel.org/userspace-api/index.html) · [BoarOS 分派机制](modules/kernel-syscall.md) · [行为验证](verification.md)


- [文件、路径与读写](syscalls/files.md)
- [挂载与命名空间](syscalls/mounts.md)
- [虚拟内存与地址同步](syscalls/memory.md)
- [进程、线程与调度](syscalls/process.md)
- [信号投递与处理](syscalls/signals.md)
- [时钟与定时器](syscalls/time.md)
- [事件通知、跟踪与异步输入输出](syscalls/events.md)
- [消息队列、信号量与进程间共享内存](syscalls/ipc.md)
- [通信端点与报文传输](syscalls/network.md)
- [凭据、密钥与系统控制](syscalls/security.md)
- [固定表中尚未接入的编号](#固定表中尚未接入的编号)

## 文件、路径与读写

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`setxattr`](syscalls/files.md#setxattr) | 5，已接入 | 5，已接入 | 在路径指向的文件上设置名为 name 的扩展属性，把 value 指向的 size 字节写入该属性。 |
| [`lsetxattr`](syscalls/files.md#lsetxattr) | 6，已接入 | 6，已接入 | 设置路径末级符号链接本身的扩展属性。 |
| [`fsetxattr`](syscalls/files.md#fsetxattr) | 7，已接入 | 7，已接入 | 在已打开的 fd 所引用的对象上设置扩展属性，将 value 指向的 size 字节写入属性 name。 |
| [`getxattr`](syscalls/files.md#getxattr) | 8，已接入 | 8，已接入 | 将路径所指对象的扩展属性 name 读入 value。 |
| [`lgetxattr`](syscalls/files.md#lgetxattr) | 9，已接入 | 9，已接入 | 读取路径末级符号链接本身的属性 name。 |
| [`fgetxattr`](syscalls/files.md#fgetxattr) | 10，已接入 | 10，已接入 | 读取 fd 所引用对象的属性 name。 |
| [`listxattr`](syscalls/files.md#listxattr) | 11，已接入 | 11，已接入 | 把路径所指对象的属性名写为连续的以 NUL 结尾的字符串，list 是输出缓冲区，size 是容量。 |
| [`llistxattr`](syscalls/files.md#llistxattr) | 12，已接入 | 12，已接入 | 枚举路径末级符号链接本身的属性名。 |
| [`flistxattr`](syscalls/files.md#flistxattr) | 13，已接入 | 13，已接入 | 枚举 fd 所引用对象的属性名。 |
| [`removexattr`](syscalls/files.md#removexattr) | 14，已接入 | 14，已接入 | 删除路径所指对象的扩展属性 name。 |
| [`lremovexattr`](syscalls/files.md#lremovexattr) | 15，已接入 | 15，已接入 | 删除末级符号链接本身的扩展属性 name。 |
| [`fremovexattr`](syscalls/files.md#fremovexattr) | 16，已接入 | 16，已接入 | 删除 fd 所引用对象的扩展属性 name。 |
| [`getcwd`](syscalls/files.md#getcwd) | 17，已接入 | 17，已接入 | 把调用进程的当前工作目录写入 buf。 |
| [`dup`](syscalls/files.md#dup) | 23，已接入 | 23，已接入 | 为 oldfd 的打开文件分配最小可用的新描述符。 |
| [`dup3`](syscalls/files.md#dup3) | 24，已接入 | 24，已接入 | 将 oldfd 的打开文件复制到指定的 newfd。 |
| [`fcntl`](syscalls/files.md#fcntl) | 25，部分支持 | 25，部分支持 | 按 cmd 操作描述符或打开文件对象。 |
| [`ioctl`](syscalls/files.md#ioctl) | 29，部分支持 | 29，部分支持 | 向 fd 所引用对象提交控制命令。 |
| [`flock`](syscalls/files.md#flock) | 32，已接入 | 32，已接入 | 尝试给打开文件取得排他协作锁。 |
| [`mknodat`](syscalls/files.md#mknodat) | 33，已接入 | 33，已接入 | 在 dirfd 指定目录下建立 pathname。 |
| [`mkdirat`](syscalls/files.md#mkdirat) | 34，已接入 | 34，已接入 | 创建目录。 |
| [`unlinkat`](syscalls/files.md#unlinkat) | 35，已接入 | 35，已接入 | 从目录中移除 pathname 指定的名称。 |
| [`symlinkat`](syscalls/files.md#symlinkat) | 36，已接入 | 36，已接入 | 在 newdirfd 指定目录下建立 linkpath，把 target 字符串写成链接内容。 |
| [`linkat`](syscalls/files.md#linkat) | 37，已接入 | 37，已接入 | 给 oldpath 指向的对象建立 newpath 硬链接，两个相对路径各自使用对应目录描述符。 |
| [`renameat`](syscalls/files.md#renameat) | 38，BoarOS 旧入口 | 38，BoarOS 旧入口 | 在同一文件系统内移动名称。 |
| [`statfs`](syscalls/files.md#statfs) | 43，已接入 | 43，已接入 | 查询 path 所在的文件系统，向 struct statfs 输出文件系统类型、块大小和用量等信息。 |
| [`fstatfs`](syscalls/files.md#fstatfs) | 44，已接入 | 44，已接入 | 查询 fd 所属文件系统，向 struct statfs 输出类型、块大小、用量和挂载属性。 |
| [`truncate`](syscalls/files.md#truncate) | 45，已接入 | 45，已接入 | 将 path 指向的普通文件调整为 length 字节。 |
| [`ftruncate`](syscalls/files.md#ftruncate) | 46，已接入 | 46，已接入 | 把可写 fd 对应文件的长度调整为 length 字节。 |
| [`fallocate`](syscalls/files.md#fallocate) | 47，部分支持 | 47，部分支持 | 为 fd 从 offset 起的 len 字节预留空间，FALLOC_FL_KEEP_SIZE 保持逻辑文件长度。 |
| [`faccessat`](syscalls/files.md#faccessat) | 48，已接入 | 48，已接入 | 检查调用者能否读取 path 指向的对象。 |
| [`chdir`](syscalls/files.md#chdir) | 49，已接入 | 49，已接入 | 把进程的当前工作目录切换为 path。 |
| [`fchdir`](syscalls/files.md#fchdir) | 50，已接入 | 50，已接入 | 通过已打开的目录描述符设置当前工作目录，检查目标类型和搜索权限。 |
| [`chroot`](syscalls/files.md#chroot) | 51，已接入 | 51，已接入 | 把调用进程的路径解析根切换为 path 指定的目录，检查 CAP_SYS_CHROOT 能力。 |
| [`fchmod`](syscalls/files.md#fchmod) | 52，已接入 | 52，已接入 | 改变 fd 指向对象的权限位，按所有者身份和相应能力检查。 |
| [`fchmodat`](syscalls/files.md#fchmodat) | 53，已接入 | 53，已接入 | 改变 dirfd 下 path 指向对象的权限位。 |
| [`fchownat`](syscalls/files.md#fchownat) | 54，已接入 | 54，已接入 | 修改对象的所有者和组，owner 或 group 为对应无符号类型的 −1 时保留该字段。 |
| [`fchown`](syscalls/files.md#fchown) | 55，已接入 | 55，已接入 | 修改 fd 指向对象的所有者和组。 |
| [`openat`](syscalls/files.md#openat) | 56，部分支持 | 56，部分支持 | 解析路径并取得打开文件描述符。 |
| [`close`](syscalls/files.md#close) | 57，已接入 | 57，已接入 | 从描述符表移除 fd。 |
| [`pipe2`](syscalls/files.md#pipe2) | 59，已接入 | 59，已接入 | 创建管道，将读端和写端按顺序写入 int pipefd[2]。 |
| [`getdents64`](syscalls/files.md#getdents64) | 61，已接入 | 61，已接入 | 从目录 fd 当前枚举位置读取变长 linux_dirent64 记录。 |
| [`lseek`](syscalls/files.md#lseek) | 62，已接入 | 62，已接入 | 调整 fd 的共享文件位置。 |
| [`read`](syscalls/files.md#read) | 63，已接入 | 63，已接入 | 向 buf 写入从 fd 读取的最多 count 字节，成功返回实际字节数。 |
| [`write`](syscalls/files.md#write) | 64，已接入 | 64，已接入 | 从 buf 向 fd 写入最多 count 字节，返回已接受的字节数。 |
| [`readv`](syscalls/files.md#readv) | 65，已接入 | 65，已接入 | 按顺序向 iov 数组描述的各缓冲区读取。 |
| [`writev`](syscalls/files.md#writev) | 66，已接入 | 66，已接入 | 按顺序写入 iov 数组描述的各缓冲区。 |
| [`pread64`](syscalls/files.md#pread64) | 67，已接入 | 67，已接入 | 从 fd 的 pos 字节处读取最多 count 字节到 buf。 |
| [`pwrite64`](syscalls/files.md#pwrite64) | 68，已接入 | 68，已接入 | 向 fd 的 pos 字节处写入 buf 中的最多 count 字节，保留共享位置。 |
| [`preadv`](syscalls/files.md#preadv) | 69，已接入 | 69，已接入 | 从显式偏移 pos 开始向 iov 数组读取。 |
| [`pwritev`](syscalls/files.md#pwritev) | 70，已接入 | 70，已接入 | 从显式偏移 pos 开始向 fd 写入 iov 数组中的内容。 |
| [`sendfile`](syscalls/files.md#sendfile) | 71，已接入 | 71，已接入 | 在内核里从 in_fd 向 out_fd 传输最多 count 字节。 |
| [`vmsplice`](syscalls/files.md#vmsplice) | 75，已接入 | 75，已接入 | 在用户向量与管道 fd 之间传输，方向由 fd 的读端或写端决定。 |
| [`splice`](syscalls/files.md#splice) | 76，部分支持 | 76，部分支持 | 在描述符间移动最多 len 字节，至少一端为管道。 |
| [`tee`](syscalls/files.md#tee) | 77，已接入 | 77，已接入 | 把输入管道的最多 len 字节复制到输出管道，输入内容继续留在原管道。 |
| [`readlinkat`](syscalls/files.md#readlinkat) | 78，已接入 | 78，已接入 | 把末级符号链接的内容写入 buf，最多 bufsiz 字节，返回实际长度。 |
| [`newfstatat`](syscalls/files.md#newfstatat) | 79，已接入 | 79，已接入 | 查询目录相对路径的文件属性。 |
| [`fstat`](syscalls/files.md#fstat) | 80，已接入 | 80，已接入 | 查询 fd 引用对象的文件属性，并填写 struct stat。 |
| [`sync`](syscalls/files.md#sync) | 81，已接入 | 81，已接入 | 请求同步各挂载文件系统的待写入数据和元数据。 |
| [`fsync`](syscalls/files.md#fsync) | 82，已接入 | 82，已接入 | 同步文件内容以及该文件所需的元数据，等待文件系统持久化完成。 |
| [`fdatasync`](syscalls/files.md#fdatasync) | 83，已接入 | 83，已接入 | 同步文件数据和读取它所必需的元数据，例如文件长度。 |
| [`sync_file_range`](syscalls/files.md#sync_file_range) | 84，部分支持 | 84，部分支持 | 对 fd 指定的字节范围发起写回。 |
| [`utimensat`](syscalls/files.md#utimensat) | 88，已接入 | 88，已接入 | 设置访问时间和修改时间。 |
| [`umask`](syscalls/files.md#umask) | 166，已接入 | 166，已接入 | 以八进制 0022 设置文件创建权限掩码，清除组和其它用户的写权限请求，返回原掩码。 |
| [`readahead`](syscalls/files.md#readahead) | 213，已接入 | 213，已接入 | 提示内核准备从 offset 起最多 count 字节的文件内容，由页缓存预读执行者处理，共享文件位置保持原值。 |
| [`fadvise64`](syscalls/files.md#fadvise64) | 223，部分支持 | 223，部分支持 | 建议内核预读 fd 中从 offset 开始的 len 字节。 |
| [`name_to_handle_at`](syscalls/files.md#name_to_handle_at) | 264，已接入 | 264，已接入 | 取得路径对象的文件句柄及其挂载标识。 |
| [`open_by_handle_at`](syscalls/files.md#open_by_handle_at) | 265，已接入 | 265，已接入 | 以 mount_fd 选定的挂载实例解析文件句柄，成功返回打开的描述符。 |
| [`syncfs`](syscalls/files.md#syncfs) | 267，已接入 | 267，已接入 | 同步 fd 所属的文件系统，成功返回 0。 |
| [`renameat2`](syscalls/files.md#renameat2) | 276，已接入 | 276，已接入 | 在同一文件系统内移动名称。 |
| [`memfd_create`](syscalls/files.md#memfd_create) | 279，部分支持 | 279，部分支持 | 创建匿名内存文件并返回描述符。 |
| [`copy_file_range`](syscalls/files.md#copy_file_range) | 285，已接入 | 285，已接入 | 在支持的两个普通文件间复制最多 len 字节。 |
| [`preadv2`](syscalls/files.md#preadv2) | 286，部分支持 | 286，部分支持 | 定位或顺序向量读。缓冲读取可用 RWF_NOWAIT。 |
| [`pwritev2`](syscalls/files.md#pwritev2) | 287，部分支持 | 287，部分支持 | 定位或顺序向量写。可按次选择同步、追加与断管信号行为。 |
| [`statx`](syscalls/files.md#statx) | 291，已接入 | 291，已接入 | 查询路径属性。 |
| [`close_range`](syscalls/files.md#close_range) | 436，已接入 | 436，已接入 | 以两个包含边界的无符号描述符编号指定区间。 |
| [`openat2`](syscalls/files.md#openat2) | 437，部分支持 | 437，部分支持 | 用 struct open_how 打开路径。 |
| [`faccessat2`](syscalls/files.md#faccessat2) | 439，已接入 | 439，已接入 | 在 dirfd 下按路径检查读权限。 |
| [`cachestat`](syscalls/files.md#cachestat) | 451，部分支持 | 451，部分支持 | 统计文件字节区间内的缓存页。 |
| [`fchmodat2`](syscalls/files.md#fchmodat2) | 452，已接入 | 452，已接入 | 设定路径对象的权限位。 |

## 挂载与命名空间

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`umount2`](syscalls/mounts.md#umount2) | 39，已接入 | 39，已接入 | 卸载 target 所在的挂载。 |
| [`mount`](syscalls/mounts.md#mount) | 40，部分支持 | 40，部分支持 | 将 source 作为 filesystemtype 文件系统连接到 target。 |
| [`pivot_root`](syscalls/mounts.md#pivot_root) | 41，已接入 | 41，已接入 | 把 new_root 指定的挂载作为新根，并把旧根移到新根下的 put_old。 |
| [`unshare`](syscalls/mounts.md#unshare) | 97，部分支持 | 97，部分支持 | 让调用线程获得某类独立资源或命名空间。 |
| [`setns`](syscalls/mounts.md#setns) | 268，部分支持 | 268，部分支持 | 按 fd 选择命名空间并切换调用线程归属。 |
| [`open_tree`](syscalls/mounts.md#open_tree) | 428，部分支持 | 428，部分支持 | 按目录相对路径取得挂载树描述符。 |
| [`move_mount`](syscalls/mounts.md#move_mount) | 429，部分支持 | 429，部分支持 | 把挂载树移到 to_dfd 下的 to_path。 |
| [`fsopen`](syscalls/mounts.md#fsopen) | 430，已接入 | 430，已接入 | 为指定名称的文件系统准备配置上下文，返回上下文描述符。 |
| [`fsconfig`](syscalls/mounts.md#fsconfig) | 431，部分支持 | 431，部分支持 | 向文件系统上下文发出命令。 |
| [`fsmount`](syscalls/mounts.md#fsmount) | 432，部分支持 | 432，部分支持 | 由文件系统上下文创建未连接的挂载或新的挂载命名空间。 |
| [`fspick`](syscalls/mounts.md#fspick) | 433，部分支持 | 433，部分支持 | 以路径所在的挂载根为对象打开重配置上下文。 |
| [`mount_setattr`](syscalls/mounts.md#mount_setattr) | 442，部分支持 | 442，部分支持 | 改变 path 处的挂载属性。 |
| [`statmount`](syscalls/mounts.md#statmount) | 457，部分支持 | 457，部分支持 | 查询 req 选定的挂载对象和字段。 |
| [`listmount`](syscalls/mounts.md#listmount) | 458，部分支持 | 458，部分支持 | 枚举 req 选定挂载树中的挂载标识。 |

## 虚拟内存与地址同步

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`futex`](syscalls/memory.md#futex) | 98，部分支持 | 98，部分支持 | 检查 uaddr 的对齐 32 位值等于 expected 时登记等待。 |
| [`set_robust_list`](syscalls/memory.md#set_robust_list) | 99，已接入 | 99，已接入 | 登记当前线程的稳健锁链表。 |
| [`get_robust_list`](syscalls/memory.md#get_robust_list) | 100，已接入 | 100，已接入 | 查询 tid 对应线程的稳健锁链表地址和长度，tid 为 0 查询自身。 |
| [`brk`](syscalls/memory.md#brk) | 214，已接入 | 214，已接入 | 查询或调整进程堆末端。原始调用返回实际地址。 |
| [`munmap`](syscalls/memory.md#munmap) | 215，已接入 | 215，已接入 | 解除从页对齐 addr 起覆盖 length 字节的映射。 |
| [`mremap`](syscalls/memory.md#mremap) | 216，部分支持 | 216，部分支持 | 缩放 old_addr 处的映射，大小以字节计。 |
| [`mmap`](syscalls/memory.md#mmap) | 222，部分支持 | 222，部分支持 | 创建 length 字节的私有匿名映射，返回映射基址。 |
| [`mprotect`](syscalls/memory.md#mprotect) | 226，已接入 | 226，已接入 | 把覆盖指定范围的映射保护设为只读。 |
| [`msync`](syscalls/memory.md#msync) | 227，已接入 | 227，已接入 | 同步指定共享文件映射的修改。 |
| [`mlock`](syscalls/memory.md#mlock) | 228，已接入 | 228，已接入 | 锁住与指定字节范围相交的页面，使其保持驻留。 |
| [`munlock`](syscalls/memory.md#munlock) | 229，已接入 | 229，已接入 | 解除该地址范围的页面锁定。 |
| [`mlockall`](syscalls/memory.md#mlockall) | 230，已接入 | 230，已接入 | 锁定当前映射，并将锁定政策应用于以后的映射。 |
| [`munlockall`](syscalls/memory.md#munlockall) | 231，已接入 | 231，已接入 | 解除调用进程各映射的锁定和未来锁定策略。 |
| [`mincore`](syscalls/memory.md#mincore) | 232，已接入 | 232，已接入 | 查询从页对齐 addr 起各页的驻留状态。 |
| [`madvise`](syscalls/memory.md#madvise) | 233，部分支持 | 233，部分支持 | 对地址范围应用 advice 指定的策略。 |
| [`riscv_hwprobe`](syscalls/memory.md#riscv_hwprobe) | 258，部分支持 | 无编号 | 查询所选处理器的硬件能力。 |
| [`riscv_flush_icache`](syscalls/memory.md#riscv_flush_icache) | 259，部分支持 | 无编号 | 通知内核发布可执行内存改动。 |
| [`process_vm_readv`](syscalls/memory.md#process_vm_readv) | 270，已接入 | 270，已接入 | 从目标进程 pid 的 remote 向量读入调用者的 local 向量。 |
| [`process_vm_writev`](syscalls/memory.md#process_vm_writev) | 271，已接入 | 271，已接入 | 把调用者 local 向量中的数据写入 pid 的 remote 向量，按目标映射权限处理，返回已搬运字节数。 |
| [`userfaultfd`](syscalls/memory.md#userfaultfd) | 282，部分支持 | 282，部分支持 | 创建用户态缺页处理描述符。 |
| [`membarrier`](syscalls/memory.md#membarrier) | 283，部分支持 | 283，部分支持 | 返回已实现命令的位集合。 |
| [`mlock2`](syscalls/memory.md#mlock2) | 284，已接入 | 284，已接入 | 把范围标为锁定，已驻留页立即受保护，其余页在缺页装入时锁定。 |
| [`rseq`](syscalls/memory.md#rseq) | 293，部分支持 | 293，部分支持 | 为调用线程登记可重启序列区域。 |
| [`memfd_secret`](syscalls/memory.md#memfd_secret) | 447，部分支持 | 447，部分支持 | 创建秘密内存文件并返回描述符。 |
| [`futex_waitv`](syscalls/memory.md#futex_waitv) | 449，部分支持 | 449，部分支持 | 按数组中指定的地址和值等待多个 32 位字。 |

## 进程、线程与调度

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`ioprio_set`](syscalls/process.md#ioprio_set) | 30，已接入 | 30，已接入 | 设置目标的输入输出优先级。 |
| [`ioprio_get`](syscalls/process.md#ioprio_get) | 31，已接入 | 31，已接入 | 查询目标的输入输出优先级，返回编码后的类别和级别。 |
| [`vhangup`](syscalls/process.md#vhangup) | 58，已接入 | 58，已接入 | 使当前控制终端进入挂断状态，使旧终端引用观察到挂断。 |
| [`acct`](syscalls/process.md#acct) | 89，已接入 | 89，已接入 | 启用进程退出记账并写入 path 所指的文件，传空指针关闭记账。 |
| [`personality`](syscalls/process.md#personality) | 92，部分支持 | 92，部分支持 | 查询当前进程执行人格。 |
| [`exit`](syscalls/process.md#exit) | 93，已接入 | 93，已接入 | 结束当前线程。 |
| [`exit_group`](syscalls/process.md#exit_group) | 94，已接入 | 94，已接入 | 结束整个线程组。 |
| [`waitid`](syscalls/process.md#waitid) | 95，已接入 | 95，已接入 | 按 idtype 和 id 选择子任务。 |
| [`set_tid_address`](syscalls/process.md#set_tid_address) | 96，已接入 | 96，已接入 | 登记线程退出时清零并通知的用户地址，返回当前线程编号。 |
| [`ptrace`](syscalls/process.md#ptrace) | 117，部分支持 | 117，部分支持 | 按 request 对目标任务执行跟踪操作。 |
| [`sched_setparam`](syscalls/process.md#sched_setparam) | 118，已接入 | 118，已接入 | 设置 pid 所指线程的调度参数，param 通过 sched_priority 指定实时优先级。 |
| [`sched_setscheduler`](syscalls/process.md#sched_setscheduler) | 119，部分支持 | 119，部分支持 | 为目标线程应用轮转实时调度策略及优先级，权限和优先级范围按策略检查。 |
| [`sched_getscheduler`](syscalls/process.md#sched_getscheduler) | 120，已接入 | 120，已接入 | 返回目标线程当前的调度策略编号。 |
| [`sched_getparam`](syscalls/process.md#sched_getparam) | 121，已接入 | 121，已接入 | 查询目标线程的调度参数，将优先级写入 struct sched_param。 |
| [`sched_setaffinity`](syscalls/process.md#sched_setaffinity) | 122，已接入 | 122，已接入 | 将目标线程可运行的处理器限制为位图 mask，len 为位图字节数。 |
| [`sched_getaffinity`](syscalls/process.md#sched_getaffinity) | 123，已接入 | 123，已接入 | 把目标线程有效的处理器亲和性写入 mask。 |
| [`sched_yield`](syscalls/process.md#sched_yield) | 124，已接入 | 124，已接入 | 让当前线程让出本轮调度机会。 |
| [`sched_get_priority_max`](syscalls/process.md#sched_get_priority_max) | 125，已接入 | 125，已接入 | 返回指定调度策略允许的最高静态优先级。 |
| [`sched_get_priority_min`](syscalls/process.md#sched_get_priority_min) | 126，已接入 | 126，已接入 | 返回指定调度策略允许的最低静态优先级。 |
| [`sched_rr_get_interval`](syscalls/process.md#sched_rr_get_interval) | 127，已接入 | 127，已接入 | 查询目标线程的轮转时间片，interval 以秒及纳秒接收结果。 |
| [`restart_syscall`](syscalls/process.md#restart_syscall) | 128，已接入 | 128，已接入 | 按当前线程保存的重启记录继续被中断的系统调用，由内核信号返回路径进入。 |
| [`setpriority`](syscalls/process.md#setpriority) | 140，已接入 | 140，已接入 | 设置指定目标的普通调度优先级。 |
| [`getpriority`](syscalls/process.md#getpriority) | 141，已接入 | 141，已接入 | 查询目标的普通调度优先级。 |
| [`reboot`](syscalls/process.md#reboot) | 142，部分支持 | 142，部分支持 | 按经校验的魔数和命令执行关机或重启。 |
| [`times`](syscalls/process.md#times) | 153，已接入 | 153，已接入 | 读取本进程及已回收子进程的用户态和内核态处理器时间，写入 struct tms，单位为时钟滴答。 |
| [`setpgid`](syscalls/process.md#setpgid) | 154，已接入 | 154，已接入 | 设置进程所属的进程组。 |
| [`getpgid`](syscalls/process.md#getpgid) | 155，已接入 | 155，已接入 | 返回目标进程的进程组编号，pid 为 0 查询自己。 |
| [`getsid`](syscalls/process.md#getsid) | 156，已接入 | 156，已接入 | 返回目标进程的会话编号，pid 为 0 查询自己。 |
| [`setsid`](syscalls/process.md#setsid) | 157，已接入 | 157，已接入 | 创建新会话和同编号的新进程组，返回会话编号。 |
| [`getrlimit`](syscalls/process.md#getrlimit) | 163，已接入 | 无编号 | 查询当前进程的描述符个数限额，在 struct rlimit 回填软、硬两个值。 |
| [`setrlimit`](syscalls/process.md#setrlimit) | 164，已接入 | 无编号 | 设置当前进程的描述符个数限额。 |
| [`getrusage`](syscalls/process.md#getrusage) | 165，已接入 | 165，已接入 | 查询指定归属的资源用量。 |
| [`prctl`](syscalls/process.md#prctl) | 167，部分支持 | 167，部分支持 | 按 option 控制调用进程或线程属性。 |
| [`getcpu`](syscalls/process.md#getcpu) | 168，已接入 | 168，已接入 | 查询当前逻辑处理器及节点编号，前两个输出可按需省略，第三槽是历史缓存参数，传空指针。 |
| [`getpid`](syscalls/process.md#getpid) | 172，已接入 | 172，已接入 | 返回调用线程所属线程组的进程编号。 |
| [`getppid`](syscalls/process.md#getppid) | 173，已接入 | 173，已接入 | 返回调用进程的父进程编号。 |
| [`gettid`](syscalls/process.md#gettid) | 178，已接入 | 178，已接入 | 返回调用线程独有的线程编号。 |
| [`clone`](syscalls/process.md#clone) | 220，部分支持 | 220，部分支持 | 创建子任务，支持按标志共享资源。两架构的后两槽顺序不同。 |
| [`execve`](syscalls/process.md#execve) | 221，已接入 | 221，已接入 | 用 path 所指程序替换当前进程映像。 |
| [`wait4`](syscalls/process.md#wait4) | 260，已接入 | 260，已接入 | 等待选定的子进程状态，返回子进程编号。 |
| [`prlimit64`](syscalls/process.md#prlimit64) | 261，已接入 | 261，已接入 | 读取或改变目标进程的限额。 |
| [`kcmp`](syscalls/process.md#kcmp) | 272，部分支持 | 272，部分支持 | 比较两个进程是否引用同一内核资源。 |
| [`sched_setattr`](syscalls/process.md#sched_setattr) | 274，部分支持 | 274，部分支持 | 按 struct sched_attr 设置目标线程的策略、普通优先级或实时优先级等属性。 |
| [`sched_getattr`](syscalls/process.md#sched_getattr) | 275，已接入 | 275，已接入 | 读取目标线程的调度属性。 |
| [`execveat`](syscalls/process.md#execveat) | 281，已接入 | 281，已接入 | 按描述符执行新程序。 |
| [`pidfd_send_signal`](syscalls/process.md#pidfd_send_signal) | 424，已接入 | 424，已接入 | 通过进程描述符投递信号。 |
| [`pidfd_open`](syscalls/process.md#pidfd_open) | 434，已接入 | 434，已接入 | 取得 pid 的稳定进程描述符，传 0 使用默认行为。 |
| [`clone3`](syscalls/process.md#clone3) | 435，部分支持 | 435，部分支持 | 通过 struct clone_args 创建子任务。 |
| [`pidfd_getfd`](syscalls/process.md#pidfd_getfd) | 438，已接入 | 438，已接入 | 复制目标进程的 targetfd 到当前文件表。 |

## 信号投递与处理

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`kill`](syscalls/signals.md#kill) | 129，已接入 | 129，已接入 | 向 pid 选定的进程或进程组发送信号。 |
| [`tkill`](syscalls/signals.md#tkill) | 130，已接入 | 130，已接入 | 向编号为 tid 的线程定向发送信号。 |
| [`tgkill`](syscalls/signals.md#tgkill) | 131，已接入 | 131，已接入 | 向指定线程组内的 tid 定向发送信号，线程需同时匹配两个编号。 |
| [`sigaltstack`](syscalls/signals.md#sigaltstack) | 132，已接入 | 132，已接入 | 设置或查询备用信号栈。 |
| [`rt_sigsuspend`](syscalls/signals.md#rt_sigsuspend) | 133，已接入 | 133，已接入 | 临时替换当前线程的信号掩码并休眠。 |
| [`rt_sigaction`](syscalls/signals.md#rt_sigaction) | 134，已接入 | 134，已接入 | 设置或查询指定信号的处理方式。 |
| [`rt_sigprocmask`](syscalls/signals.md#rt_sigprocmask) | 135，已接入 | 135，已接入 | 将 set 加入当前线程的阻塞掩码。 |
| [`rt_sigpending`](syscalls/signals.md#rt_sigpending) | 136，已接入 | 136，已接入 | 读取等待交付的信号与当前阻塞掩码的交集，写入内核布局的信号集合。 |
| [`rt_sigtimedwait`](syscalls/signals.md#rt_sigtimedwait) | 137，已接入 | 137，已接入 | 同步等待集合中的信号。 |
| [`rt_sigqueueinfo`](syscalls/signals.md#rt_sigqueueinfo) | 138，已接入 | 138，已接入 | 向目标进程投递信号并携带 siginfo，按发送者身份和可用信息类型检查。 |
| [`rt_sigreturn`](syscalls/signals.md#rt_sigreturn) | 139，已接入 | 139，已接入 | 从用户信号帧恢复寄存器、信号掩码和执行位置，通常由 C 库或内核提供的信号返回代码调用。 |
| [`rt_tgsigqueueinfo`](syscalls/signals.md#rt_tgsigqueueinfo) | 240，已接入 | 240，已接入 | 向指定线程组中的指定线程投递带 siginfo 的信号，线程需匹配两个身份编号。 |

## 时钟与定时器

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`timerfd_create`](syscalls/time.md#timerfd_create) | 85，已接入 | 85，已接入 | 创建以单调时钟计时的定时器描述符。 |
| [`timerfd_settime`](syscalls/time.md#timerfd_settime) | 86，已接入 | 86，已接入 | 按 itimerspec 设置下一次到期和周期。 |
| [`timerfd_gettime`](syscalls/time.md#timerfd_gettime) | 87，已接入 | 87，已接入 | 查询描述符定时器的剩余时间和周期，写入 struct itimerspec。 |
| [`nanosleep`](syscalls/time.md#nanosleep) | 101，已接入 | 101，已接入 | 休眠 req 指定的相对时间，秒和纳秒分别记录在 timespec 两个字段。 |
| [`getitimer`](syscalls/time.md#getitimer) | 102，已接入 | 102，已接入 | 查询进程的指定间隔定时器。 |
| [`setitimer`](syscalls/time.md#setitimer) | 103，已接入 | 103，已接入 | 设置进程间隔定时器，value 和 interval 使用秒及微秒。 |
| [`timer_create`](syscalls/time.md#timer_create) | 107，已接入 | 107，已接入 | 创建指定时钟的进程定时器。 |
| [`timer_gettime`](syscalls/time.md#timer_gettime) | 108，已接入 | 108，已接入 | 查询进程定时器的剩余时间和周期，写入 struct itimerspec。 |
| [`timer_getoverrun`](syscalls/time.md#timer_getoverrun) | 109，已接入 | 109，已接入 | 返回上一次定时器通知交付时的超期次数，即在通知尚未处理期间累计的额外到期次数。 |
| [`timer_settime`](syscalls/time.md#timer_settime) | 110，已接入 | 110，已接入 | 装设进程定时器。 |
| [`timer_delete`](syscalls/time.md#timer_delete) | 111，已接入 | 111，已接入 | 删除进程定时器，取消其未来到期计划并归还编号。 |
| [`clock_settime`](syscalls/time.md#clock_settime) | 112，已接入 | 112，已接入 | 由具备 CAP_SYS_TIME 的调用者把实时时钟设置为给定的秒和纳秒。 |
| [`clock_gettime`](syscalls/time.md#clock_gettime) | 113，已接入 | 113，已接入 | 读取指定时钟。 |
| [`clock_getres`](syscalls/time.md#clock_getres) | 114，已接入 | 114，已接入 | 查询时钟分辨率，向 timespec 写入时间粒度。 |
| [`clock_nanosleep`](syscalls/time.md#clock_nanosleep) | 115，已接入 | 115，已接入 | 睡到指定的绝对单调时间。 |
| [`gettimeofday`](syscalls/time.md#gettimeofday) | 169，已接入 | 169，已接入 | 读取以秒和微秒表示的墙钟时间到 struct timeval。 |
| [`settimeofday`](syscalls/time.md#settimeofday) | 170，已接入 | 170，已接入 | 由具备 CAP_SYS_TIME 的调用者以秒和微秒设置墙钟时间。 |
| [`adjtimex`](syscalls/time.md#adjtimex) | 171，已接入 | 171，已接入 | 按 struct timex 的 modes 读取或改变实时时钟调校参数，tx 同时接收状态。 |
| [`clock_adjtime`](syscalls/time.md#clock_adjtime) | 266，已接入 | 266，已接入 | 对指定时钟调校。 |

## 事件通知、跟踪与异步输入输出

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`io_setup`](syscalls/events.md#io_setup) | 0，已接入 | 0，已接入 | 建立原生异步输入输出上下文。 |
| [`io_destroy`](syscalls/events.md#io_destroy) | 1，已接入 | 1，已接入 | 销毁异步输入输出上下文。 |
| [`io_submit`](syscalls/events.md#io_submit) | 2，已接入 | 2，已接入 | 提交指针数组 iocbs 中的 nr 个控制块，返回已接纳的请求数。 |
| [`io_cancel`](syscalls/events.md#io_cancel) | 3，已接入 | 3，已接入 | 尝试取消由 iocb 标识的请求，result 用于交付取消的完成记录。 |
| [`io_getevents`](syscalls/events.md#io_getevents) | 4，已接入 | 4，已接入 | 收取完成记录，最多 nr 条。 |
| [`eventfd2`](syscalls/events.md#eventfd2) | 19，已接入 | 19，已接入 | 创建带初始 32 位值 initval 的 64 位事件计数器。 |
| [`epoll_create1`](syscalls/events.md#epoll_create1) | 20，已接入 | 20，已接入 | 创建就绪事件集合。 |
| [`epoll_ctl`](syscalls/events.md#epoll_ctl) | 21，已接入 | 21，已接入 | 将 fd 登记到 epfd。 |
| [`epoll_pwait`](syscalls/events.md#epoll_pwait) | 22，已接入 | 22，已接入 | 从集合取得最多 maxevents 条就绪记录。 |
| [`inotify_init1`](syscalls/events.md#inotify_init1) | 26，已接入 | 26，已接入 | 创建文件系统事件监听实例。 |
| [`inotify_add_watch`](syscalls/events.md#inotify_add_watch) | 27，已接入 | 27，已接入 | 在 fd 指定的实例内登记路径改动与写入关闭事件。 |
| [`inotify_rm_watch`](syscalls/events.md#inotify_rm_watch) | 28，已接入 | 28，已接入 | 从实例 fd 删除编号为 wd 的监视项，内核可交付 IN_IGNORED 事件作为结束标记。 |
| [`pselect6`](syscalls/events.md#pselect6) | 72，部分支持 | 72，部分支持 | 等待编号小于 nfds 的描述符。 |
| [`ppoll`](syscalls/events.md#ppoll) | 73，已接入 | 73，已接入 | 等待或查询 fds 中 nfds 个描述符。 |
| [`signalfd4`](syscalls/events.md#signalfd4) | 74，已接入 | 74，已接入 | 创建用来读取所选信号的描述符。 |
| [`perf_event_open`](syscalls/events.md#perf_event_open) | 241，部分支持 | 241，部分支持 | 按 perf_event_attr 中的 type、config、size 等字段建立计数或采样对象。 |
| [`fanotify_init`](syscalls/events.md#fanotify_init) | 262，部分支持 | 262，部分支持 | 创建文件访问通知组。 |
| [`fanotify_mark`](syscalls/events.md#fanotify_mark) | 263，部分支持 | 263，部分支持 | 为通知组增加路径标记。 |
| [`io_pgetevents`](syscalls/events.md#io_pgetevents) | 292，已接入 | 292，已接入 | 收取异步完成事件。 |
| [`io_uring_setup`](syscalls/events.md#io_uring_setup) | 425，部分支持 | 425，部分支持 | 创建提交和完成环。 |
| [`io_uring_enter`](syscalls/events.md#io_uring_enter) | 426，部分支持 | 426，部分支持 | 通知内核消费提交环中的 to_submit 项，并按指定门槛等待完成。 |
| [`io_uring_register`](syscalls/events.md#io_uring_register) | 427，部分支持 | 427，部分支持 | 由 opcode 选择环的资源登记或控制操作。 |
| [`epoll_pwait2`](syscalls/events.md#epoll_pwait2) | 441，已接入 | 441，已接入 | 等待集合事件。 |

## 消息队列、信号量与进程间共享内存

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`mq_open`](syscalls/ipc.md#mq_open) | 180，已接入 | 180，已接入 | 按 name 打开或创建消息队列，返回描述符。 |
| [`mq_unlink`](syscalls/ipc.md#mq_unlink) | 181，已接入 | 181，已接入 | 撤下名字对应的消息队列。 |
| [`mq_timedsend`](syscalls/ipc.md#mq_timedsend) | 182，已接入 | 182，已接入 | 发送 len 字节消息及优先级 prio。 |
| [`mq_timedreceive`](syscalls/ipc.md#mq_timedreceive) | 183，已接入 | 183，已接入 | 接收最高优先级的消息。 |
| [`mq_notify`](syscalls/ipc.md#mq_notify) | 184，已接入 | 184，已接入 | 登记消息到达通知。 |
| [`mq_getsetattr`](syscalls/ipc.md#mq_getsetattr) | 185，已接入 | 185，已接入 | 查询或改变队列描述符属性。 |
| [`msgget`](syscalls/ipc.md#msgget) | 186，已接入 | 186，已接入 | 按 key 查找或建立系统 V 消息队列。 |
| [`msgctl`](syscalls/ipc.md#msgctl) | 187，已接入 | 187，已接入 | 控制编号为 msqid 的消息队列。 |
| [`msgrcv`](syscalls/ipc.md#msgrcv) | 188，已接入 | 188，已接入 | 按有符号 msgtyp 选择消息，msgsz 是正文容量。 |
| [`msgsnd`](syscalls/ipc.md#msgsnd) | 189，已接入 | 189，已接入 | 提交 msgp 中的正数类型和 msgsz 字节正文。 |
| [`semget`](syscalls/ipc.md#semget) | 190，已接入 | 190，已接入 | 查找或建立系统 V 信号量集合。 |
| [`semctl`](syscalls/ipc.md#semctl) | 191，已接入 | 191，已接入 | 对集合执行控制命令。 |
| [`semtimedop`](syscalls/ipc.md#semtimedop) | 192，已接入 | 192，已接入 | 按 ops 数组提交 nsops 个信号量操作，原子应用或等待。 |
| [`semop`](syscalls/ipc.md#semop) | 193，已接入 | 193，已接入 | 按数组提交 nsops 个信号量增减或等零操作。 |
| [`shmget`](syscalls/ipc.md#shmget) | 194，已接入 | 194，已接入 | 查找或建立系统 V 共享内存段。 |
| [`shmctl`](syscalls/ipc.md#shmctl) | 195，已接入 | 195，已接入 | 查询共享内存段属性。 |
| [`shmat`](syscalls/ipc.md#shmat) | 196，已接入 | 196，已接入 | 把共享内存段映射到调用进程。 |
| [`shmdt`](syscalls/ipc.md#shmdt) | 197，已接入 | 197，已接入 | 解除以 shmaddr 为返回地址的共享内存附着，归还该映射持有的引用。 |

## 通信端点与报文传输

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`socket`](syscalls/network.md#socket) | 198，部分支持 | 198，部分支持 | 创建 IPv4 字节流套接字。 |
| [`socketpair`](syscalls/network.md#socketpair) | 199，部分支持 | 199，部分支持 | 建立一对已经连接的本地字节流套接字，按顺序把两个描述符写入 int sv[2]。 |
| [`bind`](syscalls/network.md#bind) | 200，已接入 | 200，已接入 | 把本地地址绑定到套接字。 |
| [`listen`](syscalls/network.md#listen) | 201，已接入 | 201，已接入 | 把面向连接的套接字转换为监听对象，backlog 是待接纳连接的队列请求上限。 |
| [`accept`](syscalls/network.md#accept) | 202，已接入 | 202，已接入 | 从监听套接字接纳一个连接，返回新的描述符。 |
| [`connect`](syscalls/network.md#connect) | 203，已接入 | 203，已接入 | 连接到 addr 指定的对端，addrlen 为地址字节数。 |
| [`getsockname`](syscalls/network.md#getsockname) | 204，已接入 | 204，已接入 | 取得套接字的本地地址，addrlen 先给出 addr 的容量，再接收实际长度。 |
| [`getpeername`](syscalls/network.md#getpeername) | 205，已接入 | 205，已接入 | 取得已连接套接字的对端地址，缓冲区容量和实际长度通过 addrlen 传递。 |
| [`sendto`](syscalls/network.md#sendto) | 206，已接入 | 206，已接入 | 从 buf 发送最多 len 字节。 |
| [`recvfrom`](syscalls/network.md#recvfrom) | 207，已接入 | 207，已接入 | 收取最多 len 字节到 buf。 |
| [`setsockopt`](syscalls/network.md#setsockopt) | 208，部分支持 | 208，部分支持 | 设置套接字选项。 |
| [`getsockopt`](syscalls/network.md#getsockopt) | 209，部分支持 | 209，部分支持 | 读取套接字选项。 |
| [`shutdown`](syscalls/network.md#shutdown) | 210，已接入 | 210，已接入 | 关闭连接的发送方向。 |
| [`sendmsg`](syscalls/network.md#sendmsg) | 211，已接入 | 211，已接入 | 按 msghdr 的向量、目的地址和控制区发送消息。 |
| [`recvmsg`](syscalls/network.md#recvmsg) | 212，已接入 | 212，已接入 | 按 msghdr 提供的向量、地址及控制区收取消息。 |
| [`accept4`](syscalls/network.md#accept4) | 242，已接入 | 242，已接入 | 接纳连接并设置新描述符状态。 |
| [`recvmmsg`](syscalls/network.md#recvmmsg) | 243，已接入 | 243，已接入 | 批量接收最多 vlen 条消息，messages 为 mmsghdr 数组。 |
| [`sendmmsg`](syscalls/network.md#sendmmsg) | 269，已接入 | 269，已接入 | 批量发送 mmsghdr 数组中的最多 vlen 条消息，成功接纳条目逐条写回 msg_len，返回完成条数。 |

## 凭据、密钥与系统控制

| 系统调用 | RISC-V | LoongArch | BoarOS 实际行为 |
| --- | --- | --- | --- |
| [`capget`](syscalls/security.md#capget) | 90，已接入 | 90，已接入 | 按 header 的进程编号和版本读取能力集。 |
| [`capset`](syscalls/security.md#capset) | 91，已接入 | 91，已接入 | 按版本导入三个能力集，验证新集合相对于原集合的权限和包含关系，再提交给调用线程。 |
| [`syslog`](syscalls/security.md#syslog) | 116，部分支持 | 116，部分支持 | 按 type 读取或控制内核日志。 |
| [`setregid`](syscalls/security.md#setregid) | 143，已接入 | 143，已接入 | 设置真实组和有效组编号。 |
| [`setgid`](syscalls/security.md#setgid) | 144，已接入 | 144，已接入 | 按权限设置调用线程的组身份。 |
| [`setreuid`](syscalls/security.md#setreuid) | 145，已接入 | 145，已接入 | 设置真实用户与有效用户编号。 |
| [`setuid`](syscalls/security.md#setuid) | 146，已接入 | 146，已接入 | 按权限设置调用线程的用户身份。 |
| [`setresuid`](syscalls/security.md#setresuid) | 147，已接入 | 147，已接入 | 分别设置真实、有效和保存的用户编号。 |
| [`getresuid`](syscalls/security.md#getresuid) | 148，已接入 | 148，已接入 | 将真实、有效和保存的用户编号按顺序写入三个输出地址。 |
| [`setresgid`](syscalls/security.md#setresgid) | 149，已接入 | 149，已接入 | 分别设置真实、有效和保存的组编号。 |
| [`getresgid`](syscalls/security.md#getresgid) | 150，已接入 | 150，已接入 | 将真实、有效和保存的组编号按顺序写入三个输出地址。 |
| [`setfsuid`](syscalls/security.md#setfsuid) | 151，已接入 | 151，已接入 | 尝试设置文件权限检查使用的用户编号，返回之前的文件系统用户编号。 |
| [`setfsgid`](syscalls/security.md#setfsgid) | 152，已接入 | 152，已接入 | 尝试设置文件权限检查使用的组编号，返回之前的文件系统组编号。 |
| [`getgroups`](syscalls/security.md#getgroups) | 158，已接入 | 158，已接入 | 读取附加组编号数组。 |
| [`setgroups`](syscalls/security.md#setgroups) | 159，已接入 | 159，已接入 | 以 list 中 size 个组编号替换附加组集合，要求具备 CAP_SETGID。 |
| [`uname`](syscalls/security.md#uname) | 160，已接入 | 160，已接入 | 把当前主机名空间内的内核名、主机名、版本、发布号、机器类型及域名写入 utsname 结构。 |
| [`sethostname`](syscalls/security.md#sethostname) | 161，已接入 | 161，已接入 | 设置当前主机名空间的主机名。 |
| [`setdomainname`](syscalls/security.md#setdomainname) | 162，已接入 | 162，已接入 | 设置当前主机名空间的网络信息服务域名，按字节复制并验证相应权限。 |
| [`getuid`](syscalls/security.md#getuid) | 174，已接入 | 174，已接入 | 返回调用线程的真实用户编号。 |
| [`geteuid`](syscalls/security.md#geteuid) | 175，已接入 | 175，已接入 | 返回调用线程的有效用户编号。 |
| [`getgid`](syscalls/security.md#getgid) | 176，已接入 | 176，已接入 | 返回调用线程的真实组编号。 |
| [`getegid`](syscalls/security.md#getegid) | 177，已接入 | 177，已接入 | 返回调用线程的有效组编号。 |
| [`sysinfo`](syscalls/security.md#sysinfo) | 179，已接入 | 179，已接入 | 读取系统运行秒数、负载、内存及进程计数，写入 struct sysinfo。 |
| [`add_key`](syscalls/security.md#add_key) | 217，已接入 | 217，已接入 | 创建或更新密钥并向 keyring 链接。 |
| [`request_key`](syscalls/security.md#request_key) | 218，部分支持 | 218，部分支持 | 按类型和描述搜索请求者可访问的密钥。 |
| [`keyctl`](syscalls/security.md#keyctl) | 219，部分支持 | 219，部分支持 | 按命令操作密钥和密钥环。 |
| [`seccomp`](syscalls/security.md#seccomp) | 277，部分支持 | 277，部分支持 | 用 struct sock_fprog 提交系统调用过滤程序。 |
| [`getrandom`](syscalls/security.md#getrandom) | 278，已接入 | 278，已接入 | 向 buf 写入最多 count 字节的随机数据，返回实际字节数。 |
| [`bpf`](syscalls/security.md#bpf) | 280，部分支持 | 280，部分支持 | 用 union bpf_attr 提交过滤器对象命令。 |

## 固定表中尚未接入的编号

| 系统调用 | RISC-V | LoongArch | Linux 资料 |
| --- | --- | --- | --- |
| `lookup_dcookie` | 18，Linux 保留旧编号 | 18，Linux 保留旧编号 | [Linux lookup_dcookie(2)](https://man7.org/linux/man-pages/man2/lookup_dcookie.2.html) |
| `nfsservctl` | 42，Linux 保留旧编号 | 42，Linux 保留旧编号 | [Linux nfsservctl(2)](https://man7.org/linux/man-pages/man2/nfsservctl.2.html) |
| `quotactl` | 60，尚未接入 | 60，尚未接入 | [Linux quotactl(2)](https://man7.org/linux/man-pages/man2/quotactl.2.html) |
| `kexec_load` | 104，尚未接入 | 104，尚未接入 | [Linux kexec_load(2)](https://man7.org/linux/man-pages/man2/kexec_load.2.html) |
| `init_module` | 105，尚未接入 | 105，尚未接入 | [Linux init_module(2)](https://man7.org/linux/man-pages/man2/init_module.2.html) |
| `delete_module` | 106，尚未接入 | 106，尚未接入 | [Linux delete_module(2)](https://man7.org/linux/man-pages/man2/delete_module.2.html) |
| `swapon` | 224，尚未接入 | 224，尚未接入 | [Linux swapon(2)](https://man7.org/linux/man-pages/man2/swapon.2.html) |
| `swapoff` | 225，尚未接入 | 225，尚未接入 | [Linux swapoff(2)](https://man7.org/linux/man-pages/man2/swapoff.2.html) |
| `remap_file_pages` | 234，尚未接入 | 234，尚未接入 | [Linux remap_file_pages(2)](https://man7.org/linux/man-pages/man2/remap_file_pages.2.html) |
| `mbind` | 235，尚未接入 | 235，尚未接入 | [Linux mbind(2)](https://man7.org/linux/man-pages/man2/mbind.2.html) |
| `get_mempolicy` | 236，尚未接入 | 236，尚未接入 | [Linux get_mempolicy(2)](https://man7.org/linux/man-pages/man2/get_mempolicy.2.html) |
| `set_mempolicy` | 237，尚未接入 | 237，尚未接入 | [Linux set_mempolicy(2)](https://man7.org/linux/man-pages/man2/set_mempolicy.2.html) |
| `migrate_pages` | 238，尚未接入 | 238，尚未接入 | [Linux migrate_pages(2)](https://man7.org/linux/man-pages/man2/migrate_pages.2.html) |
| `move_pages` | 239，尚未接入 | 239，尚未接入 | [Linux move_pages(2)](https://man7.org/linux/man-pages/man2/move_pages.2.html) |
| `finit_module` | 273，尚未接入 | 273，尚未接入 | [Linux finit_module(2)](https://man7.org/linux/man-pages/man2/finit_module.2.html) |
| `pkey_mprotect` | 288，尚未接入 | 288，尚未接入 | [Linux pkey_mprotect(2)](https://man7.org/linux/man-pages/man2/pkey_mprotect.2.html) |
| `pkey_alloc` | 289，尚未接入 | 289，尚未接入 | [Linux pkey_alloc(2)](https://man7.org/linux/man-pages/man2/pkey_alloc.2.html) |
| `pkey_free` | 290，尚未接入 | 290，尚未接入 | [Linux pkey_free(2)](https://man7.org/linux/man-pages/man2/pkey_free.2.html) |
| `kexec_file_load` | 294，尚未接入 | 294，尚未接入 | [Linux kexec_file_load(2)](https://man7.org/linux/man-pages/man2/kexec_file_load.2.html) |
| `process_madvise` | 440，尚未接入 | 440，尚未接入 | [Linux process_madvise(2)](https://man7.org/linux/man-pages/man2/process_madvise.2.html) |
| `quotactl_fd` | 443，尚未接入 | 443，尚未接入 | [Linux quotactl_fd(2)](https://man7.org/linux/man-pages/man2/quotactl_fd.2.html) |
| `landlock_create_ruleset` | 444，尚未接入 | 444，尚未接入 | [Linux landlock_create_ruleset(2)](https://man7.org/linux/man-pages/man2/landlock_create_ruleset.2.html) |
| `landlock_add_rule` | 445，尚未接入 | 445，尚未接入 | [Linux landlock_add_rule(2)](https://man7.org/linux/man-pages/man2/landlock_add_rule.2.html) |
| `landlock_restrict_self` | 446，尚未接入 | 446，尚未接入 | [Linux landlock_restrict_self(2)](https://man7.org/linux/man-pages/man2/landlock_restrict_self.2.html) |
| `process_mrelease` | 448，尚未接入 | 448，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L391) |
| `set_mempolicy_home_node` | 450，尚未接入 | 450，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L393) |
| `map_shadow_stack` | 453，尚未接入 | 453，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L396) |
| `futex_wake` | 454，尚未接入 | 454，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L397) |
| `futex_wait` | 455，尚未接入 | 455，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L398) |
| `futex_requeue` | 456，尚未接入 | 456，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L399) |
| `lsm_get_self_attr` | 459，尚未接入 | 459，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L402) |
| `lsm_set_self_attr` | 460，尚未接入 | 460，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L403) |
| `lsm_list_modules` | 461，尚未接入 | 461，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L404) |
| `mseal` | 462，尚未接入 | 462，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L405) |
| `setxattrat` | 463，尚未接入 | 463，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L406) |
| `getxattrat` | 464，尚未接入 | 464，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L407) |
| `listxattrat` | 465，尚未接入 | 465，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L408) |
| `removexattrat` | 466，尚未接入 | 466，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L409) |
| `open_tree_attr` | 467，尚未接入 | 467，尚未接入 | [Linux open_tree_attr(2)](https://man7.org/linux/man-pages/man2/open_tree_attr.2.html) |
| `file_getattr` | 468，尚未接入 | 468，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L411) |
| `file_setattr` | 469，尚未接入 | 469，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L412) |
| `listns` | 470，尚未接入 | 470，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L413) |
| `rseq_slice_yield` | 471，尚未接入 | 471，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L414) |
| `fchroot` | 472，尚未接入 | 472，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L415) |
