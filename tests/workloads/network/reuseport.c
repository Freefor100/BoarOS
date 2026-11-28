#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "reuseport line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
        exit(1); \
    } \
} while (0)

struct endpoint {
    union {
        struct sockaddr addr;
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
    } address;
    socklen_t length;
};

static struct endpoint loopback(int family)
{
    if (family == AF_INET) {
        return (struct endpoint){.address.v4 = {.sin_family = AF_INET,
            .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}, .length = sizeof(struct sockaddr_in)};
    }
    return (struct endpoint){.address.v6 = {.sin6_family = AF_INET6,
        .sin6_addr = IN6ADDR_LOOPBACK_INIT}, .length = sizeof(struct sockaddr_in6)};
}

static int make_socket(int family, int type, int reuse)
{
    int fd = socket(family, type, 0);
    CHECK(fd >= 0);
    if (reuse)
        CHECK(setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) == 0);
    return fd;
}

static void bind_socket(int fd, struct endpoint *local)
{
    CHECK(bind(fd, &local->address.addr, local->length) == 0);
    CHECK(getsockname(fd, &local->address.addr, &local->length) == 0);
}

static unsigned ready_socket(const int receiver[2])
{
    struct pollfd pollfds[] = {{.fd = receiver[0], .events = POLLIN},
        {.fd = receiver[1], .events = POLLIN}};
    CHECK(poll(pollfds, 2, 2000) == 1);
    unsigned selected = pollfds[1].revents != 0;
    CHECK(pollfds[selected].revents == POLLIN);
    return selected;
}

static unsigned exchange(int sender, const int receiver[2], const struct endpoint *local, int type)
{
    unsigned selected;
    if (type == SOCK_STREAM) {
        CHECK(connect(sender, &local->address.addr, local->length) == 0);
        selected = ready_socket(receiver);
        int accepted = accept(receiver[selected], NULL, NULL);
        CHECK(accepted >= 0);
        int reuse = 0, inherited = -1;
        socklen_t length = sizeof(reuse);
        CHECK(getsockopt(receiver[selected], SOL_SOCKET, SO_REUSEPORT, &reuse, &length) == 0);
        CHECK(getsockopt(accepted, SOL_SOCKET, SO_REUSEPORT, &inherited, &length) == 0 && inherited == reuse);
        close(accepted);
    } else {
        char byte;
        CHECK(sendto(sender, "x", 1, 0, &local->address.addr, local->length) == 1);
        selected = ready_socket(receiver);
        CHECK(recv(receiver[selected], &byte, 1, 0) == 1 && byte == 'x');
        if (receiver[1 - selected] >= 0)
            CHECK(recv(receiver[1 - selected], &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    }
    return selected;
}

static void distribution(int family, int type)
{
    struct endpoint local = loopback(family);
    int receiver[] = {make_socket(family, type, 1), make_socket(family, type, 1)};
    bind_socket(receiver[0], &local);
    if (type == SOCK_STREAM) CHECK(listen(receiver[0], 8) == 0);
    bind_socket(receiver[1], &local);
    if (type == SOCK_STREAM) CHECK(listen(receiver[1], 8) == 0);

    int ordinary = make_socket(family, type, 0);
    CHECK(bind(ordinary, &local.address.addr, local.length) < 0 && errno == EADDRINUSE);
    close(ordinary);

    unsigned distribution = 0;
    for (unsigned i = 0; i < 24; ++i) {
        int sender = make_socket(family, type, 0);
        unsigned selected = exchange(sender, receiver, &local, type);
        distribution |= 1U << selected;
        if (type == SOCK_DGRAM)
            CHECK(exchange(sender, receiver, &local, type) == selected);
        close(sender);
    }
    CHECK(distribution == 3);

    if (type == SOCK_DGRAM) {
        struct endpoint source = loopback(family);
        int sender = make_socket(family, type, 0);
        bind_socket(sender, &source);
        CHECK(connect(receiver[0], &source.address.addr, source.length) == 0);
        CHECK(exchange(sender, receiver, &local, type) == 0);
        int other = make_socket(family, type, 0);
        CHECK(exchange(other, receiver, &local, type) == 1);
        close(other);
        close(sender);
    }

    close(receiver[0]);
    receiver[0] = -1;
    int sender = make_socket(family, type, 0);
    CHECK(exchange(sender, receiver, &local, type) == 1);
    close(sender);
    close(receiver[1]);
    printf("reuseport %s IPv%d PASS\n", type == SOCK_STREAM ? "TCP" : "UDP",
           family == AF_INET ? 4 : 6);
}

static void uid_conflict(int type)
{
    struct endpoint local = loopback(AF_INET);
    int owner = make_socket(AF_INET, type, 1);
    bind_socket(owner, &local);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int same = make_socket(AF_INET, type, 1);
        CHECK(setresuid(65534, 65534, 65534) == 0);
        bind_socket(same, &local);
        close(same);
        int different = make_socket(AF_INET, type, 1);
        CHECK(bind(different, &local.address.addr, local.length) < 0 && errno == EADDRINUSE);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(owner);
}

static void dual_stack(int type)
{
    struct endpoint v6 = loopback(AF_INET6);
    v6.address.v6.sin6_addr = in6addr_any;
    int receiver[] = {make_socket(AF_INET6, type, 1), make_socket(AF_INET, type, 1)};
    bind_socket(receiver[0], &v6);
    if (type == SOCK_STREAM) CHECK(listen(receiver[0], 8) == 0);
    struct endpoint v4 = loopback(AF_INET);
    v4.address.v4.sin_port = v6.address.v6.sin6_port;
    bind_socket(receiver[1], &v4);
    if (type == SOCK_STREAM) CHECK(listen(receiver[1], 8) == 0);

    int sender = make_socket(AF_INET, type, 0);
    CHECK(exchange(sender, receiver, &v4, type) == 1);
    close(sender);
    sender = make_socket(AF_INET6, type, 0);
    v6.address.v6.sin6_addr = in6addr_loopback;
    CHECK(exchange(sender, receiver, &v6, type) == 0);
    close(sender);
    close(receiver[0]);
    close(receiver[1]);
}

static void tcp_shared_role(void)
{
    struct endpoint dest = loopback(AF_INET), local = loopback(AF_INET);
    int listener = make_socket(AF_INET, SOCK_STREAM, 0);
    int first = make_socket(AF_INET, SOCK_STREAM, 1);
    int second = make_socket(AF_INET, SOCK_STREAM, 1);
    bind_socket(listener, &dest);
    CHECK(listen(listener, 8) == 0);
    bind_socket(first, &local);
    bind_socket(second, &local);
    CHECK(connect(first, &dest.address.addr, dest.length) == 0);
    int accepted = accept(listener, NULL, NULL);
    CHECK(accepted >= 0);

    int reuse = 0;
    CHECK(setsockopt(second, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) == 0);
    socklen_t length = sizeof(reuse);
    reuse = -1;
    CHECK(getsockopt(second, SOL_SOCKET, SO_REUSEPORT, &reuse, &length) == 0 && reuse == 0);
    CHECK(connect(second, &dest.address.addr, dest.length) < 0 && errno == EADDRNOTAVAIL);
    reuse = 1;
    CHECK(setsockopt(second, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)) == 0);
    CHECK(listen(second, 8) == 0);

    close(first);
    close(second);
    close(accepted);
    close(listener);
    puts("reuseport TCP active and listening roles PASS");
}

static void udp_broadcast(void)
{
    struct endpoint local = loopback(AF_INET);
    local.address.v4.sin_addr.s_addr = htonl(INADDR_ANY);
    int receiver[] = {make_socket(AF_INET, SOCK_DGRAM, 1), make_socket(AF_INET, SOCK_DGRAM, 1)};
    bind_socket(receiver[0], &local);
    bind_socket(receiver[1], &local);
    int exact = make_socket(AF_INET, SOCK_DGRAM, 1);
    struct endpoint specific = local;
    specific.address.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind_socket(exact, &specific);
    int zero = 0;
    CHECK(setsockopt(receiver[0], IPPROTO_IP, IP_MULTICAST_ALL, &zero, sizeof(zero)) == 0);
    CHECK(setsockopt(receiver[1], SOL_SOCKET, SO_REUSEPORT, &zero, sizeof(zero)) == 0);

    int sender = make_socket(AF_INET, SOCK_DGRAM, 0);
    int one = 1;
    CHECK(setsockopt(sender, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) == 0);
    CHECK(setsockopt(sender, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one)) == 0);
    const uint32_t broadcast[] = {0x7fffffff, INADDR_BROADCAST};
    for (unsigned destination = 0; destination < 2; ++destination) {
        local.address.v4.sin_addr.s_addr = htonl(broadcast[destination]);
        CHECK(sendto(sender, "b", 1, 0, &local.address.addr, local.length) == 1);
        char byte;
        for (unsigned i = 0; i < 2; ++i) {
            struct pollfd ready = {.fd = receiver[i], .events = POLLIN};
            CHECK(poll(&ready, 1, 2000) == 1 && ready.revents == POLLIN);
            CHECK(recv(receiver[i], &byte, 1, MSG_DONTWAIT) == 1 && byte == 'b');
        }
        CHECK(recv(exact, &byte, 1, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    }
    close(receiver[0]);
    close(receiver[1]);
    close(exact);
    close(sender);
    puts("reuseport UDP broadcast fan-out PASS");
}

static void option_toggle(int type)
{
    struct endpoint local = loopback(AF_INET);
    int receiver[] = {make_socket(AF_INET, type, 1), make_socket(AF_INET, type, 1)};
    for (unsigned i = 0; i < 2; ++i) {
        bind_socket(receiver[i], &local);
        if (type == SOCK_STREAM) CHECK(listen(receiver[i], 8) == 0);
    }

    int zero = 0;
    CHECK(setsockopt(receiver[0], SOL_SOCKET, SO_REUSEPORT, &zero, sizeof(zero)) == 0);
    unsigned seen = 0;
    for (unsigned i = 0; i < 32; ++i) {
        int sender = make_socket(AF_INET, type, 0);
        seen |= 1U << exchange(sender, receiver, &local, type);
        close(sender);
    }
    CHECK(seen == 3);

    int one = 1;
    CHECK(setsockopt(receiver[0], SOL_SOCKET, SO_REUSEPORT, &one, sizeof(one)) == 0);
    CHECK(setsockopt(receiver[1], SOL_SOCKET, SO_REUSEPORT, &zero, sizeof(zero)) == 0);
    for (unsigned i = 0; i < 8; ++i) {
        int sender = make_socket(AF_INET, type, 0);
        CHECK(exchange(sender, receiver, &local, type) == 1);
        close(sender);
    }
    close(receiver[0]);
    close(receiver[1]);
}

int main(void)
{
    alarm(30);
    int control = make_socket(AF_INET, SOCK_DGRAM, 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(ioctl(control, SIOCGIFFLAGS, &interface) == 0);
    if (!(interface.ifr_flags & IFF_UP)) {
        interface.ifr_flags |= IFF_UP;
        CHECK(ioctl(control, SIOCSIFFLAGS, &interface) == 0);
    }
    close(control);
    distribution(AF_INET, SOCK_DGRAM);
    distribution(AF_INET6, SOCK_DGRAM);
    distribution(AF_INET, SOCK_STREAM);
    distribution(AF_INET6, SOCK_STREAM);
    dual_stack(SOCK_DGRAM);
    dual_stack(SOCK_STREAM);
    puts("reuseport dual-stack precedence PASS");
    tcp_shared_role();
    udp_broadcast();
    option_toggle(SOCK_DGRAM);
    option_toggle(SOCK_STREAM);
    puts("reuseport live group option toggles PASS");
    if (geteuid() == 0) {
        uid_conflict(SOCK_STREAM);
        uid_conflict(SOCK_DGRAM);
        puts("reuseport socket owner UID PASS");
    }
    puts("reuseport PASS");
    return 0;
}
