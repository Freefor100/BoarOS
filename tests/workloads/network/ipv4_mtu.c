#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "ipv4-mtu:%d: %s errno=%d\n", __LINE__, #test, errno); exit(1); \
} } while (0)
#define ERROR(call, code) do { errno = 0; CHECK((call) == -1 && errno == (code)); } while (0)

static int get(int fd, int option)
{
    int value = -1;
    socklen_t size = sizeof(value);
    CHECK(getsockopt(fd, IPPROTO_IP, option, &value, &size) == 0 && size == sizeof(value));
    return value;
}

static void policy(int fd, int mode)
{
    CHECK(setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &mode, sizeof(mode)) == 0);
    CHECK(get(fd, IP_MTU_DISCOVER) == mode);
}

static void options(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(fd >= 0 && get(fd, IP_MTU_DISCOVER) == IP_PMTUDISC_WANT);
    int value = 0;
    socklen_t size = sizeof(value);
    ERROR(getsockopt(fd, IPPROTO_IP, IP_MTU, &value, &size), ENOTCONN);
    ERROR(setsockopt(fd, IPPROTO_IP, IP_MTU, &value, sizeof(value)), ENOPROTOOPT);
    for (int mode = IP_PMTUDISC_DONT; mode <= 5; mode++) policy(fd, mode);
    for (int bad = -1; bad <= 6; bad += 7)
        ERROR(setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &bad, sizeof(bad)), EINVAL);
    CHECK(get(fd, IP_MTU_DISCOVER) == 5);
    unsigned char byte = IP_PMTUDISC_DO;
    CHECK(setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &byte, 1) == 0);
    byte = 0;
    size = 1;
    CHECK(getsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, &byte, &size) == 0 &&
          byte == IP_PMTUDISC_DO && size == 1);
    CHECK(setsockopt(fd, IPPROTO_IP, IP_MTU_DISCOVER, NULL, 0) == 0);
    CHECK(get(fd, IP_MTU_DISCOVER) == IP_PMTUDISC_DONT);
    close(fd);
}

static void loopback(void)
{
    int listener = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0 && client >= 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(ioctl(listener, SIOCGIFFLAGS, &interface) == 0);
    if (!(interface.ifr_flags & IFF_UP)) {
        interface.ifr_flags |= IFF_UP;
        CHECK(ioctl(listener, SIOCSIFFLAGS, &interface) == 0);
    }
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    socklen_t size = sizeof(local);
    CHECK(bind(listener, (struct sockaddr *)&local, size) == 0 && listen(listener, 1) == 0);
    CHECK(getsockname(listener, (struct sockaddr *)&local, &size) == 0);
    policy(listener, IP_PMTUDISC_DONT);
    CHECK(connect(client, (struct sockaddr *)&local, size) == 0);
    int accepted = accept(listener, NULL, NULL);
    CHECK(accepted >= 0 && get(accepted, IP_MTU_DISCOVER) == IP_PMTUDISC_DONT);
    CHECK(get(client, IP_MTU) == 65535 && get(accepted, IP_MTU) == 65535);
    close(accepted);
    close(client);
    close(listener);

    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(udp >= 0 && connect(udp, (struct sockaddr *)&local, size) == 0);
    for (int mode = IP_PMTUDISC_DONT; mode <= 5; mode++) {
        policy(udp, mode);
        CHECK(get(udp, IP_MTU) == 65535);
    }
    local.sin_family = AF_UNSPEC;
    CHECK(connect(udp, (struct sockaddr *)&local, size) == 0);
    int value;
    size = sizeof(value);
    ERROR(getsockopt(udp, IPPROTO_IP, IP_MTU, &value, &size), ENOTCONN);
    close(udp);
}

static void link_mtu(void)
{
    int receiver = socket(AF_INET, SOCK_DGRAM, 0), sender = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(receiver >= 0 && sender >= 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(ioctl(sender, SIOCGIFMTU, &interface) == 0);
    int original = interface.ifr_mtu;
    interface.ifr_mtu = 600;
    CHECK(ioctl(sender, SIOCSIFMTU, &interface) == 0);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    socklen_t size = sizeof(local);
    CHECK(bind(receiver, (struct sockaddr *)&local, size) == 0);
    CHECK(getsockname(receiver, (struct sockaddr *)&local, &size) == 0);
    CHECK(connect(sender, (struct sockaddr *)&local, size) == 0);
    CHECK(get(sender, IP_MTU) == 600);

    unsigned char over[573], received[sizeof(over)];
    for (size_t i = 0; i < sizeof(over); i++) over[i] = (unsigned char)i;
    void *unreadable = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(unreadable != MAP_FAILED);
    struct pollfd ready = {.fd = receiver, .events = POLLIN};
    for (int mode = IP_PMTUDISC_DONT; mode <= 5; mode++) {
        policy(sender, mode);
        if (mode >= IP_PMTUDISC_DO && mode <= 4) {
            ERROR(send(sender, unreadable, sizeof(over), 0), EMSGSIZE);
            CHECK(poll(&ready, 1, 0) == 0);
            CHECK(send(sender, over, sizeof(over) - 1, 0) == sizeof(over) - 1);
            CHECK(poll(&ready, 1, 1000) == 1);
            CHECK(recv(receiver, received, sizeof(received), 0) == sizeof(over) - 1);
            CHECK(memcmp(over, received, sizeof(over) - 1) == 0);
        } else {
            CHECK(send(sender, over, sizeof(over), 0) == sizeof(over));
            CHECK(poll(&ready, 1, 1000) == 1);
            CHECK(recv(receiver, received, sizeof(received), 0) == sizeof(over));
            CHECK(memcmp(over, received, sizeof(over)) == 0);
        }
    }
    CHECK(munmap(unreadable, 4096) == 0);
    interface.ifr_mtu = original;
    CHECK(ioctl(sender, SIOCSIFMTU, &interface) == 0);
    close(sender);
    close(receiver);
}

static uint16_t network_word(const unsigned char *bytes)
{
    return (uint16_t)(((unsigned)bytes[0] << 8) | bytes[1]);
}

static size_t udp_packet(int tap, unsigned char *packet, size_t capacity, uint16_t port, int id)
{
    for (int attempt = 0; attempt < 16; attempt++) {
        struct pollfd ready = {.fd = tap, .events = POLLIN};
        CHECK(poll(&ready, 1, 1000) == 1 && (ready.revents & POLLIN));
        ssize_t length = recv(tap, packet, capacity, 0);
        CHECK(length > 0);
        if (length < 20 || packet[0] != 0x45 || packet[9] != IPPROTO_UDP) continue;
        if (network_word(packet + 6) & 0x1fff) {
            if (network_word(packet + 4) == id) return (size_t)length;
        } else if (length >= 28 && network_word(packet + 22) == port) {
            return (size_t)length;
        }
    }
    CHECK(!"UDP packet was not captured");
    return 0;
}

static void fragmentation_needed(int sender, const struct sockaddr_in *local,
    const unsigned char quote[28], uint16_t mtu)
{
    unsigned char error[36] = {3, 4};
    error[6] = mtu >> 8;
    error[7] = mtu;
    memcpy(error + 8, quote, 28);
    uint32_t sum = 0;
    for (size_t i = 0; i < sizeof(error); i += 2) sum += network_word(error + i);
    sum = (sum & 0xffff) + (sum >> 16);
    sum = ~(sum + (sum >> 16));
    error[2] = (sum >> 8) & 0xff;
    error[3] = sum & 0xff;
    CHECK(sendto(sender, error, sizeof(error), 0, (const struct sockaddr *)local,
                 sizeof(*local)) == sizeof(error));
}

static void path_feedback(void)
{
    int sender = socket(AF_INET, SOCK_DGRAM, 0), receiver = socket(AF_INET, SOCK_DGRAM, 0);
    int tap = socket(AF_PACKET, SOCK_DGRAM, 0), router = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    CHECK(sender >= 0 && receiver >= 0 && tap >= 0 && router >= 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(ioctl(sender, SIOCGIFMTU, &interface) == 0);
    int original = interface.ifr_mtu;
    interface.ifr_mtu = 1200;
    CHECK(ioctl(sender, SIOCSIFMTU, &interface) == 0);
    struct sockaddr_ll link = {.sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP),
        .sll_ifindex = (int)if_nametoindex("lo")};
    CHECK(link.sll_ifindex && bind(tap, (struct sockaddr *)&link, sizeof(link)) == 0);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}};
    socklen_t size = sizeof(local);
    CHECK(bind(receiver, (struct sockaddr *)&local, size) == 0);
    CHECK(getsockname(receiver, (struct sockaddr *)&local, &size) == 0);
    CHECK(connect(sender, (struct sockaddr *)&local, size) == 0);
    int enabled = 1;
    CHECK(setsockopt(sender, IPPROTO_IP, IP_RECVERR, &enabled, sizeof(enabled)) == 0);
    policy(sender, IP_PMTUDISC_DO);
    CHECK(get(sender, IP_MTU) == 1200);
    unsigned char data[900] = {0x5a}, received[sizeof(data)], packet[1200];
    uint16_t peer = ntohs(local.sin_port);
    CHECK(send(sender, data, sizeof(data), 0) == sizeof(data));
    CHECK(recv(receiver, received, sizeof(received), 0) == sizeof(received));
    CHECK(udp_packet(tap, packet, sizeof(packet), peer, -1) == sizeof(data) + 28);
    CHECK(network_word(packet + 6) == 0x4000);

    local.sin_port = 0;
    fragmentation_needed(router, &local, packet, 800);
    struct pollfd reply = {.fd = sender, .events = POLLERR};
    CHECK(poll(&reply, 1, 1000) == 1 && (reply.revents & POLLERR));
    CHECK(get(sender, IP_MTU) == 800);
    void *unreadable = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(unreadable != MAP_FAILED);
    ERROR(send(sender, unreadable, sizeof(data), 0), EMSGSIZE);
    CHECK(munmap(unreadable, 4096) == 0);
    int error = 0;
    size = sizeof(error);
    CHECK(getsockopt(sender, SOL_SOCKET, SO_ERROR, &error, &size) == 0 && error == EMSGSIZE);

    policy(sender, IP_PMTUDISC_PROBE);
    CHECK(get(sender, IP_MTU) == 800);
    CHECK(send(sender, data, sizeof(data), 0) == sizeof(data));
    CHECK(recv(receiver, received, sizeof(received), 0) == sizeof(received));
    CHECK(udp_packet(tap, packet, sizeof(packet), peer, -1) == sizeof(data) + 28);
    CHECK(network_word(packet + 6) == 0x4000);

    policy(sender, IP_PMTUDISC_WANT);
    CHECK(send(sender, data, sizeof(data), 0) == sizeof(data));
    CHECK(recv(receiver, received, sizeof(received), 0) == sizeof(received));
    CHECK(memcmp(data, received, sizeof(data)) == 0);
    CHECK(udp_packet(tap, packet, sizeof(packet), peer, -1) == 796);
    CHECK(network_word(packet + 6) == 0x2000);
    uint16_t id = network_word(packet + 4);
    CHECK(udp_packet(tap, packet, sizeof(packet), peer, id) == 152);
    CHECK(network_word(packet + 6) == 97);

    interface.ifr_mtu = original;
    CHECK(ioctl(sender, SIOCSIFMTU, &interface) == 0);
    close(router);
    close(tap);
    close(receiver);
    close(sender);
}

int main(void)
{
    options();
    loopback();
    link_mtu();
    path_feedback();
    puts("ipv4 mtu: passed");
    return 0;
}
