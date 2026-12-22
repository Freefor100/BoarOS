# rtnetlink 网络接口与路由管理

在 Linux 网络管理体系中，`iproute2` 工具集（如 `ip link`、`ip addr`、`ip route`）并不直接读取内核数据结构，而是通过一种面向数据报的内核-用户态通信套接字——**Netlink**（地址族 `AF_NETLINK`，协议 `NETLINK_ROUTE`，简称 `rtnetlink`）——收发采用 4 字节对齐的**类型-长度-值（Type-Length-Value，TLV）**消息来查询网络接口、IP 地址与路由表。

BoarOS 通过 `NETLINK_ROUTE` 向 `iproute2` 提供接口、地址和路由查询，也支持创建和管理虚拟以太网接口对（Virtual Ethernet Pair，veth）、配置互联网协议第四版（Internet Protocol version 4，IPv4）地址和主路由表。套接字在创建时取得其网络命名空间。进程随后进入另一个网络命名空间时，已经打开的套接字仍访问原来的网络。查询在协议保护内取得状态快照，随后在保护外编码回复。 [多核网络协议栈与套接字](kernel-network.md)

---

## 一、源码组织与架构流程

| 源码路径 | 核心职责 |
| :--- | :--- |
| `net/rtnetlink.h` | 解析请求属性、解析目标命名空间标识、分派网络管理操作，并编码状态快照和确认消息 |
| `net/socket.c` | `AF_NETLINK` 套接字生命周期、端口绑定与自动分配、请求入场校验、协议域快照采样（`route_snapshot`）与精确配额入队（`netlink_send`） |
| `net/net_namespace.c` | 维护命名空间、接口和显式路由的真实状态，执行虚拟接口创建、移动、移除以及地址与路由变更 |

```mermaid
sequenceDiagram
    participant App as 用户态程序（如 ip link / ip route get）
    participant Sock as AF_NETLINK 套接字（net/socket.c）
    participant Proto as 协议服务域（lwIP netif_list）
    participant Enc as 线协议编码器（net/rtnetlink.h）

    App->>Sock: sendmsg() 提交请求（≤ 4096 B，目的端口/组播组须为 0）
    Sock->>Sock: 若未绑定则自动分配端口 ID（优先 TGID，冲突从 0x80000000 递增）
    Sock->>Enc: route_encode() 校验并分派请求
    alt 查询
        Enc->>Proto: route_snapshot() 复制当前命名空间的查询状态
        Proto-->>Enc: 交付快照并释放协议保护
    else 管理操作
        Enc->>Proto: 校验权限与目标命名空间后执行变更
        Proto-->>Enc: 返回变更结果
    end
    Enc-->>Sock: 返回实际编码长度 out.used
    Sock->>Sock: 拷贝至精确大小 socket_packet，释放临时工作区，按真实大小计费入队
    App->>Sock: recvmsg() / poll() 原子接收完整回复数据报
```

---

## 二、套接字语义、绑定与消息复用

`AF_NETLINK` / `NETLINK_ROUTE` 支持 `SOCK_RAW` 与 `SOCK_DGRAM` 两种类型，完全复用内核套接字子系统既有的有界消息队列、`poll`/`epoll`、`recvmsg`、`MSG_PEEK`、`MSG_TRUNC` 与打开文件描述生命周期，并与 POSIX 消息队列异步通知（`mq_notify(SIGEV_THREAD)`）的 32 字节通知凭证（`NETLINK_COOKIE_SIZE = 32`）无缝共存（见[POSIX 消息队列模块](posix-mqueue.md)）。

- **端口绑定（`netlink_bind`）**。同一网络命名空间内，显式绑定的非零端口标识须唯一，冲突返回 `EADDRINUSE`。显式指定 `0` 或在未绑定时发送会触发自动绑定，先尝试当前线程组标识（Thread Group ID，TGID），冲突时从 `0x80000000` 起顺序分配。
- **通信方向限制**：所有内核回复的源地址端口均为 `0`（代表内核），消息头 `nlmsg_pid` 填入接收套接字的本地端口 ID。用户态发送时若指定目标地址，地址族必须为 `AF_NETLINK`（否则 `-EINVAL`），且目标端口与组播组掩码必须为 `0`（不支持用户态互发单播或 Netlink 组播，违者返回 `-EPERM`）；附带控制消息或凭据辅助数据返回 `-EINVAL`。

---

## 三、支持的消息类型与数据导出语义

所有消息头与属性均按 4 字节对齐并清零填充字节，完整回传请求序列号 `nlmsg_seq`。全量遍历（Dump，即请求标志含 `NLM_F_DUMP = 0x300`）的每条回复均携带 `NLM_F_MULTI`（`2`）并以状态 `0` 的 `NLMSG_DONE`（类型 `3`）结尾；单条点查询若请求了 `NLM_F_ACK`（`4`），则在正常回复后追加错误码为 `0` 的 `NLMSG_ERROR`（类型 `2`）。

| 请求类型 | 支持模式与地址族 | 导出的真实内核状态 |
| :--- | :--- | :--- |
| **`RTM_GETLINK`（18）** | 全量 Dump；按接口索引 `ifi_index` 或名称 `IFLA_IFNAME` 点查询<br/>接受 `AF_UNSPEC`、`AF_INET`、`AF_INET6`、`AF_PACKET` | 接口名、接口索引、硬件类型（回环 `772` / 以太网 `1`）、MAC 地址、广播地址、MTU（回环逻辑 `65536`）、标志（`UP`/`RUNNING`/`LOWER_UP`）、运行状态（`operstate`）；内核无流量整形队列（qdisc），通过 Netlink 和设备查询 `ioctl(fd, SIOCGIFTXQLEN, &ifr)` 报告发送队列长度为零，队列类型为 `noqueue`，不伪造统计计数 |
| **`RTM_GETADDR`（22）** | 仅全量 Dump（非 Dump 返回 `NLMSG_ERROR(-EOPNOTSUPP)`）<br/>接受 `AF_UNSPEC`、`AF_INET`、`AF_INET6` | **IPv4**：每个接口的主地址和附加地址、掩码前缀长度、接口标签与非回环广播地址<br/>**IPv6**：最多 5 槽（槽 0 为回环/链路本地地址，槽 1~4 为 2 个静态与 2 个无状态自动配置 SLAAC 地址），导出真实前缀、标志（`tentative`/`dadfailed`/`deprecated`；动态地址不标 `PERMANENT`）及 `IFA_CACHEINFO`（首选/有效寿命与创建/更新时间戳） |
| **`RTM_GETROUTE`（26）** | 全量 Dump（`UNSPEC`/`INET`/`INET6`）+ **IPv4 点查询（`ip route get`）** | **IPv4**：直连子网、本机地址、默认网关和主表中的显式路由<br/>**IPv6**：链路本地与静态地址、直连前缀、默认网关，以及从路由通告学到的前缀和默认路由器 |
| **`RTM_NEWLINK`、`RTM_DELLINK`、`RTM_SETLINK`** | 创建和删除 veth 及其 macvlan 子接口，配置接口属性 | 从任一端删除时同时删除配对接口。接口两端可以放在不同命名空间，目标通过进程标识或命名空间文件描述符指定 |
| **`RTM_NEWADDR`、`RTM_DELADDR`** | IPv4 接口地址 | 添加、替换或删除 IPv4 地址，维护每个地址的子网前缀、作用域与广播地址 |
| **`RTM_NEWROUTE`、`RTM_DELROUTE`** | IPv4 主表中的单路径路由 | 配置目的前缀、出接口或下一跳及路由度量。每个网络命名空间内置 16 条显式路由的位置，加入第 17 条时扩展到 128 条。删除最后一条时归还扩展表 |

> 仅自动配置（A-only）而未标记在链（On-link）的 IPv6 SLAAC 地址只导出 `local /128` 路由，不虚构直连 `/64` 路由；处于试探态（`tentative`）或地址冲突（`dadfailed`）的 IPv6 地址不生成可用路由。

### 同一接口上的多个 IPv4 地址

例如，接口 `veth0` 已有 `10.0.0.2/24`。执行 `ip addr add 10.23.1.2/24 dev veth0` 后，这两个地址都能接收报文，应用也能用 `bind()` 选择其中一个本地地址。发送到 `10.23.1.1` 时，若应用没有指定源地址，内核按目的地址所属的直连子网选择 `10.23.1.2`。地址解析协议（Address Resolution Protocol，ARP）应答中的发送方地址取自对端查询的本地地址。

第一条地址直接保存在接口中。首次追加时才分配地址表，初始容量为 4 项，按需倍增。一个网络命名空间最多容纳 128 个附加地址。单播地址和广播地址各有散列索引，路由选择在缓存未命中时比较前缀长度。地址或路由变更后，后续发送会重新选路。同一子网的后续地址标为次地址，删除该子网主地址时一并移除。其他子网仍可使用。当前接口标签沿用接口名。

`ioctl(fd, SIOCGIFCONF, &ifc)` 逐地址返回记录，而接口统计仍按设备计数。`ioctl(fd, SIOCGIFBRDADDR, &ifr)` 读取主地址的广播地址。设置时，调用者将接口名写入 `ifr.ifr_name`，将地址族和广播地址写入 `ifr.ifr_broadaddr`，再调用 `ioctl(fd, SIOCSIFBRDADDR, &ifr)`。写入要求网络管理权限 `CAP_NET_ADMIN`。

### 通过虚拟以太网切换出口

`ip link add mv0 link veth0 type macvlan mode bridge` 在已有的虚拟以太网接口上创建一个具有独立链路层地址的子接口。内核根据目的链路层地址把单播帧分给相应接口，广播帧和组播帧则需要为各接收者保留独立的报文缓冲区。桥接模式允许同一父接口下的桥接子接口相互直送。省略模式时采用虚拟以太网端口聚合器（Virtual Ethernet Port Aggregator，VEPA）模式，由下层链路转发。当前仅支持在同一网络命名空间的 veth 上创建这两种子接口。删除父接口时一并清理子接口及其接收队列。

一个较大的 IPv4 数据报可能分成多帧。连续发送时，网络线程来不及处理对端队列，队列可能先于内存耗尽。发送路径在协议输出返回后检查对端积压，达到 32 帧时协助处理最多 32 帧。处理沿用虚拟网卡原有的接收、分片重组与套接字投递路径。这样可以在下一次发送前归还队列位置，也避免在分片发送过程中递归进入协议栈。

### IPv4 路由点查询（`ip route get`）规则

查询先匹配本机或回环地址，再比较可用直连和显式路由的前缀长度。显式路由的前缀长度相同时，优先匹配度量较小的路由。没有更具体的匹配时，尝试已配置的默认网关。 如果该目的地址和出接口有仍有效的 IPv4 重定向记录，查询返回临时下一跳 `RTA_GATEWAY`，路由表全量查询继续列出已配置的路由。
- **支持属性**：接受目的地址 `RTA_DST`（1）、源地址 `RTA_SRC`（2，须为本机已配置地址或回环子网地址）、出接口 `RTA_OIF`（4，不存在返回 `-ENODEV`，未就绪返回 `-ENETUNREACH`）与用户标识 `RTA_UID`（25，无策略路由规则，接受但不影响选路）。
- **显式出接口与表分类**：指定 `RTA_OIF` 访问非直连目标时，该接口仍须已配置网关，否则返回 `-ENETUNREACH`（不合成 Linux 的隐式 on-link 路由）。支持 `RTM_F_LOOKUP_TABLE`（`0x1000`）按真实路由归属返回 `local`（255）或 `main`（254）表；普通回复为 `/32` 解析路由，不带 `MULTI`/`DONE`。

---

## 四、快照隔离与有界内存配额

为防止路由查询拖慢数据面或造成内存膨胀，`netlink_send()` 在资源管理上遵循三项约束：

1. **查询快照**。在协议域内一次复制套接字所属命名空间的接口和相应路由。连续查询可以共用快照，同一数据报内发生管理操作后重新采样。接口快照上限为 16 个。回复队列只保存编码结果。
2. **显式上限、绝不静默截断**：单次请求上限 **`4096 B`**（超限返回 `-EMSGSIZE`），单次编码工作区上限 **`ROUTE_RESPONSE_MAX = 16384 B`**（接口数或回复超出上限直接返回 `-ENOBUFS`，绝不输出残缺却看似成功的 Dump）。
3. **精确计费与原子交付**：单条短管理请求用 128 字节的局部缓冲区编码确认消息，查询和复合请求按需分配回复工作区。编码完成后，内核按实际回复长度分配 `socket_packet`，复制内容并归还工作区，随后按真实包体积向 `socket->record_memory` 计费（受 `socket->rx_limit` 约束，且与 POSIX MQ 通知配额独立）。一次发送产生的全部回复消息（含 `MULTI` 与 `DONE`）以单个数据报原子入队，避免多进程并发共享同一套接字时消息交错；关闭套接字时逐包按实际大小归还配额。

---

<details>
<summary>展开查看：错误处理契约与定向验证入口</summary>

### 严格拒绝与错误处理契约

| 场景 | 返回错误或处理方式 |
| :--- | :--- |
| 请求尾部不足完整 16 字节 `nlmsghdr` 或 `nlmsg_len` 越界 | 按 Netlink 分帧规范丢弃畸形尾部 |
| 请求体短于最小载荷或 `rtattr` 长度/填充非法 | `NLMSG_ERROR(-EINVAL)`（回显原请求头与原载荷） |
| 未知消息类型、非 IPv4 配置、策略路由及其他未提供的控制操作 | `NLMSG_ERROR` 携带相应错误码 |
| 管理操作时，创建套接字或提交请求的进程缺少 `CAP_NET_ADMIN` | `NLMSG_ERROR(-EPERM)` |
| 非 Dump `RTM_GETLINK` 未命中接口 / 点查询 `RTA_OIF` 不存在 | `NLMSG_ERROR(-ENODEV)` |
| IPv4 点查询携带非零 `IIF`、`MARK`、`TOS`、额外表/标志、多播/广播目的、未知属性，或发起 IPv6 点查询 | `NLMSG_ERROR(-EOPNOTSUPP)`（绝不静默忽略未知选择器） |
| IPv4 点查询无可达路径或源地址不属于本机 | `NLMSG_ERROR(-ENETUNREACH)` |
| `shutdown(2)` 用于 `AF_NETLINK` 套接字 | `-EOPNOTSUPP` |

### 定向验证入口

- **宿主全链路测试（4 KiB 与 16 KiB 页配置）**：
  - `sh tests/host/rtnetlink.sh`（覆盖 FD/OFD/套接字/堆所有权、绑定冲突、三类 Dump、序列号、`MULTI`/`DONE`、点查询与选择器拒绝、ACK/错误回显、截断、接收配额与混合 MQ 关闭）
  - `FILE_IO_HOST_SHIFTS='12 14' sh tests/host/netlink-notify.sh`
- **客机与真实 `iproute2` 验证**：
  - `tests/userland/rtnetlink.py` 可载入静态 `iproute2`。消费者用原版 `ip` 创建接口对，把一端移动到子进程的网络命名空间，配置地址和路由。两个命名空间绑定相同端口，分别以传输控制协议（Transmission Control Protocol，TCP）和用户数据报协议（User Datagram Protocol，UDP）完成通信，再检查删除一端会撤销配对接口。

</details>
