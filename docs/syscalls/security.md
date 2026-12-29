# 凭据、密钥与系统控制

本页说明 BoarOS 在能力（Capabilities）、用户与组身份凭据（Credentials）、内核日志环、UTS 主机/域名、系统信息、密钥环（Keyrings）、Seccomp、随机熵源与 eBPF 子系统方面的 **29 个**系统调用。

另见 [内核日志模块](../modules/kernel-log.md)、[eBPF 子系统](../modules/kernel-bpf.md) 与 [系统调用索引](../syscalls.md)。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

---

## `capget`

- **编号与原型**：RV64 / LA64 / AArch64 `90`（[kernel/syscall/capability.c](../../kernel/syscall/capability.c) 与 [include/kernel/credentials.h](../../include/kernel/credentials.h)）
  ```c
  long ret = syscall(SYS_capget, &header, data);
  ```
- **参数与支持范围**：`hdrp` 携带协议版本号与目标 `pid`（`0` 为当前线程）；支持 `LINUX_CAPABILITY_VERSION_1(0x19980330)`（1 组 12B 数据，仅低 32 位）以及 `VERSION_2(0x20071026)` / `VERSION_3(0x20080522)`（2 组共 24B 数据，覆盖 `0..CAP_LAST_CAP(40)` 即有效掩码 `(1ULL<<41)-1`）。传入未知版本号时向 `hdrp->version` 回填 `VERSION_3`（若 `datap == NULL` 则仅做版本探测返回 `0`，否则返 `-EINVAL`）。

## `capset`

- **编号与原型**：RV64 / LA64 / AArch64 `91`（[kernel/syscall/capability.c](../../kernel/syscall/capability.c)）
  ```c
  long ret = syscall(SYS_capset, &header, data);
  ```
- **支持范围与限制**：**仅可修改自身**（`pid == 0 || pid == caller_tid`，跨任务 `-EPERM`）；严格验证 `effective <= permitted`、`permitted <= old_permitted` 与 `inheritable <= old_inheritable | bounding`（缺 `CAP_SETPCAP` 时 `<= old_inheritable | old_permitted`），并同步裁剪环境能力 `ambient &= permitted & inheritable`。

## `syslog`

- **编号与原型**：RV64 / LA64 / AArch64 `116`（[kernel/syscall/log.c](../../kernel/syscall/log.c) 与 [kernel/log.c](../../kernel/log.c)）
  ```c
  /* 原始陷入调用（区别于 C 库 syslog(3) 日志客户端，glibc 对应封装名为 klogctl） */
  long n = syscall(SYS_syslog, 3 /* SYSLOG_ACTION_READ_ALL */, buf, (int)sizeof(buf));
  ```
- **支持的 `type`（`0..10`，环形缓冲区固定 `16384` 字节 / `512` 条 / 单条至多 `1024` 字节）**：`0(CLOSE)`/`1(OPEN)`（空操作）、`2(READ，阻塞读未读游标)`、`3(READ_ALL，非阻塞读全部)`、`4(READ_CLEAR，读后推进清零游标)`、`5(CLEAR)`、`6(CONSOLE_OFF)`、`7(CONSOLE_ON)`、`8(CONSOLE_LEVEL，级别 1..8)`、`9(SIZE_UNREAD)` 与 `10(SIZE_BUFFER -> 16384)`。其中 `3` 与 `10` 允许非特权用户调用，其余需 **`CAP_SYSLOG`**（`-EPERM`）；`type < 0 || type > 10` 返 `-EINVAL`。
- **日志容量与未读数据**。`syscall(SYS_syslog, 10, NULL, 0)` 查询环形缓冲区的固定容量，调用核可直接返回。若把第二个参数改为 `9`，查询的是当前未读字节数，必须检查日志读取位置和已经发布的记录。


## `setregid`

- **编号与原型**：RV64 / LA64 / AArch64 `143`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setregid(gid_t rgid, gid_t egid);
  ```
- **支持范围与限制**：独立设定真实与有效组 ID（任一传 `(gid_t)-1` 不变）；特权（`CAP_SETGID`）允许任设，非特权仅限在当前 `rgid/egid/sgid` 间切换；同步按条件更新 `sgid` 与 `fsgid`。

## `setgid`

- **编号与原型**：RV64 / LA64 / AArch64 `144`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setgid(gid_t gid);
  ```
- **支持范围与限制**：具备 `CAP_SETGID` 时同时设定真实、有效、保存与 `fsgid`；非特权仅切换 `egid` 与 `fsgid` 至当前 `rgid` 或 `sgid`（否则 `-EPERM`）。

## `setreuid`

- **编号与原型**：RV64 / LA64 / AArch64 `145`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setreuid(uid_t ruid, uid_t euid);
  ```
- **支持范围与限制**：分别更改真实与有效用户 ID（传 `(uid_t)-1` 保持不变），按 `CAP_SETUID`、是否改变真实用户或使能 `SECBIT_KEEP_CAPS`/`SECBIT_NO_SETUID_FIXUP` 执行标准 Linux `uid_fixup` 能力裁剪规则。

## `setuid`

- **编号与原型**：RV64 / LA64 / AArch64 `146`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setuid(uid_t uid);
  ```
- **支持范围与限制**：具备 `CAP_SETUID` 时同步修改全部四个 UID 并按能力规则刷新能力位；非特权仅切换 `euid`/`fsuid` 至原 `ruid` 或 `suid`。

## `setresuid`

- **编号与原型**：RV64 / LA64 / AArch64 `147`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setresuid(uid_t ruid, uid_t euid, uid_t suid);
  ```
- **支持范围与限制**：原子更新真实、有效与保存设置 UID（传入 `-1` 保持原字段），同步更新 `fsuid = euid` 并触发能力状态调整。

## `getresuid`

- **编号与原型**：RV64 / LA64 / AArch64 `148`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int getresuid(uid_t *ruid, uid_t *euid, uid_t *suid);
  ```
- **支持范围与限制**：依次向三个有效用户指针写出调用线程当前真实、有效与保存 UID。

## `setresgid`

- **编号与原型**：RV64 / LA64 / AArch64 `149`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setresgid(gid_t rgid, gid_t egid, gid_t sgid);
  ```
- **支持范围与限制**：原子更新真实、有效与保存设置 GID（传 `-1` 不变）并置 `fsgid = egid`。

## `getresgid`

- **编号与原型**：RV64 / LA64 / AArch64 `150`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int getresgid(gid_t *rgid, gid_t *egid, gid_t *sgid);
  ```
- **支持范围与限制**：向用户态指针写出真实、有效与保存 GID。

## `setfsuid`

- **编号与原型**：RV64 / LA64 / AArch64 `151`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setfsuid(uid_t fsuid);
  ```
- **支持范围与限制**：尝试修改用于文件系统权限检查的 `fsuid`（需为现有 `r/e/s/fs` 之一或持 `CAP_SETUID`）；遵循 Linux 约定，无论更新是否被拒均返回**修改前的旧 `fsuid`**。

## `setfsgid`

- **编号与原型**：RV64 / LA64 / AArch64 `152`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setfsgid(gid_t fsgid);
  ```
- **支持范围与限制**：尝试修改文件系统访问检查 `fsgid` 并同样返回变更前的旧值。

## `getgroups`

- **编号与原型**：RV64 / LA64 / AArch64 `158`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int getgroups(int size, gid_t list[]);
  ```
- **支持范围与限制**：`size == 0` 时返回当前线程附加组数量（不触碰 `list`）；`size > 0` 时写入附加组列表（缓冲区长度小于实际组数返 `-EINVAL`）。

## `setgroups`

- **编号与原型**：RV64 / LA64 / AArch64 `159`（[kernel/syscall/credentials.c](../../kernel/syscall/credentials.c)）
  ```c
  int setgroups(size_t size, const gid_t *list);
  ```
- **支持范围与限制**：需 **`CAP_SETGID`**（`-EPERM`）；上限 **`65536`** 项，拒绝包含 `(gid_t)-1` 哨兵值（`-EINVAL`），内核自动去重排序存储。

## `uname`

- **编号与原型**：RV64 / LA64 / AArch64 `160`（[kernel/syscall/uts.c](../../kernel/syscall/uts.c)）
  ```c
  int uname(struct utsname *buf);
  ```
- **支持范围与限制**：写出 `390` 字节 UTS 命名空间名称结构（含 `sysname="Linux"`、`release="6.7.0-boaros"` 或带 `UNAME26` 人格时的 `"2.6.x"`、`machine` 等）。

## `sethostname`

- **编号与原型**：RV64 / LA64 / AArch64 `161`（[kernel/syscall/uts.c](../../kernel/syscall/uts.c)）
  ```c
  int sethostname(const char *name, size_t len);
  ```
- **支持范围与限制**：需 **`CAP_SYS_ADMIN`**（`-EPERM`）；名称长度约束 `0 <= len <= 64`（越界返 `-EINVAL`），隔离于当前 UTS 命名空间。

## `setdomainname`

- **编号与原型**：RV64 / LA64 / AArch64 `162`（[kernel/syscall/uts.c](../../kernel/syscall/uts.c)）
  ```c
  int setdomainname(const char *name, size_t len);
  ```
- **支持范围与限制**：需 **`CAP_SYS_ADMIN`**（`-EPERM`）；设置当前 UTS 命名空间 NIS 域名，`0 <= len <= 64`。

## `getuid`

- **编号与原型**：RV64 / LA64 / AArch64 `174`（快路径，[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  uid_t getuid(void);
  ```
- **支持范围**：快路径返回调用线程当前真实用户 ID。

## `geteuid`

- **编号与原型**：RV64 / LA64 / AArch64 `175`（快路径，[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  uid_t geteuid(void);
  ```
- **支持范围**：快路径返回调用线程当前有效用户 ID。

## `getgid`

- **编号与原型**：RV64 / LA64 / AArch64 `176`（快路径，[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  gid_t getgid(void);
  ```
- **支持范围**：快路径返回调用线程当前真实组 ID。

## `getegid`

- **编号与原型**：RV64 / LA64 / AArch64 `177`（快路径，[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  gid_t getegid(void);
  ```
- **支持范围**：快路径返回调用线程当前有效组 ID。

## `sysinfo`

- **编号与原型**：RV64 / LA64 / AArch64 `179`（[kernel/syscall/dispatch.c](../../kernel/syscall/dispatch.c)）
  ```c
  int sysinfo(struct sysinfo *info);
  ```
- **支持范围与限制**：写入 `112` 字节 `struct sysinfo`（`mem_unit = 1`），输出 `uptime`、`loads[3]`、`totalram`、`freeram`、`sharedram`、`bufferram` 与 `procs`。`totalswap` 和 `freeswap` 分别报告交换区的可用总容量和剩余容量，单位为字节。高位内存字段 `totalhigh` 和 `freehigh` 为 `0`。

## `add_key`

- **编号与原型**：RV64 / LA64 / AArch64 `217`（[kernel/syscall/keys.c](../../kernel/syscall/keys.c)）
  ```c
  long key = syscall(SYS_add_key, "user", "demo", payload, plen, KEY_SPEC_PROCESS_KEYRING);
  ```
- **支持范围与限制**：支持 `"keyring"`、`"user"` 与 `"logon"`（描述须含 `:` 且禁止读取载荷）三类（其它返 `-ENODEV`；描述 `<= 4096`B、载荷 `<= 32767`B）；目标环支持线程 `-1`、进程 `-2`、会话 `-3`、用户 `-4`、用户会话 `-5` 及合法正密钥环 ID；遵循用户密钥数/字节配额（超限返 `-EDQUOT`）。

## `request_key`

- **编号与原型**：RV64 / LA64 / AArch64 `218`（[kernel/syscall/keys.c](../../kernel/syscall/keys.c)）
  ```c
  long key = syscall(SYS_request_key, "user", "demo", NULL, KEY_SPEC_PROCESS_KEYRING);
  ```
- **支持范围与限制**：在进程/会话/线程/用户默认环链路（最大深度 `6`、最多 `4096` 环）中检索密钥，若找到则返回其序号。**暂不触发 `/sbin/request-key` 用户态 upcall**——当未命中且 `callout_info != NULL` 时直接创建 `60` 秒负缓存条目并返回 `-ENOKEY`。

## `keyctl`

- **编号与原型**：RV64 / LA64 / AArch64 `219`（[kernel/syscall/keys.c](../../kernel/syscall/keys.c)）
  ```c
  long ret = syscall(SYS_keyctl, KEYCTL_READ, key_id, buf, sizeof(buf));
  ```
- **支持与不支持命令清单**：
  - **支持**：`GET_KEYRING_ID(0)`、`JOIN_SESSION_KEYRING(1)`、`UPDATE(2，plen <= 4096)`、`REVOKE(3)`、`CHOWN(4)`、`SETPERM(5，掩码 0x3f3f3f3f)`、`DESCRIBE(6)`、`CLEAR(7)`、`LINK(8)`、`UNLINK(9)`、`SEARCH(10)`、`READ(11，logon 禁止读返 -EOPNOTSUPP)`、`SET_REQKEY_KEYRING(14，-1 或 0..7 除 6)`、`SET_TIMEOUT(15)`、`GET_SECURITY(17，返 1 字节 "")`、`INVALIDATE(21)` 与 `CAPABILITIES(31，返回 {0x11, 0})`。
  - **受限/不支持**：upcall 构造命令 `INSTANTIATE(12)`/`NEGATE(13)`/`REJECT(19)`/`INSTANTIATE_IOV(20)` 返回 `-EINVAL`/`-EPERM`；`ASSUME_AUTHORITY(16)` 返回 `-EINVAL`/`-ENOKEY`/`0`；`SESSION_TO_PARENT(18)` 与其余未列扩展命令（`22..30`, `>=32`）返回 **`-EOPNOTSUPP`**。

## `seccomp`

- **编号与原型**：RV64 / LA64 / AArch64 `277`（[kernel/seccomp.c](../../kernel/seccomp.c) 与 [kernel/seccomp_notify.c](../../kernel/seccomp_notify.c)）
  ```c
  /* 无标准 C 库包装，直接经 syscall(2) 提交 */
  long ret = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, 0U, &prog);
  ```
- **安装过滤器的检查顺序**。`prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0)` 也使用这条路径。内核先读取描述程序的 `struct sock_fprog`，地址不可读时返回 `EFAULT`，指令数为零或超过 4,096 时返回 `EINVAL`。随后检查调用者是否已经通过 `prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)` 禁止执行新程序时提升权限，或持有 `CAP_SYS_ADMIN` 管理能力。两者都不满足时返回 `EACCES`。只有通过检查后，内核才会读取并验证 `prog.filter` 指向的指令。
- **支持与不支持范围**：
  - `SECCOMP_SET_MODE_STRICT(0)`：仅允许 `read(63)`、`write(64)`、`exit(93)`、`rt_sigreturn(139)`，其余触发 `SIGKILL`。
  - `SECCOMP_SET_MODE_FILTER(1)`：安装 cBPF 程序（单条 `1..4096` 指令、总路径 `<= 32768`）；`flags` 支持 `TSYNC(1)`、`NEW_LISTENER(8)`、`TSYNC_ESRCH(16)`、`WAIT_KILLABLE_RECV(32)`（**不支持 `FILTER_FLAG_LOG(2)` 与 `SPEC_ALLOW(4)`，返 `-EINVAL`**）。动作支持 `KILL_PROCESS`/`KILL_THREAD`/`TRAP`/`ERRNO(<=4095)`/`USER_NOTIF`（配套 `NOTIF_RECV/SEND/ID_VALID/ADDFD` ioctl）/`TRACE`/`ALLOW`（**不支持 `RET_LOG` 与 `BPF_RET|X`，加载返 `-EOPNOTSUPP`**）。
  - `SECCOMP_GET_ACTION_AVAIL(2)` 与 `SECCOMP_GET_NOTIF_SIZES(3)`（输出 `{80, 24, 64}`）。

## `getrandom`

- **编号与原型**：RV64 / LA64 / AArch64 `278`（[kernel/syscall/random.c](../../kernel/syscall/random.c) 与 [kernel/random.c](../../kernel/random.c)）
  ```c
  ssize_t getrandom(void *buf, size_t buflen, unsigned int flags);
  ```
- **支持范围与限制**：BLAKE2s + ChaCha20 伪随机数生成器，单次上限 `0x7ffff000` 字节；`flags` 支持 `0`、`GRND_NONBLOCK(1)`、`GRND_RANDOM(2)` 与 `GRND_INSECURE(4)`（禁止同时设 `GRND_INSECURE | GRND_RANDOM`，含其它位返 `-EINVAL`）。熵池达 256 位前非 `INSECURE` 模式阻塞或返 `-EAGAIN`。

例如 `getrandom(buf, 32, GRND_NONBLOCK)` 请求 32 字节随机数据。可信熵不足时返回 `EAGAIN`。就绪后，每个处理器核都可以直接生成数据。各核在共享锁内取得本次请求的密钥并更新下一次请求使用的密钥，随后在锁外完成剩余的生成工作和用户空间复制。

### 用户态随机数生成

虚拟动态共享对象（Virtual Dynamic Shared Object，vDSO）为短请求提供五参数入口。调用者先调用 `get(NULL, 0, 0, &params, SIZE_MAX)` 取得每个线程的状态区大小、访问权限和映射标志，随后用返回的参数建立[可丢弃的匿名映射](memory.md#mmap)。每个状态区放在同一页内，按八字节对齐。线程调用 `get(buf, 16, 0, state, params.size_of_opaque_state)` 时，前 3 个参数与系统调用一致，后 2 个参数指定本线程的状态区及其大小。

以连续读取 16 字节为例。内核随机数生成器就绪后，第一次调用通过 `getrandom(state->key, 32, 0)` 为本线程单独取得 32 字节随机密钥。用户态 ChaCha20 每次产生一个 64 字节分组。首次生成两个分组，前 96 字节供应用取用，后 32 字节替换旧密钥。每次交付 16 字节后，入口立即清除状态区中对应的字节。因此，连续六次这样的请求可以共用一次填充。内核自己的生成器密钥始终留在内核中。

若请求超过剩余缓存，入口先交付剩余字节。目标地址满足机器字存储的对齐要求时，完整分组可以直接写入应用缓冲区，随后再生成两个分组来补充缓存并更新密钥。未对齐的结果可以逐字节交付。三种架构的汇编函数都将密钥和计算中间值保存在寄存器中，避免把生成器状态写到可能被子进程继承的普通用户栈上。

内核向随机池混入新材料后更新共享页中的代次。读取者发现代次变化时重新取种。状态页在取种或生成期间可能被回收，因此取种前先写入一个临时标记，只有在标记仍有效时才发布新密钥的代次。交付前还要复核线程状态、共享代次和重入标记。若状态已经失效，原请求改由系统调用重新填充。子进程继承的状态页初始为零，需要单独取种。信号处理函数重入同一状态区、随机源尚未就绪或请求标志需要内核判断时，也交给系统调用处理。

## `bpf`

- **编号与原型**：RV64 / LA64 / AArch64 `280`（[kernel/bpf/syscall.c](../../kernel/bpf/syscall.c)）
  ```c
  /* 无标准 C 库包装，直接经 syscall(2) 提交 union bpf_attr */
  long fd = syscall(SYS_bpf, BPF_MAP_CREATE, &attr, sizeof(attr));
  ```
- **支持与不支持范围**：
  - **支持 `cmd`**：`MAP_CREATE(0)`、`MAP_LOOKUP/UPDATE/DELETE_ELEM(1..3)`、`MAP_GET_NEXT_KEY(4)`、`PROG_LOAD(5)`、`OBJ_PIN/GET(6..7)`、`PROG_ATTACH(8)`、`PROG_DETACH(9)`、`PROG_TEST_RUN(10，限 SOCKET_FILTER/RAW_TRACEPOINT)`、`*_GET_NEXT_ID(11,12,23,31)`、`*_GET_FD_BY_ID(13,14,19,30)`、`OBJ_GET_INFO_BY_FD(15)`、`PROG_QUERY(16)`、`RAW_TRACEPOINT_OPEN(17，限 "sys_enter"/"sys_exit")`、`BTF_LOAD(18)`、`MAP_LOOKUP_AND_DELETE_ELEM(21)`、`MAP_FREEZE(22)`、`MAP_*_BATCH(24..27)`、`LINK_CREATE(28，仅 attach_type=BPF_PERF_EVENT(41))`、`ENABLE_STATS(32)` 与 `LINK_DETACH(34，对 perf link 返 -EOPNOTSUPP)`；`PROG_ATTACH`、`PROG_DETACH` 和 `PROG_QUERY` 支持 [控制组设备访问规则](../modules/kernel-bpf.md#五控制组的设备访问规则)。`TASK_FD_QUERY` 和 `ITER_CREATE` 返回 `-EINVAL`。
  - **支持 12 种映射**：`HASH`、`ARRAY`、`PROG_ARRAY`、`PERF_EVENT_ARRAY`、`PERCPU_HASH`、`PERCPU_ARRAY`、`STACK_TRACE`、`LRU_HASH`、`LRU_PERCPU_HASH`、`QUEUE`、`STACK`、`RINGBUF`；**6 类程序**：`SOCKET_FILTER`、`KPROBE`（仅验证加载，无挂接点）、`TRACEPOINT`、`PERF_EVENT`、`CGROUP_DEVICE`、`RAW_TRACEPOINT`。内嵌解释器 VM（无 JIT，`prog_jited = 0`）与 32 个经典 helper。
