#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "ipv4_hdrincl line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
        exit(1); \
    } \
} while (0)

static const struct sockaddr_in loopback = {
    .sin_family = AF_INET, .sin_addr = {.s_addr = __builtin_bswap32(0x7f000001)},
};

static uint16_t checksum(const unsigned char *bytes, size_t size)
{
    unsigned sum = 0;
    for (size_t i = 0; i < size; i += 2)
        sum += ((unsigned)bytes[i] << 8) | bytes[i + 1];
    while (sum >> 16) sum = (sum & 65535) + (sum >> 16);
    return (uint16_t)~sum;
}

static ssize_t send_packet(int fd, const void *data, size_t size, int flags)
{
    return sendto(fd, data, size, flags, (const struct sockaddr *)&loopback, sizeof(loopback));
}

static void receive_packet(int fd, unsigned char *result, size_t header, size_t length)
{
    struct pollfd pollfd = {.fd = fd, .events = POLLIN};
    CHECK(poll(&pollfd, 1, 2000) == 1);
    CHECK(recv(fd, result, 64, 0) == (ssize_t)length);
    CHECK((result[0] >> 4) == 4 && 4U * (result[0] & 15U) == header);
    CHECK(result[2] == 0 && result[3] == length);
    CHECK(checksum(result, header) == 0);
}

int main(void)
{
    int control = socket(AF_INET, SOCK_DGRAM, 0);
    int sender = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    int receiver = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    CHECK(control >= 0 && sender >= 0 && receiver >= 0);
    struct ifreq interface = {.ifr_name = "lo"};
    CHECK(!ioctl(control, SIOCGIFFLAGS, &interface));
    if (!(interface.ifr_flags & IFF_UP)) {
        interface.ifr_flags |= IFF_UP;
        CHECK(!ioctl(control, SIOCSIFFLAGS, &interface));
    }

    int value = -1;
    socklen_t length = sizeof(value);
    CHECK(!getsockopt(sender, IPPROTO_IP, IP_HDRINCL, &value, &length));
    CHECK(value == 0 && length == sizeof(value));
    CHECK(!getsockopt(control, IPPROTO_IP, IP_HDRINCL, &value, &length) && value == 0);
    value = 1;
    CHECK(setsockopt(control, IPPROTO_IP, IP_HDRINCL, &value, sizeof(value)) == -1 &&
          errno == ENOPROTOOPT);
    unsigned char byte = 9;
    CHECK(!setsockopt(sender, IPPROTO_IP, IP_HDRINCL, &byte, sizeof(byte)));
    length = 3;
    byte = 0;
    CHECK(!getsockopt(sender, IPPROTO_IP, IP_HDRINCL, &byte, &length));
    CHECK(length == 1 && byte == 1);

    static unsigned char packet[65536] = {
        0x46, 0x10, 0xff, 0xff, 0, 0, 0, 0, 37, IPPROTO_ICMP, 0x12, 0x34,
        0, 0, 0, 0, 127, 0, 0, 1, 1, 0, 0, 0,
        ICMP_ECHOREPLY, 0, 0xfe, 0xfd, 1, 2, 0, 0, 0x55, 0xaa,
    };
    unsigned char received[64];
    CHECK(send(sender, packet, 34, 0) == -1 && errno == EDESTADDRREQ);
    CHECK(send_packet(sender, packet, sizeof(packet), MSG_OOB) == -1 && errno == EMSGSIZE);
    CHECK(send_packet(sender, packet, 34, MSG_OOB) == -1 && errno == EOPNOTSUPP);
    struct sockaddr_in wrong_family = loopback;
    wrong_family.sin_family = AF_INET6;
    CHECK(sendto(sender, packet, 34, 0, (struct sockaddr *)&wrong_family, 15) == -1 &&
          errno == EINVAL);
    CHECK(sendto(sender, packet, 34, 0, (struct sockaddr *)&wrong_family, sizeof(wrong_family)) == -1 &&
          errno == EAFNOSUPPORT);
    CHECK(sendto(sender, packet, sizeof(packet), 0, (struct sockaddr *)&wrong_family, 15) == -1 &&
          errno == EMSGSIZE);
    CHECK(send_packet(sender, packet, 19, 0) == -1 && errno == EINVAL);
    packet[0] = 0x44;
    CHECK(send_packet(sender, packet, 34, 0) == -1 && errno == EINVAL);
    packet[0] = 0x4f;
    CHECK(send_packet(sender, packet, 34, 0) == -1 && errno == EINVAL);
    packet[0] = 0x46;

    CHECK(!ioctl(control, SIOCGIFMTU, &interface));
    int mtu = interface.ifr_mtu;
    interface.ifr_mtu = 256;
    CHECK(!ioctl(control, SIOCSIFMTU, &interface));
    void *fault = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(fault != MAP_FAILED);
    struct sockaddr_in no_route = loopback;
    CHECK(inet_pton(AF_INET, "192.0.2.1", &no_route.sin_addr) == 1);
    CHECK(sendto(sender, fault, 19, 0, (struct sockaddr *)&no_route, sizeof(no_route)) == -1 &&
          errno == ENETUNREACH);
    CHECK(send_packet(sender, fault, 19, 0) == -1 && errno == EINVAL);
    CHECK(send_packet(sender, fault, 34, 0) == -1 && errno == EFAULT);
    CHECK(send_packet(sender, fault, 257, 0) == -1 && errno == EMSGSIZE);
    CHECK(!munmap(fault, 4096));
    CHECK(send_packet(sender, packet, 257, 0) == -1 && errno == EMSGSIZE);
    interface.ifr_mtu = mtu;
    CHECK(!ioctl(control, SIOCSIFMTU, &interface));

    struct sockaddr_in unspecified = loopback;
    unspecified.sin_family = AF_UNSPEC;
    unspecified.sin_addr.s_addr = 0;
    CHECK(sendto(sender, packet, 34, 0, (struct sockaddr *)&unspecified, sizeof(unspecified)) == 34);
    receive_packet(receiver, received, 24, 34);
    CHECK(!memcmp(received + 12, packet + 16, 4));
    CHECK(received[1] == 0x10 && received[8] == 37 && received[9] == IPPROTO_ICMP);
    CHECK(!memcmp(received + 16, packet + 16, 18));

    packet[4] = 0x27;
    packet[5] = 0x48;
    packet[6] = 0x40;
    packet[12] = 127;
    packet[15] = 2;
    CHECK(!connect(sender, (const struct sockaddr *)&loopback, sizeof(loopback)));
    struct iovec vectors[] = {{.iov_base = packet, .iov_len = 13},
        {.iov_base = packet + 13, .iov_len = 21}};
    const struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};
    CHECK(sendmsg(sender, &message, MSG_MORE) == 34);
    receive_packet(receiver, received, 24, 34);
    CHECK(!memcmp(received + 4, packet + 4, 6));
    CHECK(!memcmp(received + 12, packet + 12, 22));

    CHECK(!setsockopt(sender, IPPROTO_IP, IP_HDRINCL, NULL, 0));
    length = sizeof(value);
    CHECK(!getsockopt(sender, IPPROTO_IP, IP_HDRINCL, &value, &length) && value == 0);
    const unsigned char echo[] = {ICMP_ECHOREPLY, 0, 0xfe, 0xfd, 1, 2, 0, 0};
    CHECK(send(sender, echo, sizeof(echo), 0) == (ssize_t)sizeof(echo));
    receive_packet(receiver, received, 20, 28);
    CHECK(!memcmp(received + 20, echo, sizeof(echo)));
    close(receiver);
    close(sender);
    close(control);
    puts("ipv4_hdrincl PASS");
    return 0;
}
