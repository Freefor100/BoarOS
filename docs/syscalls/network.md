# 通信端点与报文传输

[系统调用总表](../syscalls.md)

调用示例使用 C 库的 `syscall()`。调用者在包含 `<unistd.h>` 和 `<sys/syscall.h>` 后用 `SYS_*` 指定系统调用号，结构体和标志使用各接口对应的用户态头文件。示例中的变量由调用者准备。原始陷入的负错误码经 C 库的 `syscall()` 转换为 −1 并写入 `errno`。内核与 C 库的同名高级包装语义有差别时，在对应条目内单独说明。 [Linux syscall(2)](https://man7.org/linux/man-pages/man2/syscall.2.html)

实现与验证入口见[子系统说明](../modules/kernel-network.md)。该子系统的一项专题测试可用 `make test-socket-protocol-host` 运行。

## socket

`syscall(SYS_socket, AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)`

原始参数依次为 `int domain, int type, int protocol`。

创建 IPv4 字节流套接字。domain 选择地址族，type 选择套接字类型和描述符标志，协议号 0 使用该组合的默认协议。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L283) · [Linux socket(2)](https://man7.org/linux/man-pages/man2/socket.2.html)

## socketpair

`syscall(SYS_socketpair, AF_UNIX, SOCK_STREAM, 0, sv)`

原始参数依次为 `int domain, int type, int protocol, int sv[2]`。

建立一对已经连接的本地字节流套接字，按顺序把两个描述符写入 int sv[2]。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L288) · [Linux socketpair(2)](https://man7.org/linux/man-pages/man2/socketpair.2.html)

## bind

`syscall(SYS_bind, sockfd, addr, addrlen)`

原始参数为 `int, struct sockaddr *, int`。

把本地地址绑定到套接字。addr 指向与该地址族相符的地址结构，addrlen 为结构实际字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L293) · [Linux bind(2)](https://man7.org/linux/man-pages/man2/bind.2.html)

## listen

`syscall(SYS_listen, sockfd, backlog)`

原始参数为 `int, int`。

把面向连接的套接字转换为监听对象，backlog 是待接纳连接的队列请求上限。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux listen(2)](https://man7.org/linux/man-pages/man2/listen.2.html)

## accept

`syscall(SYS_accept, sockfd, addr, &addrlen)`

原始参数为 `int, struct sockaddr *, int *`。

从监听套接字接纳一个连接，返回新的描述符。addr 接收对端地址，addrlen 为输入容量及输出实际长度。地址可省略。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux accept(2)](https://man7.org/linux/man-pages/man2/accept.2.html)

## connect

`syscall(SYS_connect, sockfd, addr, addrlen)`

原始参数为 `int, struct sockaddr *, int`。

连接到 addr 指定的对端，addrlen 为地址字节数。非阻塞 TCP 正在建立连接时可返回 EINPROGRESS，完成后通过套接字状态查询结果。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux connect(2)](https://man7.org/linux/man-pages/man2/connect.2.html)

## getsockname

`syscall(SYS_getsockname, sockfd, addr, &addrlen)`

原始参数为 `int, struct sockaddr *, int *`。

取得套接字的本地地址，addrlen 先给出 addr 的容量，再接收实际长度。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux getsockname(2)](https://man7.org/linux/man-pages/man2/getsockname.2.html)

## getpeername

`syscall(SYS_getpeername, sockfd, addr, &addrlen)`

原始参数为 `int, struct sockaddr *, int *`。

取得已连接套接字的对端地址，缓冲区容量和实际长度通过 addrlen 传递。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux getpeername(2)](https://man7.org/linux/man-pages/man2/getpeername.2.html)

## sendto

`syscall(SYS_sendto, sockfd, buf, len, MSG_DONTWAIT, dest_addr, addrlen)`

原始参数为 `int, void *, size_t, unsigned, struct sockaddr *, int`。

从 buf 发送最多 len 字节。MSG_DONTWAIT 让本次操作以非阻塞方式执行，dest_addr 和 addrlen 为显式目的地址。已连接套接字可按类型省略地址。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux sendto(2)](https://man7.org/linux/man-pages/man2/sendto.2.html)

## recvfrom

`syscall(SYS_recvfrom, sockfd, buf, len, MSG_DONTWAIT, src_addr, &addrlen)`

原始参数为 `int, void *, size_t, unsigned, struct sockaddr *, int *`。

收取最多 len 字节到 buf。src_addr 可接收来源地址，addrlen 是地址容量及实际长度。MSG_DONTWAIT 让空队列立即返回相应错误。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux recvfrom(2)](https://man7.org/linux/man-pages/man2/recvfrom.2.html)

## setsockopt

`syscall(SYS_setsockopt, sockfd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled))`

原始参数为 `int fd, int level, int optname, char *optval, int optlen`。

设置套接字选项。本例发送 int 类型的 enabled，选择本地地址复用。`level` 与 `optname` 共同决定数值类型、单位和适用套接字。BoarOS 的选项范围见[套接字参数表](../modules/kernel-network.md#套接字系统调用与参数范围)。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux setsockopt(2)](https://man7.org/linux/man-pages/man2/setsockopt.2.html)

## getsockopt

`syscall(SYS_getsockopt, sockfd, SOL_SOCKET, SO_ERROR, &error, &size)`

原始参数为 `int fd, int level, int optname, char *optval, int *optlen`。

读取套接字选项。本例取得并清除待报告的套接字错误，error 是 int 输出，size 先给容量再接收实际字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux getsockopt(2)](https://man7.org/linux/man-pages/man2/getsockopt.2.html)

## shutdown

`syscall(SYS_shutdown, sockfd, SHUT_WR)`

原始参数为 `int, int`。

关闭连接的发送方向。SHUT_RD 选择接收方向，SHUT_RDWR 选择两者，套接字描述符仍由 close 释放。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux shutdown(2)](https://man7.org/linux/man-pages/man2/shutdown.2.html)

## sendmsg

`syscall(SYS_sendmsg, sockfd, &msg, MSG_NOSIGNAL)`

原始参数为 `int fd, struct msghdr *msg, unsigned flags`。

`msg` 是用户态 `struct msghdr`。`msg_iov` 指向数据向量，`msg_iovlen` 是元素数。`msg_name` 和 `msg_namelen` 提供可选目的地址及字节数。`msg_control` 和 `msg_controllen` 提供控制区和容量。BoarOS 的本地域套接字支持描述符与凭据传递。MSG_NOSIGNAL 抑制本次断管信号，调用仍返回写入错误或实际字节数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L298) · [Linux sendmsg(2)](https://man7.org/linux/man-pages/man2/sendmsg.2.html)

## recvmsg

`syscall(SYS_recvmsg, sockfd, &msg, MSG_CMSG_CLOEXEC)`

原始参数为 `int fd, struct msghdr *msg, unsigned flags`。

`msg` 为输入输出结构。调用者提供数据向量、来源地址及控制区缓冲，内核写回地址和控制区长度以及 `msg_flags`。本机 IPv4 UDP 可用 `MSG_ERRQUEUE` 读取错误队列。MSG_CMSG_CLOEXEC 使接收到的文件描述符带执行关闭标志。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L298) · [Linux recvmsg(2)](https://man7.org/linux/man-pages/man2/recvmsg.2.html)

## accept4

`syscall(SYS_accept4, sockfd, addr, &addrlen, SOCK_NONBLOCK | SOCK_CLOEXEC)`

原始参数为 `int, struct sockaddr *, int *, int`。

接纳连接并设置新描述符状态。SOCK_NONBLOCK 设置非阻塞，SOCK_CLOEXEC 设置执行关闭，地址参数与 accept 相同。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L303) · [Linux accept4(2)](https://man7.org/linux/man-pages/man2/accept4.2.html)

## recvmmsg

`syscall(SYS_recvmmsg, sockfd, messages, vlen, MSG_DONTWAIT, NULL)`

原始参数为 `int fd, struct mmsghdr *msg, unsigned int vlen, unsigned flags, struct __kernel_timespec *timeout`。

批量接收最多 vlen 条消息，messages 为 mmsghdr 数组。每个 msg_len 接收字节数，系统调用返回完成条数，最后一槽可指向超时结构。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L233) · [Linux recvmmsg(2)](https://man7.org/linux/man-pages/man2/recvmmsg.2.html)

## sendmmsg

`syscall(SYS_sendmmsg, sockfd, messages, vlen, MSG_DONTWAIT)`

原始参数为 `int fd, struct mmsghdr *msg, unsigned int vlen, unsigned flags`。

批量发送 mmsghdr 数组中的最多 vlen 条消息，成功接纳条目逐条写回 msg_len，返回完成条数。 [BoarOS 分派](../../kernel/syscall/dispatch.c#L233) · [Linux sendmmsg(2)](https://man7.org/linux/man-pages/man2/sendmmsg.2.html)
