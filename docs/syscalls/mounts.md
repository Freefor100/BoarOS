# 挂载与命名空间

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/vfs-ext4.md)。该子系统的一项专题测试可用 `make test-remount-host` 运行。

## umount2

`syscall(SYS_umount2, target, MNT_DETACH)`

原始参数为 `char *name, int flags`。

卸载 target 所在的挂载。MNT_DETACH 立即从挂载树摘除连接，仍由已有引用保有对象。flags 为 0 时执行普通卸载，MNT_EXPIRE 选择过期协议。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux umount2(2)](https://man7.org/linux/man-pages/man2/umount2.2.html)

## mount

`syscall(SYS_mount, source, target, filesystemtype, mountflags, data)`

原始参数为 `char *dev_name, char *dir_name, char *type, unsigned long flags, void *data`。

将 source 作为 filesystemtype 文件系统连接到 target。mountflags 选择只读、绑定、移动、重新挂载等行为，data 由文件系统解释。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux mount(2)](https://man7.org/linux/man-pages/man2/mount.2.html)

## pivot_root

`syscall(SYS_pivot_root, new_root, put_old)`

原始参数为 `const char *new_root, const char *put_old`。

把 new_root 指定的挂载作为新根，并把旧根移到新根下的 put_old。调用者需具备管理挂载的能力。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux pivot_root(2)](https://man7.org/linux/man-pages/man2/pivot_root.2.html)

## unshare

`syscall(SYS_unshare, CLONE_NEWUTS)`

原始参数为 `unsigned long unshare_flags`。

让调用线程获得某类独立资源或命名空间。本例复制主机名空间，成功后通过新对象解析主机名。flags 可选择其它已接入的命名空间类型和解除共享的资源。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L393) · [Linux unshare(2)](https://man7.org/linux/man-pages/man2/unshare.2.html)

## setns

`syscall(SYS_setns, fd, CLONE_NEWUTS)`

原始参数为 `int fd, int nstype`。

按 fd 选择命名空间并切换调用线程归属。对命名空间描述符，第二参数可用类型限制目标，也可传 0。对进程描述符，第二参数指定要加入的命名空间类型。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L396) · [Linux setns(2)](https://man7.org/linux/man-pages/man2/setns.2.html)

## open_tree

`syscall(SYS_open_tree, dirfd, path, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC)`

原始参数为 `int dfd, const char *path, unsigned flags`。

按目录相对路径取得挂载树描述符。OPEN_TREE_CLONE 创建未连接的树，OPEN_TREE_CLOEXEC 设置执行关闭。递归和空路径由相应标志选择。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux open_tree(2)](https://man7.org/linux/man-pages/man2/open_tree.2.html)

## move_mount

`syscall(SYS_move_mount, from_fd, "", to_dfd, to_path, MOVE_MOUNT_F_EMPTY_PATH)`

原始参数为 `int from_dfd, const char *from_path, int to_dfd, const char *to_path, unsigned int ms_flags`。

把挂载树移到 to_dfd 下的 to_path。示例使用空源路径并由 from_fd 直接指定树，MOVE_MOUNT_F_EMPTY_PATH 允许这种写法。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux move_mount(2)](https://man7.org/linux/man-pages/man2/move_mount.2.html)

## fsopen

`syscall(SYS_fsopen, "tmpfs", FSOPEN_CLOEXEC)`

原始参数为 `const char *fs_name, unsigned int flags`。

为指定名称的文件系统准备配置上下文，返回上下文描述符。FSOPEN_CLOEXEC 设置执行关闭标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux fsopen(2)](https://man7.org/linux/man-pages/man2/fsopen.2.html)

## fsconfig

`syscall(SYS_fsconfig, fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0)`

原始参数为 `int fs_fd, unsigned int cmd, const char *key, const void *value, int aux`。

向文件系统上下文发出命令。本例用 FSCONFIG_CMD_CREATE 完成实例创建，后三个参数为占位。设置配置项时由命令决定 `key`、`value` 和 `aux` 的含义。设置 tmpfs 容量可以调用 `syscall(SYS_fsconfig, fsfd, FSCONFIG_SET_STRING, "size", "64m", 0)`。`FSCONFIG_SET_FLAG` 只接收参数名。`FSCONFIG_SET_PATH` 接收路径并用 `aux` 指定解析相对路径的目录描述符。`FSCONFIG_SET_FD` 通过 `aux` 指定已有描述符。具体可配置键取决于文件系统。`FSCONFIG_CMD_CREATE_EXCL` 要求取得独立实例，`FSCONFIG_CMD_RECONFIGURE` 将配置应用到已选挂载。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux fsconfig(2)](https://man7.org/linux/man-pages/man2/fsconfig.2.html)

## fsmount

`int fsmount(int fsfd, unsigned int flags, unsigned int attr_flags)`。两架构编号都是 432。调用者先用 `fsopen()` 取得文件系统上下文，并用 `fsconfig()` 请求建立文件系统实例。具备系统管理能力 `CAP_SYS_ADMIN` 的调用者可通过 `fsmount()` 从该上下文创建挂载。下面的函数返回一个尚未连接到挂载树的只读 tmpfs 挂载描述符，调用者可以用 `move_mount()` 挂接它，也可以关闭描述符来释放引用。

```c
#define _GNU_SOURCE
#include <errno.h>
#include <linux/mount.h>
#include <sys/syscall.h>
#include <unistd.h>

static int open_readonly_tmpfs_mount(void)
{
    int fsfd = syscall(SYS_fsopen, "tmpfs", FSOPEN_CLOEXEC);
    if (fsfd == -1)
        return -1;
    int mountfd = -1;
    if (syscall(SYS_fsconfig, fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0) == 0)
        mountfd = syscall(SYS_fsmount, fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_RDONLY);
    int saved_errno = errno;
    close(fsfd);
    if (mountfd == -1)
        errno = saved_errno;
    return mountfd;
}
```

| 参数 | 取值与效果 |
| --- | --- |
| `fsfd` | 已建立实例的文件系统上下文描述符。`FSCONFIG_CMD_CREATE` 将上下文推进到可以创建挂载的阶段。 |
| `flags` | 传 `0` 创建挂载描述符。`FSMOUNT_CLOEXEC`（`0x01`）为返回的描述符设置执行关闭。`FSMOUNT_NAMESPACE`（`0x02`）把树放进新建挂载命名空间并返回该命名空间的描述符。两位可以组合。 |
| `attr_flags` | `MOUNT_ATTR_RDONLY` 把该视图设为只读。`MOUNT_ATTR_NOSUID`、`MOUNT_ATTR_NODEV`、`MOUNT_ATTR_NOEXEC`、`MOUNT_ATTR_NOSYMFOLLOW` 分别抑制文件特权位、设备节点访问、程序执行和符号链接跟随。`MOUNT_ATTR_NOATIME` 和 `MOUNT_ATTR_STRICTATIME` 互斥。`MOUNT_ATTR_NODIRATIME` 单独控制目录访问时间。传 `0` 使用默认相对访问时间策略。 |

未知的标志或非法属性组合返回 `EINVAL`。权限不足返回 `EPERM`。无效描述符返回 `EBADF`，对象类型错误返回 `EINVAL`。已经被使用的配置上下文返回 `EBUSY`。创建时一旦上下文进入已使用阶段，后续描述符安装失败也会释放本次新建的对象，应用应重新建立上下文后再试。

用新版常量时，例子中的 `FSMOUNT_CLOEXEC` 可改为 `FSMOUNT_CLOEXEC | FSMOUNT_NAMESPACE`，此时返回的是命名空间描述符，可传给 `setns(nsfd, CLONE_NEWNS)`。这个变化只来自第二个参数。第三个参数的 `MOUNT_ATTR_RDONLY` 仍然作用于挂载视图。

[BoarOS 参数检查](../../kernel/syscall/mount.c#L475) · [挂载对象的发布](../../fs/mount_context.c#L476) · [VFAT 测试中的挂载上下文](../../tests/userland/fat32.c#L264) · [Linux fsmount(2)](https://man7.org/linux/man-pages/man2/fsmount.2.html) · [参考 Linux 的新标志](https://github.com/torvalds/linux/blob/f4cdf7ca9a1fdcca413157df19753f388a5a224e/include/uapi/linux/mount.h#L113)

## fspick

`syscall(SYS_fspick, dirfd, path, FSPICK_CLOEXEC)`

原始参数为 `int dfd, const char *path, unsigned int flags`。

以路径所在的挂载根为对象打开重配置上下文。FSPICK_CLOEXEC 设置描述符的执行关闭标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux fspick(2)](https://man7.org/linux/man-pages/man2/fspick.2.html)

## mount_setattr

`syscall(SYS_mount_setattr, dirfd, path, AT_RECURSIVE, &attr, sizeof(attr))`

原始参数为 `int dfd, const char *path, unsigned int flags, struct mount_attr *uattr, size_t usize`。

改变 path 处的挂载属性。attr_set 和 attr_clr 分别设置和清除属性，propagation 选择传播方式。AT_RECURSIVE 将请求应用于子挂载。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L399) · [Linux mount_setattr(2)](https://man7.org/linux/man-pages/man2/mount_setattr.2.html)

## statmount

`syscall(SYS_statmount, &req, buf, bufsize, 0U)`

原始参数为 `const struct mnt_id_req *req, struct statmount *buf, size_t bufsize, unsigned int flags`。

查询 req 选定的挂载对象和字段。req 是带尺寸及标识的 struct mnt_id_req，buf 接收 struct statmount 和尾部字符串，bufsize 为容量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L405) · [Linux statmount(2)](https://man7.org/linux/man-pages/man2/statmount.2.html)

## listmount

`syscall(SYS_listmount, &req, ids, nr_ids, 0U)`

原始参数为 `const struct mnt_id_req *req, u64 *mnt_ids, size_t nr_mnt_ids, unsigned int flags`。

枚举 req 选定挂载树中的挂载标识。ids 是 64 位标识数组，nr_ids 是容量，返回实际写入的标识数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L408) · [Linux listmount(2)](https://man7.org/linux/man-pages/man2/listmount.2.html)
