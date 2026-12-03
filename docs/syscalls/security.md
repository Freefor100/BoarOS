# 凭据、密钥与系统控制

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-syscall.md)。该子系统的一项专题测试可用 `make test-capability-abi-riscv` 运行。

## capget

`syscall(SYS_capget, &header, data)`

原始参数为 `cap_user_header_t header, cap_user_data_t dataptr`。

按 header 的进程编号和版本读取能力集。data 接收有效、允许和可继承能力位，长度由版本确定。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L596) · [Linux capget(2)](https://man7.org/linux/man-pages/man2/capget.2.html)

## capset

`syscall(SYS_capset, &header, data)`

原始参数为 `cap_user_header_t header, const cap_user_data_t data`。

按版本导入三个能力集，验证新集合相对于原集合的权限和包含关系，再提交给调用线程。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L599) · [Linux capset(2)](https://man7.org/linux/man-pages/man2/capset.2.html)

## syslog

`syscall(SYS_syslog, type, buf, len)`

原始参数为 `int type, char *buf, int len`。

按 type 读取或控制内核日志。读取命令的 buf 是用户缓冲区，len 为容量，返回读取的字节数或查询结果。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L841) · [Linux syslog(2)](https://man7.org/linux/man-pages/man2/syslog.2.html)

## setregid

`syscall(SYS_setregid, rgid, egid)`

原始参数为 `gid_t rgid, gid_t egid`。

设置真实组和有效组编号。传 gid_t 的 −1 保留对应字段，选择新的编号受调用者身份及能力限制。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setregid(2)](https://man7.org/linux/man-pages/man2/setregid.2.html)

## setgid

`syscall(SYS_setgid, gid)`

原始参数为 `gid_t gid`。

按权限设置调用线程的组身份。具备 CAP_SETGID 时可同时改变真实、有效及保存的组编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setgid(2)](https://man7.org/linux/man-pages/man2/setgid.2.html)

## setreuid

`syscall(SYS_setreuid, ruid, euid)`

原始参数为 `uid_t ruid, uid_t euid`。

设置真实用户与有效用户编号。传 uid_t 的 −1 保留对应字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setreuid(2)](https://man7.org/linux/man-pages/man2/setreuid.2.html)

## setuid

`syscall(SYS_setuid, uid)`

原始参数为 `uid_t uid`。

按权限设置调用线程的用户身份。具备 CAP_SETUID 时可同时改变真实、有效及保存的用户编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setuid(2)](https://man7.org/linux/man-pages/man2/setuid.2.html)

## setresuid

`syscall(SYS_setresuid, ruid, euid, suid)`

原始参数为 `uid_t ruid, uid_t euid, uid_t suid`。

分别设置真实、有效和保存的用户编号。任一参数可传 uid_t 的 −1 以保留该字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setresuid(2)](https://man7.org/linux/man-pages/man2/setresuid.2.html)

## getresuid

`syscall(SYS_getresuid, &ruid, &euid, &suid)`

原始参数为 `uid_t *ruid, uid_t *euid, uid_t *suid`。

将真实、有效和保存的用户编号按顺序写入三个输出地址。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux getresuid(2)](https://man7.org/linux/man-pages/man2/getresuid.2.html)

## setresgid

`syscall(SYS_setresgid, rgid, egid, sgid)`

原始参数为 `gid_t rgid, gid_t egid, gid_t sgid`。

分别设置真实、有效和保存的组编号。任一参数可传 gid_t 的 −1 以保留该字段。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setresgid(2)](https://man7.org/linux/man-pages/man2/setresgid.2.html)

## getresgid

`syscall(SYS_getresgid, &rgid, &egid, &sgid)`

原始参数为 `gid_t *rgid, gid_t *egid, gid_t *sgid`。

将真实、有效和保存的组编号按顺序写入三个输出地址。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux getresgid(2)](https://man7.org/linux/man-pages/man2/getresgid.2.html)

## setfsuid

`syscall(SYS_setfsuid, uid)`

原始参数为 `uid_t uid`。

尝试设置文件权限检查使用的用户编号，返回之前的文件系统用户编号。请求须满足凭据规则。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setfsuid(2)](https://man7.org/linux/man-pages/man2/setfsuid.2.html)

## setfsgid

`syscall(SYS_setfsgid, gid)`

原始参数为 `gid_t gid`。

尝试设置文件权限检查使用的组编号，返回之前的文件系统组编号。请求须满足凭据规则。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setfsgid(2)](https://man7.org/linux/man-pages/man2/setfsgid.2.html)

## getgroups

`syscall(SYS_getgroups, size, list)`

原始参数为 `int gidsetsize, gid_t *grouplist`。

读取附加组编号数组。size 是数组容量，以元素计，传 0 时查询所需数量。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux getgroups(2)](https://man7.org/linux/man-pages/man2/getgroups.2.html)

## setgroups

`syscall(SYS_setgroups, size, list)`

原始参数为 `int gidsetsize, gid_t *grouplist`。

以 list 中 size 个组编号替换附加组集合，要求具备 CAP_SETGID。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L602) · [Linux setgroups(2)](https://man7.org/linux/man-pages/man2/setgroups.2.html)

## uname

`syscall(SYS_uname, &name)`

原始参数为 `struct new_utsname *name`。

把当前主机名空间内的内核名、主机名、版本、发布号、机器类型及域名写入 utsname 结构。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L763) · [Linux uname(2)](https://man7.org/linux/man-pages/man2/uname.2.html)

## sethostname

`syscall(SYS_sethostname, name, len)`

原始参数为 `char *name, int len`。

设置当前主机名空间的主机名。name 指向 len 个输入字节，调用者需具备管理该命名空间的能力。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L763) · [Linux sethostname(2)](https://man7.org/linux/man-pages/man2/sethostname.2.html)

## setdomainname

`syscall(SYS_setdomainname, name, len)`

原始参数为 `char *name, int len`。

设置当前主机名空间的网络信息服务域名，按字节复制并验证相应权限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L763) · [Linux setdomainname(2)](https://man7.org/linux/man-pages/man2/setdomainname.2.html)

## getuid

`syscall(SYS_getuid)`

该入口只接收调用编号。

返回调用线程的真实用户编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L976) · [Linux getuid(2)](https://man7.org/linux/man-pages/man2/getuid.2.html)

## geteuid

`syscall(SYS_geteuid)`

该入口只接收调用编号。

返回调用线程的有效用户编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L976) · [Linux geteuid(2)](https://man7.org/linux/man-pages/man2/geteuid.2.html)

## getgid

`syscall(SYS_getgid)`

该入口只接收调用编号。

返回调用线程的真实组编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L976) · [Linux getgid(2)](https://man7.org/linux/man-pages/man2/getgid.2.html)

## getegid

`syscall(SYS_getegid)`

该入口只接收调用编号。

返回调用线程的有效组编号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L976) · [Linux getegid(2)](https://man7.org/linux/man-pages/man2/getegid.2.html)

## sysinfo

`syscall(SYS_sysinfo, &info)`

原始参数为 `struct sysinfo *info`。

读取系统运行秒数、负载、内存及进程计数，写入 struct sysinfo。内存量按 mem_unit 换算。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L247) · [Linux sysinfo(2)](https://man7.org/linux/man-pages/man2/sysinfo.2.html)

## add_key

`syscall(SYS_add_key, type, description, payload, plen, keyring)`

原始参数为 `const char *_type, const char *_description, const void *_payload, size_t plen, key_serial_t destringid`。

创建或更新密钥并向 keyring 链接。type 和 description 描述密钥，payload 提供 plen 字节内容，返回密钥序列号。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L814) · [Linux add_key(2)](https://man7.org/linux/man-pages/man2/add_key.2.html)

## request_key

`syscall(SYS_request_key, type, description, callout_info, dest_keyring)`

原始参数为 `const char *_type, const char *_description, const char *_callout_info, key_serial_t destringid`。

按类型和描述搜索请求者可访问的密钥。成功时返回序列号，并按目标密钥环参数建立链接。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L814) · [Linux request_key(2)](https://man7.org/linux/man-pages/man2/request_key.2.html)

## keyctl

`syscall(SYS_keyctl, KEYCTL_READ, key, buf, size, 0UL)`

原始参数为 `int cmd, unsigned long arg2, unsigned long arg3, unsigned long arg4, unsigned long arg5`。

按命令操作密钥和密钥环。本例读取 key 的内容，buf 为字节缓冲区，size 给出容量。返回可用长度，最后一槽占位。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L814) · [Linux keyctl(2)](https://man7.org/linux/man-pages/man2/keyctl.2.html)

## seccomp

`syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, flags, &prog)`

原始参数为 `unsigned int op, unsigned int flags, void *uargs`。

用 struct sock_fprog 提交系统调用过滤程序。`flags` 可选 `SECCOMP_FILTER_FLAG_TSYNC` 同步线程组的过滤策略，或用 `SECCOMP_FILTER_FLAG_NEW_LISTENER` 创建用户态通知描述符。程序结构的 `len` 是指令数，`filter` 是指令数组指针。设置 `no_new_privs` 或具备相应能力后才允许安装。查询和过滤器返回动作见[过滤与用户态通知](../modules/kernel-syscall.md#23-安全计算模式的用户态通知seccomp)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L216) · [Linux seccomp(2)](https://man7.org/linux/man-pages/man2/seccomp.2.html)

## getrandom

`syscall(SYS_getrandom, buf, count, GRND_NONBLOCK)`

原始参数为 `char *buf, size_t count, unsigned int flags`。

向 buf 写入最多 count 字节的随机数据，返回实际字节数。熵池尚未就绪且使用 GRND_NONBLOCK 时返回 EAGAIN。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L844) · [Linux getrandom(2)](https://man7.org/linux/man-pages/man2/getrandom.2.html)

## bpf

`syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr))`

原始参数为 `int cmd, union bpf_attr *attr, unsigned int size, struct bpf_common_attr *attr_common, unsigned int size_common`。

用 union bpf_attr 提交过滤器对象命令。本例创建映射，需提供类型、键和值长度及最大条数，成功返回描述符。程序、映射及挂接的操作范围见[扩展伯克利包过滤器接口](../modules/kernel-bpf.md)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L220) · [Linux bpf(2)](https://man7.org/linux/man-pages/man2/bpf.2.html)
