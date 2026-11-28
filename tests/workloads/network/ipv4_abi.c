#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "ipv4-abi:%d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
#define ERROR(call, expected) do { errno = 0; CHECK((call) == -1 && errno == (expected)); } while (0)
static const void *const bad = (void *)(uintptr_t)-1;
static size_t page_size;

/* Linux IPv4 error-queue wire layout, also used with the musl-only sysroot. */
struct sock_extended_err {
    uint32_t ee_errno;
    uint8_t ee_origin, ee_type, ee_code, ee_pad;
    uint32_t ee_info, ee_data;
};
enum { SO_EE_ORIGIN_LOCAL = 1, SO_EE_ORIGIN_ICMP = 2 };

static int opt_set(int fd, int level, int option, const void *value, socklen_t size)
{ return (int)syscall(SYS_setsockopt, fd, level, option, value, size); }
static int opt_get(int fd, int level, int option, void *value, socklen_t *size)
{ return (int)syscall(SYS_getsockopt, fd, level, option, value, size); }
static int integer(int fd, int level, int option)
{
    int value = -99;
    socklen_t size = sizeof(value);
    CHECK(!opt_get(fd, level, option, &value, &size) && size == sizeof(value));
    return value;
}
static unsigned char *guarded(void)
{
    unsigned char *p = mmap(NULL, page_size * 2, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED && !mprotect(p + page_size, page_size, PROT_NONE));
    return p;
}
static void loopback_up(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(!ioctl(fd, SIOCGIFFLAGS, &interface));
    if (!(interface.ifr_flags & IFF_UP)) {
        interface.ifr_flags |= IFF_UP;
        CHECK(!ioctl(fd, SIOCSIFFLAGS, &interface));
    }
    CHECK(!close(fd));
}

static void udp_fionread(int family)
{
    int receiver = socket(family, SOCK_DGRAM, 0);
    int sender = socket(family, SOCK_DGRAM, 0);
    CHECK(receiver >= 0 && sender >= 0);
    union {
        struct sockaddr generic;
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
    } address = {0};
    socklen_t size;
    if (family == AF_INET) {
        address.v4.sin_family = AF_INET;
        address.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        size = sizeof(address.v4);
    } else {
        address.v6.sin6_family = AF_INET6;
        address.v6.sin6_addr = in6addr_loopback;
        size = sizeof(address.v6);
    }
    CHECK(!bind(receiver, &address.generic, size));
    CHECK(!getsockname(receiver, &address.generic, &size));
    CHECK(!connect(sender, &address.generic, size));

    int length = -1;
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 0);
    CHECK(send(sender, "one", 3, 0) == 3);
    CHECK(send(sender, "", 0, 0) == 0);
    CHECK(send(sender, "second", 6, 0) == 6);
    struct pollfd ready = {.fd = receiver, .events = POLLIN};
    CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
    ERROR(ioctl(receiver, FIONREAD, bad), EFAULT);
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 3);
    char data[8];
    CHECK(recv(receiver, data, 1, MSG_PEEK) == 1 && data[0] == 'o');
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 3);
    CHECK(recv(receiver, data, sizeof(data), 0) == 3 && !memcmp(data, "one", 3));
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 0);
    CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
    CHECK(recv(receiver, data, sizeof(data), 0) == 0);
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 6);
    CHECK(recv(receiver, data, sizeof(data), 0) == 6 && !memcmp(data, "second", 6));
    CHECK(!ioctl(receiver, FIONREAD, &length) && length == 0);
    CHECK(!close(sender) && !close(receiver));
}

static void receive_buffer_force(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    int value = 1 << 20;
    CHECK(!opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, sizeof(value)));
    CHECK(integer(fd, SOL_SOCKET, SO_RCVBUF) == value * 2);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t address_size = sizeof(address);
    CHECK(!bind(fd, (struct sockaddr *)&address, address_size));
    CHECK(!getsockname(fd, (struct sockaddr *)&address, &address_size));
    int sender = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sender >= 0 && !connect(sender, (struct sockaddr *)&address, address_size));
    /* Before the first read, queue more payload than the ordinary BoarOS limit. */
    static unsigned char payload[9000];
    for (unsigned i = 0; i < 12; ++i) {
        payload[0] = i;
        CHECK(send(sender, payload, sizeof(payload), 0) == sizeof(payload));
    }
    for (unsigned i = 0; i < 12; ++i) {
        CHECK(recv(fd, payload, sizeof(payload), MSG_DONTWAIT) == sizeof(payload));
        CHECK(payload[0] == i);
    }
    CHECK(!close(sender));
    socklen_t size = sizeof(value);
    ERROR(opt_get(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, &size), ENOPROTOOPT);
    value = INT_MAX;
    CHECK(!opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, sizeof(value)));
    CHECK(integer(fd, SOL_SOCKET, SO_RCVBUF) == INT_MAX - 1);
    value = 1;
    CHECK(!opt_set(fd, SOL_SOCKET, SO_RCVBUF, &value, sizeof(value)));
    int minimum = integer(fd, SOL_SOCKET, SO_RCVBUF);
    value = -1;
    CHECK(!opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, sizeof(value)));
    CHECK(integer(fd, SOL_SOCKET, SO_RCVBUF) == minimum);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct { uint32_t version; int32_t pid; } header = {.version = 0x20080522U};
        struct { uint32_t effective, permitted, inheritable; } data[2];
        CHECK(!syscall(SYS_capget, &header, data));
        data[0].effective &= ~(1U << 12); /* CAP_NET_ADMIN */
        CHECK(!syscall(SYS_capset, &header, data));
        ERROR(opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, 3), EINVAL);
        ERROR(opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, bad, sizeof(value)), EFAULT);
        ERROR(opt_set(fd, SOL_SOCKET, SO_RCVBUFFORCE, &value, sizeof(value)), EPERM);
        CHECK(integer(fd, SOL_SOCKET, SO_RCVBUF) == minimum);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(fd));
}

static void scalar_options(void)
{
    for (unsigned kind = 0; kind < 3; kind++) {
        int fd = socket(AF_INET, kind == 0 ? SOCK_DGRAM : kind == 1 ? SOCK_STREAM : SOCK_RAW,
            kind == 2 ? IPPROTO_ICMP : 0);
        CHECK(fd >= 0);
        CHECK(integer(fd, SOL_SOCKET, SO_BROADCAST) == 0);
        int value = -7;
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BROADCAST, &value, sizeof(value)));
        CHECK(integer(fd, SOL_SOCKET, SO_BROADCAST) == 1);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BROADCAST, &value, 3), EINVAL);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BROADCAST, bad, 4), EFAULT);
        socklen_t size = 0;
        CHECK(!opt_get(fd, SOL_SOCKET, SO_BROADCAST, (void *)bad, &size) && !size);
        unsigned char bytes[8];
        memset(bytes, 0xa5, sizeof(bytes)); size = 2;
        CHECK(!opt_get(fd, SOL_SOCKET, SO_BROADCAST, bytes, &size) && size == 2);
        CHECK(bytes[0] == 1 && bytes[1] == 0 && bytes[2] == 0xa5);

        int default_ttl = integer(fd, IPPROTO_IP, IP_TTL);
        CHECK(default_ttl == 64);
        value = 37;
        CHECK(!opt_set(fd, IPPROTO_IP, IP_TTL, &value, 4));
        CHECK(integer(fd, IPPROTO_IP, IP_TTL) == value);
        for (unsigned length = 1; length <= 3; length++) {
            memset(bytes, 0xa5, sizeof(bytes)); size = length;
            CHECK(!opt_get(fd, IPPROTO_IP, IP_TTL, bytes, &size) && size == 1);
            CHECK(bytes[0] == 37 && bytes[1] == 0xa5);
        }
        value = 0; ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, &value, 4), EINVAL);
        value = 256; ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, &value, 4), EINVAL);
        value = -2; ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, &value, 4), EINVAL);
        ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, bad, 0), EINVAL);
        ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, bad, 1), EFAULT);
        unsigned char *p = guarded();
        p[page_size - 1] = 21;
        CHECK(!opt_set(fd, IPPROTO_IP, IP_TTL, p + page_size - 1, 3));
        CHECK(integer(fd, IPPROTO_IP, IP_TTL) == 21);
        ERROR(opt_set(fd, IPPROTO_IP, IP_TTL, p + page_size - 1, 4), EFAULT);
        value = -1;
        CHECK(!opt_set(fd, IPPROTO_IP, IP_TTL, &value, 4));
        CHECK(integer(fd, IPPROTO_IP, IP_TTL) == default_ttl);

        /* SOL_SOCKET copies the value first; SOL_IP publishes its length first. */
        socklen_t *readonly = (void *)p;
        *readonly = 4;
        CHECK(!mprotect(p, page_size, PROT_READ));
        value = 99;
        ERROR(opt_get(fd, SOL_SOCKET, SO_BROADCAST, &value, readonly), EFAULT);
        CHECK(value == 1);
        value = 99;
        ERROR(opt_get(fd, IPPROTO_IP, IP_TTL, &value, readonly), EFAULT);
        CHECK(value == 99);
        size = 3;
        ERROR(opt_get(fd, IPPROTO_IP, IP_TTL, (void *)bad, &size), EFAULT);
        CHECK(size == 1);
        CHECK(!munmap(p, page_size * 2));

        if (kind == 1) {
            value = 9;
            ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_TTL, &value, 4), EINVAL);
        } else {
            CHECK(integer(fd, IPPROTO_IP, IP_MULTICAST_TTL) == 1);
            value = 0;
            CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_TTL, &value, 4));
            CHECK(integer(fd, IPPROTO_IP, IP_MULTICAST_TTL) == 0);
            value = 255;
            CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_TTL, &value, 1));
            CHECK(integer(fd, IPPROTO_IP, IP_MULTICAST_TTL) == 255);
            value = -1;
            CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_TTL, &value, 4));
            CHECK(integer(fd, IPPROTO_IP, IP_MULTICAST_TTL) == 1);
            value = 256;
            ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_TTL, &value, 4), EINVAL);
        }
        CHECK(!close(fd));
    }
    puts("IPV4 ABI PASS scalar-options");
}

static void device_options(void)
{
    for (unsigned family = 0; family < 2; family++) {
        int fd = socket(family ? AF_INET6 : AF_INET, SOCK_DGRAM, 0);
        CHECK(fd >= 0);
        char name[20];
        socklen_t size = 16;
        CHECK(!opt_get(fd, SOL_SOCKET, SO_BINDTODEVICE, (void *)bad, &size) && !size);
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, NULL, 0));
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 2));
        memset(name, 0xa5, sizeof(name)); size = 15;
        ERROR(opt_get(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &size), EINVAL);
        CHECK(size == 15 && (unsigned char)name[0] == 0xa5);
        size = sizeof(name);
        CHECK(!opt_get(fd, SOL_SOCKET, SO_BINDTODEVICE, name, &size));
        CHECK(size == 3 && !strcmp(name, "lo") && (unsigned char)name[3] == 0xa5);
        size = 16;
        ERROR(opt_get(fd, SOL_SOCKET, SO_BINDTODEVICE, (void *)bad, &size), EFAULT);
        CHECK(size == 16);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, "boar-missing", 13), ENODEV);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, bad, 1), EFAULT);
        unsigned char *p = guarded();
        unsigned char *tail = p + page_size - 15;
        memset(tail, 0, 15); memcpy(tail, "lo", 2);
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, tail, 16));
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, p + page_size - 1, 15), EFAULT);
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, bad, 0));
        size = 0;
        CHECK(!opt_get(fd, SOL_SOCKET, SO_BINDTODEVICE, NULL, &size) && !size);
        CHECK(!munmap(p, page_size * 2) && !close(fd));
    }
    puts("IPV4 ABI PASS device-options");
}

static void multicast_interface(void)
{
    unsigned lo = if_nametoindex("lo");
    CHECK(lo);
    uint32_t address = htonl(INADDR_LOOPBACK), zero = 0;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0);
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &address, 4));
    uint32_t output = 0; socklen_t size = 4;
    CHECK(!opt_get(fd, IPPROTO_IP, IP_MULTICAST_IF, &output, &size));
    CHECK(size == 4 && output == address);
    struct ip_mreq request = {.imr_multiaddr = {htonl(0xfefefefe)}, .imr_interface = {address}};
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &request, sizeof(request)));
    struct ip_mreqn indexed = {.imr_ifindex = (int)lo};
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &indexed, sizeof(indexed)));
    output = 1; size = 4;
    CHECK(!opt_get(fd, IPPROTO_IP, IP_MULTICAST_IF, &output, &size) && !output);
    indexed.imr_address.s_addr = address;
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &indexed, sizeof(indexed)));
    indexed.imr_ifindex = INT_MAX;
    ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &indexed, sizeof(indexed)), EADDRNOTAVAIL);
    ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, bad, 3), EINVAL);
    ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, bad, 4), EFAULT);
    unsigned char *p = guarded();
    memcpy(p + page_size - 4, &address, 4);
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, p + page_size - 4, 7));
    ERROR(opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, p + page_size - 4, 8), EFAULT);
    size = 2; output = 0xa5a5a5a5;
    CHECK(!opt_get(fd, IPPROTO_IP, IP_MULTICAST_IF, &output, &size) && size == 2);
    CHECK(!memcmp(&output, &address, 2) && ((unsigned char *)&output)[2] == 0xa5);
    size = 2;
    ERROR(opt_get(fd, IPPROTO_IP, IP_MULTICAST_IF, (void *)bad, &size), EFAULT);
    CHECK(size == 2);
    uint32_t alias = htonl(UINT32_C(0x7f000002));
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &alias, sizeof(alias)));
    struct sockaddr_in group = {.sin_family = AF_INET, .sin_port = htons(23456),
        .sin_addr = {htonl(UINT32_C(0xef010101))}};
    CHECK(sendto(fd, "alias", 5, MSG_DONTWAIT, (void *)&group, sizeof(group)) == 5);
    indexed.imr_ifindex = (int)lo;
    indexed.imr_address.s_addr = htonl(UINT32_C(0x0ac80009));
    int raw = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP); CHECK(raw >= 0);
    const int senders[] = {fd, raw};
    for (unsigned i = 0; i < sizeof(senders) / sizeof(senders[0]); i++) {
        /* Indexed selection retains the requested address, but send must
         * resolve it as local before publishing any packet. */
        CHECK(!opt_set(senders[i], IPPROTO_IP, IP_MULTICAST_IF, &indexed, sizeof(indexed)));
        ERROR(sendto(senders[i], "alias", 5, MSG_DONTWAIT, (void *)&group, sizeof(group)), ENETUNREACH);
    }
    CHECK(!close(raw));
    CHECK(!opt_set(fd, IPPROTO_IP, IP_MULTICAST_IF, &zero, 4));
    int tcp = socket(AF_INET, SOCK_STREAM, 0); CHECK(tcp >= 0);
    ERROR(opt_set(tcp, IPPROTO_IP, IP_MULTICAST_IF, &zero, 4), EINVAL);
    CHECK(!close(tcp) && !munmap(p, page_size * 2) && !close(fd));
    puts("IPV4 ABI PASS multicast-interface");
}

static uint16_t checksum(const void *data, size_t size)
{
    const unsigned char *bytes = data;
    uint32_t sum = 0;
    for (; size >= 2; size -= 2, bytes += 2) sum += ((unsigned)bytes[0] << 8) | bytes[1];
    if (size) sum += (unsigned)bytes[0] << 8;
    while (sum >> 16) sum = (sum & 65535) + (sum >> 16);
    return htons((uint16_t)~sum);
}
static void raw_boundaries(void)
{
    ERROR(socket(AF_INET, SOCK_RAW, 0), EPROTONOSUPPORT);
    ERROR(socket(AF_INET, SOCK_RAW, -1), EINVAL);
    ERROR(socket(AF_INET, SOCK_RAW, 263), EINVAL);
    int fd = socket(AF_INET, SOCK_RAW | SOCK_NONBLOCK | SOCK_CLOEXEC, IPPROTO_ICMP);
    CHECK(fd >= 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK) && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    unsigned char request[24] = {8, 0};
    uint16_t id = htons((uint16_t)getpid()), sequence = htons(7), sum;
    memcpy(request + 4, &id, 2); memcpy(request + 6, &sequence, 2);
    for (unsigned i = 8; i < sizeof(request); i++) request[i] = (unsigned char)(i * 7);
    sum = checksum(request, sizeof(request)); memcpy(request + 2, &sum, 2);
    ERROR(send(fd, request, sizeof(request), 0), EDESTADDRREQ);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    CHECK(!bind(fd, (void *)&address, sizeof(address)));
    struct sockaddr_in local = {0}; socklen_t size = sizeof(local);
    CHECK(!getsockname(fd, (void *)&local, &size));
    CHECK(local.sin_family == AF_INET && local.sin_addr.s_addr == address.sin_addr.s_addr &&
        local.sin_port == htons(IPPROTO_ICMP));
    unsigned char *large = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(large != MAP_FAILED);
    ERROR(sendto(fd, large, 65536, 0, (void *)&address, sizeof(address)), EMSGSIZE);
    ERROR(syscall(SYS_sendto, fd, bad, sizeof(request), 0, &address, sizeof(address)), EFAULT);
    CHECK(sendto(fd, request, sizeof(request), 0, (void *)&address, sizeof(address)) == (ssize_t)sizeof(request));
    unsigned char packet[128];
    int reply = 0;
    for (unsigned n = 0; n < 4 && !reply; n++) {
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        CHECK(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
        ssize_t full = recv(fd, packet, 1, MSG_PEEK | MSG_TRUNC);
        CHECK(full >= (ssize_t)(20 + sizeof(request)));
        struct iovec iov = {packet, 1};
        struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
        CHECK(recvmsg(fd, &message, MSG_PEEK) == 1 && (message.msg_flags & MSG_TRUNC));
        struct sockaddr_in peer = {0}; size = sizeof(peer);
        ssize_t received = recvfrom(fd, packet, sizeof(packet), 0, (void *)&peer, &size);
        CHECK(received == full && size == sizeof(peer) && peer.sin_family == AF_INET &&
            peer.sin_addr.s_addr == address.sin_addr.s_addr && !peer.sin_port);
        unsigned header = (packet[0] & 15) * 4;
        CHECK((packet[0] >> 4) == 4 && header >= 20 && received == (ssize_t)(header + sizeof(request)));
        if (packet[header] == 0 && !memcmp(packet + header + 4, request + 4, sizeof(request) - 4)) {
            CHECK(checksum(packet + header, (size_t)received - header) == 0);
            reply = 1;
        }
    }
    CHECK(reply && !munmap(large, 65536) && !close(fd));
    puts("IPV4 ABI PASS raw-boundaries");
}

static void permissions(void)
{
    fflush(NULL);
    pid_t child = fork(); CHECK(child >= 0);
    if (!child) {
        /* Native capability v3 layout; standalone musl has no Linux headers. */
        struct { uint32_t version; int32_t pid; } header = {.version = 0x20080522U};
        struct { uint32_t effective, permitted, inheritable; } data[2];
        CHECK(!syscall(SYS_capget, &header, data));
        data[0].effective &= ~(1U << 13); /* CAP_NET_RAW */
        CHECK(!syscall(SYS_capset, &header, data));
        ERROR(socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), EPERM);
        ERROR(socket(AF_INET, SOCK_RAW, 0), EPROTONOSUPPORT);
        ERROR(socket(AF_INET, SOCK_RAW, -1), EINVAL);
        ERROR(socket(AF_INET, SOCK_RAW | 0x100, IPPROTO_ICMP), EINVAL);
        int fd = socket(AF_INET, SOCK_DGRAM, 0); CHECK(fd >= 0);
        CHECK(!opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3));
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3), EPERM);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, NULL, 0), EPERM);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, "boar-missing", 13), ENODEV);
        ERROR(opt_set(fd, SOL_SOCKET, SO_BINDTODEVICE, bad, 1), EFAULT);
        CHECK(!close(fd));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("IPV4 ABI PASS permissions");
}

static void tcp_message_options(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0 && integer(listener, SOL_SOCKET, SO_OOBINLINE) == 0);
    int option = 1;
    CHECK(!opt_set(listener, SOL_SOCKET, SO_OOBINLINE, &option, sizeof(option)));
    CHECK(integer(listener, SOL_SOCKET, SO_OOBINLINE) == 1);
    socklen_t size = sizeof(option);
    ERROR(opt_get(listener, SOL_SOCKET, SO_OOBINLINE, NULL, &size), EFAULT);
    ERROR(opt_get(listener, 500, SO_OOBINLINE, &option, NULL), EOPNOTSUPP);
    ERROR(opt_get(listener, IPPROTO_UDP, SO_OOBINLINE, &option, &size), EOPNOTSUPP);
    ERROR(opt_get(listener, IPPROTO_IP, -1, &option, &size), ENOPROTOOPT);

    struct sockaddr_in address = {.sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    size = sizeof(address);
    CHECK(!bind(listener, (struct sockaddr *)&address, size) && !listen(listener, 1));
    CHECK(!getsockname(listener, (struct sockaddr *)&address, &size));
    int receive_buffer = 1 << 20;
    CHECK(!opt_set(listener, SOL_SOCKET, SO_RCVBUFFORCE, &receive_buffer, sizeof(receive_buffer)));
    int sender = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(sender >= 0 && !connect(sender, (struct sockaddr *)&address, size));
    int receiver = accept(listener, NULL, NULL);
    CHECK(receiver >= 0 && integer(receiver, SOL_SOCKET, SO_OOBINLINE) == 1);
    CHECK(integer(receiver, SOL_SOCKET, SO_RCVBUF) == receive_buffer * 2);

    char byte = 'x';
    struct iovec data = {&byte, 1};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1,
        .msg_name = &address, .msg_namelen = (socklen_t)-1};
    ERROR(recvmsg(receiver, &message, MSG_OOB), EINVAL);
    message.msg_name = NULL;
    message.msg_namelen = 0;
    ERROR(recvmsg(receiver, &message, MSG_OOB), EINVAL);
    ERROR(recvmsg(listener, &message, MSG_OOB), ENOTCONN);
    ERROR(recvmsg(receiver, &message, MSG_ERRQUEUE), EAGAIN);
    union {
        struct cmsghdr alignment;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    message.msg_control = control.bytes;
    message.msg_controllen = sizeof(control.bytes);
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int)) - sizeof(struct cmsghdr);
    ERROR(sendmsg(sender, &message, 0), EINVAL);
    header->cmsg_len = CMSG_LEN(sizeof(int));
    int ignored_descriptor = -1;
    memcpy(CMSG_DATA(header), &ignored_descriptor, sizeof(ignored_descriptor));
    CHECK(sendmsg(sender, &message, 0) == 1);
    byte = 0;
    memset(control.bytes, 0, sizeof(control.bytes));
    CHECK(recvmsg(receiver, &message, 0) == 1 && byte == 'x' && !message.msg_controllen);
    CHECK(!close(receiver) && !close(sender) && !close(listener));
    puts("IPV4 ABI PASS tcp-message-options");
}

static void udp_send_to_closed_port(int fd, const struct sockaddr_in *address)
{
    struct pollfd watch = {.fd = fd};
    CHECK(sendto(fd, "quote", 5, 0, (const struct sockaddr *)address, sizeof(*address)) == 5);
    CHECK(poll(&watch, 1, 1000) == 1 && watch.revents == POLLERR);
}

static void udp_error_queue_overflow(int fd, const struct sockaddr_in *destination)
{
    int capacity = 4096;
    CHECK(!opt_set(fd, SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)));
    for (unsigned int i = 0; i < 128; i++) {
        CHECK(sendto(fd, &i, sizeof(i), 0, (const struct sockaddr *)destination,
            sizeof(*destination)) == sizeof(i));
        int error = 0;
        for (unsigned int retry = 0; retry < 4096 && !error; retry++) {
            error = integer(fd, SOL_SOCKET, SO_ERROR);
            if (!error) sched_yield();
        }
        CHECK(error == ECONNREFUSED);
    }
    unsigned int data, count = 0;
    struct iovec iov = {&data, sizeof(data)};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    ssize_t result;
    int pending = 0;
    while ((result = recvmsg(fd, &message, MSG_ERRQUEUE)) >= 0) {
        if (count) CHECK(pending == ECONNREFUSED);
        CHECK(result == sizeof(data) && data == count++ &&
            message.msg_flags == (MSG_ERRQUEUE | MSG_CTRUNC));
        pending = integer(fd, SOL_SOCKET, SO_ERROR);
    }
    CHECK(result == -1 && errno == EAGAIN && count > 1 && count < 128 && !pending);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == 0);
}

struct udp_error_toggle {
    pthread_barrier_t start;
    int fd;
};

static void *toggle_udp_error_queue(void *arg)
{
    struct udp_error_toggle *context = arg;
    int enabled = 1;
    CHECK(!opt_set(context->fd, SOL_IP, IP_RECVERR, &enabled, sizeof(enabled)));
    int started = pthread_barrier_wait(&context->start);
    CHECK(started == 0 || started == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned int i = 0; i < 128; i++) {
        char data[5];
        struct iovec iov = {data, sizeof(data)};
        struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
        ssize_t size = recvmsg(context->fd, &message, MSG_ERRQUEUE);
        CHECK((size == sizeof(data) && !memcmp(data, "quote", sizeof(data))) ||
            (size == -1 && errno == EAGAIN));
        CHECK(!opt_set(context->fd, SOL_IP, IP_RECVERR, NULL, 0));
        int error = integer(context->fd, SOL_SOCKET, SO_ERROR);
        CHECK(!error || error == ECONNREFUSED);
        CHECK(!opt_set(context->fd, SOL_IP, IP_RECVERR, &enabled, sizeof(enabled)));
    }
    return NULL;
}

static void udp_error_queue_race(int fd, const struct sockaddr_in *destination)
{
    struct udp_error_toggle context = {.fd = fd};
    pthread_t worker;
    CHECK(!pthread_barrier_init(&context.start, NULL, 2));
    CHECK(!pthread_create(&worker, NULL, toggle_udp_error_queue, &context));
    int started = pthread_barrier_wait(&context.start);
    CHECK(started == 0 || started == PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned int i = 0; i < 128; i++) {
        ssize_t sent = sendto(fd, "quote", 5, 0, (const struct sockaddr *)destination, sizeof(*destination));
        CHECK(sent == 5 || (sent == -1 && errno == ECONNREFUSED));
    }
    CHECK(!pthread_join(worker, NULL) && !pthread_barrier_destroy(&context.start));
    CHECK(!opt_set(fd, SOL_IP, IP_RECVERR, NULL, 0));
    struct msghdr empty = {0};
    ERROR(recvmsg(fd, &empty, MSG_ERRQUEUE), EAGAIN);
    int error = integer(fd, SOL_SOCKET, SO_ERROR);
    CHECK(!error || error == ECONNREFUSED);
}

static void udp_error_queue(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    int reservation = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0 && reservation >= 0);
    struct sockaddr_in destination = {.sin_family = AF_INET,
        .sin_addr.s_addr = htonl(0x7f000002)};
    socklen_t size = sizeof(destination);
    CHECK(!bind(reservation, (struct sockaddr *)&destination, size));
    CHECK(!getsockname(reservation, (struct sockaddr *)&destination, &size));
    CHECK(!close(reservation));

    struct sockaddr_in original;
    char data[5];
    struct iovec iov[] = {{data, 1}, {data + 1, 2}};
    union {
        struct cmsghdr alignment;
        unsigned char bytes[128];
    } control;
    struct msghdr message = {.msg_iov = iov, .msg_iovlen = 2};
    CHECK(integer(fd, SOL_IP, IP_RECVERR) == 0);
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EAGAIN);
    unsigned char enabled = 1;
    CHECK(!opt_set(fd, SOL_IP, IP_RECVERR, &enabled, sizeof(enabled)));
    CHECK(integer(fd, SOL_IP, IP_RECVERR) == 1);
    udp_send_to_closed_port(fd, &destination);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == ECONNREFUSED);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == 0);
    struct pollfd watch = {.fd = fd};
    CHECK(poll(&watch, 1, 0) == 1 && watch.revents == POLLERR);

    message.msg_name = &original;
    message.msg_namelen = sizeof(original);
    message.msg_control = control.bytes;
    message.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(fd, &message, MSG_ERRQUEUE | MSG_PEEK | MSG_TRUNC) == 3);
    CHECK(!memcmp(data, "quo", 3) && message.msg_flags == (MSG_ERRQUEUE | MSG_TRUNC));
    CHECK(message.msg_namelen == sizeof(original) && original.sin_family == AF_INET &&
        original.sin_port == destination.sin_port && original.sin_addr.s_addr == destination.sin_addr.s_addr);
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    CHECK(header && header->cmsg_level == SOL_IP && header->cmsg_type == IP_RECVERR &&
        header->cmsg_len == CMSG_LEN(sizeof(struct sock_extended_err) + sizeof(struct sockaddr_in)) &&
        !CMSG_NXTHDR(&message, header));
    const struct sock_extended_err *error = (const void *)CMSG_DATA(header);
    const struct sockaddr_in *offender = (const void *)(error + 1);
    CHECK(error->ee_errno == ECONNREFUSED && error->ee_origin == SO_EE_ORIGIN_ICMP &&
        error->ee_type == 3 && error->ee_code == 3 && !error->ee_info && !error->ee_data);
    CHECK(offender->sin_family == AF_INET && !offender->sin_port &&
        offender->sin_addr.s_addr == destination.sin_addr.s_addr);
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EAGAIN);

    udp_send_to_closed_port(fd, &destination);
    iov[0].iov_base = (void *)1;
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EFAULT);
    iov[0].iov_base = data;
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EAGAIN);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == 0);

    udp_send_to_closed_port(fd, &destination);
    size = sizeof(original);
    CHECK(recvfrom(fd, data, sizeof(data), MSG_ERRQUEUE, (struct sockaddr *)&original, &size) == 5);
    CHECK(size == sizeof(original) && original.sin_port == destination.sin_port && !memcmp(data, "quote", 5));

    static char oversized[65536];
    udp_send_to_closed_port(fd, &destination);
    struct sockaddr_in invalid = destination;
    invalid.sin_port = 0;
    ERROR(sendto(fd, data, 1, 0, (struct sockaddr *)&invalid, sizeof(invalid)), EINVAL);
    ERROR(send(fd, data, 1, 0), EDESTADDRREQ);
    ERROR(sendto(fd, oversized, 65508, 0, (struct sockaddr *)&destination, sizeof(destination)), EMSGSIZE);
    ERROR(sendto(fd, oversized, sizeof(oversized), 0, (struct sockaddr *)&destination, sizeof(destination)), EMSGSIZE);
    ERROR(sendto(fd, (void *)1, 1, 0, (struct sockaddr *)&destination, sizeof(destination)), ECONNREFUSED);
    size = sizeof(original);
    CHECK(recvfrom(fd, data, sizeof(data), MSG_ERRQUEUE, (struct sockaddr *)&original, &size) == 5);
    message.msg_controllen = sizeof(control.bytes);
    CHECK(recvmsg(fd, &message, MSG_ERRQUEUE) == 0 && message.msg_flags == MSG_ERRQUEUE);
    header = CMSG_FIRSTHDR(&message);
    CHECK(header && header->cmsg_level == SOL_IP && header->cmsg_type == IP_RECVERR);
    error = (const void *)CMSG_DATA(header);
    offender = (const void *)(error + 1);
    CHECK(error->ee_errno == EMSGSIZE && error->ee_origin == SO_EE_ORIGIN_LOCAL &&
        !error->ee_type && !error->ee_code && error->ee_info == 65535 && !error->ee_data);
    CHECK(original.sin_family == AF_INET && !original.sin_port && original.sin_addr.s_addr == destination.sin_addr.s_addr &&
        offender->sin_family == AF_UNSPEC);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == 0);

    udp_send_to_closed_port(fd, &destination);
    CHECK(!opt_set(fd, SOL_IP, IP_RECVERR, NULL, 0));
    CHECK(integer(fd, SOL_IP, IP_RECVERR) == 0);
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EAGAIN);
    CHECK(integer(fd, SOL_SOCKET, SO_ERROR) == ECONNREFUSED);
    CHECK(!opt_set(fd, SOL_IP, IP_RECVERR, &enabled, sizeof(enabled)));
    udp_error_queue_overflow(fd, &destination);
    udp_error_queue_race(fd, &destination);
    CHECK(!connect(fd, (struct sockaddr *)&destination, sizeof(destination)));
    udp_send_to_closed_port(fd, &destination);
    ERROR(recv(fd, data, sizeof(data), MSG_DONTWAIT), ECONNREFUSED);
    ERROR(recvmsg(fd, &message, MSG_ERRQUEUE), EAGAIN);
    CHECK(!close(fd));
    puts("IPV4 ABI PASS udp-error-queue");
}

int main(void)
{
    page_size = (size_t)sysconf(_SC_PAGESIZE); CHECK(page_size >= 4096);
    loopback_up();
    udp_fionread(AF_INET);
    udp_fionread(AF_INET6);
    puts("IPV4 ABI PASS udp-fionread");
    receive_buffer_force();
    puts("IPV4 ABI PASS receive-buffer-force");
    scalar_options();
    tcp_message_options();
    udp_error_queue();
    device_options();
    multicast_interface();
    raw_boundaries();
    permissions();
    puts("IPV4 ABI PASS");
    return 0;
}
