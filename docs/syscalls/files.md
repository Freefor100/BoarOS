# 文件、路径与读写

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-files.md)。该子系统的一项专题测试可用 `make test-selected-abi-riscv` 运行。

## setxattr

`syscall(SYS_setxattr, path, name, value, size, flags)`

原始参数为 `const char *path, const char *name, const void *value, size_t size, int flags`。

在路径指向的文件上设置扩展属性。将 `value` 指向的 `size` 字节写到属性 `name`。三个设置入口共有的 `flags` 可以是 0、`XATTR_CREATE` 或 `XATTR_REPLACE`。0 允许新建与覆盖，`XATTR_CREATE` 在属性已存在时返回 `EEXIST`，`XATTR_REPLACE` 在属性缺失时返回 `ENODATA`。列表和读取接口允许以 `size=0` 查询所需空间。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux setxattr(2)](https://man7.org/linux/man-pages/man2/setxattr.2.html)

## lsetxattr

`syscall(SYS_lsetxattr, path, name, value, size, flags)`

原始参数为 `const char *path, const char *name, const void *value, size_t size, int flags`。

设置路径末级符号链接本身的扩展属性。name 指定属性名，value 和 size 指定属性内容。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux lsetxattr(2)](https://man7.org/linux/man-pages/man2/lsetxattr.2.html)

## fsetxattr

`syscall(SYS_fsetxattr, fd, name, value, size, flags)`

原始参数为 `int fd, const char *name, const void *value, size_t size, int flags`。

在已打开的 fd 所引用的对象上设置扩展属性，将 value 指向的 size 字节写入属性 name。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux fsetxattr(2)](https://man7.org/linux/man-pages/man2/fsetxattr.2.html)

## getxattr

`syscall(SYS_getxattr, path, name, value, size)`

原始参数为 `const char *path, const char *name, void *value, size_t size`。

将路径所指对象的扩展属性 name 读入 value。size 为缓冲区容量，返回属性字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux getxattr(2)](https://man7.org/linux/man-pages/man2/getxattr.2.html)

## lgetxattr

`syscall(SYS_lgetxattr, path, name, value, size)`

原始参数为 `const char *path, const char *name, void *value, size_t size`。

读取路径末级符号链接本身的属性 name。value 指向输出缓冲区，size 为容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux lgetxattr(2)](https://man7.org/linux/man-pages/man2/lgetxattr.2.html)

## fgetxattr

`syscall(SYS_fgetxattr, fd, name, value, size)`

原始参数为 `int fd, const char *name, void *value, size_t size`。

读取 fd 所引用对象的属性 name。value 指向输出缓冲区，size 为容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux fgetxattr(2)](https://man7.org/linux/man-pages/man2/fgetxattr.2.html)

## listxattr

`syscall(SYS_listxattr, path, list, size)`

原始参数为 `const char *path, char *list, size_t size`。

把路径所指对象的属性名写为连续的以 NUL 结尾的字符串，list 是输出缓冲区，size 是容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux listxattr(2)](https://man7.org/linux/man-pages/man2/listxattr.2.html)

## llistxattr

`syscall(SYS_llistxattr, path, list, size)`

原始参数为 `const char *path, char *list, size_t size`。

枚举路径末级符号链接本身的属性名。list 接收连续的以 NUL 结尾的字符串，size 为容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux llistxattr(2)](https://man7.org/linux/man-pages/man2/llistxattr.2.html)

## flistxattr

`syscall(SYS_flistxattr, fd, list, size)`

原始参数为 `int fd, char *list, size_t size`。

枚举 fd 所引用对象的属性名。list 接收连续的以 NUL 结尾的字符串，size 为容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux flistxattr(2)](https://man7.org/linux/man-pages/man2/flistxattr.2.html)

## removexattr

`syscall(SYS_removexattr, path, name)`

原始参数为 `const char *path, const char *name`。

删除路径所指对象的扩展属性 name。属性不存在时返回 ENODATA。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux removexattr(2)](https://man7.org/linux/man-pages/man2/removexattr.2.html)

## lremovexattr

`syscall(SYS_lremovexattr, path, name)`

原始参数为 `const char *path, const char *name`。

删除末级符号链接本身的扩展属性 name。属性不存在时返回 ENODATA。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux lremovexattr(2)](https://man7.org/linux/man-pages/man2/lremovexattr.2.html)

## fremovexattr

`syscall(SYS_fremovexattr, fd, name)`

原始参数为 `int fd, const char *name`。

删除 fd 所引用对象的扩展属性 name。属性不存在时返回 ENODATA。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L332) · [Linux fremovexattr(2)](https://man7.org/linux/man-pages/man2/fremovexattr.2.html)

## getcwd

`syscall(SYS_getcwd, buf, size)`

原始参数为 `char *buf, unsigned long size`。

把调用进程的当前工作目录写入 buf。size 包含末尾 NUL 的空间，原始调用返回写入的字节数。空间不足返回 ERANGE。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L443) · [Linux getcwd(2)](https://man7.org/linux/man-pages/man2/getcwd.2.html)

## dup

`syscall(SYS_dup, oldfd)`

原始参数为 `unsigned int fildes`。

为 oldfd 的打开文件分配最小可用的新描述符。两个描述符共享文件偏移和文件状态，返回新描述符。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L368) · [Linux dup(2)](https://man7.org/linux/man-pages/man2/dup.2.html)

## dup3

`syscall(SYS_dup3, oldfd, newfd, O_CLOEXEC)`

原始参数为 `unsigned int oldfd, unsigned int newfd, int flags`。

将 oldfd 的打开文件复制到指定的 newfd。O_CLOEXEC 设置新描述符的执行关闭标志，也可传 0。两个编号相同时返回 EINVAL。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L373) · [Linux dup3(2)](https://man7.org/linux/man-pages/man2/dup3.2.html)

## fcntl

`syscall(SYS_fcntl, fd, F_GETFL, 0)`

原始参数为 `unsigned int fd, unsigned int cmd, unsigned long arg`。

按 cmd 操作描述符或打开文件对象。本例查询 fd 的访问模式和状态标志，第三个参数为占位。锁命令接收 struct flock 指针，复制命令接收新描述符的下界。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L378) · [Linux fcntl(2)](https://man7.org/linux/man-pages/man2/fcntl.2.html)

## ioctl

`syscall(SYS_ioctl, fd, FIONREAD, &bytes)`

原始参数为 `unsigned int fd, unsigned int cmd, unsigned long arg`。

向 fd 所引用对象提交控制命令。本例用 FIONREAD 将当前可读字节数写入 int 输出参数 bytes。命令选择参数的布局和输入输出方向，具体命令由对象实现。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L383) · [Linux ioctl(2)](https://man7.org/linux/man-pages/man2/ioctl.2.html)

## flock

`syscall(SYS_flock, fd, LOCK_EX | LOCK_NB)`

原始参数为 `unsigned int fd, unsigned int cmd`。

尝试给打开文件取得排他协作锁。LOCK_NB 使竞争时立即返回 EWOULDBLOCK。LOCK_SH 申请共享锁，LOCK_UN 释放锁。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L227) · [Linux flock(2)](https://man7.org/linux/man-pages/man2/flock.2.html)

## mknodat

`syscall(SYS_mknodat, dirfd, pathname, mode, dev)`

原始参数为 `int dfd, const char *filename, umode_t mode, unsigned dev`。

在 dirfd 指定目录下建立 pathname。mode 同时给出文件类型和权限位，创建设备节点时 dev 编码主次设备号并检查创建设备节点的权限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L459) · [Linux mknodat(2)](https://man7.org/linux/man-pages/man2/mknodat.2.html)

## mkdirat

`syscall(SYS_mkdirat, dirfd, pathname, mode)`

原始参数为 `int dfd, const char *pathname, umode_t mode`。

创建目录。pathname 为绝对路径或以 dirfd 为基准的相对路径，mode 给出请求权限，创建掩码参与最终权限计算。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L462) · [Linux mkdirat(2)](https://man7.org/linux/man-pages/man2/mkdirat.2.html)

## unlinkat

`syscall(SYS_unlinkat, dirfd, pathname, AT_REMOVEDIR)`

原始参数为 `int dfd, const char *pathname, int flag`。

从目录中移除 pathname 指定的名称。AT_REMOVEDIR 选择删除空目录，传 0 选择删除非目录项。其它硬链接及已打开引用各自保有对象。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L467) · [Linux unlinkat(2)](https://man7.org/linux/man-pages/man2/unlinkat.2.html)

## symlinkat

`syscall(SYS_symlinkat, target, newdirfd, linkpath)`

原始参数为 `const char *oldname, int newdfd, const char *newname`。

在 newdirfd 指定目录下建立 linkpath，把 target 字符串写成链接内容。目标可以稍后创建。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L472) · [Linux symlinkat(2)](https://man7.org/linux/man-pages/man2/symlinkat.2.html)

## linkat

`syscall(SYS_linkat, olddirfd, oldpath, newdirfd, newpath, 0)`

原始参数为 `int olddfd, const char *oldname, int newdfd, const char *newname, int flags`。

给 oldpath 指向的对象建立 newpath 硬链接，两个相对路径各自使用对应目录描述符。AT_SYMLINK_FOLLOW 跟随源路径末级符号链接，传 0 使用链接本身。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L451) · [Linux linkat(2)](https://man7.org/linux/man-pages/man2/linkat.2.html)

## renameat

`syscall(38L, olddirfd, oldpath, newdirfd, newpath)`

固定参考 Linux 原生表使用 `renameat2`。BoarOS 的旧编号可直接传给 `syscall()`。

原始参数为 `int olddfd, const char *oldname, int newdfd, const char *newname`。

在同一文件系统内移动名称。四个路径参数与 renameat2 相同，旧编号等效于 renameat2 的 flags 为 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L454) · [Linux renameat(2)](https://man7.org/linux/man-pages/man2/renameat.2.html)

## statfs

`syscall(SYS_statfs, path, &buf)`

原始参数为 `const char *path, struct statfs *buf`。

查询 path 所在的文件系统，向 struct statfs 输出文件系统类型、块大小和用量等信息。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L438) · [Linux statfs(2)](https://man7.org/linux/man-pages/man2/statfs.2.html)

## fstatfs

`syscall(SYS_fstatfs, fd, &buf)`

原始参数为 `unsigned int fd, struct statfs *buf`。

查询 fd 所属文件系统，向 struct statfs 输出类型、块大小、用量和挂载属性。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L438) · [Linux fstatfs(2)](https://man7.org/linux/man-pages/man2/fstatfs.2.html)

## truncate

`syscall(SYS_truncate, path, length)`

原始参数为 `const char *path, long length`。

将 path 指向的普通文件调整为 length 字节。缩短后读不到原尾部，扩展部分读取为零。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L477) · [Linux truncate(2)](https://man7.org/linux/man-pages/man2/truncate.2.html)

## ftruncate

`syscall(SYS_ftruncate, fd, length)`

原始参数为 `unsigned int fd, off_t length`。

把可写 fd 对应文件的长度调整为 length 字节。文件位置继续由打开文件对象保存。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L483) · [Linux ftruncate(2)](https://man7.org/linux/man-pages/man2/ftruncate.2.html)

## fallocate

`syscall(SYS_fallocate, fd, FALLOC_FL_KEEP_SIZE, offset, len)`

原始参数为 `int fd, int mode, loff_t offset, loff_t len`。

为 fd 从 offset 起的 len 字节预留空间，FALLOC_FL_KEEP_SIZE 保持逻辑文件长度。打洞、清零等模式根据文件系统实现处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L480) · [Linux fallocate(2)](https://man7.org/linux/man-pages/man2/fallocate.2.html)

## faccessat

`syscall(SYS_faccessat, dirfd, path, R_OK)`

原始参数为 `int dfd, const char *filename, int mode`。

检查调用者能否读取 path 指向的对象。R_OK 请求读权限，W_OK 和 X_OK 分别请求写和执行权限，F_OK 查询名称是否存在。使用真实身份。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L585) · [Linux faccessat(2)](https://man7.org/linux/man-pages/man2/faccessat.2.html)

## chdir

`syscall(SYS_chdir, path)`

原始参数为 `const char *filename`。

把进程的当前工作目录切换为 path。路径必须解析到可搜索目录。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L446) · [Linux chdir(2)](https://man7.org/linux/man-pages/man2/chdir.2.html)

## fchdir

`syscall(SYS_fchdir, fd)`

原始参数为 `unsigned int fd`。

通过已打开的目录描述符设置当前工作目录，检查目标类型和搜索权限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L446) · [Linux fchdir(2)](https://man7.org/linux/man-pages/man2/fchdir.2.html)

## chroot

`syscall(SYS_chroot, path)`

原始参数为 `const char *filename`。

把调用进程的路径解析根切换为 path 指定的目录，检查 CAP_SYS_CHROOT 能力。当前工作目录由独立接口设置。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L446) · [Linux chroot(2)](https://man7.org/linux/man-pages/man2/chroot.2.html)

## fchmod

`syscall(SYS_fchmod, fd, mode)`

原始参数为 `unsigned int fd, umode_t mode`。

改变 fd 指向对象的权限位，按所有者身份和相应能力检查。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L426) · [Linux fchmod(2)](https://man7.org/linux/man-pages/man2/fchmod.2.html)

## fchmodat

`syscall(SYS_fchmodat, dirfd, path, mode)`

原始参数为 `int dfd, const char *filename, umode_t mode`。

改变 dirfd 下 path 指向对象的权限位。原始调用传三个参数，带路径标志的调用使用 fchmodat2。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L426) · [Linux fchmodat(2)](https://man7.org/linux/man-pages/man2/fchmodat.2.html)

## fchownat

`syscall(SYS_fchownat, dirfd, path, owner, group, flags)`

原始参数为 `int dfd, const char *filename, uid_t user, gid_t group, int flag`。

修改对象的所有者和组，owner 或 group 为对应无符号类型的 −1 时保留该字段。flags 影响末级符号链接解析。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L421) · [Linux fchownat(2)](https://man7.org/linux/man-pages/man2/fchownat.2.html)

## fchown

`syscall(SYS_fchown, fd, owner, group)`

原始参数为 `unsigned int fd, uid_t user, gid_t group`。

修改 fd 指向对象的所有者和组。owner 或 group 为对应无符号类型的 −1 时保留该字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L421) · [Linux fchown(2)](https://man7.org/linux/man-pages/man2/fchown.2.html)

## openat

`syscall(SYS_openat, dirfd, path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644)`

原始参数为 `int dfd, const char *filename, int flags, umode_t mode`。

解析路径并取得打开文件描述符。O_CREAT 允许创建，O_WRONLY 请求只写，O_CLOEXEC 使新描述符在成功执行新程序时关闭。0644 是八进制请求权限，创建时受 umask 约束。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L503) · [Linux openat(2)](https://man7.org/linux/man-pages/man2/openat.2.html)

## close

`syscall(SYS_close, fd)`

原始参数为 `unsigned int fd`。

从描述符表移除 fd。其它描述符或内核操作仍持有引用时，对象继续存活。无效 fd 返回 EBADF。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L518) · [Linux close(2)](https://man7.org/linux/man-pages/man2/close.2.html)

## pipe2

`syscall(SYS_pipe2, pipefd, O_NONBLOCK | O_CLOEXEC)`

原始参数为 `int *fildes, int flags`。

创建管道，将读端和写端按顺序写入 int pipefd[2]。O_NONBLOCK 设置非阻塞状态，O_CLOEXEC 设置执行关闭标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L388) · [Linux pipe2(2)](https://man7.org/linux/man-pages/man2/pipe2.2.html)

## getdents64

`syscall(SYS_getdents64, fd, buf, count)`

原始参数为 `unsigned int fd, struct linux_dirent64 *dirent, unsigned int count`。

从目录 fd 当前枚举位置读取变长 linux_dirent64 记录。count 为缓冲区字节数，返回实际占用字节数，枚举结束返回 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L567) · [Linux getdents64(2)](https://man7.org/linux/man-pages/man2/getdents64.2.html)

## lseek

`syscall(SYS_lseek, fd, offset, SEEK_SET)`

原始参数为 `unsigned int fd, off_t offset, unsigned int whence`。

调整 fd 的共享文件位置。offset 为有符号字节偏移，SEEK_SET 相对文件起点，SEEK_CUR 相对当前位置，SEEK_END 相对文件长度。成功返回绝对偏移。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L950) · [Linux lseek(2)](https://man7.org/linux/man-pages/man2/lseek.2.html)

## read

`syscall(SYS_read, fd, buf, count)`

原始参数为 `unsigned int fd, char *buf, size_t count`。

向 buf 写入从 fd 读取的最多 count 字节，成功返回实际字节数。普通文件到达末尾时返回 0，部分进展以短读取返回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L946) · [Linux read(2)](https://man7.org/linux/man-pages/man2/read.2.html)

## write

`syscall(SYS_write, fd, buf, count)`

原始参数为 `unsigned int fd, const char *buf, size_t count`。

从 buf 向 fd 写入最多 count 字节，返回已接受的字节数。普通文件更新相应偏移。已经完成的前缀可以先于故障以短写返回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L948) · [Linux write(2)](https://man7.org/linux/man-pages/man2/write.2.html)

## readv

`syscall(SYS_readv, fd, iov, iovcnt)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen`。

按顺序向 iov 数组描述的各缓冲区读取。iovcnt 是元素个数，返回整个数组实际读入的字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L528) · [Linux readv(2)](https://man7.org/linux/man-pages/man2/readv.2.html)

## writev

`syscall(SYS_writev, fd, iov, iovcnt)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen`。

按顺序写入 iov 数组描述的各缓冲区。iovcnt 是元素个数，返回实际写入的总字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L562) · [Linux writev(2)](https://man7.org/linux/man-pages/man2/writev.2.html)

## pread64

`syscall(SYS_pread64, fd, buf, count, pos)`

原始参数为 `unsigned int fd, char *buf, size_t count, loff_t pos`。

从 fd 的 pos 字节处读取最多 count 字节到 buf。保留打开文件的共享位置。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L533) · [Linux pread64(2)](https://man7.org/linux/man-pages/man2/pread64.2.html)

## pwrite64

`syscall(SYS_pwrite64, fd, buf, count, pos)`

原始参数为 `unsigned int fd, const char *buf, size_t count, loff_t pos`。

向 fd 的 pos 字节处写入 buf 中的最多 count 字节，保留共享位置。带追加状态的打开文件按实现的追加规则处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L538) · [Linux pwrite64(2)](https://man7.org/linux/man-pages/man2/pwrite64.2.html)

## preadv

`syscall(SYS_preadv, fd, iov, iovcnt, pos, 0UL)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen, unsigned long pos_l, unsigned long pos_h`。

从显式偏移 pos 开始向 iov 数组读取。原始 64 位入口保留第五个参数槽，示例传 0。共享位置继续由其它操作使用。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L543) · [Linux preadv(2)](https://man7.org/linux/man-pages/man2/preadv.2.html)

## pwritev

`syscall(SYS_pwritev, fd, iov, iovcnt, pos, 0UL)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen, unsigned long pos_l, unsigned long pos_h`。

从显式偏移 pos 开始向 fd 写入 iov 数组中的内容。原始 64 位入口保留第五个槽，示例传 0。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L543) · [Linux pwritev(2)](https://man7.org/linux/man-pages/man2/pwritev.2.html)

## sendfile

`syscall(SYS_sendfile, out_fd, in_fd, &offset, count)`

原始参数为 `int out_fd, int in_fd, loff_t *offset, size_t count`。

在内核里从 in_fd 向 out_fd 传输最多 count 字节。offset 指向输入端偏移并在成功传输后推进，传空指针则使用输入端共享位置。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L554) · [Linux sendfile(2)](https://man7.org/linux/man-pages/man2/sendfile.2.html)

## vmsplice

`syscall(SYS_vmsplice, fd, iov, nr_segs, SPLICE_F_NONBLOCK)`

原始参数为 `int fd, const struct iovec *iov, unsigned long nr_segs, unsigned int flags`。

在用户向量与管道 fd 之间传输，方向由 fd 的读端或写端决定。nr_segs 是向量个数，SPLICE_F_NONBLOCK 请求非阻塞操作。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L548) · [Linux vmsplice(2)](https://man7.org/linux/man-pages/man2/vmsplice.2.html)

## splice

`syscall(SYS_splice, fd_in, off_in, fd_out, off_out, len, flags)`

原始参数为 `int fd_in, loff_t *off_in, int fd_out, loff_t *off_out, size_t len, unsigned int flags`。

在描述符间移动最多 len 字节，至少一端为管道。普通文件的显式偏移指针接收更新值，管道端偏移须为空。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L548) · [Linux splice(2)](https://man7.org/linux/man-pages/man2/splice.2.html)

## tee

`syscall(SYS_tee, fd_in, fd_out, len, SPLICE_F_NONBLOCK)`

原始参数为 `int fdin, int fdout, size_t len, unsigned int flags`。

把输入管道的最多 len 字节复制到输出管道，输入内容继续留在原管道。返回实际复制的字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L548) · [Linux tee(2)](https://man7.org/linux/man-pages/man2/tee.2.html)

## readlinkat

`syscall(SYS_readlinkat, dirfd, path, buf, bufsiz)`

原始参数为 `int dfd, const char *path, char *buf, int bufsiz`。

把末级符号链接的内容写入 buf，最多 bufsiz 字节，返回实际长度。输出直接按返回长度处理。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L591) · [Linux readlinkat(2)](https://man7.org/linux/man-pages/man2/readlinkat.2.html)

## newfstatat

`syscall(SYS_newfstatat, dirfd, path, &buf, AT_SYMLINK_NOFOLLOW)`

原始参数为 `int dfd, const char *filename, struct stat *statbuf, int flag`。

查询目录相对路径的文件属性。AT_SYMLINK_NOFOLLOW 查询末级符号链接本身，buf 指向 struct stat。C 库公开名称为 fstatat。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L580) · [Linux newfstatat(2)](https://man7.org/linux/man-pages/man2/newfstatat.2.html)

## fstat

`syscall(SYS_fstat, fd, &buf)`

原始参数为 `unsigned int fd, struct stat *statbuf`。

查询 fd 引用对象的文件属性，并填写 struct stat。无效 fd 返回 EBADF。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L625) · [Linux fstat(2)](https://man7.org/linux/man-pages/man2/fstat.2.html)

## sync

`syscall(SYS_sync)`

该入口只接收调用编号。

请求同步各挂载文件系统的待写入数据和元数据。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L488) · [Linux sync(2)](https://man7.org/linux/man-pages/man2/sync.2.html)

## fsync

`syscall(SYS_fsync, fd)`

原始参数为 `unsigned int fd`。

同步文件内容以及该文件所需的元数据，等待文件系统持久化完成。成功返回 0，失败返回对应错误。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L492) · [Linux fsync(2)](https://man7.org/linux/man-pages/man2/fsync.2.html)

## fdatasync

`syscall(SYS_fdatasync, fd)`

原始参数为 `unsigned int fd`。

同步文件数据和读取它所必需的元数据，例如文件长度。成功返回 0，失败返回对应错误。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L492) · [Linux fdatasync(2)](https://man7.org/linux/man-pages/man2/fdatasync.2.html)

## sync_file_range

`syscall(SYS_sync_file_range, fd, offset, length, SYNC_FILE_RANGE_WRITE)`

原始参数为 `int fd, loff_t offset, loff_t nbytes, unsigned int flags`。

对 fd 指定的字节范围发起写回。长度 0 表示到文件末尾。WAIT_BEFORE 和 WAIT_AFTER 分别选择等待此前写回和本次提交的写回。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L889) · [Linux sync_file_range(2)](https://man7.org/linux/man-pages/man2/sync_file_range.2.html)

## utimensat

`syscall(SYS_utimensat, dirfd, path, times, flags)`

原始参数为 `int dfd, const char *filename, struct __kernel_timespec *utimes, int flags`。

设置访问时间和修改时间。times 是两个按此顺序的 timespec 元素，秒和纳秒分别写入 tv_sec、tv_nsec。UTIME_NOW 和 UTIME_OMIT 分别选择当前时间与保留字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L411) · [Linux utimensat(2)](https://man7.org/linux/man-pages/man2/utimensat.2.html)

## umask

`syscall(SYS_umask, 0022)`

原始参数为 `int mask`。

以八进制 0022 设置文件创建权限掩码，清除组和其它用户的写权限请求，返回原掩码。调用进程共享文件系统上下文时也共享这个掩码。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L417) · [Linux umask(2)](https://man7.org/linux/man-pages/man2/umask.2.html)

## readahead

`syscall(SYS_readahead, fd, offset, count)`

原始参数为 `int fd, loff_t offset, size_t count`。

提示内核准备从 offset 起最多 count 字节的文件内容，由页缓存预读执行者处理，共享文件位置保持原值。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L551) · [Linux readahead(2)](https://man7.org/linux/man-pages/man2/readahead.2.html)

## fadvise64

`syscall(SYS_fadvise64, fd, offset, len, POSIX_FADV_WILLNEED)`

原始参数为 `int fd, int64_t offset, int64_t len, int advice`。

建议内核预读 fd 中从 offset 开始的 len 字节。len 为 0 时延伸至文件末尾。`POSIX_FADV_NORMAL` 恢复默认策略，`POSIX_FADV_RANDOM` 抑制推测预读，`POSIX_FADV_SEQUENTIAL` 提高预读窗口上限，`POSIX_FADV_NOREUSE` 跳过缓存访问热度提升。`POSIX_FADV_DONTNEED` 提交范围写回后回收可回收的干净页。策略保存于打开文件对象，显式预读和回收作用于索引节点的缓存。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L551) · [Linux fadvise64(2)](https://man7.org/linux/man-pages/man2/fadvise64.2.html)

## name_to_handle_at

`syscall(SYS_name_to_handle_at, dirfd, path, handle, &mount_id, flags)`

原始参数为 `int dfd, const char *name, struct file_handle *handle, void *mnt_id, int flag`。

取得路径对象的文件句柄及其挂载标识。handle 的 handle_bytes 入参给出容量，空间不足时内核回写所需大小。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L498) · [Linux name_to_handle_at(2)](https://man7.org/linux/man-pages/man2/name_to_handle_at.2.html)

## open_by_handle_at

`syscall(SYS_open_by_handle_at, mount_fd, handle, O_RDONLY)`

原始参数为 `int mountdirfd, struct file_handle *handle, int flags`。

以 mount_fd 选定的挂载实例解析文件句柄，成功返回打开的描述符。按权限及文件句柄有效性检查，失效句柄返回 ESTALE。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L498) · [Linux open_by_handle_at(2)](https://man7.org/linux/man-pages/man2/open_by_handle_at.2.html)

## syncfs

`syscall(SYS_syncfs, fd)`

原始参数为 `int fd`。

同步 fd 所属的文件系统，成功返回 0。其它挂载通过各自的实例进行同步。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L488) · [Linux syncfs(2)](https://man7.org/linux/man-pages/man2/syncfs.2.html)

## renameat2

`syscall(SYS_renameat2, olddirfd, oldpath, newdirfd, newpath, RENAME_NOREPLACE)`

原始参数为 `int olddfd, const char *oldname, int newdfd, const char *newname, unsigned int flags`。

在同一文件系统内移动名称。RENAME_NOREPLACE 要求目标不存在，目标存在时返回 EEXIST。RENAME_EXCHANGE 交换两个现有名称。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L454) · [Linux renameat2(2)](https://man7.org/linux/man-pages/man2/renameat2.2.html)

## memfd_create

`syscall(SYS_memfd_create, name, MFD_CLOEXEC | MFD_ALLOW_SEALING)`

原始参数为 `const char *uname_ptr, unsigned int flags`。

创建匿名内存文件并返回描述符。name 用作可见名称，MFD_ALLOW_SEALING 允许随后设置文件封印。MFD_HUGETLB 选择大页后备。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L510) · [Linux memfd_create(2)](https://man7.org/linux/man-pages/man2/memfd_create.2.html)

## copy_file_range

`syscall(SYS_copy_file_range, fd_in, off_in, fd_out, off_out, len, 0U)`

原始参数为 `int fd_in, loff_t *off_in, int fd_out, loff_t *off_out, size_t len, unsigned int flags`。

在支持的两个普通文件间复制最多 len 字节。各偏移指针可为空以使用共享位置，flags 为 0，返回实际复制的字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L231) · [Linux copy_file_range(2)](https://man7.org/linux/man-pages/man2/copy_file_range.2.html)

## preadv2

`syscall(SYS_preadv2, fd, iov, iovcnt, pos, 0UL, RWF_NOWAIT)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen, unsigned long pos_l, unsigned long pos_h, rwf_t flags`。

通过第六个参数指定本次读取的标志。pos 为 −1 时使用并推进共享位置。`RWF_NOWAIT` 用于可报告页缓存状态的缓冲文件读取。遇到需等待的文件偏移锁、缓存页或用户页时，返回已读前缀，无进展时返回 `EAGAIN`。直接输入输出等不适用的对象返回 `EOPNOTSUPP`。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L543) · [Linux preadv2(2)](https://man7.org/linux/man-pages/man2/preadv2.2.html)

## pwritev2

`syscall(SYS_pwritev2, fd, iov, iovcnt, pos, 0UL, RWF_DSYNC)`

原始参数为 `unsigned long fd, const struct iovec *vec, unsigned long vlen, unsigned long pos_l, unsigned long pos_h, rwf_t flags`。

通过第六个参数指定本次写入的标志。pos 为 −1 时使用并推进共享位置。`RWF_DSYNC` 要求同步本次实际接纳的数据范围。`RWF_SYNC` 同步完整的本次写入，`RWF_APPEND` 请求追加，`RWF_NOAPPEND` 清除当前请求的普通追加状态。两者同时设置返回 `EINVAL`。`RWF_NOSIGNAL` 抑制本次断管信号。当前写入入口对 `RWF_NOWAIT`、`RWF_ATOMIC` 和 `RWF_DONTCACHE` 返回 `EOPNOTSUPP`。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L543) · [Linux pwritev2(2)](https://man7.org/linux/man-pages/man2/pwritev2.2.html)

## statx

`syscall(SYS_statx, AT_FDCWD, path, 0, STATX_BASIC_STATS, &stx)`

原始参数为 `int dfd, const char *path, unsigned flags, unsigned mask, struct statx *buffer`。

查询路径属性。AT_FDCWD 让相对路径从当前工作目录解析，第三个参数 0 选择默认查找和同步方式，STATX_BASIC_STATS 请求基础属性。`struct statx` 的 `stx_mask` 标明实际填写的字段。`STATX_DIOALIGN` 请求直接输入输出的内存和文件偏移对齐单位，以字节回填到 `stx_dio_mem_align` 和 `stx_dio_offset_align`，适用对象由文件系统与块设备提供。`AT_EMPTY_PATH` 允许从 `dirfd` 直接取对象，`AT_SYMLINK_NOFOLLOW` 查询末级链接本身。无效输出地址返回 `EFAULT`。 [文件系统与对齐语义](../modules/vfs-ext4.md#44-高级文件语义直接-io稀疏文件acl-与文件句柄) [BoarOS 分派](../../kernel/syscall/dispatch.c#L577) · [Linux statx(2)](https://man7.org/linux/man-pages/man2/statx.2.html)

## close_range

`syscall(SYS_close_range, first, last, CLOSE_RANGE_CLOEXEC)`

原始参数为 `unsigned int fd, unsigned int max_fd, unsigned int flags`。

以两个包含边界的无符号描述符编号指定区间。传 0 关闭区间中的描述符，CLOSE_RANGE_CLOEXEC 改为设置执行关闭标志，CLOSE_RANGE_UNSHARE 请求先解除文件表共享。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L229) · [Linux close_range(2)](https://man7.org/linux/man-pages/man2/close_range.2.html)

## openat2

`syscall(SYS_openat2, dirfd, path, &how, sizeof(how))`

原始参数为 `int dfd, const char *filename, struct open_how *how, size_t size`。

用 struct open_how 打开路径。flags 指定打开标志，mode 指定创建权限，resolve 限制路径解析。size 提供结构体的字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L503) · [Linux openat2(2)](https://man7.org/linux/man-pages/man2/openat2.2.html)

## faccessat2

`syscall(SYS_faccessat2, dirfd, path, R_OK, AT_EACCESS)`

原始参数为 `int dfd, const char *filename, int mode, int flags`。

在 dirfd 下按路径检查读权限。AT_EACCESS 指定使用有效身份，flags 为 0 时使用真实身份。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L585) · [Linux faccessat2(2)](https://man7.org/linux/man-pages/man2/faccessat2.2.html)

## cachestat

`syscall(SYS_cachestat, fd, &range, &stats, 0U)`

原始参数为 `unsigned int fd, struct cachestat_range *cstat_range, struct cachestat *cstat, unsigned int flags`。

统计文件字节区间内的缓存页。range 提供 off 和 len，stats 接收缓存页、脏页、写回页及已回收页的计数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L898) · [Linux cachestat(2)](https://man7.org/linux/man-pages/man2/cachestat.2.html)

## fchmodat2

`syscall(SYS_fchmodat2, dirfd, path, mode, AT_SYMLINK_NOFOLLOW)`

原始参数为 `int dfd, const char *filename, umode_t mode, unsigned int flags`。

设定路径对象的权限位。第四个参数 AT_SYMLINK_NOFOLLOW 选择末级符号链接本身，各对象的支持情况由文件系统决定。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L426) · [Linux fchmodat(2)](https://man7.org/linux/man-pages/man2/fchmodat.2.html)
