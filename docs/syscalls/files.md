# 文件、路径与读写

本页说明 BoarOS 在路径解析、描述符管理、普通/向量与零拷贝 I/O、文件元数据（`stat`/`statx`/`statfs`）、扩展属性（`xattr`）、`fcntl`/`ioctl` 多路控制、内存文件 `memfd_create` 与缓存页统计 `cachestat` 方面的 **83 个**系统调用。

## 全局约束与架构快路径

- **快路径**：`read(63)`、`write(64)` 与 `lseek(62)` 走 [kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)的系统调用分派快路径。
- **核心上限**：进程描述符表初始容量 `32`，随使用增长。`RLIMIT_NOFILE` 默认软限额为 `1024`，默认硬限额和内核上限均为 `8192`（[限额定义](../../include/kernel/rlimit.h)）；最大路径长 `KERNEL_FS_PATH_MAX = 4096`；单次内核读写截断上限为页对齐的 `INT32_MAX`（`KERNEL_FILES_MAX_RW_COUNT`），`readv`/`writev` 类操作每次最大 `1024` 段（越界返 `-EINVAL`）。
- **编号说明**：`renameat(38)` 在 AArch64 为 Linux 原生编号，在 RISC-V 与 LoongArch 上作为 BoarOS 兼容旧入口继续保留；磁盘配额 `quotactl(60)` 尚未接入（返 `-ENOSYS`）。

> **调用约定提示**：下文错误码如 `-EINVAL`、`-EOPNOTSUPP` 均指内核陷入指令在返回值寄存器中返回的负值；经由标准 C 库 `syscall(2)` 调用时，C 库统一将其转换为返回 `-1` 并设置线程局部 `errno`；具名 C 库函数则按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，少数如 `posix_fadvise(2)` 直接返回正错误号），详见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)。

---

## `setxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `5`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int setxattr(const char *path, const char *name, const void *value, size_t size, int flags);
  ```
- **参数与支持范围**：设置路径对应文件的扩展属性 `name`（最大 `255` 字节）与值（最大 `65536` 字节）；`flags` 仅允许 `0`、`XATTR_CREATE(1，已存在返 -EEXIST)` 与 `XATTR_REPLACE(2，不存在返 -ENODATA)`，其它位 `-EINVAL`；属性名越界返 `-ERANGE`，值超 `64 KiB` 返 `-E2BIG`；无后端扩展属性节点对象（如管道/套接字）返 `-EOPNOTSUPP`。

## `lsetxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `6`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags);
  ```
- **支持范围**：语义同 `setxattr`，但不跟随末级符号链接，作用于符号链接节点本身。

## `fsetxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `7`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int fsetxattr(int fd, const char *name, const void *value, size_t size, int flags);
  ```
- **支持范围**：语义同 `setxattr`，按已打开文件描述符 `fd` 操作；拒绝 `O_PATH` 描述符（`-EBADF`）。

## `getxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `8`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t getxattr(const char *path, const char *name, void *value, size_t size);
  ```
- **支持范围**：读取属性 `name` 的内容；当 `size == 0` 时仅返回属性值所需字节长度；缓冲不足返 `-ERANGE`。

## `lgetxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `9`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size);
  ```
- **支持范围**：不跟随末级符号链接读取符号链接本身的扩展属性。

## `fgetxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `10`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t fgetxattr(int fd, const char *name, void *value, size_t size);
  ```
- **支持范围**：按打开描述符 `fd` 读取扩展属性；`O_PATH` 返 `-EBADF`。

## `listxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `11`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t listxattr(const char *path, char *list, size_t size);
  ```
- **支持范围**：以连续 `\0` 分隔格式输出对象全部扩展属性键名（`size == 0` 返回总字节数；无底层数据节点如管道/套接字返 `0`）。

## `llistxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `12`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t llistxattr(const char *path, char *list, size_t size);
  ```
- **支持范围**：不跟随末级符号链接枚举扩展属性键名列表。

## `flistxattr`

- **编号与原型**：RV64 / LA64 / AArch64 `13`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  ssize_t flistxattr(int fd, char *list, size_t size);
  ```
- **支持范围**：按描述符 `fd` 枚举扩展属性键名；`O_PATH` 返 `-EBADF`。

## `removexattr`

- **编号与原型**：RV64 / LA64 / AArch64 `14`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int removexattr(const char *path, const char *name);
  ```
- **支持范围**：删除路径目标上的扩展属性 `name`。

## `lremovexattr`

- **编号与原型**：RV64 / LA64 / AArch64 `15`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int lremovexattr(const char *path, const char *name);
  ```
- **支持范围**：不跟随末级符号链接删除扩展属性。

## `fremovexattr`

- **编号与原型**：RV64 / LA64 / AArch64 `16`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int fremovexattr(int fd, const char *name);
  ```
- **支持范围**：按描述符删除扩展属性；拒绝 `O_PATH`（`-EBADF`）。

## `setxattrat`

程序已经打开一个目录时，可以将它的文件描述符作为查找起点。例如，让 `dirfd` 指向工作目录，下列调用为其中的 `report` 新建扩展属性 `user.status`，值为五个字节。

```c
const char value[] = "ready";
struct xattr_args args = {
    .value = (uintptr_t)value,
    .size = sizeof(value) - 1,
    .flags = XATTR_CREATE,
};
long ret = syscall(SYS_setxattrat, dirfd, "report", 0,
                   "user.status", &args, sizeof(args));
```

三架构的系统调用编号均为 463。路径为绝对路径时从进程根目录开始查找。相对路径搭配 `AT_FDCWD` 时从当前工作目录开始查找。`syscall()` 的第四个实参 `0` 是路径标志，默认跟随末段符号链接。改为 `AT_SYMLINK_NOFOLLOW` 时，操作对象是符号链接自身。传入 `AT_EMPTY_PATH` 并使用空字符串或空指针时，可以直接操作已打开的文件，即使它原来的名称已被删除。仅以 `O_PATH` 方式打开的描述符不能用于这种直接访问。

`struct xattr_args` 依次包含 64 位用户缓冲区地址、32 位字节数和 32 位属性标志。标志为零时允许新建或替换。`XATTR_CREATE` 要求名称尚未存在，冲突时返回 `EEXIST`。`XATTR_REPLACE` 要求名称已经存在，找不到时返回 `ENODATA`。成功返回 0。内核沿用原有扩展属性的权限检查和文件系统后端。

## `getxattrat`

编号 464。调用 `syscall(SYS_getxattrat, dirfd, "report", 0, "user.status", &args, sizeof(args))`。将 `args.flags` 设为零，`args.value` 指向输出缓冲区，`args.size` 表示容量。先传零容量可以查询所需字节数。读取成功时返回实际字节数，容量不足返回 `ERANGE`。

这两个系统调用都按最后一个参数检查结构体长度。短于 16 字节返回 `EINVAL`。超过一个基页，或超出已知结构体的部分含有非零字节，返回 `E2BIG`。

## `listxattrat`

编号 465。调用 `syscall(SYS_listxattrat, dirfd, "report", 0, names, sizeof(names))`。内核把调用者有权查看的属性名依次写入 `names`，每个名字以空字符结束，返回值包括这些结束符。传入空指针和零容量可以查询所需长度。

## `removexattrat`

编号 466。调用 `syscall(SYS_removexattrat, dirfd, "report", 0, "user.status")` 删除指定属性。成功返回 0，属性不存在时返回 `ENODATA`。上述四个接口采用相同的路径标志和[路径解析规则](../../fs/files/metadata.c)。

## `getcwd`

- **编号与原型**：RV64 / LA64 / AArch64 `17`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/files/path.c](../../fs/files/path.c)）
  ```c
  long getcwd(char *buf, unsigned long size);
  ```
- **支持范围**：读取当前工作目录绝对路径到 `buf`（返回含 `\0` 长度，最大 `4096`）；处于 `chroot`/`pivot_root` 外部时前缀 `"(unreachable)"`；缓冲区太小返 `-ERANGE`。

## `dup`

- **编号与原型**：RV64 / LA64 / AArch64 `23`（[fs/files/table.c](../../fs/files/table.c)）
  ```c
  int dup(int oldfd);
  ```
- **支持范围**：分配最小可用空闲 FD 指向相同打开文件描述，新 FD 默认清除 `FD_CLOEXEC`；越限返 `-EMFILE`。

## `dup3`

- **编号与原型**：RV64 / LA64 / AArch64 `24`（[fs/files/table.c](../../fs/files/table.c)）
  ```c
  int dup3(int oldfd, int newfd, int flags);
  ```
- **支持范围**：原子复制并（若打开）关闭原有 `newfd`；`flags` 仅支持 `0` 或 `O_CLOEXEC(02000000)`，`oldfd == newfd` 或未知位返 `-EINVAL`，`newfd` 超 `RLIMIT_NOFILE` 返 `-EBADF`。

## `fcntl`

- **编号与原型**：RV64 / LA64 / AArch64 `25`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/files/table.c](../../fs/files/table.c)）
  ```c
  int fcntl(int fd, int cmd, ... /* arg */);
  ```
- **支持命令范围**：
  - `F_DUPFD(0)` 和 `F_DUPFD_CLOEXEC(1030)` 复制描述符。`fcntl(fd, F_DUPFD_QUERY, other)`（命令号 1027）判断两个描述符是否引用同一个打开文件描述。由 `dup(fd)` 得到的副本返回 1，两次独立打开同一个文件返回 0，任一描述符无效时返回 `EBADF`。
  - `fcntl(fd, F_CREATED_QUERY)`（命令号 1028）查询这次打开是否新建了有名文件。两个进程先后调用 `open("log", O_RDWR | O_CREAT, 0600)`，如果文件原来不存在，创建者查询得到 1，打开已有文件的一方得到 0。复制创建者的描述符后，副本仍指向同一份打开文件描述，查询也得到 1。用 `O_TMPFILE` 创建匿名文件时得到 0。
  - `F_GETFD(1)` 和 `F_SETFD(2)` 操作单个描述符的标志。`F_GETFL(3)` 和 `F_SETFL(4)` 操作共享的文件状态标志，管道写端可以通过后者切换分包模式。
  - 锁：`F_GETLK(5)` / `F_SETLK(6)` / `F_SETLKW(7)` 及 `F_OFD_GETLK(36)` / `F_OFD_SETLK(37)` / `F_OFD_SETLKW(38)`（OFD 要求 `l_pid == 0`，死锁检测链长上限 `10`）。
  - 异步与租约：`F_SETOWN(8)`、`GETOWN(9)`、`SETSIG(10)`、`GETSIG(11)`、`SETOWN_EX(15)`、`GETOWN_EX(16)`、`F_SETLEASE(1024)`、`GETLEASE(1025)`。
  - 密封与管道：`F_ADD_SEALS(1033)`/`GET_SEALS(1034)`（仅 `tmpfs`/`hugetlbfs` 可写 `MFD_ALLOW_SEALING` 文件）及 `F_SETPIPE_SZ(1031)`/`GETPIPE_SZ(1032)`（非特权封顶 `1 MiB`）。
  - **限制**：`O_PATH` 仅允许 `GETFD`/`SETFD`/`GETFL`/`DUPFD*` 和 `F_CREATED_QUERY`（其余 `-EBADF`）；其它未列 `cmd` 返 `-EINVAL`。

## `ioctl`

- **编号与原型**：RV64 / LA64 / AArch64 `29`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/files/table.c](../../fs/files/table.c)）
  ```c
  int ioctl(int fd, unsigned long request, ... /* arg */);
  ```
- **支持命令家族**：`FIONBIO`/`FIOASYNC`/`FIONREAD`/`FIOSETOWN`/`FS_IOC_GET/SETFLAGS`(`IMMUTABLE|APPEND|NODUMP`)；命名空间 `NS_GET_*`；网络接口及默认路由 `SIOC*`；块设备 `BLK*`，其中 `ioctl(fd, BLKZEROOUT, range)` 通过 `uint64_t range[2]` 接收字节偏移和长度，由设备执行清零；`/dev/loop*` 与 `/dev/loop-control`；TTY/PTY `TC*`/`TIOC*`；`/dev/random`(`RNDGETENTCNT`/`RNDADDENTROPY`)；RTC(`RTC_RD/SET_TIME`/`ALM`/`AIE/UIE`/`WKALM`)；Seccomp 监听通知；Perf FD 与 `inotify`/`fanotify` 的 `FIONREAD`。`BLKDISCARD` 返回 `-EOPNOTSUPP`，其余未接入命令返回 `-ENOTTY`/`-ENOTSUP`。

在 ext2、ext3、ext4 和 FAT32 的普通文件上，具备原始设备访问能力 `CAP_SYS_RAWIO` 的进程可以用 `int block = 0; ioctl(fd, FIBMAP, &block);` 查询第一个逻辑块。调用成功时，内核将对应的文件系统物理块号写回 `block`，空洞返回块号 0。一次调用只查询一个块，文件被截断或重新分配后，之前查到的位置可能变化。申请者缺少权限时返回 `EPERM`，传入负数时返回 `EINVAL`，块号超出有符号整数范围时返回 `ERANGE`。

例如，服务器可以用 `socketpair(AF_UNIX, SOCK_STREAM, 0, pair)` 建立进程间控制通道。主进程调用 `fcntl(pair[0], F_SETOWN, getpid())` 指定自己接收信号，再用 `int on = 1; ioctl(pair[0], FIOASYNC, &on);` 开启异步通知。对端写入控制消息时，内核向主进程发送 `SIGIO`，消息内容仍由主进程调用 `read()` 或 `recvmsg()` 读取。

`FIOASYNC` 的第三个参数指向一个整数，非零表示开启，零表示关闭。通过 `dup()` 复制的描述符共享这一设置。切换通知只改变 `O_ASYNC`，保留非阻塞等其他状态。重复设置相同状态返回成功。参数地址不可读时返回 `EFAULT`，对没有异步通知机制的普通文件请求开启通知时返回 `ENOTTY`。

应用声明 `int bytes` 后，可调用 `ioctl(fd, FIONREAD, &bytes)` 查询可读字节数。内核只取一次快照，查询不会消费数据。普通文件返回文件大小减去当前偏移的有符号整数，偏移超过文件尾 3 字节时结果为 `-3`，调用本身仍返回 0。管道的读端和写端都能查询管道内尚未读出的总字节数。本地数据报套接字报告首条报文的长度，流式和有序分组套接字报告全部剩余正文的长度。

## `flock`

- **编号与原型**：RV64 / LA64 / AArch64 `32`（[fs/files/flock.c](../../fs/files/flock.c)）
  ```c
  int flock(int fd, int operation);
  ```
- **支持范围**：支持 `LOCK_SH(1)`、`LOCK_EX(2)`、`LOCK_UN(8)` 与 `LOCK_NB(4)`；历史标志 `LOCK_MAND(32)` 作为空操作返回 `0`；其它位返 `-EINVAL`。

## `mknodat`

- **编号与原型**：RV64 / LA64 / AArch64 `33`（[fs/files/path.c](../../fs/files/path.c)与 [fs/vfs.c](../../fs/vfs.c)）
  ```c
  int mknodat(int dirfd, const char *pathname, mode_t mode, dev_t dev);
  ```
- **支持范围**：支持创建常规文件（`0`/`S_IFREG`）、字符/块设备（`S_IFCHR`/`S_IFBLK`，需 `CAP_MKNOD`）、命名管道（`S_IFIFO`）与套接字节点（`S_IFSOCK`）；禁止 `S_IFDIR`（`-EPERM`），不支持的文件系统返 `-ENOTSUP`。

## `mkdirat`

- **编号与原型**：RV64 / LA64 / AArch64 `34`
  ```c
  int mkdirat(int dirfd, const char *pathname, mode_t mode);
  ```
- **支持范围**：结合进程 `umask` 创建新目录。

## `unlinkat`

- **编号与原型**：RV64 / LA64 / AArch64 `35`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int unlinkat(int dirfd, const char *pathname, int flags);
  ```
- **支持范围**：`flags` 仅允许 `0`（移除非目录名称）或 `AT_REMOVEDIR(0x200)`（移除空目录），其它位返 `-EINVAL`。

## `symlinkat`

- **编号与原型**：RV64 / LA64 / AArch64 `36`
  ```c
  int symlinkat(const char *target, int newdirfd, const char *linkpath);
  ```
- **支持范围**：在 `newdirfd` 下创建内容为 `target` 的符号链接。

## `linkat`

- **编号与原型**：RV64 / LA64 / AArch64 `37`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags);
  ```
- **支持范围**：`flags` 支持 `AT_SYMLINK_FOLLOW(0x400)` 与 `AT_EMPTY_PATH(0x1000)`（空路径需 `CAP_DAC_READ_SEARCH` 或同属主）；支持在 `tmpfs`/`ext4` 将非 `O_EXCL` 的 `O_TMPFILE` 链接入目录。

## `renameat`

- **编号与原型**：RV64 / LA64 / AArch64 `38`（`BoarOS 旧入口`）
  ```c
  int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath);
  ```
- **支持范围**：在同一挂载内原子移动或覆盖目录项，等价于 `flags = 0` 的 `renameat2`。

## `statfs`

- **编号与原型**：RV64 / LA64 / AArch64 `43`（[include/kernel/files.h](../../include/kernel/files.h)）
  ```c
  int statfs(const char *path, struct statfs *buf);
  ```
- **支持范围**：按路径填充 120 字节 RV64/asm-generic `struct statfs`（含类型魔数、块大小、容量与挂载标志）。

## `fstatfs`

- **编号与原型**：RV64 / LA64 / AArch64 `44`
  ```c
  int fstatfs(int fd, struct statfs *buf);
  ```
- **支持范围**：语义同 `statfs`，按已打开文件描述符查询所属文件系统。

## `truncate`

- **编号与原型**：RV64 / LA64 / AArch64 `45`（[fs/files/io.c](../../fs/files/io.c)）
  ```c
  int truncate(const char *path, off_t length);
  ```
- **支持范围**：按写权限将常规文件调整为 `length` 字节（负长度 `-EINVAL`）。

## `ftruncate`

- **编号与原型**：RV64 / LA64 / AArch64 `46`
  ```c
  int ftruncate(int fd, off_t length);
  ```
- **支持范围**：按可写 `fd` 将文件调整为 `length` 字节，遵循密封与只读校验。

## `fallocate`

- **编号与原型**：RV64 / LA64 / AArch64 `47`（[fs/open_file.c](../../fs/open_file.c)、[fs/vfs.c](../../fs/vfs.c)、[fs/ext4_backend.c](../../fs/ext4_backend.c)、[third_party/lwext4/src/ext4.c](../../third_party/lwext4/src/ext4.c)与 [fs/tmpfs.c](../../fs/tmpfs.c)）
  ```c
  int fallocate(int fd, int mode, off_t offset, off_t len);
  /* 原始陷入示例 */
  long ret = syscall(SYS_fallocate, fd, FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE, offset, len);
  ```
- **通用前置检查**：要求以可写方式打开常规文件或块设备。管道返回 `-ESPIPE`，目录返回 `-EISDIR`，`O_PATH` 或只读描述符返回 `-EBADF`，负偏移或非正长度返回 `-EINVAL`，`offset + len` 溢出返回 `-EFBIG`。常规文件允许的 5 种模式为 `0`（普通预分配并按需扩展文件）、`FALLOC_FL_KEEP_SIZE(1)`（预分配并保持文件长度）、`FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE(3)`（打洞释放数据块）、`FALLOC_FL_ZERO_RANGE(0x10)`（清零区间并按需扩展文件）和 `FALLOC_FL_ZERO_RANGE | FALLOC_FL_KEEP_SIZE(0x11)`（清零区间并保持文件长度）。其余模式返回 `-EOPNOTSUPP`。
- **块设备范围清零**：`fallocate(fd, FALLOC_FL_ZERO_RANGE, offset, len)` 将扇区对齐的区间交给设备清零。追加 `FALLOC_FL_KEEP_SIZE` 可把区间末尾裁到设备容量。块层在已挂载设备上返回 `-EBUSY`，后端缺少清零能力时返回 `-EOPNOTSUPP`。实现见 [块设备文件](../../fs/block_file.c) 和 [VirtIO 块设备驱动](../../drivers/virtio/block.c)。
- **按文件系统与操作模式的支持矩阵**：
  | 文件系统 | 普通预分配（`0` / `KEEP_SIZE`） | 打洞（`KEEP_SIZE \| PUNCH_HOLE`） | 区间清零（`ZERO_RANGE` / `ZERO_RANGE \| KEEP_SIZE`） | 备注 |
  | :--- | :--- | :--- | :--- | :--- |
  | **`ext4`**（extent 树文件） | 支持 | 支持 | 支持（`fallocate_zero_range = true`） | 由 `ext4_backend_fallocate` 调用 lwext4 `ext4_fallocate`；不带 `EXT4_INODE_FLAG_EXTENTS` 的旧间接块文件（如传统 `ext2`/`ext3`）返 `-EOPNOTSUPP` |
  | **`tmpfs`** | 支持 | 支持 | 不支持（`-EOPNOTSUPP`） | `fallocate_inode` 仅实现预分配与打洞 |
  | **`hugetlbfs`** | 支持 | 支持 | 不支持（`-EOPNOTSUPP`） | `huge_fallocate` 按大页粒度预分配或释放整大页/清零边界 |
  | **`overlay`** | 委托上层 | 委托上层 | 委托上层 | 先执行 `copy_up` 复制到可写上层，再按上层文件系统能力处理 |
  | **`vfat` 等其余文件系统** | 不支持（`-EOPNOTSUPP`） | 不支持（`-EOPNOTSUPP`） | 不支持（`-EOPNOTSUPP`） | 未注册 `.fallocate` 回调 |

## `faccessat`

- **编号与原型**：RV64 / LA64 / AArch64 `48`（[kernel/syscall/file.c](../../kernel/syscall/file.c)）
  ```c
  int faccessat(int dirfd, const char *pathname, int mode);
  ```
- **支持范围**：以调用者真实 UID/GID 检查权限（固定 `flags = 0`）；`mode` 支持 `F_OK(0)` 与 `R_OK(4)`/`W_OK(2)`/`X_OK(1)` 组合。

## `chdir`

- **编号与原型**：RV64 / LA64 / AArch64 `49`
  ```c
  int chdir(const char *path);
  ```
- **支持范围**：切换工作目录，校验目标为目录且具备搜索执行权。

## `fchdir`

- **编号与原型**：RV64 / LA64 / AArch64 `50`
  ```c
  int fchdir(int fd);
  ```
- **支持范围**：按已打开目录描述符切换工作目录。

## `chroot`

- **编号与原型**：RV64 / LA64 / AArch64 `51`
  ```c
  int chroot(const char *path);
  ```
- **支持范围**：需 **`CAP_SYS_CHROOT`**（`-EPERM`），切换当前文件系统上下文解析根目录。

## `fchmod`

- **编号与原型**：RV64 / LA64 / AArch64 `52`
  ```c
  int fchmod(int fd, mode_t mode);
  ```
- **支持范围**：校验属主或 `CAP_FOWNER` 后更新权限模式位。

## `fchmodat`

- **编号与原型**：RV64 / LA64 / AArch64 `53`（[kernel/syscall/file.c](../../kernel/syscall/file.c)）
  ```c
  int fchmodat(int dirfd, const char *pathname, mode_t mode);
  ```
- **支持范围**：固定 `flags = 0` 跟随符号链接修改目标权限位。

## `fchownat`

- **编号与原型**：RV64 / LA64 / AArch64 `54`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int fchownat(int dirfd, const char *pathname, uid_t owner, gid_t group, int flags);
  ```
- **支持范围**：传 `(uid_t)-1` 或 `(gid_t)-1` 保留原值；`flags` 支持 `AT_SYMLINK_NOFOLLOW(0x100)` 与 `AT_EMPTY_PATH(0x1000)`（其它 `-EINVAL`）。

## `fchown`

- **编号与原型**：RV64 / LA64 / AArch64 `55`
  ```c
  int fchown(int fd, uid_t owner, gid_t group);
  ```
- **支持范围**：按描述符修改文件属主与属组。

## `openat`

- **编号与原型**：RV64 / LA64 / AArch64 `56`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int openat(int dirfd, const char *pathname, int flags, ... /* mode_t mode */);
  ```
- **支持与限制**：支持 `O_RDONLY/WRONLY/RDWR` 及 `CREAT/EXCL/NOCTTY/TRUNC/APPEND/NONBLOCK/DSYNC/SYNC/DIRECTORY/NOFOLLOW/NOATIME/CLOEXEC/LARGEFILE/PATH/TMPFILE`。**`O_TMPFILE` 仅支持 `tmpfs`/`hugetlbfs`/`ext4`**（其余 `-EOPNOTSUPP`）；**`O_DIRECT` 仅支持块设备及 `ext4`/`vfat`**（其余 `-EINVAL`）。带 `O_PATH` 时按传统行为屏蔽其余多余标志。
- AArch64 的 `openat`、`openat2` 和 `fcntl` 使用 Linux arm64 的文件标志位。`O_DIRECTORY`、`O_NOFOLLOW`、`O_DIRECT`、`O_LARGEFILE` 分别占第 14、15、16、17 位，`O_TMPFILE` 包含本架构的 `O_DIRECTORY` 位。
- **相对路径的起点**。在 `openat(AT_FDCWD, "config", O_RDONLY, 0)` 中，`AT_FDCWD` 是有符号整数 `-100`，表示从当前工作目录查找。内核按 32 位有符号整数解释目录描述符。即使 64 位寄存器的高 32 位为零，低 32 位的 `0xffffff9c` 仍表示 `-100`。其他以目录描述符指定查找起点的接口遵循相同约定。


## `close`

- **编号与原型**：RV64 / LA64 / AArch64 `57`（[fs/files/table.c](../../fs/files/table.c)）
  ```c
  int close(int fd);
  ```
- **支持范围**：从描述符表释放 `fd`，在最后一个引用归零时同步关闭底层对象。

## `pipe2`

- **编号与原型**：RV64 / LA64 / AArch64 `59`（[fs/files/table.c](../../fs/files/table.c)）
  ```c
  int pipe2(int pipefd[2], int flags);
  ```
成功时返回 0，并将读端和写端分别写入 `pipefd[0]` 和 `pipefd[1]`。传入 `O_CLOEXEC` 后，执行新程序时关闭两个描述符。`O_NONBLOCK` 使读写在无法立即推进时返回 `EAGAIN`。

普通管道将多次写入的内容连接成字节流。使用 `pipe2(pipefd, O_DIRECT)` 时，管道按包保存数据。假设写端先写入 `hello`，再写入 `world`，读端第一次只读三个字节，就会得到 `hel`，第一个包剩余的 `lo` 随即丢弃。下次读取从 `world` 开始。超过单个管道缓冲页的写入分成多个包。通过 `fcntl(pipefd[1], F_SETFL, flags)` 改变分包标志，只影响后续写入，已经排队的数据保留原来的边界。

## `getdents64`

- **编号与原型**：RV64 / LA64 / AArch64 `61`
  ```c
  ssize_t getdents64(int fd, void *dirp, size_t count);
  /* 原始陷入示例 */
  long n = syscall(SYS_getdents64, dirfd, buf, sizeof(buf));
  ```
- **支持范围**：读取 8 字节对齐的变长 `struct linux_dirent64` 目录项记录流。

## `lseek`

- **编号与原型**：RV64 / LA64 / AArch64 `62`（快路径，[fs/files/io.c](../../fs/files/io.c)）
  ```c
  off_t lseek(int fd, off_t offset, int whence);
  ```
- **支持范围**：支持 `SEEK_SET(0)`、`SEEK_CUR(1)`、`SEEK_END(2)`、`SEEK_DATA(3)` 与 `SEEK_HOLE(4)`；`whence > 4` 返 `-EINVAL`，不可定位描述符返 `-ESPIPE`。

## `read`

- **编号与原型**：RV64 / LA64 / AArch64 `63`（快路径）
  ```c
  ssize_t read(int fd, void *buf, size_t count);
  ```
- **支持范围**：按当前文件偏移读取最多 `count`（截断至页对齐 `INT32_MAX`）字节并推进偏移。

## `write`

- **编号与原型**：RV64 / LA64 / AArch64 `64`（快路径）
  ```c
  ssize_t write(int fd, const void *buf, size_t count);
  ```
- **支持范围**：按当前偏移（或 `O_APPEND` 末尾）写入最多 `count` 字节并推进偏移。

## `readv`

- **编号与原型**：RV64 / LA64 / AArch64 `65`
  ```c
  ssize_t readv(int fd, const struct iovec *iov, int iovcnt);
  ```
- **支持范围**：顺序散布读取至最多 `1024` 个缓冲区段并推进偏移。

## `writev`

- **编号与原型**：RV64 / LA64 / AArch64 `66`
  ```c
  ssize_t writev(int fd, const struct iovec *iov, int iovcnt);
  ```
- **支持范围**：顺序聚集写入最多 `1024` 个缓冲区段并推进偏移。

## `pread64`

- **编号与原型**：RV64 / LA64 / AArch64 `67`
  ```c
  ssize_t pread64(int fd, void *buf, size_t count, off_t offset);
  ```
- **支持范围**：从显式非负 `offset` 读取（`-EINVAL` 若 `< 0`），不改动共享文件偏移。

## `pwrite64`

- **编号与原型**：RV64 / LA64 / AArch64 `68`
  ```c
  ssize_t pwrite64(int fd, const void *buf, size_t count, off_t offset);
  ```
- **支持范围**：向显式非负 `offset` 写入而不改动共享文件偏移；带 `O_APPEND` 时依 Linux 规则忽略偏移追加至末尾。

## `preadv`

- **编号与原型**：RV64 / LA64 / AArch64 `69`（[kernel/syscall/file.c](../../kernel/syscall/file.c)）
  ```c
  ssize_t preadv(int fd, const struct iovec *iov, int iovcnt, off_t offset);
  ```
- **支持范围**：要求 `offset >= 0`（否则 `-EINVAL`）与 `iovcnt <= 1024`，不更新共享文件偏移。

## `pwritev`

- **编号与原型**：RV64 / LA64 / AArch64 `70`
  ```c
  ssize_t pwritev(int fd, const struct iovec *iov, int iovcnt, off_t offset);
  ```
- **支持范围**：要求 `offset >= 0`，按向量写入而不更新共享文件偏移。

## `sendfile`

- **编号与原型**：RV64 / LA64 / AArch64 `71`（[fs/files/transfer.c](../../fs/files/transfer.c)）
  ```c
  ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count);
  ```
- **支持范围**：`in_fd` 必须为常规文件（管道/套接字配非空 `offset` 返 `-ESPIPE`），`out_fd` 支持常规文件、套接字、管道与可写设备（禁用 `O_APPEND`）；可选读改 `*offset`。

## `vmsplice`

- **编号与原型**：RV64 / LA64 / AArch64 `75`（[fs/files/transfer.c](../../fs/files/transfer.c)）
  ```c
  ssize_t vmsplice(int fd, const struct iovec *iov, size_t nr_segs, unsigned int flags);
  ```
- **支持范围**：`fd` 必须为管道（否则 `-EBADF`），`nr_segs <= 1024`；支持 `SPLICE_F_MOVE(1)`、`NONBLOCK(2)`、`MORE(4)` 与 `GIFT(8)`（`GIFT` 合法接纳而不作零拷贝页赠予）。

## `splice`

- **编号与原型**：RV64 / LA64 / AArch64 `76`（[fs/files/transfer.c](../../fs/files/transfer.c)）
  ```c
  ssize_t splice(int fd_in, off_t *off_in, int fd_out, off_t *off_out,
                 size_t len, unsigned int flags);
  ```
- **支持范围**：至少一端必须为管道且两端非同管道；管道端偏移必为 `NULL`（`-ESPIPE`）。另一端支持常规文件、生成虚拟文件、块设备、套接字及 `null`/`zero`/`full`/`random`/`urandom` 字符设备；禁设 `O_APPEND` 输出。

## `tee`

- **编号与原型**：RV64 / LA64 / AArch64 `77`（[fs/files/transfer.c](../../fs/files/transfer.c)）
  ```c
  ssize_t tee(int fd_in, int fd_out, size_t len, unsigned int flags);
  ```
- **支持范围**：两个不同的匿名/命名管道间无消费复制至多 `len` 字节；允许 `SPLICE_F_*` 全部 4 位掩码。

## `readlinkat`

- **编号与原型**：RV64 / LA64 / AArch64 `78`（[include/kernel/files.h](../../include/kernel/files.h)）
  ```c
  ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz);
  ```
- **支持范围**：读取符号链接目标内容写入 `buf`（最多 `bufsiz` 字节，**不自动补 `\0`**）；非符号链接返 `-EINVAL`。

## `newfstatat`

- **编号与原型**：RV64 / LA64 / AArch64 `79`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int fstatat(int dirfd, const char *pathname, struct stat *statbuf, int flags);
  ```
- **支持范围**：写入 `128` 字节 `struct stat`；`flags` 支持 `AT_SYMLINK_NOFOLLOW(0x100)`、`AT_EMPTY_PATH(0x1000)` 与 `AT_NO_AUTOMOUNT(0x800)`。

## `fstat`

- **编号与原型**：RV64 / LA64 / AArch64 `80`
  ```c
  int fstat(int fd, struct stat *statbuf);
  ```
- **支持范围**：查询打开文件描述元数据填充 `128` 字节 `struct stat`。

## `sync`

- **编号与原型**：RV64 / LA64 / AArch64 `81`
  ```c
  void sync(void);
  ```
- **支持范围**：将所有已挂载文件系统的脏数据页和元数据刷写至存储设备。

## `fsync`

- **编号与原型**：RV64 / LA64 / AArch64 `82`
  ```c
  int fsync(int fd);
  ```
- **支持范围**：同步文件全部脏页及关联元数据并等待设备落盘完成。

## `fdatasync`

- **编号与原型**：RV64 / LA64 / AArch64 `83`
  ```c
  int fdatasync(int fd);
  ```
- **支持范围**：仅刷新文件数据及读取数据所需关键元数据。

## `sync_file_range`

- **编号与原型**：RV64 / LA64 / AArch64 `84`（[fs/files/io.c](../../fs/files/io.c)与 [fs/vfs.c](../../fs/vfs.c)）
  ```c
  int sync_file_range(int fd, off_t offset, off_t nbytes, unsigned int flags);
  ```
- **支持与限制**：支持 `SYNC_FILE_RANGE_WAIT_BEFORE(1)`、`WRITE(2)` 与 `WAIT_AFTER(4)`（其它位或负偏移 `-EINVAL`）；常规文件执行区间写回，块设备与消息队列返回 `0`，目录及生成虚拟文件返 `-ESPIPE`。

## `utimensat`

- **编号与原型**：RV64 / LA64 / AArch64 `88`
  ```c
  int utimensat(int dirfd, const char *pathname,
                const struct timespec times[2], int flags);
  ```
- **支持范围**：纳秒精度更新访问与修改时间（支持 `UTIME_NOW`、`UTIME_OMIT`、`times == NULL`、`pathname == NULL` 直接更新 `dirfd`，及 `AT_SYMLINK_NOFOLLOW`）。

## `umask`

- **编号与原型**：RV64 / LA64 / AArch64 `166`
  ```c
  mode_t umask(mode_t mask);
  ```
- **支持范围**：将当前上下文的文件创建权限掩码置为 `mask & 0777` 并返回此前掩码值。

## `readahead`

- **编号与原型**：RV64 / LA64 / AArch64 `213`（[fs/open_file.c](../../fs/open_file.c)）
  ```c
  ssize_t readahead(int fd, off_t offset, size_t count);
  ```
- **支持范围**：要求可读（否则 `-EBADF`）的常规文件（否则 `-EINVAL`），触发从 `offset` 起 `count` 字节页面预读（同 `POSIX_FADV_WILLNEED`）。

## `fadvise64`

- **编号与原型**：RV64 / LA64 / AArch64 `223`（[fs/open_file.c](../../fs/open_file.c)）
  ```c
  int posix_fadvise(int fd, off_t offset, off_t len, int advice);
  ```
- **支持范围**：`advice` 仅允许 `0..5`（`POSIX_FADV_NORMAL`、`RANDOM`、`SEQUENTIAL`、`WILLNEED`、`DONTNEED`、`NOREUSE`），其余值返 `-EINVAL`；对非普通文件/memfd/生成虚拟文件视作空操作返回 `0`。注意：内核陷入返回 `-errno`（`syscall(SYS_fadvise64, ...)` 返回 `-1` 并置 `errno`），而具名 C 库函数 `posix_fadvise()` 按 POSIX 约定在失败时直接返回正错误号而不修改 `errno`。

## `name_to_handle_at`

- **编号与原型**：RV64 / LA64 / AArch64 `264`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int name_to_handle_at(int dirfd, const char *pathname,
                        struct file_handle *handle, int *mount_id, int flags);
  ```
- **支持与限制**：支持 `AT_HANDLE_MNT_ID_UNIQUE(1)`、`AT_HANDLE_FID(0x200)`、`AT_SYMLINK_FOLLOW(0x400)` 与 `AT_EMPTY_PATH(0x1000)`；**`AT_HANDLE_CONNECTABLE(2)` 返回 `-EOPNOTSUPP`**（且禁与 `FID`/`EMPTY_PATH` 混用返 `-EINVAL`）。固定载荷尺寸，缓冲最大 `128` 字节。

## `open_by_handle_at`

- **编号与原型**：RV64 / LA64 / AArch64 `265`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int open_by_handle_at(int mount_fd, struct file_handle *handle, int flags);
  ```
- **支持范围**：需 **`CAP_DAC_READ_SEARCH`**（`-EPERM`）；`mount_fd == AT_FDCWD` 使用当前工作目录所属挂载，拒绝 `O_PATH` 形态 `mount_fd`（`-EBADF`）。

## `syncfs`

- **编号与原型**：RV64 / LA64 / AArch64 `267`
  ```c
  int syncfs(int fd);
  ```
- **同步范围**：刷新 `fd` 所属文件系统实例的脏数据和元数据。对可写的叠加文件系统（OverlayFS），同步整个可写上层；本次同步失败时直接返回错误。
- **无持久化后端的描述符**：`eventfd`、`timerfd`、`signalfd`、`pidfd` 和 `inotify` 无需写回，`syncfs` 返回成功；这些描述符的 `fsync` 和 `fdatasync` 仍返回 `EINVAL`。
- **历史写回错误**：每次独立打开文件时记录所属文件系统实例的错误序号。`syncfs` 检查并更新这个序号，`dup` 复制的描述符共享同一份记录。通过叠加层调用时只检查叠加层自身的历史，上层文件系统之前的错误由直接在上层打开的描述符观察。

## `renameat2`

- **编号与原型**：RV64 / LA64 / AArch64 `276`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int renameat2(int olddirfd, const char *oldpath,
                int newdirfd, const char *newpath, unsigned int flags);
  ```
- **支持与限制**：`flags` 支持 `0`、`RENAME_NOREPLACE(1)` 与 `RENAME_EXCHANGE(2)`（两者互斥）；**`RENAME_WHITEOUT(4)` 返回 `-ENOTSUP`**，其余未知位返 `-EINVAL`。

## `memfd_create`

- **编号与原型**：RV64 / LA64 / AArch64 `279`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/tmpfs.c](../../fs/tmpfs.c)）
  ```c
  int memfd_create(const char *name, unsigned int flags);
  ```
- **支持范围**：名称最多 `249` 字节；支持 `MFD_CLOEXEC(1)`、`ALLOW_SEALING(2)`、`HUGETLB(4)`（仅 `0` 或当前架构默认大页阶，否则 `-ENODEV`）、`NOEXEC_SEAL(8)` 与 `EXEC(16)`（后两者同设 `-EINVAL`）。

## `copy_file_range`

- **编号与原型**：RV64 / LA64 / AArch64 `285`（[fs/files/transfer.c](../../fs/files/transfer.c)）
  ```c
  ssize_t copy_file_range(int fd_in, off_t *off_in,
                          int fd_out, off_t *off_out, size_t len, unsigned int flags);
  ```
- **支持范围**：`flags` 须为 `0`；仅限同一文件系统/实例的常规文件间拷贝（跨实例返 `-EXDEV`，同文件重叠区间返 `-EINVAL`，禁 `O_APPEND` 输出）。

## `preadv2`

- **编号与原型**：RV64 / LA64 / AArch64 `286`（[fs/files/io.c](../../fs/files/io.c)）
  ```c
  ssize_t preadv2(int fd, const struct iovec *iov, int iovcnt, off_t offset, int flags);
  ```
- **支持与限制**：`offset >= -1`（`-1` 用共享偏移）；`flags` 支持 `RWF_HIPRI(1)`（空操作）、`DSYNC(2)`、`SYNC(4)`、`NOWAIT(8，仅限开启页缓存报告的普通缓冲读)`、`APPEND(0x10)`、`NOAPPEND(0x20)`（互斥 `-EINVAL`）与 `NOSIGNAL(0x100)`；**`RWF_ATOMIC(0x40)`、`DONTCACHE(0x80)` 及未知位返 `-EOPNOTSUPP`**。

## `pwritev2`

- **编号与原型**：RV64 / LA64 / AArch64 `287`（[fs/files/io.c](../../fs/files/io.c)）
  ```c
  ssize_t pwritev2(int fd, const struct iovec *iov, int iovcnt, off_t offset, int flags);
  ```
- **支持与限制**：`offset >= -1`；支持 `HIPRI`/`DSYNC`/`SYNC`/`APPEND`/`NOAPPEND`/`NOSIGNAL`；写路径**不支持 `RWF_NOWAIT(8)`、`ATOMIC` 与 `DONTCACHE`，返回 `-EOPNOTSUPP`**。

## `statx`

- **编号与原型**：RV64 / LA64 / AArch64 `291`（[fs/files/path.c](../../fs/files/path.c)与 [fs/vfs.c](../../fs/vfs.c)）
  ```c
  int statx(int dirfd, const char *pathname, int flags,
            unsigned int mask, struct statx *statxbuf);
  ```
- **支持范围**：`flags` 支持 `AT_SYMLINK_NOFOLLOW`、`EMPTY_PATH`、`NO_AUTOMOUNT` 与 `STATX_FORCE_SYNC`/`DONT_SYNC`（互斥）；禁止 `STATX__RESERVED(0x80000000)`；输出 `STATX_BASIC_STATS`、`STATX_BTIME`、`MNT_ID`、`MNT_ID_UNIQUE` 与直接 I/O 对齐字段 `STATX_DIOALIGN`。

## `close_range`

- **编号与原型**：RV64 / LA64 / AArch64 `436`（[kernel/sched/process.c](../../kernel/sched/process.c)）
  ```c
  int close_range(unsigned int first, unsigned int last, unsigned int flags);
  ```
- **支持范围**：支持 `flags = 0`、`CLOSE_RANGE_UNSHARE(2)` 与 `CLOSE_RANGE_CLOEXEC(4)`；`first > last` 或含未知位返 `-EINVAL`。

## `openat2`

- **编号与原型**：RV64 / LA64 / AArch64 `437`（[kernel/syscall/file.c](../../kernel/syscall/file.c)与 [fs/files/path.c](../../fs/files/path.c)）
  ```c
  /* 标准 C 库通常无直接封装，需通过 syscall(2) 调用 */
  struct open_how how = { .flags = O_RDONLY | O_CLOEXEC, .mode = 0, .resolve = RESOLVE_BENEATH };
  long fd = syscall(SYS_openat2, dirfd, pathname, &how, sizeof(how));
  ```
- **打开参数**。`size` 是 `how` 的字节数。小于 24 字节时返回 `EINVAL`，超过一页或扩展部分含非零字节时返回 `E2BIG`。内核严格检查 `openat` 的打开标志及其与 `O_PATH` 的组合。`OPENAT2_REGULAR` 要求目标是普通文件。`O_EMPTYPATH` 返回 `ENOTSUP`。
- **路径范围**。`RESOLVE_BENEATH` 要求路径留在 `dirfd` 指定的目录之下。`RESOLVE_IN_ROOT` 则把这个目录临时当作解析绝对路径时的根。二者不能同时指定。`RESOLVE_NO_XDEV` 禁止跨越挂载点，`RESOLVE_NO_MAGICLINKS` 禁止跟随进程文件系统中直接指向内核对象的特殊链接，`RESOLVE_NO_SYMLINKS` 禁止跟随任何符号链接。
- **仅查缓存**。例如，设置 `how.resolve = RESOLVE_BENEATH | RESOLVE_CACHED` 后，程序可以先尝试打开已经查过的相对路径。目录项缓存能确认文件存在时，内核继续检查本次打开所需的权限。缓存可以确认名称不存在时返回 `ENOENT`。缺少目录项、需要读取符号链接目标或无法在缓存中核实目录搜索权限时返回 `EAGAIN`。调用者若允许等待，可以去掉 `RESOLVE_CACHED` 后重试，保留原有的目录范围限制。当前缓存查找覆盖最长 256 字节的简单路径，复杂路径可能需要重试。创建、截断和创建匿名临时文件的请求与 `RESOLVE_CACHED` 一起使用时也返回 `EAGAIN`。

## `faccessat2`

- **编号与原型**：RV64 / LA64 / AArch64 `439`（[fs/files/path.c](../../fs/files/path.c)）
  ```c
  int faccessat2(int dirfd, const char *pathname, int mode, int flags);
  ```
- **支持范围**：`mode` 支持 `F_OK`/`R_OK`/`W_OK`/`X_OK`；`flags` 支持 `AT_EACCESS(0x200)`（按有效 UID/GID 校验）、`AT_SYMLINK_NOFOLLOW(0x100)` 与 `AT_EMPTY_PATH(0x1000)`。

## `cachestat`

- **编号与原型**：RV64 / LA64 / AArch64 `451`（[fs/files/io.c](../../fs/files/io.c)）
  ```c
  /* 标准 C 库通常无直接封装，需通过 syscall(2) 调用 */
  struct cachestat_range range = { .off = 0, .len = 4096 };
  struct cachestat cs;
  long ret = syscall(SYS_cachestat, fd, &range, &cs, 0U);
  ```
- **支持范围**：`flags` 须为 `0`；目标须具备可报告页缓存接口（否则 `-EOPNOTSUPP`）并持有写打开或允许 `mincore` 权限（否则 `-EPERM`），写入 `nr_cache`、`nr_dirty`、`nr_writeback`、`nr_evicted` 与 `nr_recently_evicted`。

## `fchmodat2`

- **编号与原型**：RV64 / LA64 / AArch64 `452`（[fs/files/metadata.c](../../fs/files/metadata.c)）
  ```c
  int fchmodat2(int dirfd, const char *pathname, mode_t mode, int flags);
  ```
- **支持范围**：`flags` 支持 `0`、`AT_SYMLINK_NOFOLLOW(0x100)` 与 `AT_EMPTY_PATH(0x1000)`；若命中符号链接按 Linux ABI 返回 **`-EOPNOTSUPP`**。
