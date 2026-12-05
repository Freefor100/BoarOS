# 挂载与命名空间

本页说明 BoarOS 在挂载管理、新式挂载应用程序二进制接口（Application Binary Interface，ABI）及命名空间隔离（Namespace）方面的 14 个系统调用，包括传统 `mount`/`umount2`/`pivot_root`、新式挂载上下文系列（`fsopen`/`fsconfig`/`fsmount`/`move_mount`/`open_tree`/`fspick`/`mount_setattr`）、挂载自省（`statmount`/`listmount`）与线程级隔离原语（`unshare`/`setns`）。

相关内核设计见 [系统调用索引](../syscalls.md)、[VFS 与 ext4](../modules/vfs-ext4.md) 及 [PID 命名空间](../modules/pid-namespace.md)。下文 `-EINVAL`、`-EOPNOTSUPP` 等负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

### 全局挂载与文件系统支持范围

1. **已支持挂载的 15 种文件系统类型**（定义于 [fs/mount_context.c](../../fs/mount_context.c) 第 31–39 行）：
   - 块设备文件系统（须提供块设备节点 `source`）：`ext4`、`ext3`、`ext2`、`vfat`（FAT32）。
   - 虚拟与伪文件系统：`devtmpfs`、`tmpfs`、`devpts`、`proc`、`mqueue`、`bpf`、`tracefs`、`sysfs`、`cgroup2`、`overlay`（OverlayFS）、`hugetlbfs`。
   - 传入其他文件系统名时，在 `mount` / `fsopen` 中返回 `-ENODEV`。
2. **命名空间支持矩阵**：已实现挂载（`CLONE_NEWNS`）、主机名（`CLONE_NEWUTS`）、IPC（`CLONE_NEWIPC`）、进程号（`CLONE_NEWPID`）、网络（`CLONE_NEWNET`）、用户（`CLONE_NEWUSER`）和[控制组（`CLONE_NEWCGROUP`）](../modules/kernel-scheduler.md#55-控制组命名空间与子树委派)命名空间。时间命名空间待接入。

---

## `umount2`

- **编号与原型**：RV64 / LA64 `39`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c)）
  ```c
  int umount2(const char *target, int flags);
  ```
- **参数与宏解析**：
  - `target`：待卸载挂载点的路径（不能超出 `KERNEL_FS_PATH_MAX = 4096`）。
  - `flags`：
    - `0`：立即常规卸载；若仍被打开文件或子挂载占用则返回 `-EBUSY`（对根挂载点不带标志卸载会按只读重新挂载）。
    - `MNT_FORCE`（`1`）：强制卸载（当前独立使用返回 `-ENOTSUP`）。
    - `MNT_DETACH`（`2`）：懒惰卸载（立即从命名空间路径树剥离，待最后引用关闭后销毁）。
    - `MNT_EXPIRE`（`4`）：标记挂载为过期（首次标记，再次无忙访问时卸载；禁止与 `MNT_FORCE`/`MNT_DETACH` 合用或用于根挂载，违者 `-EINVAL`）。
    - `UMOUNT_NOFOLLOW`（`8`）：解析 `target` 末级分量时不跟随符号链接。
- **BoarOS 支持范围与限制**：
  - 调用者须在当前挂载命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。目标为锁定的继承挂载时，普通卸载和 `MNT_DETACH` 均返回 `EINVAL`。目标须是当前挂载命名空间中的挂载根。
  - 支持 `MNT_DETACH`、`MNT_EXPIRE` 和 `UMOUNT_NOFOLLOW`。单独使用 `MNT_FORCE` 或传入未支持的标志返回 `ENOTSUP`。

## `mount`

- **编号与原型**：RV64 / LA64 `40`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c)）
  ```c
  int mount(const char *source, const char *target,
            const char *filesystemtype, unsigned long mountflags, const void *data);
  ```
- **参数与宏解析**：
  - `source`：源设备路径、源挂载点路径或标识名称（绑定/移动挂载时必须非空）。
  - `target`：目标挂载点目录路径（或改变传播属性的目标挂载根）。
  - `filesystemtype`：文件系统名字符串（传 `NULL` 在 `MS_BIND`、`MS_MOVE`、`MS_REMOUNT` 或传播修改时可省略）。
  - `mountflags`：按位掩码：
    - 行为标志：`MS_REMOUNT(32)`（重挂改变标志与选项）、`MS_BIND(4096)`（绑定挂载，支持将 `/proc/<pid>/ns/*` 绑定保留）、`MS_MOVE(8192)`（原子迁移挂载子树）、`MS_REC(16384)`（递归绑定或递归变更传播，单独新建挂载传之返 `-ENOTSUP`）。
    - 传播类型标志（互斥）：`MS_UNBINDABLE(1<<17)`、`MS_PRIVATE(1<<18)`、`MS_SLAVE(1<<19)`、`MS_SHARED(1<<20)`（合称 `0x1e0000`）。
    - 挂载点语义标志：`MS_RDONLY(1)`、`MS_NOSUID(2)`、`MS_NODEV(4)`、`MS_NOEXEC(8)`、`MS_SYNCHRONOUS(16)`、`MS_DIRSYNC(128)`、`MS_NOSYMFOLLOW(256)`、`MS_NOATIME(1024)`、`MS_NODIRATIME(2048)`、`MS_SILENT(32768)`、`MS_RELATIME(1<<21)`、`MS_STRICTATIME(1<<24)`。
  - `data`：以逗号分隔的挂载选项字符串（`overlay` 最长按 `KERNEL_MOUNT_OPTIONS_MAX` 导入，其余常规文件系统上限 `256` 字节）。
- **BoarOS 支持范围与限制**：
  - 调用者须在当前挂载命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。初始用户命名空间的管理员可创建表中全部 15 种文件系统。子用户命名空间可创建 `tmpfs`，也可在拥有目标进程标识符命名空间且符合可见性条件时创建 `proc`。详细条件见[用户命名空间内的挂载](#用户命名空间内的挂载)。
  - **不支持的旧/未实现标志**：`MS_MANDLOCK(64)`、`MS_POSIXACL(1<<16)`、`MS_KERNMOUNT(1<<22)`、`MS_I_VERSION(1<<23)`、`MS_LAZYTIME(1<<25)` 等返回 `-ENOTSUP`；绑定或迁移非当前命名空间挂载返 `-EINVAL`；覆盖相同数据源根挂载返 `-EBUSY`。

## `pivot_root`

- **编号与原型**：RV64 / LA64 `41`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c)）
  ```c
  long ret = syscall(SYS_pivot_root, new_root, put_old);
  ```
- **参数与宏解析**：
  - `new_root`：将成为当前挂载命名空间新根的挂载根目录路径。
  - `put_old`：位于 `new_root` 内部用于承接原根挂载点的已存在目录。
- **BoarOS 支持范围与限制**：
  - 调用者须在当前挂载命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。两条路径须为目录且同处当前挂载命名空间。若新根位于一个连接被锁定的继承挂载上，返回 `EINVAL`。

## `unshare`

- **编号与原型**：RV64 / LA64 `97`（实现于 [kernel/sched/process.c](../../kernel/sched/process.c) 第 3623–3675 行）
  ```c
  int unshare(int flags);
  ```
- **参数与宏解析**：
  - `flags` 决定将调用线程从哪些共享内核资源剥离：
    - `CLONE_FS(0x200)`：独立工作目录/根目录/umask 上下文。
    - `CLONE_FILES(0x400)`：复制并独占打开文件描述符表。
    - `CLONE_SYSVSEM(0x40000)`：独立 System V 信号量 `undo` 组。
    - `CLONE_THREAD(0x10000)`：允许与 `CLONE_NEWPID` 或 `CLONE_NEWUSER` 合用，当前线程组须只有 1 个成员（符合固定 Linux `ksys_unshare` 约束，单独使用返 `-EINVAL`）。
    - `CLONE_NEWNS(0x20000)`：创建新挂载命名空间（自动触发 `CLONE_FS`）。
    - `CLONE_NEWUTS(0x04000000)`：创建新 UTS（主机名/域名）命名空间。
    - `CLONE_NEWIPC(0x08000000)`：创建新 IPC 命名空间（自动隔离 POSIX 消息队列与 SysV IPC）。
    - `CLONE_NEWPID(0x20000000)`：为**后续创建的子进程**设置新 PID 命名空间（调用者自身 PID 不变，嵌套深度上限受 `KERNEL_PID_NAMESPACE_MAX_DEPTH` 限制，满返 `-ENOSPC`）。
    - `CLONE_NEWNET(0x40000000)`：创建新网络命名空间。
    - `CLONE_NEWUSER(0x10000000)`：创建子用户命名空间，切换调用线程的凭据视图并独立持有工作目录与根目录上下文。
    - `CLONE_NEWCGROUP(0x02000000)`：创建控制组命名空间，将调用线程当前所在的控制组固定为新视图的根。
- **BoarOS 支持范围与限制**：
  - 普通用户可在单线程状态下创建子用户命名空间。创建者的有效用户和组标识须在父空间有映射，进程的根目录须位于当前挂载命名空间的根。其他命名空间的创建要求所属用户命名空间中的 `CAP_SYS_ADMIN`。

## `setns`

- **编号与原型**：RV64 / LA64 `268`（实现于 [kernel/sched/process.c](../../kernel/sched/process.c) 第 3676–3712 行）
  ```c
  int setns(int fd, int nstype);
  ```
- **参数与宏解析**：
  - `fd`：指向 `/proc/<pid>/ns/*` 命名空间文件的描述符，或由 `pidfd_open(434)` 获得的进程描述符 `pidfd`。
  - `nstype` 指定目标命名空间，可选 `CLONE_NEWNS`、`CLONE_NEWUTS`、`CLONE_NEWIPC`、`CLONE_NEWPID`、`CLONE_NEWNET`、`CLONE_NEWUSER` 和 `CLONE_NEWCGROUP`。传入单命名空间描述符时，填该类型或填 `0` 以自动匹配。传入进程描述符时，填一个或多个类型的按位或。
- **BoarOS 支持范围与限制**：
  - 加入用户命名空间要求在目标空间具备 `CAP_SYS_ADMIN`、调用者为单线程、文件系统上下文独占。其他命名空间的能力检查以目标对象的所属用户命名空间为准，加入挂载命名空间还检查调用者空间的 `CAP_SYS_CHROOT`。以 `O_PATH` 打开的命名空间文件返回 `-EINVAL`，已退出的进程描述符返回 `-ESRCH`。

## 用户命名空间的身份映射

用户标识符（User Identifier，UID）和组标识符（Group Identifier，GID）在内核中使用全局编号。用户命名空间的 `uid_map` 与 `gid_map` 每行接受三个十进制整数，依次为子空间起始编号、父空间起始编号、连续编号数。例如向 `/proc/self/uid_map` 写入 `0 1000 1`，会把父空间中的 UID 1000 映射成子空间中的 UID 0。命令查询的编号按调用者的视图转换。发布映射前，查询未映射的编号得到 65534。

映射一次提交，校验编号范围、重叠和父空间中是否已有对应编号。写入权限由打开文件时的凭据和目标命名空间确定。普通创建者可映射自己的有效 UID。映射自己的有效 GID 前，先向 `/proc/self/setgroups` 写入 `deny`。该约束向子空间继承，禁止撤回。映射父空间 UID 0 还要检查设置文件能力的权限。全局管理员操作使用初始用户命名空间的权限，已接入对象的局部操作使用对象所属用户命名空间的权限。

## 用户命名空间内的挂载

`unshare(CLONE_NEWUSER | CLONE_NEWNS)` 让新的用户命名空间拥有复制后的挂载树。挂载、卸载、移动挂载及修改挂载属性时，内核检查调用者在这个所有者空间中的 `CAP_SYS_ADMIN`。创建文件系统和重配置整个文件系统实例时，内核还检查该实例所属用户命名空间。只修改视图属性的 `mount(NULL, target, NULL, MS_BIND | MS_REMOUNT | flags, NULL)` 使用挂载树权限及该视图的属性锁。

- `mount("tmpfs", target, "tmpfs", 0, "mode=0750,uid=0,gid=0")` 创建独立的临时文件系统。根目录的用户和组通过挂载者的身份映射转换，未映射的编号返回 `EINVAL`。新挂载接口可通过 `fsopen("tmpfs", 0)` 建立上下文，再调用 `fsconfig(..., FSCONFIG_CMD_CREATE, ...)`、`fsmount(...)` 和 `move_mount(...)`。
- `mount("proc", target, "proc", 0, NULL)` 以调用者所在的进程标识符（Process Identifier，PID）命名空间确定进程目录的可见范围。通过 `fsopen("proc", 0)` 创建的上下文在打开时记录该范围。调用者须在目标 PID 命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。子用户命名空间新建完整视图时，已有完整 `proc` 根须处于可见状态，且已有挂载锁定的只读和访问时间属性须延续。`subset=pid` 将新视图限制在进程相关条目。
- `mount("none", target, "cgroup2", 0, NULL)` 以当前控制组命名空间的根挂载控制组子树。调用者须分别在挂载命名空间和控制组命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。
- 复制到权限较低的用户命名空间时，继承的共享挂载改为单向接收上游传播。继承的子挂载锁定其连接，单独卸载或移动返回 `EINVAL`。复制时已有的只读、禁止使用设备文件、禁止执行和禁止通过文件获得特权属性，以及访问时间策略均受保护。重挂载或 `mount_setattr()` 尝试解除这些限制时返回 `EPERM`。递归绑定保留受锁定的子挂载。

## `open_tree`

- **编号与原型**：RV64 / LA64 `428`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c)）
  ```c
  long fd = syscall(SYS_open_tree, AT_FDCWD, pathname, OPEN_TREE_CLONE | OPEN_TREE_CLOEXEC);
  ```
- **参数与宏解析**：
  - `dfd`、`filename`：定位目标路径或挂载根的目录描述符与相对路径。
  - `flags`：
    - `OPEN_TREE_CLONE(1)`：克隆子树为未连接的匿名挂载树；不设则打开原有树引用。
    - `OPEN_TREE_NAMESPACE(2)`：将克隆出的挂载树封装进独立的新挂载命名空间（与 `OPEN_TREE_CLONE` 互斥，同设返 `-EINVAL`）。
    - `OPEN_TREE_CLOEXEC(02000000)`：对返回的新 FD 置 `FD_CLOEXEC`。
    - 路径解析标准 `AT_*` 标志：`AT_EMPTY_PATH(0x1000)`、`AT_NO_AUTOMOUNT(0x800)`、`AT_SYMLINK_NOFOLLOW(0x100)`、`AT_RECURSIVE(0x8000)`（后者须与 `OPEN_TREE_CLONE` 或 `OPEN_TREE_NAMESPACE` 合用，否则 `-EINVAL`）。
- **BoarOS 支持范围与限制**：
  - 使用 `OPEN_TREE_CLONE` 或 `OPEN_TREE_NAMESPACE` 时需要 `CAP_SYS_ADMIN`（`-EPERM`），且源位置须属于当前命名空间或已分离的同源匿名树（否则 `-EINVAL`）。其余未知位返回 `-EINVAL`。

## `move_mount`

- **编号与原型**：RV64 / LA64 `429`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c)）
  ```c
  long ret = syscall(SYS_move_mount, mntfd, "", AT_FDCWD, target_dir, MOVE_MOUNT_F_EMPTY_PATH);
  ```
- **参数与宏解析**：
  - `from_dfd`/`from_pathname`：源挂载树或 `open_tree`/`fsmount` 返回的匿名树 FD。
  - `to_dfd`/`to_pathname`：目标挂载目录位置。
  - `flags`（合法掩码 `0x377`）：
    - `MOVE_MOUNT_F_SYMLINKS(0x1)` / `F_AUTOMOUNTS(0x2)` / `F_EMPTY_PATH(0x4)`：源路径符号链接、自动挂载、空路径支持。
    - `MOVE_MOUNT_T_SYMLINKS(0x10)` / `T_AUTOMOUNTS(0x20)` / `T_EMPTY_PATH(0x40)`：目标路径对应标志。
    - `MOVE_MOUNT_SET_GROUP(0x100)`：复制共享传播组而非移动挂载本身。
    - `MOVE_MOUNT_BENEATH(0x200)`：挂载到目标顶部现有挂载点的**下方**（与 `MOVE_MOUNT_SET_GROUP` 互斥，同时设置返 `-EINVAL`）。
- **BoarOS 支持范围与限制**：
  - 需 `CAP_SYS_ADMIN`；不允许处于已退休或正在退出的命名空间中的挂载操作（`-EINVAL`）。

## `fsopen`

- **编号与原型**：RV64 / LA64 `430`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 495–505 行）
  ```c
  long fsfd = syscall(SYS_fsopen, "tmpfs", FSOPEN_CLOEXEC);
  ```
- **参数与宏解析**：
  - `fs_name`：目标文件系统类型名（须在 15 种支持列表内，否则 `-ENODEV`）。
  - `flags`：仅支持 `0` 或 `FSOPEN_CLOEXEC(1)`，其它值返 `-EINVAL`。
- **BoarOS 支持范围与限制**：
  - 调用者须在当前挂载命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。返回的上下文描述符用于后续 `fsconfig` 和 `fsmount`。具体文件系统的创建权限在提交创建命令时检查。

## `fsconfig`

- **编号与原型**：RV64 / LA64 `431`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 434–472 行及 [fs/mount_context.c](../../fs/mount_context.c) 第 397–475 行）
  ```c
  long ret = syscall(SYS_fsconfig, fsfd, FSCONFIG_SET_STRING, "source", "/dev/vdb3", 0);
  long ok  = syscall(SYS_fsconfig, fsfd, FSCONFIG_CMD_CREATE, NULL, NULL, 0);
  ```
- **参数与宏解析**：
  - `fd`：`fsopen` 或 `fspick` 打开的上下文描述符。
  - `cmd`：配置命令：
    - `FSCONFIG_SET_FLAG(0)`：设置无值布尔标志（`key` 必非空，`value=NULL, aux=0`）。
    - `FSCONFIG_SET_STRING(1)`：设置键值字符串（如 `key="source"`、`value="/dev/vdb3"`，`aux=0`）。
    - `FSCONFIG_SET_BINARY(2)`、`FSCONFIG_SET_PATH(3)`、`FSCONFIG_SET_PATH_EMPTY(4)`、`FSCONFIG_SET_FD(5)`：设置二进制块（`0 < aux <= 1 MiB`）、路径或描述符参数。
    - `FSCONFIG_CMD_CREATE(6)` / `FSCONFIG_CMD_CREATE_EXCL(8)`：提交新建挂载实例（`key=value=NULL, aux=0`）。
    - `FSCONFIG_CMD_RECONFIGURE(7)`：对 `fspick` 打开的实例应用重新配置。
- **BoarOS 支持范围与限制**：
  - **前端/后端差异**：系统调用前端按 Linux ABI 校验命令 `0..8` 的参数格式（未知命令返 `-EOPNOTSUPP`）；但在当前上下文后端（[mount_context.c](../../fs/mount_context.c) 第 416 行）中，通用属性（`ro`/`rw`/`sync`/`async`/`dirsync`）、`source` 以及各具体文件系统的参数仅接受 `FSCONFIG_SET_FLAG(0)` 与 `FSCONFIG_SET_STRING(1)`，因此调用 `SET_BINARY(2)`、`SET_PATH(3)`、`SET_PATH_EMPTY(4)`、`SET_FD(5)` 会返回 **`-EINVAL`**。重配置阶段可更改 `proc` 的视图选项和 `cgroup2` 的 `nsdelegate` 选项。

## `fsmount`

- **编号与原型**：RV64 / LA64 `432`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 480–492 行）
  ```c
  long mntfd = syscall(SYS_fsmount, fsfd, FSMOUNT_CLOEXEC, MOUNT_ATTR_NOEXEC | MOUNT_ATTR_NOSUID);
  ```
- **参数与宏解析**：
  - `fs_fd`：经 `fsconfig(..., FSCONFIG_CMD_CREATE)` 提交成功、处于就绪态的上下文 FD。
  - `flags`：支持 `0`、`FSMOUNT_CLOEXEC(1)`、`FSMOUNT_NAMESPACE(2)`（创建于独立新挂载命名空间）及其组合；其它位返 `-EINVAL`。
  - `attr_flags`：新挂载的属性位（允许掩码 `0xff | 0x200000`）：
    - `MOUNT_ATTR_RDONLY(1)`、`NOSUID(2)`、`NODEV(4)`、`NOEXEC(8)`、`NODIRATIME(0x80)`、`NOSYMFOLLOW(0x200000)`；
    - 访问时间策略位 `0x70` 仅限 `0`（`RELATIME`）、`0x10`（`NOATIME`）、`0x20`（`STRICTATIME`），其余组合返 `-EINVAL`。
- **BoarOS 支持范围与限制**：
  - 普通调用检查挂载命名空间及文件系统实例的管理权限。`FSMOUNT_NAMESPACE` 将新挂载装入独立的挂载命名空间，目前由初始用户命名空间的管理员使用。已经创建的上下文成功生成挂载描述符后，重复调用返回 `EBUSY`。

## `fspick`

- **编号与原型**：RV64 / LA64 `433`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 507–518 行）
  ```c
  long fsfd = syscall(SYS_fspick, AT_FDCWD, "/mnt", FSPICK_CLOEXEC);
  ```
- **参数与宏解析**：
  - `flags`（`0..15`）：支持 `FSPICK_CLOEXEC(1)`、`FSPICK_SYMLINK_NOFOLLOW(2)`、`FSPICK_NO_AUTOMOUNT(4)`、`FSPICK_EMPTY_PATH(8)`；未知位返 `-EINVAL`。
- **BoarOS 支持范围与限制**：
  - 调用者须在当前挂载命名空间的所属用户命名空间中具备 `CAP_SYS_ADMIN`。路径须指向该命名空间内的挂载根。使用返回的上下文执行 `fsconfig(fd, FSCONFIG_CMD_RECONFIGURE, NULL, NULL, 0)` 时，还需具备文件系统实例的管理权限。

## `mount_setattr`

- **编号与原型**：RV64 / LA64 `442`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 277–303、395–398 行）
  ```c
  long ret = syscall(SYS_mount_setattr, AT_FDCWD, "/mnt", AT_RECURSIVE, &attr, sizeof(attr));
  ```
- **参数与宏解析**：
  - `flags`：支持 `AT_SYMLINK_NOFOLLOW(0x100)`、`AT_NO_AUTOMOUNT(0x800)`、`AT_EMPTY_PATH(0x1000)`、`AT_RECURSIVE(0x8000)`。
  - `uattr`（`usize >= 32` 且 `<= 4096`，超过 32 字节的尾部须全零否则 `-E2BIG`）：
    ```c
    struct mount_attr {
        uint64_t attr_set;    /* 要开启的 MOUNT_ATTR_* 位 */
        uint64_t attr_clr;    /* 要清除的 MOUNT_ATTR_* 位 */
        uint64_t propagation; /* 0 或单一 MS_SHARED/SLAVE/PRIVATE/UNBINDABLE */
        uint64_t userns_fd;   /* ID 映射用户命名空间 FD（暂不支持） */
    };
    ```
- **BoarOS 支持范围与限制**：
  - 需 `CAP_SYS_ADMIN`；`attr_set`/`attr_clr` 支持 `MOUNT_ATTR_RDONLY(1)`、`NOSUID(2)`、`NODEV(4)`、`NOEXEC(8)`、`__ATIME(0x70)`（清除旧 atime 策略时必须完整包含 `0x70` 掩码）、`NODIRATIME(0x80)`、`NOSYMFOLLOW(0x200000)`。若设置或清除 **`MOUNT_ATTR_IDMAP(0x100000)`**（映射挂载属主）则直接返回 **`-EOPNOTSUPP`**。

## `statmount`

- **编号与原型**：RV64 / LA64 `457`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 538–815 行）
  ```c
  long ret = syscall(SYS_statmount, &req, buf, bufsize, 0U /* 或 STATMOUNT_BY_FD */);
  ```
- **参数与宏解析**：
  - `req`（`size` 24..4096 字节，带尾零检查）：可通过唯一 `mnt_id`（`> KERNEL_VFS_MOUNT_UNIQUE_ID_BASE`）指定挂载，或配合 `flags = STATMOUNT_BY_FD(1)` 通过 `req->mnt_fd` 查询；`req->param` 为欲查询的 `STATMOUNT_*` 位图掩码。
- **BoarOS 支持范围与限制**：
  - **已实现输出字段**：`STATMOUNT_SB_BASIC(1)`、`STATMOUNT_MNT_BASIC(2)`、`STATMOUNT_PROPAGATE_FROM(4)`、`STATMOUNT_MNT_ROOT(8)`、`STATMOUNT_MNT_POINT(16)`、`STATMOUNT_FS_TYPE(32)`、`STATMOUNT_MNT_NS_ID(64)`、`STATMOUNT_SB_SOURCE(512)`、`STATMOUNT_SUPPORTED_MASK(4096)`。
  - **暂不支持字段**（不会置入返回 `stx.mask`，仅请求 `MNT_OPTS`/`FS_SUBTYPE`/`OPT_ARRAY`/`OPT_SEC_ARRAY`/`MNT_UIDMAP`/`MNT_GIDMAP` 且缓冲区恰好等于 512 字节时不扩写字符串）：若用户按另一命名空间数字 ID 查询（`mnt_ns_id != 当前`），返回 `-EOPNOTSUPP`。缓冲区不足容纳请求字符串返 `-EOVERFLOW`。

## `listmount`

- **编号与原型**：RV64 / LA64 `458`（实现于 [kernel/syscall/mount.c](../../kernel/syscall/mount.c) 第 909–952 行）
  ```c
  long count = syscall(SYS_listmount, &req, ids, nr_ids, 0U /* 或 LISTMOUNT_REVERSE */);
  ```
- **参数与宏解析**：
  - `req->mnt_id`：起始参考挂载唯一 ID（传 `LSMT_ROOT = UINT64_MAX` 表示从根挂载开始枚举）；`req->param`：分页游标（上一次结果最后一个 ID）。
  - `flags`：仅支持 `0` 或 `LISTMOUNT_REVERSE(1)`（按 ID 降序返回），其余返 `-EINVAL`。
- **BoarOS 支持范围与限制**：
  - 单次请求 `nr_mnt_ids` 上限 **`1,000,000`**（超过返回 `-EOVERFLOW`）。可通过 `req->mnt_ns_fd` 查询已打开挂载命名空间，但若只传跨命名空间数值 ID `req->mnt_ns_id`（不同于当前）则返回 `-EOPNOTSUPP`。
