# 系统调用覆盖与语义索引

本页按名称和编号列出 BoarOS 对 Linux 应用二进制接口（Application Binary Interface，ABI）的支持。先选程序运行的架构，再点开系统调用名，查阅参数、支持的标志组合、返回值和典型错误。使用 C 库的程序还需要区分内核返回值与包装函数返回值，见下文的 `brk()` 例子。

| 表中状态 | 含义 |
| :--- | :--- |
| **已接入** | 该入口已实现表中描述的主要行为。资源上限和使用条件见对应分卷。 |
| **部分支持** | 程序可以使用列出的命令、标志组合和对象类型。其余请求可能返回功能未实现、操作不支持或参数无效，具体错误取决于调用条件。 |
| **尚未接入** | 参考 Linux 编号表已为该架构分配编号，但 BoarOS 尚未实现，分派返回 `-ENOSYS`（`-38`，功能未实现）。 |
| **Linux 保留旧编号** | 固定版本参考表保留名称与编号，但 Linux 入口本身为 `sys_ni_syscall`，调用固定返回 `-ENOSYS`。 |
| **无编号** | 参考 Linux 的该架构原生表未分配此系统调用号；用户态 C 库（`glibc` / `musl`）通常自动改用通用替代接口（例如 LoongArch 上用 `prlimit64` 替代 `getrlimit`/`setrlimit`）。 |
| **BoarOS 旧入口** | BoarOS 为兼容旧程序保留 `renameat(38)`；RISC-V 与 LoongArch 原生表默认改用 `renameat2(276)`，而 AArch64 原生表本就保留 `renameat(38)`。 |

### 三架构覆盖统计

统计范围包括架构陷入入口、公共快速路径和通用分派器。按架构分别统计不同的系统调用编号。比如 `ioctl()` 无论处理多少设备命令，都计作一个入口。三种架构共有 287 个编号，其中包括通过旧编号调用的兼容入口。

| 目标架构 | 已接入 | 部分支持 | BoarOS 旧入口 | 合计 | 公共集合以外的编号 |
| --- | ---: | ---: | ---: | ---: | --- |
| RISC-V 64（RV64） | 226 | 64 | 1 | **291** | `getrlimit(163)`、`setrlimit(164)`、`riscv_hwprobe(258)`、`riscv_flush_icache(259)` |
| LoongArch 64（LA64） | 224 | 62 | 1 | **287** | 资源限额通过公共入口 `prlimit64(261)` 访问 |
| AArch64（ARM64） | 228 | 62 | 0 | **290** | `getrlimit(163)`、`setrlimit(164)`、`map_shadow_stack(453)` |

`renameat(38)` 在 AArch64 上属于原生入口，在 RISC-V 和 LoongArch 上属于 BoarOS 保留的旧入口。统计时每个架构只计算一次。三种架构的陷入指令分别见[系统调用分派](modules/kernel-syscall.md)。

对照范围采用仓库固定的 Linux 源码快照，按通用表的 `common`、`64` 条目和各架构选择的入口核对。

[固定参考版本](../references/sources.tsv) · [Linux 编号表](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl) · [Linux man-pages](https://www.kernel.org/doc/man-pages/) · [Linux 用户空间接口文档](https://docs.kernel.org/userspace-api/index.html) · [BoarOS 系统调用分派机制](modules/kernel-syscall.md) · [接口行为与验证](verification.md)

### 分卷目录

- [文件、路径与读写](syscalls/files.md) · [挂载与命名空间](syscalls/mounts.md) · [虚拟内存与地址同步](syscalls/memory.md)
- [进程、线程与调度](syscalls/process.md) · [信号投递与处理](syscalls/signals.md) · [时钟与定时器](syscalls/time.md)
- [事件通知、跟踪与异步输入输出](syscalls/events.md) · [消息队列、信号量与进程间共享内存](syscalls/ipc.md) · [通信端点与报文传输](syscalls/network.md)
- [凭据、密钥与系统控制](syscalls/security.md) · [固定表中尚未接入的编号](#固定表中尚未接入的编号)

---

## 原始系统调用层与标准 C 库封装层的区别

以读取符号链接为例。假设 `path` 指向有效的符号链接，`buf` 是有效缓冲区。程序把缓冲区长度设为零，在不同层次会看到不同的错误表示。

| 观察位置 | 如何发起请求 | 看到的结果 |
| --- | --- | --- |
| 处理器寄存器 | 传入编号 78、`AT_FDCWD`、`path`、`buf`、`0`，执行 RISC-V 的 `ecall`、LoongArch 的 `syscall 0` 或 AArch64 的 `svc #0` | 内核返回 `-EINVAL`，即 −22，表示长度无效。本索引使用这一层的负错误码 |
| C 库的通用调用函数 | `syscall(SYS_readlinkat, AT_FDCWD, path, buf, 0)`，其中 `AT_FDCWD` 表示相对路径从当前工作目录开始查找 | C 库把内核返回的负错误码转换成 −1，并把当前线程的 `errno` 设为 `EINVAL` |
| C 库的具名函数 | `readlinkat(AT_FDCWD, path, buf, 0)` | 结果取决于包装函数传给内核的实际参数。有的实现传递原长度，有的实现使用一字节临时缓冲区，再向调用者返回零 |

`brk()` 的差别在返回值。`long top = syscall(SYS_brk, 0)` 可以查询当前堆顶。请求地址越界或内存不足时，内核保留原堆顶并返回它。应用通过 `int brk(void *addr)` 调用时，C 库按自己的约定报告成功或失败。例如 glibc 比较内核返回的地址与请求地址，向应用返回 0 或 −1。

还要留意正错误号。部分可移植操作系统接口（Portable Operating System Interface，POSIX）函数直接返回错误号。比如 `clock_nanosleep(clock, flags, &req, &rem)` 遇到信号中断会返回 `EINTR`。此时应检查函数返回值。详见 [Linux 系统调用手册](https://man7.org/linux/man-pages/man2/syscall.2.html)。

<details>
<summary>常见内核术语与英文缩写</summary>

| 缩写 | 中英文全称 | 简要含义 |
| :--- | :--- | :--- |
| **FD / OFD** | 文件描述符（File Descriptor）/ 打开文件描述（Open File Description） | FD 是进程内的整数句柄槽位；OFD 是内核中保存共享读写偏移与打开标志的对象，多个 FD 可经 `dup`/`fork` 指向同一 OFD。 |
| **VFS / VMA** | 虚拟文件系统（Virtual File System）/ 虚拟内存区域（Virtual Memory Area） | VFS 统一抽象各类文件系统；VMA 描述进程虚拟地址空间中一段连续且属性一致的映射区间。 |
| **PID / TID / TGID** | 进程号（Process ID）/ 线程号（Thread ID）/ 线程组号（Thread Group ID） | Linux 内核以线程为调度单位，同属一进程的线程共享同一 TGID（即用户态 `getpid()` 所见值），各有独立 TID。 |
| **UID / GID** | 用户标识（User ID）/ 组标识（Group ID） | 标识进程所属用户与用户组，细分为真实（real）、有效（effective）、保存设置（saved set）与文件系统（fs）四类。 |
| **PI / NUMA** | 优先级继承（Priority Inheritance）/ 非一致性内存访问（Non-Uniform Memory Access） | PI 防止高优先级线程等低优先级持锁者发生优先级反转；NUMA 指多路服务器中不同处理器访问内存延迟不同的架构（BoarOS 当前报告单节点 `0`）。 |
| **vDSO** | 虚拟动态共享对象（Virtual Dynamic Shared Object） | 内核映射到每个用户进程的小段只读共享代码，供 C 库在用户态查询时钟、生成随机字节和从信号处理函数返回，具体入口见[时钟与共享代码](modules/kernel-time.md)。 |
| **AIO / SQ / CQ / SQE** | 异步输入输出（Asynchronous I/O）/ 提交队列（Submission Queue）/ 完成队列（Completion Queue）/ 提交队列条目（Submission Queue Entry） | `io_uring` 通过共享的提交队列和完成队列传递请求与结果。原生 AIO 通过 `io_submit(ctx, nr, iocbpp)` 提交请求指针数组，内核把结果写入共享完成环。 |
| **TTY / PTY / RTC** | 电传打字机终端（Teletypewriter）/ 伪终端（Pseudo-Terminal）/ 硬件实时时钟（Real-Time Clock） | TTY/PTY 提供行编辑、回显与会话作业控制；RTC 在断电后依靠电池维持真实墙钟时间。 |
| **IPC / PMU** | 进程间通信（Inter-Process Communication）/ 性能监控单元（Performance Monitoring Unit） | IPC 包含消息队列、信号量与共享内存；PMU 是处理器内置的硬件事件（周期、退休指令）计数器。 |
| **eBPF / cBPF / BTF / JIT** | 扩展/经典伯克利包过滤器（Extended/Classic Berkeley Packet Filter）/ BPF 类型格式（BPF Type Format）/ 即时编译（Just-In-Time） | 允许用户将经内核校验的小程序安全载入内核执行报文过滤与事件跟踪；BTF 描述内核数据结构供观测工具自省。 |

</details>
---

## 文件、路径与读写

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`setxattr`](syscalls/files.md#setxattr) | 5，已接入 | 5，已接入 | 5，已接入 | 为 `path` 目标对象写入扩展属性 `name`；`flags` 支持 `0`、`XATTR_CREATE`、`XATTR_REPLACE`，属性名最长 `255` 字节、值最大 `64 KiB`。 |
| [`lsetxattr`](syscalls/files.md#lsetxattr) | 6，已接入 | 6，已接入 | 6，已接入 | 与 `setxattr` 相同，但不跟随末级符号链接（作用于链接本身）。 |
| [`fsetxattr`](syscalls/files.md#fsetxattr) | 7，已接入 | 7，已接入 | 7，已接入 | 与 `setxattr` 相同，改用打开文件描述符 `fd` 指定目标；拒绝 `O_PATH` 描述符（`-EBADF`）。 |
| [`getxattr`](syscalls/files.md#getxattr) | 8，已接入 | 8，已接入 | 8，已接入 | 读取 `path` 目标的扩展属性 `name`；`size == 0` 时返回属性值所需字节数而不拷贝数据。 |
| [`lgetxattr`](syscalls/files.md#lgetxattr) | 9，已接入 | 9，已接入 | 9，已接入 | 与 `getxattr` 相同，不跟随末级符号链接。 |
| [`fgetxattr`](syscalls/files.md#fgetxattr) | 10，已接入 | 10，已接入 | 10，已接入 | 与 `getxattr` 相同，按 `fd` 读取扩展属性；拒绝 `O_PATH`（`-EBADF`）。 |
| [`listxattr`](syscalls/files.md#listxattr) | 11，已接入 | 11，已接入 | 11，已接入 | 枚举 `path` 目标所有扩展属性名称（NUL 分隔序列）；无后端数据时返回 `0`。 |
| [`llistxattr`](syscalls/files.md#llistxattr) | 12，已接入 | 12，已接入 | 12，已接入 | 与 `listxattr` 相同，不跟随末级符号链接。 |
| [`flistxattr`](syscalls/files.md#flistxattr) | 13，已接入 | 13，已接入 | 13，已接入 | 与 `listxattr` 相同，按 `fd` 枚举；拒绝 `O_PATH`（`-EBADF`）。 |
| [`removexattr`](syscalls/files.md#removexattr) | 14，已接入 | 14，已接入 | 14，已接入 | 移除 `path` 目标上的扩展属性 `name`。 |
| [`lremovexattr`](syscalls/files.md#lremovexattr) | 15，已接入 | 15，已接入 | 15，已接入 | 与 `removexattr` 相同，不跟随末级符号链接。 |
| [`fremovexattr`](syscalls/files.md#fremovexattr) | 16，已接入 | 16，已接入 | 16，已接入 | 与 `removexattr` 相同，按 `fd` 移除扩展属性；拒绝 `O_PATH`（`-EBADF`）。 |
| [`getcwd`](syscalls/files.md#getcwd) | 17，已接入 | 17，已接入 | 17，已接入 | 读取当前工作目录绝对路径到 `buf`（含 NUL 字节数，最大 `4096`）；处于 `chroot`/`pivot_root` 外部时前缀为 `(unreachable)`。 |
| [`dup`](syscalls/files.md#dup) | 23，已接入 | 23，已接入 | 23，已接入 | 为 `oldfd` 分配最小可用空闲描述符，共享同一个打开文件描述，新描述符清除 `FD_CLOEXEC`。 |
| [`dup3`](syscalls/files.md#dup3) | 24，已接入 | 24，已接入 | 24，已接入 | 将 `oldfd` 原子复制到指定 `newfd`（必要时先关闭原 `newfd`）；`flags` 仅允许 `0` 或 `O_CLOEXEC`，`oldfd == newfd` 返回 `-EINVAL`。 |
| [`fcntl`](syscalls/files.md#fcntl) | 25，部分支持 | 25，部分支持 | 25，部分支持 | 支持描述符与文件状态控制（`F_DUPFD*`、`F_GET/SETFD`、`F_GET/SETFL`）、记录锁与 OFD 锁（`F_GETLK/SETLK*`、`F_OFD_*`）、异步属主与信号（`F_SETOWN*`、`F_SETSIG`）、文件租约（`F_GET/SETLEASE`）、tmpfs/hugetlbfs 密封（`F_ADD/GET_SEALS`）及管道容量（`F_SETPIPE_SZ/GETPIPE_SZ`）；`O_PATH` 仅允许 `GETFD/SETFD/GETFL/DUPFD*`。 |
| [`ioctl`](syscalls/files.md#ioctl) | 29，部分支持 | 29，部分支持 | 29，部分支持 | 按对象分派控制命令：覆盖 `FIONBIO`/`FIONREAD`/`FIOSETOWN`/`FS_IOC_*`、网络接口与默认路由（`SIOC*`）、命名空间查询（`NS_GET_*`）、块设备（`BLK*`）、回环（`LOOP_*`）、TTY/PTY（`TC*`/`TIOC*`）、随机数池（`RND*`）、RTC（`RTC_*`）、`seccomp` 通知与 `perf_event` 控制；不支持命令返回 `-ENOTTY` / `-ENOTSUP`。 |
| [`flock`](syscalls/files.md#flock) | 32，已接入 | 32，已接入 | 32，已接入 | 对打开文件描述施加或释放协作锁：支持 `LOCK_SH`（共享锁）、`LOCK_EX`（排他锁）、`LOCK_UN`（解锁）与 `LOCK_NB`（非阻塞）；过时 `LOCK_MAND` 作为空操作返回 `0`。 |
| [`mknodat`](syscalls/files.md#mknodat) | 33，已接入 | 33，已接入 | 33，已接入 | 在 `dirfd` 目录下创建特殊/普通文件节点：支持 `S_IFREG`、`S_IFCHR`、`S_IFBLK`（后两者需 `CAP_MKNOD`）、`S_IFIFO`、`S_IFSOCK`；禁止 `S_IFDIR`（`-EPERM`）。 |
| [`mkdirat`](syscalls/files.md#mkdirat) | 34，已接入 | 34，已接入 | 34，已接入 | 在 `dirfd` 目录下创建权限经进程 `umask` 掩码裁剪后的新目录。 |
| [`unlinkat`](syscalls/files.md#unlinkat) | 35，已接入 | 35，已接入 | 35，已接入 | 删除目录项；`flags` 仅支持 `0`（删除文件/链接）或 `AT_REMOVEDIR`（删除空目录）。 |
| [`symlinkat`](syscalls/files.md#symlinkat) | 36，已接入 | 36，已接入 | 36，已接入 | 在 `newdirfd` 目录下创建内容为 `target` 的符号链接 `linkpath`。 |
| [`linkat`](syscalls/files.md#linkat) | 37，已接入 | 37，已接入 | 37，已接入 | 建立硬链接；`flags` 支持 `AT_SYMLINK_FOLLOW` 与 `AT_EMPTY_PATH`（空路径需 `CAP_DAC_READ_SEARCH` 或匹配属主），支持在 `tmpfs`/`ext4` 将非 `O_EXCL` 的 `O_TMPFILE` 链接入目录。 |
| [`renameat`](syscalls/files.md#renameat) | 38，BoarOS 旧入口 | 38，BoarOS 旧入口 | 38，已接入 | 在同一挂载与文件系统实例内原子重命名或移动目录项（等价于 `flags = 0` 的 `renameat2`）。 |
| [`statfs`](syscalls/files.md#statfs) | 43，已接入 | 43，已接入 | 43，已接入 | 查询 `path` 所在挂载的文件系统类型、块大小、块/inode 用量、文件系统标识与挂载标志，填充 `120` 字节 `struct statfs`。 |
| [`fstatfs`](syscalls/files.md#fstatfs) | 44，已接入 | 44，已接入 | 44，已接入 | 与 `statfs` 相同，按 `fd` 查询所属文件系统统计信息。 |
| [`truncate`](syscalls/files.md#truncate) | 45，已接入 | 45，已接入 | 45，已接入 | 将 `path` 指向的常规文件截断或零扩展至 `length` 字节，遵循写入权限、追加保护与密封检查。 |
| [`ftruncate`](syscalls/files.md#ftruncate) | 46，已接入 | 46，已接入 | 46，已接入 | 按可写 `fd` 将文件调整为 `length` 字节，支持常规文件与符合条件的对象。 |
| [`fallocate`](syscalls/files.md#fallocate) | 47，部分支持 | 47，部分支持 | 47，部分支持 | `ext4` 的区段文件支持预分配、打洞和清零，`tmpfs` 与 `hugetlbfs` 支持预分配和打洞，`overlay` 委托上层。支持设备清零命令的裸块设备接受 `ZERO_RANGE` 及 `ZERO_RANGE \| KEEP_SIZE`。 |
| [`faccessat`](syscalls/files.md#faccessat) | 48，已接入 | 48，已接入 | 48，已接入 | 使用真实 UID/GID 检查对 `dirfd` 相对路径的访问权（`mode` 支持 `F_OK`、`R_OK`、`W_OK`、`X_OK` 位组合，固定 `flags = 0`）。 |
| [`chdir`](syscalls/files.md#chdir) | 49，已接入 | 49，已接入 | 49，已接入 | 将进程当前工作目录切换至 `path` 指定的目录，检查目标为目录及执行（搜索）权限。 |
| [`fchdir`](syscalls/files.md#fchdir) | 50，已接入 | 50，已接入 | 50，已接入 | 通过已打开目录描述符 `fd` 切换工作目录。 |
| [`chroot`](syscalls/files.md#chroot) | 51，已接入 | 51，已接入 | 51，已接入 | 切换进程路径解析根目录；要求具备 `CAP_SYS_CHROOT` 能力。 |
| [`fchmod`](syscalls/files.md#fchmod) | 52，已接入 | 52，已接入 | 52，已接入 | 按属主或 `CAP_FOWNER` 校验后修改 `fd` 对应文件权限模式位（`S_ISUID`/`S_ISGID`/`S_ISVTX`/`0777`）。 |
| [`fchmodat`](syscalls/files.md#fchmodat) | 53，已接入 | 53，已接入 | 53，已接入 | 按 `dirfd` 与 `pathname` 修改目标对象权限位（固定 `flags = 0` 跟随符号链接）。 |
| [`fchownat`](syscalls/files.md#fchownat) | 54，已接入 | 54，已接入 | 54，已接入 | 修改目标所有者 UID 与属组 GID（传 `(uid_t)-1` 或 `(gid_t)-1` 保持原值）；`flag` 支持 `AT_SYMLINK_NOFOLLOW` 与 `AT_EMPTY_PATH`。 |
| [`fchown`](syscalls/files.md#fchown) | 55，已接入 | 55，已接入 | 55，已接入 | 按 `fd` 修改目标对象的 UID 与 GID。 |
| [`openat`](syscalls/files.md#openat) | 56，部分支持 | 56，部分支持 | 56，部分支持 | 支持常用读写与创建标志（`O_RDONLY/WRONLY/RDWR`、`O_CREAT`、`O_EXCL`、`O_TRUNC`、`O_APPEND`、`O_NONBLOCK`、`O_SYNC/DSYNC`、`O_DIRECTORY`、`O_NOFOLLOW`、`O_NOATIME`、`O_CLOEXEC`、`O_PATH`）；`O_TMPFILE` 仅限 `tmpfs`/`hugetlbfs`/`ext4`，`O_DIRECT` 仅限块设备及实现直接对齐的 `ext4`/`vfat`。 |
| [`close`](syscalls/files.md#close) | 57，已接入 | 57，已接入 | 57，已接入 | 释放进程描述符表槽位；最后一个引用退出时刷新并销毁底层打开文件描述。 |
| [`pipe2`](syscalls/files.md#pipe2) | 59，已接入 | 59，已接入 | 59，已接入 | 创建单向匿名管道并将 `[read_fd, write_fd]` 写入用户数组；`flags` 仅支持 `0`、`O_CLOEXEC`、`O_NONBLOCK` 组合。 |
| [`getdents64`](syscalls/files.md#getdents64) | 61，已接入 | 61，已接入 | 61，已接入 | 从目录描述符当前偏移读取若干 8 字节对齐、变长 `struct linux_dirent64` 目录项记录。 |
| [`lseek`](syscalls/files.md#lseek) | 62，已接入 | 62，已接入 | 62，已接入 | 调整打开文件描述的读写偏移量（快路径入口）；支持 `SEEK_SET(0)`、`SEEK_CUR(1)`、`SEEK_END(2)`、`SEEK_DATA(3)`、`SEEK_HOLE(4)`，不可定位对象返回 `-ESPIPE`。 |
| [`read`](syscalls/files.md#read) | 63，已接入 | 63，已接入 | 63，已接入 | 从 `fd` 读取至多 `count` 字节到 `buf`（快路径入口）；单次上限受 `KERNEL_FILES_MAX_RW_COUNT`（页对齐 `INT32_MAX`）约束。 |
| [`write`](syscalls/files.md#write) | 64，已接入 | 64，已接入 | 64，已接入 | 将 `buf` 中至多 `count` 字节写入 `fd`（快路径入口），遵守 `O_APPEND`、管道原子阈值、密封及信号中断规则。 |
| [`readv`](syscalls/files.md#readv) | 65，已接入 | 65，已接入 | 65，已接入 | 将数据按顺序散布读取到至多 `1024` 个 `struct iovec` 缓冲区，并更新共享文件偏移。 |
| [`writev`](syscalls/files.md#writev) | 66，已接入 | 66，已接入 | 66，已接入 | 将至多 `1024` 个 `struct iovec` 缓冲区按顺序聚集写入 `fd`，并更新共享文件偏移。 |
| [`pread64`](syscalls/files.md#pread64) | 67，已接入 | 67，已接入 | 67，已接入 | 从显式偏移 `pos`（`pos >= 0`）读取至多 `count` 字节，不修改 `fd` 的共享文件位置。 |
| [`pwrite64`](syscalls/files.md#pwrite64) | 68，已接入 | 68，已接入 | 68，已接入 | 向显式偏移 `pos`（`pos >= 0`）写入至多 `count` 字节，不修改共享文件位置；忽略与位置相关时遵循 Linux `O_APPEND` 语义。 |
| [`preadv`](syscalls/files.md#preadv) | 69，已接入 | 69，已接入 | 69，已接入 | 从显式偏移 `pos`（`pos >= 0`）执行向量散布读取，不改动共享文件位置。 |
| [`pwritev`](syscalls/files.md#pwritev) | 70，已接入 | 70，已接入 | 70，已接入 | 向显式偏移 `pos`（`pos >= 0`）执行向量聚集写入，不改动共享文件位置。 |
| [`sendfile`](syscalls/files.md#sendfile) | 71，已接入 | 71，已接入 | 71，已接入 | 在内核态将常规文件 `in_fd` 数据复制到 `out_fd`（支持常规文件、套接字、管道及可写设备，`out_fd` 不可含 `O_APPEND`）；可选更新 `*offset`。 |
| [`vmsplice`](syscalls/files.md#vmsplice) | 75，已接入 | 75，已接入 | 75，已接入 | 在管道描述符与用户向量间移动数据；支持 `SPLICE_F_MOVE`/`NONBLOCK`/`MORE`/`GIFT` 位（`GIFT` 接受但不作零拷贝页赠予）。 |
| [`splice`](syscalls/files.md#splice) | 76，部分支持 | 76，部分支持 | 76，部分支持 | 在两个描述符（至少其一为管道且不相同）之间零用户态中转传输数据；非管道端支持常规文件、生成文件、块设备、套接字及实现 splice 的字符设备（`null`/`zero`/`full`/`random`/`urandom`）。 |
| [`tee`](syscalls/files.md#tee) | 77，已接入 | 77，已接入 | 77，已接入 | 在两个不同管道间非消费性复制至多 `len` 字节（源管道数据保留），支持标准 `SPLICE_F_*` 标志。 |
| [`readlinkat`](syscalls/files.md#readlinkat) | 78，已接入 | 78，已接入 | 78，已接入 | 读取符号链接目标字符串（最多 `bufsiz` 字节，不自动追加 NUL，空路径需 `AT` 语义检查，非符号链接返回 `-EINVAL`）。 |
| [`newfstatat`](syscalls/files.md#newfstatat) | 79，已接入 | 79，已接入 | 79，已接入 | 查询 `dirfd` 下路径属性填充 `128` 字节 `struct stat`；支持 `AT_SYMLINK_NOFOLLOW`、`AT_EMPTY_PATH`、`AT_NO_AUTOMOUNT`（后一标志局部树忽略）。 |
| [`fstat`](syscalls/files.md#fstat) | 80，已接入 | 80，已接入 | 80，已接入 | 按打开文件描述符 `fd` 查询元数据并填充 `128` 字节 `struct stat`。 |
| [`sync`](syscalls/files.md#sync) | 81，已接入 | 81，已接入 | 81，已接入 | 请求同步所有已挂载文件系统的脏数据页缓存与元数据。 |
| [`fsync`](syscalls/files.md#fsync) | 82，已接入 | 82，已接入 | 82，已接入 | 将 `fd` 对应文件全部已修改数据及索引元数据刷新到持久层（或等待设备刷新）。 |
| [`fdatasync`](syscalls/files.md#fdatasync) | 83，已接入 | 83，已接入 | 83，已接入 | 仅同步 `fd` 文件数据及检索数据所需元数据（省略无关时间戳等刷新）。 |
| [`sync_file_range`](syscalls/files.md#sync_file_range) | 84，部分支持 | 84，部分支持 | 84，部分支持 | 按 `SYNC_FILE_RANGE_WAIT_BEFORE(1)` / `WRITE(2)` / `WAIT_AFTER(4)` 控制普通文件区间写回；块设备与消息队列视作空操作返回 `0`，目录及生成文件返回 `-ESPIPE`。 |
| [`utimensat`](syscalls/files.md#utimensat) | 88，已接入 | 88，已接入 | 88，已接入 | 以纳秒精度设置访问时间 `atime` 与修改时间 `mtime`，支持 `UTIME_NOW`、`UTIME_OMIT` 及 `AT_SYMLINK_NOFOLLOW`。 |
| [`umask`](syscalls/files.md#umask) | 166，已接入 | 166，已接入 | 166，已接入 | 将进程文件模式创建掩码设置为 `mask & 0777`，用于新建文件/目录时屏蔽对应权限位，并返回旧掩码。 |
| [`readahead`](syscalls/files.md#readahead) | 213，已接入 | 213，已接入 | 213，已接入 | 对可读常规文件从 `offset` 起异步预读 `count` 字节到页缓存，不改动文件位置；非可读或非常规文件返回 `-EBADF` / `-EINVAL`。 |
| [`fadvise64`](syscalls/files.md#fadvise64) | 223，部分支持 | 223，部分支持 | 223，部分支持 | 接受 `POSIX_FADV_NORMAL(0)`、`RANDOM(1)`、`SEQUENTIAL(2)`、`WILLNEED(3)`、`DONTNEED(4)`、`NOREUSE(5)`；对其余建议码返回 `-EINVAL`，对非普通/内存/生成文件作空操作返回 `0`。 |
| [`name_to_handle_at`](syscalls/files.md#name_to_handle_at) | 264，已接入 | 264，已接入 | 264，已接入 | 为可导出文件生成唯一结构化 `struct file_handle` 及挂载 ID；支持 `AT_HANDLE_MNT_ID_UNIQUE`、`AT_HANDLE_FID`、`AT_SYMLINK_FOLLOW`、`AT_EMPTY_PATH`；`AT_HANDLE_CONNECTABLE` 返回 `-EOPNOTSUPP`。 |
| [`open_by_handle_at`](syscalls/files.md#open_by_handle_at) | 265，已接入 | 265，已接入 | 265，已接入 | 以 `mount_fd`（或 `AT_FDCWD`）选定挂载实例并按 `handle` 重新打开文件；需要 `CAP_DAC_READ_SEARCH`，拒绝 `O_PATH` 引用挂载描述符。 |
| [`syncfs`](syscalls/files.md#syncfs) | 267，已接入 | 267，已接入 | 267，已接入 | 同步 `fd` 所属整个挂载文件系统实例。 |
| [`renameat2`](syscalls/files.md#renameat2) | 276，已接入 | 276，已接入 | 276，已接入 | 原子重命名或交换文件；`flags` 支持 `0`、`RENAME_NOREPLACE(1)`、`RENAME_EXCHANGE(2)`，`RENAME_WHITEOUT(4)` 返回 `-ENOTSUP`。 |
| [`memfd_create`](syscalls/files.md#memfd_create) | 279，部分支持 | 279，部分支持 | 279，部分支持 | 创建匿名内存文件描述符；支持 `MFD_CLOEXEC`、`MFD_ALLOW_SEALING`、`MFD_HUGETLB`（仅支持默认大页阶，否则 `-ENODEV`）、`MFD_NOEXEC_SEAL`、`MFD_EXEC`；名称最长 `249` 字节。 |
| [`copy_file_range`](syscalls/files.md#copy_file_range) | 285，已接入 | 285，已接入 | 285，已接入 | 在同一文件系统实例的常规文件间拷贝（`flags` 必须为 `0`），跨文件系统/挂载返回 `-EXDEV`，拒绝重叠区间与 `O_APPEND` 输出。 |
| [`preadv2`](syscalls/files.md#preadv2) | 286，部分支持 | 286，部分支持 | 286，部分支持 | `pos == -1` 时按共享偏移读取；支持 `RWF_HIPRI`、`RWF_DSYNC`、`RWF_SYNC`、`RWF_APPEND`、`RWF_NOAPPEND`、`RWF_NOSIGNAL`、`RWF_NOWAIT`（仅缓存可读常规文件），`RWF_ATOMIC`/`RWF_DONTCACHE` 返回 `-EOPNOTSUPP`。 |
| [`pwritev2`](syscalls/files.md#pwritev2) | 287，部分支持 | 287，部分支持 | 287，部分支持 | `pos == -1` 时按共享偏移写入；支持 `RWF_DSYNC`/`SYNC`/`APPEND`/`NOAPPEND`/`NOSIGNAL`，写路径不支持 `RWF_NOWAIT`、`RWF_ATOMIC`、`RWF_DONTCACHE`（返回 `-EOPNOTSUPP`）。 |
| [`statx`](syscalls/files.md#statx) | 291，已接入 | 291，已接入 | 291，已接入 | 按掩码输出扩展属性结构 `struct statx`，支持 `STATX_BASIC_STATS`、`STATX_BTIME`、`STATX_MNT_ID` / `STATX_MNT_ID_UNIQUE` 与 `STATX_DIOALIGN`；支持 `AT_SYMLINK_NOFOLLOW`/`EMPTY_PATH`/`NO_AUTOMOUNT`/同步控制标志。 |
| [`close_range`](syscalls/files.md#close_range) | 436，已接入 | 436，已接入 | 436，已接入 | 批量操作 `[first, last]` 区间内的打开描述符；支持 `0`（关闭）、`CLOSE_RANGE_UNSHARE(2)`（先取消表共享）、`CLOSE_RANGE_CLOEXEC(4)`（设为 exec 时关闭）。 |
| [`openat2`](syscalls/files.md#openat2) | 437，部分支持 | 437，部分支持 | 437，部分支持 | 使用可扩展 `struct open_how` 与尾零校验严格打开路径；支持 `RESOLVE_NO_XDEV`、`NO_MAGICLINKS`、`NO_SYMLINKS`、`BENEATH`、`IN_ROOT`；`RESOLVE_CACHED` 固定返回 `-EAGAIN`，`O_EMPTYPATH` 返回 `-ENOTSUP`。 |
| [`faccessat2`](syscalls/files.md#faccessat2) | 439，已接入 | 439，已接入 | 439，已接入 | 带 `flags` 的访问权限检查；`mode` 支持 `F_OK`/`R_OK`/`W_OK`/`X_OK`，`flags` 支持 `AT_EACCESS`（改用有效 UID/GID）、`AT_SYMLINK_NOFOLLOW`、`AT_EMPTY_PATH`。 |
| [`cachestat`](syscalls/files.md#cachestat) | 451，部分支持 | 451，部分支持 | 451，部分支持 | 统计支持页缓存报告的普通文件区间内缓存/脏页/回写/逐出页数；`flags` 须为 `0`，需可写描述符或可读权限，不支持对象返回 `-EOPNOTSUPP`。 |
| [`fchmodat2`](syscalls/files.md#fchmodat2) | 452，已接入 | 452，已接入 | 452，已接入 | 带 `flags` 修改权限位，支持 `AT_SYMLINK_NOFOLLOW` 与 `AT_EMPTY_PATH`；目标为符号链接时按 Linux 规则返回 `-EOPNOTSUPP`。 |

---

## 挂载与命名空间

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`umount2`](syscalls/mounts.md#umount2) | 39，已接入 | 39，已接入 | 39，已接入 | 卸载指定挂载点，需 `CAP_SYS_ADMIN`；`flags` 支持 `MNT_DETACH(2)`、`MNT_EXPIRE(4)`、`UMOUNT_NOFOLLOW(8)`，单独传 `MNT_FORCE(1)`（未配 `MNT_EXPIRE`）返回 `-ENOTSUP`。 |
| [`mount`](syscalls/mounts.md#mount) | 40，部分支持 | 40，部分支持 | 40，部分支持 | 需 `CAP_SYS_ADMIN`；支持 `MS_BIND`、`MS_MOVE`、`MS_REMOUNT`、`MS_REC`、传播属性（`SHARED/SLAVE/PRIVATE/UNBINDABLE`），支持控制组子树挂载及 15 种内置文件系统（`ext4/3/2`、`vfat`、`tmpfs`、`devtmpfs`、`proc`、`sysfs`、`devpts`、`mqueue`、`bpf`、`tracefs`、`cgroup2`、`overlay`、`hugetlbfs`）；`MS_MANDLOCK`/`POSIXACL`/`LAZYTIME`/`I_VERSION` 返回 `-ENOTSUP`。 |
| [`pivot_root`](syscalls/mounts.md#pivot_root) | 41，已接入 | 41，已接入 | 41，已接入 | 需 `CAP_SYS_ADMIN`；将当前命名空间根挂载移入 `put_old` 并切换 `new_root` 为新根。 |
| [`unshare`](syscalls/mounts.md#unshare) | 97，部分支持 | 97，部分支持 | 97，部分支持 | 脱离共享上下文或创建命名空间。用户命名空间通过 `CLONE_NEWUSER` 建立。其他命名空间的创建要求其所属用户命名空间中的 `CAP_SYS_ADMIN`。支持挂载、主机名、进程间通信、进程标识、网络和控制组命名空间。 |
| [`setns`](syscalls/mounts.md#setns) | 268，部分支持 | 268，部分支持 | 268，部分支持 | 按 `/proc/<pid>/ns/*` 描述符或进程描述符切换挂载、主机名、进程间通信、进程标识、网络、用户和控制组命名空间。能力检查使用目标用户命名空间。 |
| [`open_tree`](syscalls/mounts.md#open_tree) | 428，部分支持 | 428，部分支持 | 428，部分支持 | 打开挂载树或克隆为匿名/独立挂载命名空间树；支持 `OPEN_TREE_CLONE`、`OPEN_TREE_NAMESPACE`（`flags & 3` 需 `CAP_SYS_ADMIN`）、`OPEN_TREE_CLOEXEC` 及标准 `AT_*` 路径标志。 |
| [`move_mount`](syscalls/mounts.md#move_mount) | 429，部分支持 | 429，部分支持 | 429，部分支持 | 将现有或通过 `open_tree`/`fsmount` 创建的匿名挂载树移动挂接到目标目录，支持全部 `MOVE_MOUNT_*` 标志与 `MOVE_MOUNT_BENEATH`/`SET_GROUP`，需 `CAP_SYS_ADMIN`。 |
| [`fsopen`](syscalls/mounts.md#fsopen) | 430，已接入 | 430，已接入 | 430，已接入 | 为支持的 `fs_name` 创建挂载配置上下文描述符（需 `CAP_SYS_ADMIN`），`flags` 支持 `0` 或 `FSOPEN_CLOEXEC`。 |
| [`fsconfig`](syscalls/mounts.md#fsconfig) | 431，部分支持 | 431，部分支持 | 431，部分支持 | 配置或提交文件系统上下文；前端校验 `cmd` `0..8`，后端实现通用 VFS 开关（`ro`/`rw`/`sync`/`async`/`dirsync`）、`source` 与各文件系统字符串参数（`SET_FLAG`/`SET_STRING`/`CMD_CREATE`/`CMD_RECONFIGURE`/`CMD_CREATE_EXCL`），暂不消费 `SET_BINARY`/`SET_PATH`/`SET_PATH_EMPTY`/`SET_FD`。 |
| [`fsmount`](syscalls/mounts.md#fsmount) | 432，部分支持 | 432，部分支持 | 432，部分支持 | 从就绪上下文实例化新挂载对象（`flags` 支持 `FSMOUNT_CLOEXEC` 与 `FSMOUNT_NAMESPACE`，需 `CAP_SYS_ADMIN`），支持 `MOUNT_ATTR_RDONLY/NOSUID/NODEV/NOEXEC/NOATIME/STRICTATIME/NODIRATIME/NOSYMFOLLOW`（不含 `IDMAP`）。 |
| [`fspick`](syscalls/mounts.md#fspick) | 433，部分支持 | 433，部分支持 | 433，部分支持 | 按路径打开已存在挂载根的重新配置上下文（需 `CAP_SYS_ADMIN`），支持全部 `FSPICK_*` 标志；后续通过 `fsconfig(..., FSCONFIG_CMD_RECONFIGURE)` 生效。 |
| [`mount_setattr`](syscalls/mounts.md#mount_setattr) | 442，部分支持 | 442，部分支持 | 442，部分支持 | 使用可扩展 `struct mount_attr` 修改挂载属性与传播方式（`AT_RECURSIVE` 等）；拒绝 `MOUNT_ATTR_IDMAP`（`-EOPNOTSUPP`）。 |
| [`statmount`](syscalls/mounts.md#statmount) | 457，部分支持 | 457，部分支持 | 457，部分支持 | 通过唯一挂载 ID 或 `STATMOUNT_BY_FD` 查询挂载元信息；支持 `SB_BASIC`、`MNT_BASIC`、`PROPAGATE_FROM`、`MNT_ROOT`、`MNT_POINT`、`FS_TYPE`、`MNT_NS_ID`、`SB_SOURCE` 与 `SUPPORTED_MASK`；不支持选项/安全数组及 ID 映射字段。 |
| [`listmount`](syscalls/mounts.md#listmount) | 458，部分支持 | 458，部分支持 | 458，部分支持 | 枚举可见挂载（支持 `LISTMOUNT_REVERSE` 倒序及 `param` 游标分页，`limit <= 1000000`）；不支持跨命名空间数字 `mnt_ns_id` 查询（`-EOPNOTSUPP`）。 |

---

## 虚拟内存与地址同步

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`futex`](syscalls/memory.md#futex) | 98，部分支持 | 98，部分支持 | 98，部分支持 | 支持用户空间快速互斥等待、唤醒与优先级继承（PI）：覆盖 `WAIT`、`WAKE`、`REQUEUE`、`CMP_REQUEUE`、`WAKE_OP`（op `0..4`, cmp `0..5`）、`LOCK_PI`/`UNLOCK_PI`/`TRYLOCK_PI`/`LOCK_PI2`、`WAIT_BITSET`/`WAKE_BITSET` 与 `WAIT_REQUEUE_PI`/`CMP_REQUEUE_PI`，均支持 `FUTEX_PRIVATE_FLAG`；不支持过时 `FUTEX_FD`（`-ENOSYS`）。 |
| [`set_robust_list`](syscalls/memory.md#set_robust_list) | 99，已接入 | 99，已接入 | 99，已接入 | 注册当前线程的稳健锁链表头指针（`len` 必须为 `24` 字节）；线程退出时内核扫描至多 `2048` 项并唤醒等待者（含普通锁与 PI 锁）。 |
| [`get_robust_list`](syscalls/memory.md#get_robust_list) | 100，已接入 | 100，已接入 | 100，已接入 | 按权限检查读取目标线程 `pid`（`0` 表示自身）的稳健锁链表头指针与长度 `24`。 |
| [`brk`](syscalls/memory.md#brk) | 214，已接入 | 214，已接入 | 214，已接入 | 调整或查询进程匿名堆顶 `brk`（严格按 Linux 原始 ABI 返回调整后的 64 位实际堆顶地址）；检查 `RLIMIT_DATA`、`RLIMIT_AS` 与 VMA 重叠。 |
| [`munmap`](syscalls/memory.md#munmap) | 215，已接入 | 215，已接入 | 215，已接入 | 解除 `[addr, addr + align(len))` 区间内（含空洞）的全部虚拟内存映射并裁剪边界 VMA。 |
| [`mremap`](syscalls/memory.md#mremap) | 216，部分支持 | 216，部分支持 | 216，部分支持 | 支持 `MREMAP_MAYMOVE`、`MREMAP_FIXED` 与等长 `MREMAP_DONTUNMAP`；但仅限匿名 mmap、hugetlb 或特定 SysV SHM 区域，不支持跨多 VMA 的等长 `MREMAP_FIXED` 搬移与 `ELF_PRIVATE` VMA（返回 `-EOPNOTSUPP`）。 |
| [`mmap`](syscalls/memory.md#mmap) | 222，部分支持 | 222，部分支持 | 222，部分支持 | 支持匿名映射与文件/大页/`secretmem`/`io_uring`/`bpf` 映射/`AF_PACKET` 环形区后备的 `MAP_SHARED`、`MAP_PRIVATE`、`MAP_SHARED_VALIDATE`；支持 `PROT_READ/WRITE/EXEC`（AArch64 另支持 `PROT_BTI` 与 `PROT_MTE`）、`MAP_FIXED`/`FIXED_NOREPLACE`/`GROWSDOWN`/`LOCKED`/`POPULATE`/`STACK`/`HUGETLB`；忽略未实现修饰位或对特殊组合返回错误。 |
| [`mprotect`](syscalls/memory.md#mprotect) | 226，已接入 | 226，已接入 | 226，已接入 | 按页对齐修改连续映射范围的访问保护位：支持 `PROT_NONE`、`PROT_READ`、`PROT_WRITE`、`PROT_EXEC` 、`PROT_GROWSDOWN`（AArch64 另支持 `PROT_BTI` 与 `PROT_MTE`）（禁止突破 VMA 最大许可权）；`PROT_GROWSUP` 等未知位返回 `-EINVAL`。 |
| [`msync`](syscalls/memory.md#msync) | 227，已接入 | 227，已接入 | 227，已接入 | 同步共享文件映射修改：支持 `MS_ASYNC`、`MS_SYNC` 与 `MS_INVALIDATE`（拒绝 `ASYNC \| SYNC`，锁定页遇 `INVALIDATE` 返回 `-EBUSY`，存在空洞返回 `-ENOMEM`）。 |
| [`mlock`](syscalls/memory.md#mlock) | 228，已接入 | 228，已接入 | 228，已接入 | 将覆盖区间 `[addr, addr + len)` 的所有映射页锁定在物理内存中并立即缺页填装，受 `RLIMIT_MEMLOCK` 配额约束。 |
| [`munlock`](syscalls/memory.md#munlock) | 229，已接入 | 229，已接入 | 229，已接入 | 解除区间页面的内存锁定标志与未来锁定状态并归还 `RLIMIT_MEMLOCK` 记账。 |
| [`mlockall`](syscalls/memory.md#mlockall) | 230，已接入 | 230，已接入 | 230，已接入 | 锁定进程现有与/或未来所有映射：`flags` 支持 `MCL_CURRENT(1)`、`MCL_FUTURE(2)` 与 `MCL_ONFAULT(4)` 合法组合，受 `RLIMIT_MEMLOCK` 限制。 |
| [`munlockall`](syscalls/memory.md#munlockall) | 231，已接入 | 231，已接入 | 231，已接入 | 解除当前进程全部映射的物理驻留锁定并清除 `MCL_FUTURE` 策略。 |
| [`mincore`](syscalls/memory.md#mincore) | 232，已接入 | 232，已接入 | 232，已接入 | 按页检测从页对齐 `start` 起区间内页框、大页、内存对象及页缓存的实际驻留状态，每页写入 1 字节 `0/1`（不触发缺页）。 |
| [`swapon`](syscalls/memory.md#swapon) | 224，部分支持 | 224，部分支持 | 224，部分支持 | 在专用设备、分区或已分配磁盘块的普通文件上启用交换区。 |
| [`swapoff`](syscalls/memory.md#swapoff) | 225，部分支持 | 225，部分支持 | 225，部分支持 | 将指定交换区仍在使用的页读回内存后，解除对文件或设备的占用。 |
| [`madvise`](syscalls/memory.md#madvise) | 233，部分支持 | 233，部分支持 | 233，部分支持 | 支持 `MADV_NORMAL/RANDOM/SEQUENTIAL`、`WILLNEED`、`DONTNEED`、`FREE`、`REMOVE`、`DONTFORK/DOFORK`、`WIPEONFORK/KEEPONFORK`、`DONTDUMP/DODUMP`、`HUGEPAGE/NOHUGEPAGE/COLLAPSE` 与 `POPULATE_READ/WRITE`；支持以 `MADV_PAGEOUT` 换出私有匿名页、共享匿名页和 System V 共享内存的基页。`MADV_COLD`/`MERGEABLE`/`DONTNEED_LOCKED` 返回 `-EINVAL`。 |
| [`riscv_hwprobe`](syscalls/memory.md#riscv_hwprobe) | 258，部分支持 | 无编号 | 无编号 | 仅限 RV64；支持键 `0..10`（`MVENDORID/MARCHID/MIMPID`、基础行为 `IMA`、拓展位 `FD/C/V/Zba/Zbb/Zbs/Zicboz`、`ZICBOZ_BLOCK_SIZE`、性能查询、最大用户虚地址与时间基频）及 `RISCV_HWPROBE_WHICH_CPUS`；未知键设 `key = -1`。 |
| [`riscv_flush_icache`](syscalls/memory.md#riscv_flush_icache) | 259，部分支持 | 无编号 | 无编号 | 仅限 RV64；支持全局同步（`flags = 0`）或当前核心局部刷新（`SYS_RISCV_FLUSH_ICACHE_LOCAL = 1`），每次均刷新整个当前地址空间（忽略局部起止参数）。 |
| [`process_vm_readv`](syscalls/memory.md#process_vm_readv) | 270，已接入 | 270，已接入 | 270，已接入 | 从目标进程 `pid` 远程向量 `rvec` 跨空间直接读取内存到本地向量 `lvec`，执行 ptrace 等级权限检查，每侧上限 `1024` 段。 |
| [`process_vm_writev`](syscalls/memory.md#process_vm_writev) | 271，已接入 | 271，已接入 | 271，已接入 | 将本地向量 `lvec` 数据直接写入目标进程 `pid` 远程向量 `rvec`，按写时复制和映射权限逐页拷贝。 |
| [`userfaultfd`](syscalls/memory.md#userfaultfd) | 282，部分支持 | 282，部分支持 | 282，部分支持 | 支持 `UFFD_USER_MODE_ONLY`（无之需 `CAP_SYS_PTRACE`）、`O_NONBLOCK`、`O_CLOEXEC`；`ioctl` 支持 `UFFDIO_API`（`features` 须为 `0`）、`REGISTER`（仅 `MISSING` 模式）、`UNREGISTER`、`WAKE`、`COPY` 与 `ZEROPAGE`；不支持 `WP`/`MINOR`/`CONTINUE` 特性。 |
| [`membarrier`](syscalls/memory.md#membarrier) | 283，部分支持 | 283，部分支持 | 283，部分支持 | 跨核内存屏障；支持 `QUERY`、`GLOBAL`、`GLOBAL_EXPEDITED`/`REGISTER_*`、`PRIVATE_EXPEDITED`/`REGISTER_*`、`PRIVATE_EXPEDITED_RSEQ`/`REGISTER_*`（含 `FLAG_CPU`）与 `GET_REGISTRATIONS`；不支持 `SYNC_CORE` 变体（`-EINVAL`）。 |
| [`mlock2`](syscalls/memory.md#mlock2) | 284，已接入 | 284，已接入 | 284，已接入 | 锁定指定内存范围；`flags` 支持 `0`（等价 `mlock`）与 `MLOCK_ONFAULT(1)`（仅在后续缺页时再锁定）。 |
| [`rseq`](syscalls/memory.md#rseq) | 293，部分支持 | 293，部分支持 | 293，部分支持 | 为当前线程注册或注销固定 `32` 字节对齐的 `struct rseq` 可重启临界区（提供 `cpu_id`/`cpu_id_start` 更新与 `rseq_cs` 中止校验）；不支持大于 32 字节的可扩展版本。 |
| [`memfd_secret`](syscalls/memory.md#memfd_secret) | 447，部分支持 | 447，部分支持 | 447，部分支持 | 创建移出内核直接映射区的秘密内存描述符（`flags` 仅支持 `0` 或 `O_CLOEXEC(02000000)`，误传 `FD_CLOEXEC(1)` 返 `-EINVAL`；页面仅允许 `MAP_SHARED` 映射并计入 `RLIMIT_MEMLOCK`）；内核直映隔离未开启时返回 `-ENOSYS`。 |
| [`futex_waitv`](syscalls/memory.md#futex_waitv) | 449，部分支持 | 449，部分支持 | 449，部分支持 | 同时等待 `1..128` 个 `32` 位字（`FUTEX_32`，支持进程间共享及按需附加 `FUTEX_PRIVATE_FLAG` 的私有等待，支持可选 `CLOCK_REALTIME`/`MONOTONIC` 绝对超时）；不支持 NUMA `WAITV_MPOL` 位（`-EOPNOTSUPP`）。 |
| [`map_shadow_stack`](syscalls/memory.md#map_shadow_stack) | 453，尚未接入 | 453，尚未接入 | 453，已接入 | 仅 AArch64 接入；分配受保护控制栈（Guarded Control Stack，GCS）私有映射，支持 `SHADOW_STACK_SET_TOKEN`（写入切换令牌）与 `SHADOW_STACK_SET_MARKER`（尾部留零标记）。 |
| [`futex_wake`](syscalls/memory.md#futex_wake) | 454，部分支持 | 454，部分支持 | 454，部分支持 | 按掩码唤醒指定 32 位字的等待者。唤醒数为零时只校验等待键。 |
| [`futex_wait`](syscalls/memory.md#futex_wait) | 455，部分支持 | 455，部分支持 | 455，部分支持 | 32 位字等于期望值时登记掩码并等待，可设置单调时钟或实时时钟的绝对期限。 |
| [`futex_requeue`](syscalls/memory.md#futex_requeue) | 456，部分支持 | 456，部分支持 | 456，部分支持 | 比较源 32 位字，唤醒指定数量的等待者，将后续等待者移到目标字的队列。 |

---

## 进程、线程与调度

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`ioprio_set`](syscalls/process.md#ioprio_set) | 30，已接入 | 30，已接入 | 30，已接入 | 按 `IOPRIO_WHO_PROCESS(1)`/`PGRP(2)`/`USER(3)` 设置 I/O 调度类别（`NONE=0`, `RT=1`, `BE=2`, `IDLE=3`）与级别（`0..7`）；设置 `RT` 需 `CAP_SYS_ADMIN` 或 `CAP_SYS_NICE`。 |
| [`ioprio_get`](syscalls/process.md#ioprio_get) | 31，已接入 | 31，已接入 | 31，已接入 | 查询进程、进程组或用户所有任务中编码的最高 I/O 优先级。 |
| [`vhangup`](syscalls/process.md#vhangup) | 58，已接入 | 58，已接入 | 58，已接入 | 需 `CAP_SYS_TTY_CONFIG`；将控制终端标记挂断并唤醒异步等待者，解绑会话终端绑定并向会话首进程发送 `SIGHUP`/`SIGCONT`。 |
| [`acct`](syscalls/process.md#acct) | 89，已接入 | 89，已接入 | 89，已接入 | 需 `CAP_SYS_PACCT`；为当前 PID 命名空间启用写向 `filename` 的 `acct_v3`（64 字节）进程退出记账，传 `NULL` 关闭。 |
| [`personality`](syscalls/process.md#personality) | 92，部分支持 | 92，部分支持 | 92，部分支持 | 传 `0xffffffff` 查询当前人格；设置支持 `UNAME26`、`ADDR_NO_RANDOMIZE`、`READ_IMPLIES_EXEC` 与 `STICKY_TIMEOUTS` 标志位；不支持旧执行域（如 `PER_LINUX32` 等，返回 `-EOPNOTSUPP`）。 |
| [`exit`](syscalls/process.md#exit) | 93，已接入 | 93，已接入 | 93，已接入 | 立即终止当前线程（其余兄弟线程继续存在），将退出码截断为 `status & 0xff`。 |
| [`exit_group`](syscalls/process.md#exit_group) | 94，已接入 | 94，已接入 | 94，已接入 | 立即终止当前线程所属整个线程组，保存 `status & 0xff` 并触发父进程回收通知。 |
| [`waitid`](syscalls/process.md#waitid) | 95，已接入 | 95，已接入 | 95，已接入 | 按 `P_ALL(0)`/`P_PID(1)`/`P_PGID(2)`/`P_PIDFD(3)` 等待状态变化并填充 `siginfo_t` 与可选 `rusage`；支持 `WEXITED`/`WSTOPPED`/`WCONTINUED`/`WNOHANG`/`WNOWAIT`/`__WALL`/`__WCLONE`/`__WNOTHREAD`。 |
| [`set_tid_address`](syscalls/process.md#set_tid_address) | 96，已接入 | 96，已接入 | 96，已接入 | 记录 `clear_child_tid` 地址并返回当前活动 PID 命名空间 TID；线程退出且仍有其余共享线程时清零并 `futex` 唤醒 1 个等待者。 |
| [`ptrace`](syscalls/process.md#ptrace) | 117，部分支持 | 117，部分支持 | 117，部分支持 | 支持 `TRACEME`、`ATTACH`、`SEIZE`、`INTERRUPT`、`LISTEN`、`CONT`/`SYSCALL`/`DETACH`/`KILL`、读写目标内存（`PEEK/POKE*`）、`GET/SETREGSET`（含向量/FPU）、`GET/SETSIGINFO`、`GET/SETSIGMASK`、`GET_SYSCALL_INFO`、`SETOPTIONS` 与 `GETEVENTMSG`；LA64 另有 `PEEKUSER/POKEUSER`；AArch64 另支持指令单步 `PTRACE_SINGLESTEP`、硬件断点/观察点、`PTRACE_PEEK/POKEMTETAGS` 及 `NT_ARM_*` 寄存器集；RV64 / LA64 不支持 `SINGLESTEP`、`SYSEMU`（返回 `-EIO`）。 |
| [`sched_setparam`](syscalls/process.md#sched_setparam) | 118，已接入 | 118，已接入 | 118，已接入 | 不改变调度策略编号，仅更新目标线程 `SCHED_FIFO`/`SCHED_RR` 静态优先级（普通策略优先级必须为 `0`；不支持 `SCHED_DEADLINE`）。 |
| [`sched_setscheduler`](syscalls/process.md#sched_setscheduler) | 119，部分支持 | 119，部分支持 | 119，部分支持 | 设置目标线程调度策略与优先级：支持 `SCHED_OTHER(0)`、`FIFO(1)`、`RR(2)`、`BATCH(3)`、`IDLE(5)` 及可选 `SCHED_RESET_ON_FORK`；实时策略需 `CAP_SYS_NICE` 或 `RLIMIT_RTPRIO`；`SCHED_DEADLINE(6)` 须改用 `sched_setattr`（此处 `-EINVAL`）。 |
| [`sched_getscheduler`](syscalls/process.md#sched_getscheduler) | 120，已接入 | 120，已接入 | 120，已接入 | 返回目标线程当前调度策略编号（含若设置了的 `SCHED_RESET_ON_FORK` 标志）。 |
| [`sched_getparam`](syscalls/process.md#sched_getparam) | 121，已接入 | 121，已接入 | 121，已接入 | 读取目标线程调度参数并填充 `struct sched_param`（实时优先级或 `0`）。 |
| [`sched_setaffinity`](syscalls/process.md#sched_setaffinity) | 122，已接入 | 122，已接入 | 122，已接入 | 设置目标线程允许调度的 64 位处理器掩码（按在线处理器过滤，需至少包含 1 个在线核）。 |
| [`sched_getaffinity`](syscalls/process.md#sched_getaffinity) | 123，已接入 | 123，已接入 | 123，已接入 | 将目标线程有效 CPU 亲和掩码写入缓冲区（`len >= 8` 且 8 字节对齐，返回写入字节数 `8`）。 |
| [`sched_yield`](syscalls/process.md#sched_yield) | 124，已接入 | 124，已接入 | 124，已接入 | 使当前线程自愿放弃本轮处理器使用权并重新入队。 |
| [`sched_get_priority_max`](syscalls/process.md#sched_get_priority_max) | 125，已接入 | 125，已接入 | 125，已接入 | 返回指定策略允许的最大静态优先级（`FIFO`/`RR` 返回 `99`；`OTHER`/`BATCH`/`IDLE`/`DEADLINE`/`EXT` 返回 `0`）。 |
| [`sched_get_priority_min`](syscalls/process.md#sched_get_priority_min) | 126，已接入 | 126，已接入 | 126，已接入 | 返回指定策略允许的最小静态优先级（`FIFO`/`RR` 返回 `1`；其余合法策略返回 `0`）。 |
| [`sched_rr_get_interval`](syscalls/process.md#sched_rr_get_interval) | 127，已接入 | 127，已接入 | 127，已接入 | 读取调度时间片：`SCHED_RR` 返回轮转片长（受 `sched_rr_timeslice_ms` 控制，默认 `100ms`），公平类返回 `10ms`，`FIFO`/`DEADLINE` 返回 `0`。 |
| [`restart_syscall`](syscalls/process.md#restart_syscall) | 128，已接入 | 128，已接入 | 128，已接入 | 线程恢复运行后，内核按原来的截止时间继续限时等待或睡眠。当前线程没有待恢复的调用时返回 `-EINTR`。 |
| [`setpriority`](syscalls/process.md#setpriority) | 140，已接入 | 140，已接入 | 140，已接入 | 按 `PRIO_PROCESS(0)`/`PRIO_PGRP(1)`/`PRIO_USER(2)` 设置 `nice` 值（截断至 `[-20, 19]`；提高优先级或跨主操作受 `CAP_SYS_NICE` / `RLIMIT_NICE` 检查）。 |
| [`getpriority`](syscalls/process.md#getpriority) | 141，已接入 | 141，已接入 | 141，已接入 | 查询目标作用域内最高优先级，遵循 Linux 偏置编码返回值 `20 - nice`（即 `1..40`）。 |
| [`reboot`](syscalls/process.md#reboot) | 142，部分支持 | 142，部分支持 | 142，部分支持 | 校验魔数与 `CAP_SYS_BOOT` 后支持 `RESTART`、`HALT`、`POWER_OFF`、`RESTART2`、`CAD_ON`、`CAD_OFF` 及子 PID 命名空间关停；`SW_SUSPEND` 与 `KEXEC` 返回 `-EINVAL`。 |
| [`times`](syscalls/process.md#times) | 153，已接入 | 153，已接入 | 153，已接入 | 将本进程与已回收子进程的用户/内核 CPU 滴答写入可选 `struct tms`，返回开机以来的累计时钟滴答数。 |
| [`setpgid`](syscalls/process.md#setpgid) | 154，已接入 | 154，已接入 | 154，已接入 | 在同一会话内新建进程组或把子进程移入指定进程组（`0` 代表当前 PID/自成一组）。 |
| [`getpgid`](syscalls/process.md#getpgid) | 155，已接入 | 155，已接入 | 155，已接入 | 查询指定 `pid`（`0` 表示自身）所属进程组号。 |
| [`getsid`](syscalls/process.md#getsid) | 156，已接入 | 156，已接入 | 156，已接入 | 查询指定 `pid`（`0` 表示自身）所属会话号。 |
| [`setsid`](syscalls/process.md#setsid) | 157，已接入 | 157，已接入 | 157，已接入 | 为非进程组长创建新会话及新进程组，清除控制终端关联，返回新会话 ID。 |
| [`getrlimit`](syscalls/process.md#getrlimit) | 163，已接入 | 无编号 | 163，已接入 | 仅限 RV64 与 AArch64；读取当前线程组 `0..15`（如 `RLIMIT_CPU`、`DATA`、`STACK`、`NOFILE`、`MEMLOCK`、`AS`、`SIGPENDING`、`MSGQUEUE` 等）的软硬限额（`NOFILE` 最高硬封顶 `8192`）。 |
| [`setrlimit`](syscalls/process.md#setrlimit) | 164，已接入 | 无编号 | 164，已接入 | 仅限 RV64 与 AArch64；设置当前线程组 `0..15` 号资源软硬限额；提高硬上限需 `CAP_SYS_RESOURCE`，`NOFILE` 超过 `8192` 返回 `-EPERM`。 |
| [`getrusage`](syscalls/process.md#getrusage) | 165，已接入 | 165，已接入 | 165，已接入 | 按 `RUSAGE_SELF(0)`、`RUSAGE_CHILDREN(-1)` 或 `RUSAGE_THREAD(1)` 填充 `struct rusage`（用户/系统时间、`maxrss`、缺页、上下文切换与块 I/O 计数）。 |
| [`prctl`](syscalls/process.md#prctl) | 167，部分支持 | 167，部分支持 | 167，部分支持 | 控制进程与线程属性：支持 `PDEATHSIG`、`DUMPABLE`(0/1)、`KEEPCAPS`、`NAME`、`SECCOMP`(strict/filter)、`CAPBSET_*`、`SECUREBITS`、`TIMERSLACK`、`CHILD_SUBREAPER`、`NO_NEW_PRIVS`、`THP_DISABLE`、`CAP_AMBIENT`，RV64 另有向量控制 `PR_RISCV_V_*`；AArch64 另有 SVE/SME 向量长度（`PR_SVE/SME_*_VL`）、指针认证（`PR_PAC_*`）、带标签地址（`PR_*_TAGGED_ADDR_CTRL`）与受保护控制栈（`PR_*_SHADOW_STACK_STATUS`）；其余选项返回 `-EINVAL`。 |
| [`getcpu`](syscalls/process.md#getcpu) | 168，已接入 | 168，已接入 | 168，已接入 | 写入当前逻辑 CPU 编号及 NUMA 节点编号 `0`（两者均允许传 `NULL`，`tcache` 忽略）。 |
| [`getpid`](syscalls/process.md#getpid) | 172，已接入 | 172，已接入 | 172，已接入 | 快路径查询调用线程所在线程组在活动 PID 命名空间内的 TGID。 |
| [`getppid`](syscalls/process.md#getppid) | 173，已接入 | 173，已接入 | 173，已接入 | 快路径查询父进程在当前命名空间内可见的 TGID（跨界不可见返回 `0`）。 |
| [`gettid`](syscalls/process.md#gettid) | 178，已接入 | 178，已接入 | 178，已接入 | 快路径查询调用线程自身在活动命名空间内的线程 ID。 |
| [`clone`](syscalls/process.md#clone) | 220，部分支持 | 220，部分支持 | 220，部分支持 | 创建线程或进程；支持线程模式、`FORK`/`VFORK` 进程模式及 `PIDFD`/`SETTLS`/`PARENT_SETTID`/`CHILD_CLEARTID`/`CLEAR_SIGHAND`/已实现的命名空间；不支持 `CLONE_PARENT`/`CLONE_NEWTIME`（RV64 与 AArch64 第 4/5 槽位为 `tls`/`ctid`，LA64 两者顺序互换）。 |
| [`execve`](syscalls/process.md#execve) | 221，已接入 | 221，已接入 | 221，已接入 | 加载 ELF64 可执行文件或 `#!` 解释器脚本（含动态链接器 `PT_INTERP`），处理 setuid/setgid、文件能力、`no_new_privs` 与参数栈上限 `RLIMIT_STACK`。 |
| [`wait4`](syscalls/process.md#wait4) | 260，已接入 | 260，已接入 | 260，已接入 | 等待任意、同组、指定组或指定子进程结束/停止/恢复，返回状态字与可选 `struct rusage`；支持 `WNOHANG`/`WUNTRACED`/`WCONTINUED`/`__WNOTHREAD`/`__WALL`/`__WCLONE`。 |
| [`prlimit64`](syscalls/process.md#prlimit64) | 261，已接入 | 261，已接入 | 261，已接入 | 三架构通用原子读取/修改任意权限允许进程的 64 位资源限额（支持资源 `0..15`，`NOFILE` 上限 `8192`）。 |
| [`kcmp`](syscalls/process.md#kcmp) | 272，部分支持 | 272，部分支持 | 272，部分支持 | 比较两个进程的内核资源引用关系（返回 `0`/`1`/`2`）：支持 `KCMP_FILE`、`VM`、`FILES`、`FS`、`SIGHAND`、`IO`、`SYSVSEM`；`KCMP_EPOLL_TFD(7)` 返回 `-EOPNOTSUPP`。 |
| [`sched_setattr`](syscalls/process.md#sched_setattr) | 274，部分支持 | 274，部分支持 | 274，部分支持 | 通过 `struct sched_attr` 设置调度策略与参数（完整支持 `SCHED_DEADLINE` EDF 准入控制与公平类请求时间片）；`RECLAIM`/`DL_OVERRUN`/`UTIL_CLAMP_*` 与 `SCHED_EXT` 返回 `-ENOTSUP`。 |
| [`sched_getattr`](syscalls/process.md#sched_getattr) | 275，已接入 | 275，已接入 | 275，已接入 | 读取目标线程的 `56` 字节 `struct sched_attr`（包含 `deadline` 运行时/截止期/周期参数）。 |
| [`execveat`](syscalls/process.md#execveat) | 281，已接入 | 281，已接入 | 281，已接入 | 按 `dirfd` 相对路径或 `fd` 本身执行新映像，支持 `AT_EMPTY_PATH` 与 `AT_SYMLINK_NOFOLLOW`；继承 `O_CLOEXEC` 或路径模式检查规则。 |
| [`pidfd_send_signal`](syscalls/process.md#pidfd_send_signal) | 424，已接入 | 424，已接入 | 424，已接入 | 通过 `pidfd`、`/proc/<pid>` 目录描述符或 `PIDFD_SELF_THREAD`/`PIDFD_SELF_THREAD_GROUP` 发送信号及 `siginfo_t`；支持 `PIDFD_SIGNAL_THREAD`/`THREAD_GROUP`/`PIDFD_SIGNAL_PROCESS_GROUP` 范围标志。 |
| [`pidfd_open`](syscalls/process.md#pidfd_open) | 434，已接入 | 434，已接入 | 434，已接入 | 打开目标任务描述符（带 `FD_CLOEXEC`），`flags` 支持 `PIDFD_THREAD`（目标可为非主线程）与 `PIDFD_NONBLOCK`。 |
| [`clone3`](syscalls/process.md#clone3) | 435，部分支持 | 435，部分支持 | 435，部分支持 | 通过可扩展 `struct clone_args` 与尾零检查创建任务，另支持 `set_tid` 多层 PID 注入与 `CLONE_INTO_CGROUP`；同样不支持 `CLONE_PARENT`/`CLONE_NEWTIME`。 |
| [`pidfd_getfd`](syscalls/process.md#pidfd_getfd) | 438，已接入 | 438，已接入 | 438，已接入 | 经 Ptrace 权限校验后从 `pidfd` 指向进程复制目标 `targetfd` 至当前进程描述符表并置 `FD_CLOEXEC`（`flags` 必须为 `0`）。 |

---

## 信号投递与处理

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`kill`](syscalls/signals.md#kill) | 129，已接入 | 129，已接入 | 129，已接入 | 向指定进程（`pid > 0`）、调用者进程组（`0`）、指定进程组（`-pid`）或所有可见非 init 进程（`-1`）投递信号；`sig == 0` 仅作存活性和权限探测。 |
| [`tkill`](syscalls/signals.md#tkill) | 130，已接入 | 130，已接入 | 130，已接入 | 按活动 PID 命名空间线程 ID 定向投递信号至单个线程（`tid <= 0` 返回 `-EINVAL`）。 |
| [`tgkill`](syscalls/signals.md#tgkill) | 131，已接入 | 131，已接入 | 131，已接入 | 按 `(tgid, tid)` 联合校验线程组与线程归属后定向投递信号，消除 PID 回绕误投。 |
| [`sigaltstack`](syscalls/signals.md#sigaltstack) | 132，已接入 | 132，已接入 | 132，已接入 | 设置或查询备用信号栈（支持 `SS_ONSTACK`、`SS_DISABLE` 与 `SS_AUTODISARM`；最小栈约束 RV64 为 `2048` 字节，LA64 为 `4096` 字节，AArch64 为 `5120` 字节）。 |
| [`rt_sigsuspend`](syscalls/signals.md#rt_sigsuspend) | 133，已接入 | 133，已接入 | 133，已接入 | 原子替换信号阻塞掩码并挂起等待信号，待处理器返回或终止后恢复原掩码，固定返回 `-EINTR`。 |
| [`rt_sigaction`](syscalls/signals.md#rt_sigaction) | 134，已接入 | 134，已接入 | 134，已接入 | 查询或安装信号处理动作；RV64 / LA64 内核 ABI 为 `24` 字节（跳板统一用 vDSO `sigreturn`，不收 `sa_restorer`），AArch64 为 `32` 字节（含 `sa_restorer` 并接受 `SA_RESTORER` 与 `SA_EXPOSE_TAGBITS`）；均支持 `SA_NOCLDSTOP/NOCLDWAIT/SIGINFO/ONSTACK/RESTART/NODEFER/RESETHAND`。 |
| [`rt_sigprocmask`](syscalls/signals.md#rt_sigprocmask) | 135，已接入 | 135，已接入 | 135，已接入 | 读取旧阻塞集，并按 `how`（`SIG_BLOCK=0`、`SIG_UNBLOCK=1`、`SIG_SETMASK=2`）阻塞、解除或替换调用线程掩码（静默剔除 `SIGKILL`/`SIGSTOP`）。 |
| [`rt_sigpending`](syscalls/signals.md#rt_sigpending) | 136，已接入 | 136，已接入 | 136，已接入 | 读取本线程私有与线程组共享的已挂起且当前被阻塞信号集，写入 8 字节掩码输出。 |
| [`rt_sigtimedwait`](syscalls/signals.md#rt_sigtimedwait) | 137，已接入 | 137，已接入 | 137，已接入 | 同步等待并消费 `uthese` 中的挂起信号（可选写入 `128` 字节 `siginfo_t`）；支持 `NULL` 无限阻塞、零超时轮询或相对单调超时（超时返回 `-EAGAIN`）。 |
| [`rt_sigqueueinfo`](syscalls/signals.md#rt_sigqueueinfo) | 138，已接入 | 138，已接入 | 138，已接入 | 向 `pid` 指定进程发送信号并附带受检查的 `siginfo_t`；实时信号（`32..64`）按 `RLIMIT_SIGPENDING` 排队，禁止伪造正数或 `SI_TKILL` 编码跨进程投递。 |
| [`rt_sigreturn`](syscalls/signals.md#rt_sigreturn) | 139，已接入 | 139，已接入 | 139，已接入 | 由 vDSO 信号返回跳板调用，从用户信号帧恢复全部通用/浮点/向量上下文（RV64 Vector、LA64 FPU/LSX/LASX、AArch64 FP/SIMD/SVE/SME/GCS）、信号掩码及备用栈；畸形帧触发 `SIGSEGV`。 |
| [`rt_tgsigqueueinfo`](syscalls/signals.md#rt_tgsigqueueinfo) | 240，已接入 | 240，已接入 | 240，已接入 | 向由 `(tgid, tid)` 唯一锁定的特定线程投递附带 `siginfo_t` 的排队信号。 |

---

## 时钟与定时器

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`timerfd_create`](syscalls/time.md#timerfd_create) | 85，已接入 | 85，已接入 | 85，已接入 | 创建定时文件描述符；支持 `CLOCK_REALTIME`、`MONOTONIC`、`BOOTTIME` 与 `*_ALARM`（后者需 `CAP_WAKE_ALARM`），`flags` 支持 `TFD_NONBLOCK`/`TFD_CLOEXEC`。 |
| [`timerfd_settime`](syscalls/time.md#timerfd_settime) | 86，已接入 | 86，已接入 | 86，已接入 | 装设或停止 `timerfd`，支持绝对时间（`TFD_TIMER_ABSTIME`）与墙钟跳变取消（`TFD_TIMER_CANCEL_ON_SET`，触发后读取返 `-ECANCELED`），可选返回旧剩余配置。 |
| [`timerfd_gettime`](syscalls/time.md#timerfd_gettime) | 87，已接入 | 87，已接入 | 87，已接入 | 查询 `timerfd` 当前剩余超时与重复周期（未启用时 `it_value` 全零）。 |
| [`nanosleep`](syscalls/time.md#nanosleep) | 101，已接入 | 101，已接入 | 101，已接入 | 按相对 `CLOCK_REALTIME` 转换到单调时钟高精度休眠；被信号中断写入剩余时间到 `rem` 并通过重启块支持 `SA_RESTART`。 |
| [`getitimer`](syscalls/time.md#getitimer) | 102，已接入 | 102，已接入 | 102，已接入 | 读取当前进程 `ITIMER_REAL(0)`、`ITIMER_VIRTUAL(1)` 或 `ITIMER_PROF(2)` 间隔定时器的剩余时间与周期（微秒精度）。 |
| [`setitimer`](syscalls/time.md#setitimer) | 103，已接入 | 103，已接入 | 103，已接入 | 装设进程间隔定时器（到期分别递送 `SIGALRM`、`SIGVTALRM`、`SIGPROF`）；传全零 `new_value` 取消。 |
| [`timer_create`](syscalls/time.md#timer_create) | 107，已接入 | 107，已接入 | 107，已接入 | 创建 POSIX 进程定时器（支持 `REALTIME`/`MONOTONIC`/`PROCESS_CPUTIME`/`THREAD_CPUTIME`/`BOOTTIME`/`*_ALARM`/`TAI` 及动态 CPU 时钟；预占 `RLIMIT_SIGPENDING`）；通知支持 `SIGEV_SIGNAL`/`NONE`/`THREAD`/`THREAD_ID`。 |
| [`timer_gettime`](syscalls/time.md#timer_gettime) | 108，已接入 | 108，已接入 | 108，已接入 | 查询 POSIX 进程定时器当前剩余时间与重载周期。 |
| [`timer_getoverrun`](syscalls/time.md#timer_getoverrun) | 109，已接入 | 109，已接入 | 109，已接入 | 查询指定 POSIX 定时器上一次信号交付前累计的额外超期到期次数。 |
| [`timer_settime`](syscalls/time.md#timer_settime) | 110，已接入 | 110，已接入 | 110，已接入 | 装设、重设或停用 POSIX 定时器，支持 `TIMER_ABSTIME` 绝对时间标志与可选旧状态回填。 |
| [`timer_delete`](syscalls/time.md#timer_delete) | 111，已接入 | 111，已接入 | 111，已接入 | 撤销并释放 POSIX 进程定时器及关联超期队列资源。 |
| [`clock_settime`](syscalls/time.md#clock_settime) | 112，已接入 | 112，已接入 | 112，已接入 | 需 `CAP_SYS_TIME`；仅支持调整 `CLOCK_REALTIME` 墙钟时间（触发受影响定时器重索引与唤醒），其余时钟返回 `-EINVAL`。 |
| [`clock_gettime`](syscalls/time.md#clock_gettime) | 113，已接入 | 113，已接入 | 113，已接入 | 读取 `REALTIME`、`MONOTONIC`、`PROCESS_CPUTIME`、`THREAD_CPUTIME`、`MONOTONIC_RAW`、`REALTIME_COARSE`、`MONOTONIC_COARSE`、`BOOTTIME`、`TAI`、`*_ALARM`（有 RTC 时）及有效负值动态 CPU 时钟。 |
| [`clock_getres`](syscalls/time.md#clock_getres) | 114，已接入 | 114，已接入 | 114，已接入 | 返回上述全部受支持时钟的分辨率（高精度/调度时钟 `1 ns`，粗粒度/用户态 CPU 统计时钟 `1e9 / KERNEL_TICKS_PER_SECOND` ns）。 |
| [`clock_nanosleep`](syscalls/time.md#clock_nanosleep) | 115，已接入 | 115，已接入 | 115，已接入 | 支持 `REALTIME`、`MONOTONIC`、`PROCESS_CPUTIME`、`BOOTTIME`、`*_ALARM`（需 `CAP_WAKE_ALARM` 与 RTC）、`TAI` 及负值动态 CPU 时钟的相对与 `TIMER_ABSTIME` 绝对休眠；`THREAD_CPUTIME`/`MONOTONIC_RAW`/`*_COARSE` 返回 `-EOPNOTSUPP`。 |
| [`gettimeofday`](syscalls/time.md#gettimeofday) | 169，已接入 | 169，已接入 | 169，已接入 | 获取微秒级实时墙钟时间与内核时区偏移信息（`tv` 或 `tz` 可任选省略）。 |
| [`settimeofday`](syscalls/time.md#settimeofday) | 170，已接入 | 170，已接入 | 170，已接入 | 需 `CAP_SYS_TIME`；设置墙钟 `timeval` 与/或时区 `tz`（限制 `-900 <= tz_minuteswest <= 900`），并处理首次时区跃迁语义。 |
| [`adjtimex`](syscalls/time.md#adjtimex) | 171，已接入 | 171，已接入 | 171，已接入 | 读取或调整 `CLOCK_REALTIME` 频率、偏移与状态字（修改需 `CAP_SYS_TIME`）；支持常见 `ADJ_*` 模式，拒绝 `STA_INS`/`STA_DEL` 闰秒插删（`-EOPNOTSUPP`）。 |
| [`clock_adjtime`](syscalls/time.md#clock_adjtime) | 266，已接入 | 266，已接入 | 266，已接入 | 仅支持调整 `CLOCK_REALTIME`（与 `adjtimex` 共享实现）；对其余合法静态时钟返回 `-EOPNOTSUPP`。 |

---

## 事件通知、跟踪与异步输入输出

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`io_setup`](syscalls/events.md#io_setup) | 0，已接入 | 0，已接入 | 0，已接入 | 创建共享 AIO 环形上下文（`*ctx` 须初值为 `0`，`nr_reqs` 在 `1..0x400000` 内且受全局事件总配额 `65536` 约束）。 |
| [`io_destroy`](syscalls/events.md#io_destroy) | 1，已接入 | 1，已接入 | 1，已接入 | 撤销指定 AIO 上下文、排干正在运行的后台请求并释放环形区映射。 |
| [`io_submit`](syscalls/events.md#io_submit) | 2，已接入 | 2，已接入 | 2，已接入 | 批量提交 `iocb` 异步请求：支持 `PREAD/PWRITE/PREADV/PWRITEV`、`FSYNC/FDSYNC` 与 `POLL`。支持 `IOCB_FLAG_RESFD`；读写请求校验 `IOCB_FLAG_IOPRIO` 的优先级编码和权限，暂不用于块队列调度。`NOOP` 等其余 opcode 返回 `-EINVAL`。 |
| [`io_cancel`](syscalls/events.md#io_cancel) | 3，已接入 | 3，已接入 | 3，已接入 | 仅针对已挂入索引表的 `IOCB_CMD_POLL` 请求发起异步取消（当前实现忽略第 3 参 `result`，触发取消返回 `-EINPROGRESS`，未找到返回 `-EINVAL`）。 |
| [`io_getevents`](syscalls/events.md#io_getevents) | 4，已接入 | 4，已接入 | 4，已接入 | 从 AIO 完成环收取 `[min_nr, nr]` 个 `io_event`（可选相对 `timespec` 超时）；无新事件时被信号唤醒返回 `-EINTR`。 |
| [`eventfd2`](syscalls/events.md#eventfd2) | 19，已接入 | 19，已接入 | 19，已接入 | 创建带初始 `32` 位计数器的 64 位事件累加描述符；支持 `EFD_SEMAPHORE(1)`、`EFD_NONBLOCK` 与 `EFD_CLOEXEC`。 |
| [`epoll_create1`](syscalls/events.md#epoll_create1) | 20，已接入 | 20，已接入 | 20，已接入 | 创建 epoll 事件监听实例；`flags` 支持 `0` 或 `EPOLL_CLOEXEC(0x80000)`。 |
| [`epoll_ctl`](syscalls/events.md#epoll_ctl) | 21，已接入 | 21，已接入 | 21，已接入 | 支持 `EPOLL_CTL_ADD/DEL/MOD` 管理最大嵌套 `4` 层的目标描述符集合（支持 `EPOLLET` 边缘触发与 `EPOLLONESHOT`，含 `POLLERR/HUP`）；支持 `EPOLLEXCLUSIVE` 独占唤醒；`EPOLLWAKEUP` 尚无电源管理行为。 |
| [`epoll_pwait`](syscalls/events.md#epoll_pwait) | 22，已接入 | 22，已接入 | 22，已接入 | 原子切换临时信号掩码并在毫秒级超时内收集至多 `maxevents` 个就绪事件，信号打断返回 `-EINTR`。 |
| [`inotify_init1`](syscalls/events.md#inotify_init1) | 26，已接入 | 26，已接入 | 26，已接入 | 创建文件目录变动监视实例；支持 `IN_NONBLOCK` 与 `IN_CLOEXEC`（每真实 UID 上限 `128` 组）。 |
| [`inotify_add_watch`](syscalls/events.md#inotify_add_watch) | 27，已接入 | 27，已接入 | 27，已接入 | 在指定 `inotify` 实例内监控路径（支持完整标准 `IN_*` 事件掩码与 `IN_ONLYDIR/DONT_FOLLOW/EXCL_UNLINK/MASK_CREATE/MASK_ADD/ONESHOT`，`FIONREAD` 可查积压字节数）。 |
| [`inotify_rm_watch`](syscalls/events.md#inotify_rm_watch) | 28，已接入 | 28，已接入 | 28，已接入 | 从实例移除监视句柄 `wd` 并入队 `IN_IGNORED` 结束通知。 |
| [`pselect6`](syscalls/events.md#pselect6) | 72，部分支持 | 72，部分支持 | 72，部分支持 | 多路等待位图（限制 `0 <= nfds <= 8192`，匹配内核描述符上限）；支持 `sigset_argpack`（8 字节掩码）与单调时钟剩余时间写回（尊重 `STICKY_TIMEOUTS` 人格）。 |
| [`ppoll`](syscalls/events.md#ppoll) | 73，已接入 | 73，已接入 | 73，已接入 | 多路等待 `struct pollfd` 数组（项数受当前 `RLIMIT_NOFILE` 软限约束），支持可选 8 字节临时信号掩码与剩余时间写回。 |
| [`signalfd4`](syscalls/events.md#signalfd4) | 74，已接入 | 74，已接入 | 74，已接入 | 创建或更新接收指定信号（`128` 字节 `signalfd_siginfo`）的描述符；支持 `SFD_NONBLOCK`/`SFD_CLOEXEC` 创建（修改已有 `ufd` 仅替换监听信号集）。 |
| [`perf_event_open`](syscalls/events.md#perf_event_open) | 241，部分支持 | 241，部分支持 | 241，部分支持 | 支持软件时钟/占位/`BPF_OUTPUT` 及 `6` 个内核跟踪点（`sys_enter/exit`、`sched_wakeup/switch`、`block_rq_issue/complete`）；AArch64 已接入硬件 PMUv3（`HARDWARE`/`RAW`）与硬件断点（`BREAKPOINT`）计数及采样，RV64 / LA64 返 `-ENOENT`，`group_fd` 须为 `-1`；支持 `read`/`mmap`/`poll`/`ioctl`。 |
| [`fanotify_init`](syscalls/events.md#fanotify_init) | 262，部分支持 | 262，部分支持 | 262，部分支持 | 创建通知组；支持 `NOTIF/CONTENT/PRE_CONTENT`、`CLOEXEC/NONBLOCK/UNLIMITED_*`、`REPORT_PIDFD/TID/FID/DIR_FID/NAME/TARGET_FID`；部分新特性标志返回 `-EOPNOTSUPP`。 |
| [`fanotify_mark`](syscalls/events.md#fanotify_mark) | 263，部分支持 | 263，部分支持 | 263，部分支持 | 添加/移除 inode/挂载/文件系统监视掩码（支持读写/权限事件、`FAN_RENAME`、`FAN_FS_ERROR` 等及写回 `FAN_ALLOW/DENY` 响应）；挂载/文件系统监视需 `CAP_SYS_ADMIN`。 |
| [`io_pgetevents`](syscalls/events.md#io_pgetevents) | 292，已接入 | 292，已接入 | 292，已接入 | 原子替换信号掩码并收取 AIO 完成事件；零事件时受信号打断返回 `-ERESTARTSYS` 并登记重启。 |
| [`io_uring_setup`](syscalls/events.md#io_uring_setup) | 425，部分支持 | 425，部分支持 | 425，部分支持 | 建立共享 SQ/CQ 环；支持 `CQSIZE`、`CLAMP`、`R_DISABLED`、`SUBMIT_ALL`、`SQE128`、`CQE32`、`SINGLE_ISSUER`、`DEFER_TASKRUN`、`NO_MMAP`、`NO_SQARRAY`；不支持 `SQPOLL`/`IOPOLL`（`-EINVAL`）。 |
| [`io_uring_enter`](syscalls/events.md#io_uring_enter) | 426，部分支持 | 426，部分支持 | 426，部分支持 | 提交 SQE 并可选等待 CQ 完成；支持 `GETEVENTS`/`EXT_ARG`/`ABS_TIMER` 及 **51 种常用操作码**（读写、文件/套接字、`timeout`、`poll`、`zcrx`、`uring_cmd` 等）；不支持操作码返 `-EINVAL`。 |
| [`io_uring_register`](syscalls/events.md#io_uring_register) | 427，部分支持 | 427，部分支持 | 427，部分支持 | 注册与解绑固定缓冲区/文件表/`eventfd`/探针/人格/限制/环激活/`zcrx` 零拷贝接收队列及控制操作；其余注册操作返 `-EINVAL`。 |
| [`epoll_pwait2`](syscalls/events.md#epoll_pwait2) | 441，已接入 | 441，已接入 | 441，已接入 | 使用纳秒级 `struct __kernel_timespec` 超时精度并支持临时信号掩码切换的 epoll 等待。 |

---

## 消息队列、信号量与进程间共享内存

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`mq_open`](syscalls/ipc.md#mq_open) | 180，已接入 | 180，已接入 | 180，已接入 | 在活动 IPC 命名空间打开/创建 POSIX 消息队列（带 `FD_CLOEXEC`），受 `RLIMIT_MSGQUEUE` 与队列数/消息大小上下限限制。 |
| [`mq_unlink`](syscalls/ipc.md#mq_unlink) | 181，已接入 | 181，已接入 | 181，已接入 | 删除当前 IPC 命名空间中的指定队列名（已打开描述符仍可用至全关闭）。 |
| [`mq_timedsend`](syscalls/ipc.md#mq_timedsend) | 182，已接入 | 182，已接入 | 182，已接入 | 按优先级 `0..32767` 向队列投递消息（队列满时按 `CLOCK_REALTIME` 绝对超时或非阻塞返回）。 |
| [`mq_timedreceive`](syscalls/ipc.md#mq_timedreceive) | 183，已接入 | 183，已接入 | 183，已接入 | 取出当前优先级最高、同优先级最早入队的消息并输出优先级；队列空时支持绝对实时超时。 |
| [`mq_notify`](syscalls/ipc.md#mq_notify) | 184，已接入 | 184，已接入 | 184，已接入 | 当空队列新消息到达时触发一次性异步通知（支持 `SIGEV_SIGNAL`、`SIGEV_NONE` 与基于 Netlink 套接字的 `SIGEV_THREAD` 投递），传 `NULL` 注销。 |
| [`mq_getsetattr`](syscalls/ipc.md#mq_getsetattr) | 185，已接入 | 185，已接入 | 185，已接入 | 查询消息队列属性并将当前描述符的阻塞标志切换为 `O_NONBLOCK` 或阻塞态（仅 `mq_flags` 中 `O_NONBLOCK` 可改）。 |
| [`msgget`](syscalls/ipc.md#msgget) | 186，已接入 | 186，已接入 | 186，已接入 | 按 `key`（含 `IPC_PRIVATE`）及 `IPC_CREAT`/`IPC_EXCL`/权限位创建或查找 System V 消息队列。 |
| [`msgctl`](syscalls/ipc.md#msgctl) | 187，已接入 | 187，已接入 | 187，已接入 | 执行 `IPC_RMID`、`IPC_SET`、`IPC_STAT`、`IPC_INFO`、`MSG_STAT`、`MSG_INFO`、`MSG_STAT_ANY` 控制命令（原生 64 位 ABI 不带 `IPC_64` 掩码）。 |
| [`msgrcv`](syscalls/ipc.md#msgrcv) | 188，已接入 | 188，已接入 | 188，已接入 | 按 `msgtyp`（`0`、`>0`、`<0`）、`IPC_NOWAIT`、`MSG_EXCEPT`、`MSG_NOERROR` 与非破坏性 `MSG_COPY` 读取消息。 |
| [`msgsnd`](syscalls/ipc.md#msgsnd) | 189，已接入 | 189，已接入 | 189，已接入 | 向 System V 队列写入 `mtype >= 1`、`0..8192` 字节负载消息，支持 `IPC_NOWAIT`。 |
| [`semget`](syscalls/ipc.md#semget) | 190，已接入 | 190，已接入 | 190，已接入 | 按 `key` 创建或取得含 `0..32000` 个信号量的 System V 信号量数组。 |
| [`semctl`](syscalls/ipc.md#semctl) | 191，已接入 | 191，已接入 | 191，已接入 | 支持 `IPC_RMID`/`SET`/`STAT`/`INFO`、`SEM_STAT`/`INFO`/`STAT_ANY` 与 `GETPID/GETVAL/GETALL/GETNCNT/GETZCNT/SETVAL/SETALL`（兼容 `IPC_64` 剥离）。 |
| [`semtimedop`](syscalls/ipc.md#semtimedop) | 192，已接入 | 192，已接入 | 192，已接入 | 原子应用 `1..500` 个信号量操作（支持加减、等零、`IPC_NOWAIT` 与进程退出回滚 `SEM_UNDO`）并支持相对单调超时。 |
| [`semop`](syscalls/ipc.md#semop) | 193，已接入 | 193，已接入 | 193，已接入 | 无超时限制版 `semtimedop`，原子提交或阻塞等待全部信号量操作完成。 |
| [`shmget`](syscalls/ipc.md#shmget) | 194，已接入 | 194，已接入 | 194，已接入 | 创建或打开 System V 共享内存段（支持 `IPC_CREAT/EXCL`、`SHM_NORESERVE` 及受权控制的 `SHM_HUGETLB` 默认大页）。 |
| [`shmctl`](syscalls/ipc.md#shmctl) | 195，已接入 | 195，已接入 | 195，已接入 | 支持 `IPC_RMID`（挂起至零引用回收）、`IPC_SET/STAT/INFO`、`SHM_STAT/INFO/STAT_ANY` 与 `SHM_LOCK/UNLOCK`（检查 `CAP_IPC_LOCK` 与 `RLIMIT_MEMLOCK`）。 |
| [`shmat`](syscalls/ipc.md#shmat) | 196，已接入 | 196，已接入 | 196，已接入 | 将共享内存段映射到进程虚拟地址空间，支持 `SHM_RDONLY`、`SHM_RND`、`SHM_REMAP` 与 `SHM_EXEC`。 |
| [`shmdt`](syscalls/ipc.md#shmdt) | 197，已接入 | 197，已接入 | 197，已接入 | 按映射首地址解除当前进程由 `shmat` 建立的整段共享内存附着。 |

---

## 通信端点与报文传输

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`socket`](syscalls/network.md#socket) | 198，部分支持 | 198，部分支持 | 198，部分支持 | 创建套接字（支持 `SOCK_NONBLOCK`/`SOCK_CLOEXEC`）；地址族支持 `AF_UNIX`（流/报/顺序包）、`AF_INET`（TCP/UDP/ICMP 与 IGMP RAW）、`AF_INET6`（TCP/UDP）、`AF_NETLINK`（`NETLINK_ROUTE` 与 `NETLINK_SOCK_DIAG`）与 `AF_PACKET`（需 `CAP_NET_RAW`）。 |
| [`socketpair`](syscalls/network.md#socketpair) | 199，部分支持 | 199，部分支持 | 199，部分支持 | 创建已互联的匿名双向套接字对写入 `sv[2]`；仅支持 `AF_UNIX` 下的 `SOCK_STREAM`、`SOCK_DGRAM` 与 `SOCK_SEQPACKET`，其余合法地址族按 Linux 语义返 `-EOPNOTSUPP`。 |
| [`bind`](syscalls/network.md#bind) | 200，已接入 | 200，已接入 | 200，已接入 | 为套接字绑定地址：`AF_UNIX`（路径、抽象名与 2 字节自动绑定）、`AF_INET`/`AF_INET6`、`AF_NETLINK`（单播 PID）及 `AF_PACKET`（网卡索引与协议）。 |
| [`listen`](syscalls/network.md#listen) | 201，已接入 | 201，已接入 | 201，已接入 | 将流/顺序包套接字置入被动监听状态并设定连接队列上限（`AF_UNIX` 截断为 `4096`，lwIP TCP 截断为 `255`）。 |
| [`accept`](syscalls/network.md#accept) | 202，已接入 | 202，已接入 | 202，已接入 | 从监听套接字队列提取一个已完成连接并返回新套接字描述符，可选输出对端地址。 |
| [`connect`](syscalls/network.md#connect) | 203，已接入 | 203，已接入 | 203，已接入 | 发起主动连接（对面向连接的流式协议执行握手，对无连接数据报预设默认对端地址；`AF_INET` 下 `0.0.0.0` 自动映射为 `127.0.0.1`）。 |
| [`getsockname`](syscalls/network.md#getsockname) | 204，已接入 | 204，已接入 | 204，已接入 | 查询套接字当前绑定的本地协议地址与实际地址长度。 |
| [`getpeername`](syscalls/network.md#getpeername) | 205，已接入 | 205，已接入 | 205，已接入 | 查询已连接套接字的对端协议地址。 |
| [`sendto`](syscalls/network.md#sendto) | 206，已接入 | 206，已接入 | 206，已接入 | 发送缓冲数据到已连接套接字或指定 `dest_addr`，支持 `MSG_DONTWAIT`、`MSG_NOSIGNAL`、`MSG_MORE`、`MSG_EOR` 等对应协议支持的标志。 |
| [`recvfrom`](syscalls/network.md#recvfrom) | 207，已接入 | 207，已接入 | 207，已接入 | 接收数据并可选返回源地址，支持 `MSG_DONTWAIT`、`MSG_PEEK`、`MSG_TRUNC`、`MSG_WAITALL` 与 `MSG_ERRQUEUE`（仅 IPv4 UDP）；不支持带外数据 `MSG_OOB`。 |
| [`setsockopt`](syscalls/network.md#setsockopt) | 208，部分支持 | 208，部分支持 | 208，部分支持 | 支持 `SOL_SOCKET`（复用、缓冲容量、超时、绑定网卡、cBPF/eBPF 过滤器、凭证传递等）、`SOL_IP`（TTL、HDRINCL、组播、PKTINFO、RECVERR 等）、`IPPROTO_TCP`（NODELAY/MAXSEG/CORK/保活参数）、`IPPROTO_IPV6`（V6ONLY/组播）与 `SOL_PACKET`（v3 RX 环与版本/保留空间）。 |
| [`getsockopt`](syscalls/network.md#getsockopt) | 209，部分支持 | 209，部分支持 | 209，部分支持 | 查询上述 5 个协议层受支持选项（含只读状态选项 `SO_TYPE`、`SO_ERROR`、`SO_PEERCRED`、`SO_ACCEPTCONN`、`IP_MTU`、`TCP_INFO`、`PACKET_STATISTICS` 与 `PACKET_HDRLEN`）。 |
| [`shutdown`](syscalls/network.md#shutdown) | 210，已接入 | 210，已接入 | 210，已接入 | 按 `SHUT_RD(0)`（禁收）、`SHUT_WR(1)`（禁发并送 FIN）或 `SHUT_RDWR(2)`（双向半关闭）关闭连接传输，校验连接状态。 |
| [`sendmsg`](syscalls/network.md#sendmsg) | 211，已接入 | 211，已接入 | 211，已接入 | 基于 `struct msghdr`（至多 `1024` 个向量与 `< 128 KiB` 控制消息）发送消息；支持 `AF_UNIX` `SCM_RIGHTS`（至多 253 FD）/ `SCM_CREDENTIALS` 与 `SOL_IP` `IP_PKTINFO`。 |
| [`recvmsg`](syscalls/network.md#recvmsg) | 212，已接入 | 212，已接入 | 212，已接入 | 基于 `struct msghdr` 收取数据与辅助控制消息，支持 `MSG_CMSG_CLOEXEC`（对接收 FD 置位）、`MSG_CTRUNC` 截断标示及 `IP_RECVERR` 错误队列出队。 |
| [`accept4`](syscalls/network.md#accept4) | 242，已接入 | 242，已接入 | 242，已接入 | 提取连接并在返回前原子为新描述符设置 `SOCK_NONBLOCK` 与/或 `SOCK_CLOEXEC`。 |
| [`recvmmsg`](syscalls/network.md#recvmmsg) | 243，已接入 | 243，已接入 | 243，已接入 | 一次调用批量收取至多 `vlen` 条消息，支持 `MSG_WAITFORONE`（首包之后切为非阻塞）与相对 `timespec` 超时。 |
| [`sendmmsg`](syscalls/network.md#sendmmsg) | 269，已接入 | 269，已接入 | 269，已接入 | 一次调用批量发送至多 `vlen`（上限截断 `1024`）条 `mmsghdr` 消息，并逐条回填 `msg_len`。 |

---

## 凭据、密钥与系统控制

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | 支持范围与核心语义 |
| :--- | :--- | :--- | :--- | :--- |
| [`capget`](syscalls/security.md#capget) | 90，已接入 | 90，已接入 | 90，已接入 | 按能力协议版本（v1 仅 32 位、v2/v3 支持当前全部 41 位能力 `0..40`）读取指定任务的能力掩码（版本不匹配时按 Linux 语义回填 v3）。 |
| [`capset`](syscalls/security.md#capset) | 91，已接入 | 91，已接入 | 91，已接入 | 仅可修改自身能力；严格检验有效/允许/可继承集合单调性边界并同步裁剪环境能力集（Ambient）。 |
| [`syslog`](syscalls/security.md#syslog) | 116，部分支持 | 116，部分支持 | 116，部分支持 | 操作 `16 KiB`/`512` 条环形内核日志缓冲区：完整支持 Linux `0..10`（关闭/打开、阻塞读、读全部、读清、清空、关/开控制台输出、设日志级别 `1..8`、查询未读与总容量）；类型 `3` 与 `10` 允许非特权读，其余需 `CAP_SYSLOG`。 |
| [`setregid`](syscalls/security.md#setregid) | 143，已接入 | 143，已接入 | 143，已接入 | 分别修改真实 GID 与有效 GID（`-1` 保持不变），按特权更新保存设置 GID 与 `fsgid`。 |
| [`setgid`](syscalls/security.md#setgid) | 144，已接入 | 144，已接入 | 144，已接入 | 有 `CAP_SETGID` 时同时设定 r/e/s/fs GID，否则仅限在已保存集合间切换有效 GID。 |
| [`setreuid`](syscalls/security.md#setreuid) | 145，已接入 | 145，已接入 | 145，已接入 | 分别修改真实 UID 与有效 UID，同步处理能力集保留/清除（`uid_fixup`）规则。 |
| [`setuid`](syscalls/security.md#setuid) | 146，已接入 | 146，已接入 | 146，已接入 | 有 `CAP_SETUID` 时同步设定全部四个 UID 并执行能力调整，非特权仅切 `euid`/`fsuid`。 |
| [`setresuid`](syscalls/security.md#setresuid) | 147，已接入 | 147，已接入 | 147，已接入 | 分别修改真实、有效与保存设置 UID（任意字段传 `-1` 不变），自动联动更新 `fsuid` 与可继承/有效能力。 |
| [`getresuid`](syscalls/security.md#getresuid) | 148，已接入 | 148，已接入 | 148，已接入 | 读取当前线程的真实、有效与保存设置 UID 并依次写入用户态三个指针。 |
| [`setresgid`](syscalls/security.md#setresgid) | 149，已接入 | 149，已接入 | 149，已接入 | 分别修改真实、有效与保存设置 GID 并更新 `fsgid`。 |
| [`getresgid`](syscalls/security.md#getresgid) | 150，已接入 | 150，已接入 | 150，已接入 | 读取当前线程的真实、有效与保存设置 GID 写入用户态指针。 |
| [`setfsuid`](syscalls/security.md#setfsuid) | 151，已接入 | 151，已接入 | 151，已接入 | 尝试切换文件系统访问检查 UID（`euid` 变动时不改变），无论是否受限均返回变更前的旧 `fsuid`。 |
| [`setfsgid`](syscalls/security.md#setfsgid) | 152，已接入 | 152，已接入 | 152，已接入 | 尝试切换文件系统访问检查 GID，返回变更前的旧 `fsgid`。 |
| [`getgroups`](syscalls/security.md#getgroups) | 158，已接入 | 158，已接入 | 158，已接入 | 读取当前排序后的附加组 ID 列表（`size == 0` 返回附加组总数，非零且容量不足返回 `-EINVAL`）。 |
| [`setgroups`](syscalls/security.md#setgroups) | 159，已接入 | 159，已接入 | 159，已接入 | 需 `CAP_SETGID`；替换进程附加组列表（上限 `65536` 项，拒绝 `(gid_t)-1`）并自动去重排序。 |
| [`uname`](syscalls/security.md#uname) | 160，已接入 | 160，已接入 | 160，已接入 | 填充 `390` 字节 `struct new_utsname`（含 UTS 命名空间内主机名与 NIS 域名，受 `UNAME26` 人格影响输出 `2.6.x` 兼容发布号）。 |
| [`sethostname`](syscalls/security.md#sethostname) | 161，已接入 | 161，已接入 | 161，已接入 | 需 `CAP_SYS_ADMIN`；设置当前 UTS 命名空间主机名（`0 <= len <= 64`）。 |
| [`setdomainname`](syscalls/security.md#setdomainname) | 162，已接入 | 162，已接入 | 162，已接入 | 需 `CAP_SYS_ADMIN`；设置当前 UTS 命名空间 NIS 域名（`0 <= len <= 64`）。 |
| [`getuid`](syscalls/security.md#getuid) | 174，已接入 | 174，已接入 | 174，已接入 | 快路径查询调用线程当前真实用户 ID。 |
| [`geteuid`](syscalls/security.md#geteuid) | 175，已接入 | 175，已接入 | 175，已接入 | 快路径查询调用线程当前有效用户 ID。 |
| [`getgid`](syscalls/security.md#getgid) | 176，已接入 | 176，已接入 | 176，已接入 | 快路径查询调用线程当前真实组 ID。 |
| [`getegid`](syscalls/security.md#getegid) | 177，已接入 | 177，已接入 | 177，已接入 | 快路径查询调用线程当前有效组 ID。 |
| [`sysinfo`](syscalls/security.md#sysinfo) | 179，已接入 | 179，已接入 | 179，已接入 | 写入 `112` 字节 `struct sysinfo`（运行时间、三阶系统负载、可用/缓存物理内存及运行进程计数，交换区总量与可用量按字节报告，高位内存置 `0`）。 |
| [`add_key`](syscalls/security.md#add_key) | 217，已接入 | 217，已接入 | 217，已接入 | 创建或更新密钥并挂载到目标密钥环（支持 `"keyring"`、`"user"`、`"logon"` 类型，遵循每用户密钥数与字节配额限制）。 |
| [`request_key`](syscalls/security.md#request_key) | 218，部分支持 | 218，部分支持 | 218，部分支持 | 搜索调用者进程/会话/线程/用户密钥环链路（深度 `6`）；尚未提供 `/sbin/request-key` 用户态 upcall，带 `callout_info` 未命中时直接植入 60 秒负密钥并返回 `-ENOKEY`。 |
| [`keyctl`](syscalls/security.md#keyctl) | 219，部分支持 | 219，部分支持 | 219，部分支持 | 支持密钥管理 `0..11`、`14`、`15`、`17`、`21`、`31`（查找、加入、更新、吊销、属主、权限、描述、清空、链接/解链、搜索、读取、超期、能力查询等）；upcall 实例化类命令返 `-EINVAL`/`-EPERM`，`SESSION_TO_PARENT` 及扩展加密命令返 `-EOPNOTSUPP`。 |
| [`seccomp`](syscalls/security.md#seccomp) | 277，部分支持 | 277，部分支持 | 277，部分支持 | 支持严格模式 `SET_MODE_STRICT`、经典 BPF 过滤器模式 `SET_MODE_FILTER`（含 `TSYNC`/`TSYNC_ESRCH`/`NEW_LISTENER`/`WAIT_KILLABLE_RECV` 及用户态通知 ioctl）、`GET_ACTION_AVAIL` 与 `GET_NOTIF_SIZES`；不支持 `FILTER_FLAG_LOG`/`SPEC_ALLOW` 与 `RET_LOG`/`BPF_RET\|X`。 |
| [`getrandom`](syscalls/security.md#getrandom) | 278，已接入 | 278，已接入 | 278，已接入 | 基于 BLAKE2s 播种的 ChaCha20 生成器向用户写入至多 `0x7ffff000` 字节随机数据；支持 `GRND_NONBLOCK(1)`、`GRND_RANDOM(2)`、`GRND_INSECURE(4)` 合法组合，熵不足 `< 256` 位时阻塞或返回 `-EAGAIN`。 |
| [`bpf`](syscalls/security.md#bpf) | 280，部分支持 | 280，部分支持 | 280，部分支持 | 支持 eBPF 映射（12 种映射含 `HASH/ARRAY/PROG_ARRAY/PERF_EVENT_ARRAY/PERCPU/STACK_TRACE/LRU/QUEUE/STACK/RINGBUF`）、验证器与解释器 VM（5 类程序、30 余个辅助函数）、BTF 加载、固定/批操作、`BPF_RAW_TRACEPOINT_OPEN` 与 `BPF_LINK_CREATE(BPF_PERF_EVENT)`；暂不支持 JIT 编译、kprobe 挂接及部分新链接/迭代命令。 |

---

## 固定表中尚未接入的编号

下表列出仓库固定 Linux 编号表（RV64、LA64 与 AArch64 三架构均尚未实现）的入口；分派层对这些编号统一返回 `-ENOSYS`。

| 系统调用 | RISC-V 64 | LoongArch 64 | AArch64 | Linux 参考 |
| :--- | :--- | :--- | :--- | :--- |
| `lookup_dcookie` | 18，Linux 保留旧编号 | 18，Linux 保留旧编号 | 18，Linux 保留旧编号 | [Linux lookup_dcookie(2)](https://man7.org/linux/man-pages/man2/lookup_dcookie.2.html) |
| `nfsservctl` | 42，Linux 保留旧编号 | 42，Linux 保留旧编号 | 42，Linux 保留旧编号 | [Linux nfsservctl(2)](https://man7.org/linux/man-pages/man2/nfsservctl.2.html) |
| `quotactl` | 60，尚未接入 | 60，尚未接入 | 60，尚未接入 | [Linux quotactl(2)](https://man7.org/linux/man-pages/man2/quotactl.2.html) |
| `kexec_load` | 104，尚未接入 | 104，尚未接入 | 104，尚未接入 | [Linux kexec_load(2)](https://man7.org/linux/man-pages/man2/kexec_load.2.html) |
| `init_module` | 105，尚未接入 | 105，尚未接入 | 105，尚未接入 | [Linux init_module(2)](https://man7.org/linux/man-pages/man2/init_module.2.html) |
| `delete_module` | 106，尚未接入 | 106，尚未接入 | 106，尚未接入 | [Linux delete_module(2)](https://man7.org/linux/man-pages/man2/delete_module.2.html) |
| `remap_file_pages` | 234，尚未接入 | 234，尚未接入 | 234，尚未接入 | [Linux remap_file_pages(2)](https://man7.org/linux/man-pages/man2/remap_file_pages.2.html) |
| `mbind` | 235，尚未接入 | 235，尚未接入 | 235，尚未接入 | [Linux mbind(2)](https://man7.org/linux/man-pages/man2/mbind.2.html) |
| `get_mempolicy` | 236，尚未接入 | 236，尚未接入 | 236，尚未接入 | [Linux get_mempolicy(2)](https://man7.org/linux/man-pages/man2/get_mempolicy.2.html) |
| `set_mempolicy` | 237，尚未接入 | 237，尚未接入 | 237，尚未接入 | [Linux set_mempolicy(2)](https://man7.org/linux/man-pages/man2/set_mempolicy.2.html) |
| `migrate_pages` | 238，尚未接入 | 238，尚未接入 | 238，尚未接入 | [Linux migrate_pages(2)](https://man7.org/linux/man-pages/man2/migrate_pages.2.html) |
| `move_pages` | 239，尚未接入 | 239，尚未接入 | 239，尚未接入 | [Linux move_pages(2)](https://man7.org/linux/man-pages/man2/move_pages.2.html) |
| `finit_module` | 273，尚未接入 | 273，尚未接入 | 273，尚未接入 | [Linux finit_module(2)](https://man7.org/linux/man-pages/man2/finit_module.2.html) |
| `pkey_mprotect` | 288，尚未接入 | 288，尚未接入 | 288，尚未接入 | [Linux pkey_mprotect(2)](https://man7.org/linux/man-pages/man2/pkey_mprotect.2.html) |
| `pkey_alloc` | 289，尚未接入 | 289，尚未接入 | 289，尚未接入 | [Linux pkey_alloc(2)](https://man7.org/linux/man-pages/man2/pkey_alloc.2.html) |
| `pkey_free` | 290，尚未接入 | 290，尚未接入 | 290，尚未接入 | [Linux pkey_free(2)](https://man7.org/linux/man-pages/man2/pkey_free.2.html) |
| `kexec_file_load` | 294，尚未接入 | 294，尚未接入 | 294，尚未接入 | [Linux kexec_file_load(2)](https://man7.org/linux/man-pages/man2/kexec_file_load.2.html) |
| `process_madvise` | 440，尚未接入 | 440，尚未接入 | 440，尚未接入 | [Linux process_madvise(2)](https://man7.org/linux/man-pages/man2/process_madvise.2.html) |
| `quotactl_fd` | 443，尚未接入 | 443，尚未接入 | 443，尚未接入 | [Linux quotactl_fd(2)](https://man7.org/linux/man-pages/man2/quotactl_fd.2.html) |
| `landlock_create_ruleset` | 444，尚未接入 | 444，尚未接入 | 444，尚未接入 | [Linux landlock_create_ruleset(2)](https://man7.org/linux/man-pages/man2/landlock_create_ruleset.2.html) |
| `landlock_add_rule` | 445，尚未接入 | 445，尚未接入 | 445，尚未接入 | [Linux landlock_add_rule(2)](https://man7.org/linux/man-pages/man2/landlock_add_rule.2.html) |
| `landlock_restrict_self` | 446，尚未接入 | 446，尚未接入 | 446，尚未接入 | [Linux landlock_restrict_self(2)](https://man7.org/linux/man-pages/man2/landlock_restrict_self.2.html) |
| `process_mrelease` | 448，尚未接入 | 448，尚未接入 | 448，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L391) |
| `set_mempolicy_home_node` | 450，尚未接入 | 450，尚未接入 | 450，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L393) |
| `lsm_get_self_attr` | 459，尚未接入 | 459，尚未接入 | 459，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L402) |
| `lsm_set_self_attr` | 460，尚未接入 | 460，尚未接入 | 460，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L403) |
| `lsm_list_modules` | 461，尚未接入 | 461，尚未接入 | 461，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L404) |
| `mseal` | 462，尚未接入 | 462，尚未接入 | 462，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L405) |
| `setxattrat` | 463，尚未接入 | 463，尚未接入 | 463，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L406) |
| `getxattrat` | 464，尚未接入 | 464，尚未接入 | 464，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L407) |
| `listxattrat` | 465，尚未接入 | 465，尚未接入 | 465，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L408) |
| `removexattrat` | 466，尚未接入 | 466，尚未接入 | 466，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L409) |
| `open_tree_attr` | 467，尚未接入 | 467，尚未接入 | 467，尚未接入 | [Linux open_tree_attr(2)](https://man7.org/linux/man-pages/man2/open_tree_attr.2.html) |
| `file_getattr` | 468，尚未接入 | 468，尚未接入 | 468，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L411) |
| `file_setattr` | 469，尚未接入 | 469，尚未接入 | 469，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L412) |
| `listns` | 470，尚未接入 | 470，尚未接入 | 470，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L413) |
| `rseq_slice_yield` | 471，尚未接入 | 471，尚未接入 | 471，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L414) |
| `fchroot` | 472，尚未接入 | 472，尚未接入 | 472，尚未接入 | [Linux 编号和入口](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/scripts/syscall.tbl#L415) |
