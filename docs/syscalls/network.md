# 通信端点与报文传输

本页说明 BoarOS 在套接字网络、Unix 域通信、Netlink 路由管理与分组环形抓取方面的 18 个系统调用。底层传输栈与过滤机制见 [网络模块文档](../modules/kernel-network.md) 与 [net/rtnetlink.h](../../net/rtnetlink.h)。下文负错误码均指内核陷入指令在寄存器中的返回值；经由标准 C 库 `syscall(2)` 调用时统一返回 `-1` 并设置 `errno`，具名库函数按各自接口约定返回错误（多数返回 `-1` 并置 `errno`，见 [调用层说明](../syscalls.md#原始系统调用层与标准-c-库封装层的区别)）。

## 全局协议族、标志与控制消息范围

- **支持地址族**（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)，其余族返 `-EAFNOSUPPORT`）：
  - `AF_UNIX(1)`：`SOCK_STREAM(1)`、`DGRAM(2)`、`SEQPACKET(5)`（`protocol = 0` 或 `1`；支持路径/抽象名/自动绑定）。
  - `AF_INET(2)`：`STREAM`（TCP）、`DGRAM`（UDP）、`RAW(3)`（支持 `IPPROTO_ICMP(1)` 与 `IPPROTO_IGMP(2)` 且需 `CAP_NET_RAW`）。
  - `AF_INET6(10)`：`STREAM`（TCP）、`DGRAM`（UDP）；**不支持 `AF_INET6` `SOCK_RAW`**。
  - `AF_NETLINK(16)`：`RAW`/`DGRAM`，协议为 `NETLINK_ROUTE(0)` 或 `NETLINK_SOCK_DIAG(4)`。后者提供 IPv4、IPv6 TCP 和 UDP 的批量诊断查询。`bind` 多播组 `!= 0` 返回 `-EOPNOTSUPP`。
  - `AF_PACKET(17)`：`RAW`/`DGRAM`（需 `CAP_NET_RAW`），支持 v3 捕获环与 `mmap`（`connect`/`listen`/`accept`/`getpeername`/`shutdown` 返 `-EOPNOTSUPP`）。
- **传输标志（`msg_flags`）**：支持 `MSG_DONTWAIT(0x40)`、`MSG_NOSIGNAL(0x4000)`、`MSG_PEEK(0x2)`、`MSG_TRUNC(0x20)`、`MSG_CMSG_CLOEXEC(0x40000000)`、`MSG_CTRUNC(0x8)`、`MSG_MORE(0x8000)`（UDP/TCP/`SEQPACKET`/IPv4 RAW）、`MSG_EOR(0x80)`（`SEQPACKET` 与 `sendmmsg`）、`MSG_WAITALL(0x100)`（TCP、UNIX 流、`SEQPACKET` 和 `NETLINK`）、`MSG_ERRQUEUE(0x2000)`（仅 IPv4 UDP）与 `MSG_WAITFORONE(0x10000)`（`recvmmsg`）；**不支持 `MSG_OOB(0x1)`**（TCP 接收返 `-EINVAL`/`-ENOTCONN`，其余协议返 `-EOPNOTSUPP`）。

---

## `socket`

- **编号与原型**：RV64 / LA64 / AArch64 `198`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int socket(int domain, int type, int protocol);
  /* 原始陷入示例 */
  long fd = syscall(SYS_socket, AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  ```
- **参数与支持范围**：`type` 低位指定语义类型，高位可按位组合 `SOCK_NONBLOCK(00004000)` 与 `SOCK_CLOEXEC(02000000)`（其它高位 `-EINVAL`）。按上方地址族支持范围创建未连接套接字描述符，未实现类型/协议分别返回 `-EAFNOSUPPORT`、`-ESOCKTNOSUPPORT` 或 `-EPROTONOSUPPORT`。

## `socketpair`

- **编号与原型**：RV64 / LA64 / AArch64 `199`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)与 [fs/files/socket.c](../../fs/files/socket.c)）
  ```c
  int socketpair(int domain, int type, int protocol, int sv[2]);
  ```
- **参数与限制**：创建已相互连接的匿名双向套接字对写入 `sv[2]`。**仅支持 `AF_UNIX(1)`** 下的 `SOCK_STREAM`、`SOCK_DGRAM`、`SOCK_SEQPACKET` 与 `NONBLOCK`/`CLOEXEC`；其余合法地址族均返回 **`-EOPNOTSUPP`**。

## `bind`

- **编号与原型**：RV64 / LA64 / AArch64 `200`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
  ```
应用想指定出站地址、让内核稍后选择端口时，可在绑定前调用 `setsockopt(fd, IPPROTO_IP, IP_BIND_ADDRESS_NO_PORT, &one, sizeof(one))`，其中 `int one = 1`。此时把源端口填成零，`bind()` 会检查并记住源地址，`getsockname()` 仍显示端口零。随后建立连接、首次发送数据报或开始监听时，传输层才分配端口。显式填写非零端口时，绑定阶段就检查冲突并占用端口。

- **支持范围与限制**：`addrlen` 限 `0..128`（最小要求：`UNIX>=2`、`INET>=16`、`INET6>=24`、`NETLINK>=12`、`PACKET>=20`）；`AF_NETLINK` 多播组 `groups != 0` 返回 `-EOPNOTSUPP`。

## `listen`

- **编号与原型**：RV64 / LA64 / AArch64 `201`（[net/socket.c](../../net/socket.c)）
  ```c
  int listen(int sockfd, int backlog);
  ```
- **支持范围与限制**：仅适用于 `SOCK_STREAM`/`SOCK_SEQPACKET`（其余 `-EOPNOTSUPP`）；`backlog` 在 `AF_UNIX` 钳位于 `[0, 4096]`，在 lwIP TCP 钳位于 `[1, 255]`。

## `accept`

- **编号与原型**：RV64 / LA64 / AArch64 `202`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
  ```
- **支持范围与限制**：从监听套接字连接队列提取首个已完成连接并返回新套接字描述符（等价 `accept4(..., 0)`）；`addr` 与 `addrlen` 均允许同时为 `NULL`。

## `connect`

- **编号与原型**：RV64 / LA64 / AArch64 `203`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
  ```
对于已连接的网络流套接字，调用者可以把 `struct sockaddr reset = { .sa_family = AF_UNSPEC }` 传给 `connect(fd, &reset, sizeof(reset))`。内核断开原连接、清理旧连接的接收数据，保留套接字和文件描述符。程序随后可用同一描述符重新绑定并监听。

如果另一个线程还在等待旧连接握手，内核会区分断开前后的两次连接，让原等待者收到 `EPIPE`，避免把新连接的成功误报给它。显式绑定的非零端口在断开时仍由原套接字占用。当前实现对监听中的套接字返回 `EINVAL`，对仍有读写请求持有缓冲区的套接字返回 `EBUSY`。

- **支持范围与限制**：为流/顺序包套接字建立连接，为数据报设置默认目标；`AF_INET` 下连接 `0.0.0.0` 自动映射为 `127.0.0.1`；非阻塞模式支持返回 `-EINPROGRESS`。

## `getsockname`

- **编号与原型**：RV64 / LA64 / AArch64 `204`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int getsockname(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
  ```
- **支持范围与限制**：输出套接字本地绑定地址；若提供缓冲区小于真实长度则按容量拷贝前缀但在 `*addrlen` 写回实际完整长度。

## `getpeername`

- **编号与原型**：RV64 / LA64 / AArch64 `205`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int getpeername(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
  ```
- **支持范围与限制**：查询已连接对端协议地址（未连接返回 `-ENOTCONN`；`AF_PACKET` 返回 `-EOPNOTSUPP`）。

## `sendto`

- **编号与原型**：RV64 / LA64 / AArch64 `206`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
                 const struct sockaddr *dest_addr, socklen_t addrlen);
  ```
- **支持范围与限制**：向 `dest_addr`（或已连接的默认对端，此时传 `NULL`）发送最多 `len` 字节数据，`flags` 遵循页首传输标志规则。

## `recvfrom`

- **编号与原型**：RV64 / LA64 / AArch64 `207`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
                   struct sockaddr *src_addr, socklen_t *addrlen);
  ```
- **支持范围与限制**：收取数据并可选写回对端源地址；支持 `MSG_PEEK`、`MSG_TRUNC`、`MSG_DONTWAIT`、`MSG_WAITALL` 与 `MSG_ERRQUEUE`（仅 IPv4 UDP）；不支持 `MSG_OOB`。

## `setsockopt`

- **编号与原型**：RV64 / LA64 / AArch64 `208`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int setsockopt(int sockfd, int level, int optname, const void *optval, socklen_t optlen);
  ```
- **支持的协议层与可写选项**：
  - `SOL_SOCKET(1)`：`SO_REUSEADDR(2)`、`BROADCAST(6)`、`SNDBUF(7)`、`RCVBUF(8)`（写入加倍，非强设上限非网 4 MiB / TCP 256 KiB / UDP 收 212992B / 其他 INET 发 32768B）、`KEEPALIVE(9)`、`OOBINLINE(10)`、`REUSEPORT(15)`、`PASSCRED(16)`、`RCVTIMEO(20)`、`SNDTIMEO(21)`、`BINDTODEVICE(25)`、`ATTACH_FILTER(26，cBPF <= 4096)`、`DETACH_FILTER(27)`、`SNDBUFFORCE(32)`/`RCVBUFFORCE(33)`（需 `CAP_NET_ADMIN`）、`LOCK_FILTER(44)`、`ATTACH_BPF(50，eBPF)`。
  - `SOL_IP(0)`：`IP_TTL(2)`、`HDRINCL(3，RAW)`、`PKTINFO(8)`、`MTU_DISCOVER(10)`、`RECVERR(11，UDP)`、`RECVTTL(12)`、`IP_BIND_ADDRESS_NO_PORT(24)`、`MULTICAST_IF(32)`、`MULTICAST_TTL(33)`、`MULTICAST_LOOP(34)`、`ADD/DROP_MEMBERSHIP(35/36)`、`MCAST_JOIN/LEAVE_GROUP(42/45)`、`MULTICAST_ALL(49)`。
  - `IPPROTO_TCP(6)`：`TCP_NODELAY(1)`、`MAXSEG(2)`、`CORK(3)`、`KEEPIDLE(4)`、`KEEPINTVL(5)`、`KEEPCNT(6)`。
  - `IPPROTO_IPV6(41)`：`IPV6_ADDRFORM(1)`、`IPV6_MULTICAST_IF(17)`、`HOPS(18)`、`LOOP(19)`、`ADD/DROP_MEMBERSHIP(20/21)`、`V6ONLY(26)`、`MULTICAST_ALL(29)`。
  - `SOL_PACKET(263)`：`PACKET_RX_RING(5，需 TPACKET_V3)`、`VERSION(10)`、`RESERVE(12)`。
  - 其余选项返 `-ENOPROTOOPT`。

双栈服务可以用一个监听套接字接收两种地址族的连接。例如，对端使用 `127.0.0.1` 时，双栈监听者最初看到的对端地址为 `::ffff:127.0.0.1`。要把已接纳的连接交给只处理第四版网际协议（Internet Protocol version 4，IPv4）的程序，可设置 `int family = AF_INET` 并调用 `setsockopt(fd, IPPROTO_IPV6, IPV6_ADDRFORM, &family, sizeof(family))`。原连接保持通畅，此后 `getsockname()` 和 `getpeername()` 按 `struct sockaddr_in` 返回地址。尚未连接时返回 `ENOTCONN`，对端是原生第六版网际协议（Internet Protocol version 6，IPv6）地址时返回 `EADDRNOTAVAIL`。

## `getsockopt`

- **编号与原型**：RV64 / LA64 / AArch64 `209`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int getsockopt(int sockfd, int level, int optname, void *optval, socklen_t *optlen);
  ```
- **支持的查询选项**：覆盖上述全部可写选项外，另支持只读查询 **`SO_TYPE(3)`、`SO_ERROR(4，读后清零)`、`SO_PEERCRED(17，12B)`、`SO_ACCEPTCONN(30)`、`SO_PROTOCOL(38)`、`SO_DOMAIN(39)`、`IP_MTU(14)`、`TCP_INFO(11，232 字节)`、`PACKET_STATISTICS(6，读后清零)` 与 `PACKET_HDRLEN(11)`**。其它层或未知选项返 `-ENOPROTOOPT`（TCP 查询外层选项返 `-EOPNOTSUPP`）。
- **套接字身份**：`SO_DOMAIN` 返回地址族，`SO_PROTOCOL` 返回创建时选定的协议编号，两者均为整数，连接与关闭流程不改变它们。对 `AF_PACKET`，用于筛选接收帧的以太类型不属于这个编号。

## `shutdown`

- **编号与原型**：RV64 / LA64 / AArch64 `210`（[net/socket.c](../../net/socket.c)）
  ```c
  int shutdown(int sockfd, int how);
  ```
- **支持范围与限制**：`how` 仅允许 `SHUT_RD(0)`（关闭接收）、`SHUT_WR(1)`（关闭发送/TCP 发 FIN）或 `SHUT_RDWR(2)`（双向半关闭），否则 `-EINVAL`。未连接的 INET 套接字返回 `-ENOTCONN`；`AF_NETLINK`/`AF_PACKET` 返回 `-EOPNOTSUPP`。

## `sendmsg`

- **编号与原型**：RV64 / LA64 / AArch64 `211`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)与 [kernel/syscall/socket_control.c](../../kernel/syscall/socket_control.c)）
  ```c
  ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags);
  ```
- **支持范围与限制**：向量上限 `1024`，控制区 `< 128 KiB`。支持 `AF_UNIX` 随附 `SCM_RIGHTS(1)`（最多 `253` 个 FD）与 `SCM_CREDENTIALS(2)`、`AF_INET` 随附 `IP_PKTINFO(8)` 及 TCP 对有效 `SOL_SOCKET` 控制头的兼容验证；不支持其它控制消息返 `-EINVAL`/`-EOPNOTSUPP`。

## `recvmsg`

- **编号与原型**：RV64 / LA64 / AArch64 `212`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)与 [kernel/syscall/socket_control.c](../../kernel/syscall/socket_control.c)）
  ```c
  ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags);
  ```
- **支持范围与限制**：收包并填充辅助消息：支持 `AF_UNIX` 接收 `SCM_RIGHTS`（受 `MSG_CMSG_CLOEXEC` 置位控制）及 `SCM_CREDENTIALS`（`SO_PASSCRED`）、IPv4 接收 `IP_PKTINFO(8)` / `IP_TTL(2)` / `IP_RECVERR(11)`（在 `MSG_ERRQUEUE` 下出队）及截断标记 `MSG_CTRUNC(0x8)`。

## `accept4`

- **编号与原型**：RV64 / LA64 / AArch64 `242`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags);
  ```
- **支持范围与限制**：接纳连接并在安装新描述符时原子设置 `SOCK_NONBLOCK(00004000)` 与/或 `SOCK_CLOEXEC(02000000)`（其它位返 `-EINVAL`）。

## `recvmmsg`

- **编号与原型**：RV64 / LA64 / AArch64 `243`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int recvmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen,
               int flags, struct __kernel_timespec *timeout);
  ```
- **支持范围与限制**：批量收取至多 `vlen` 条消息并写回各 `msg_len`；支持 `MSG_WAITFORONE(0x10000)`（首条收取成功后续消息自动转非阻塞）与相对单调 `timeout`（可传 `NULL`）。

## `sendmmsg`

- **编号与原型**：RV64 / LA64 / AArch64 `269`（[kernel/syscall/socket.c](../../kernel/syscall/socket.c)）
  ```c
  int sendmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags);
  ```
- **支持范围与限制**：`vlen` 上限截断为 `1024`，逐条发送并回填已发送长度到每项 `msg_len`，返回成功发出条数。
