#define _GNU_SOURCE
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

union ancillary {
    struct cmsghdr alignment;
    unsigned char bytes[CMSG_SPACE(sizeof(struct in_pktinfo)) + CMSG_SPACE(sizeof(int))];
};

static unsigned records;

static void record(const char *name, long result, size_t size, int flags,
    const unsigned char *data, size_t length)
{
    printf("ABI ipv4.%s %ld %ld %zu %d 0 ", name, result,
        result < 0 ? -result : 0, size, flags);
    if (!length) putchar('-');
    for (size_t i = 0; i < length; ++i) printf("%02x", data[i]);
    putchar('\n');
    ++records;
}

static void scalar(const char *name, int result)
{
    record(name, result < 0 ? -errno : result, 0, 0, NULL, 0);
}

static void require(int condition, const char *operation)
{
    if (condition) return;
    perror(operation);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void receive(const char *name, ssize_t result, struct msghdr *message)
{
    record(name, result < 0 ? -errno : result, result < 0 ? 0 : message->msg_controllen,
        result < 0 ? 0 : message->msg_flags, message->msg_control,
        result < 0 ? 0 : message->msg_controllen);
}

static ssize_t send_info(int fd, const struct sockaddr_in *destination, int index,
    in_addr_t source, size_t payload_size)
{
    char bytes[] = "ping";
    union ancillary control = {0};
    struct iovec iov = {bytes, sizeof(bytes)};
    struct msghdr message = {
        .msg_name = (void *)destination, .msg_namelen = sizeof(*destination),
        .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = CMSG_SPACE(sizeof(struct in_pktinfo)),
    };
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    header->cmsg_len = CMSG_LEN(payload_size);
    header->cmsg_level = IPPROTO_IP;
    header->cmsg_type = IP_PKTINFO;
    struct in_pktinfo info = {
        .ipi_ifindex = index, .ipi_spec_dst = {.s_addr = source},
        /* This field describes the received destination and is ignored on send. */
        .ipi_addr = {.s_addr = htonl(0xcb007101)},
    };
    memcpy(CMSG_DATA(header), &info, sizeof(info));
    return sendmsg(fd, &message, 0);
}

int main(void)
{
    int rx = socket(AF_INET, SOCK_DGRAM, 0);
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    require(rx >= 0 && tx >= 0, "socket");
    struct ifreq loop = {.ifr_name = "lo"};
    require(ioctl(rx, SIOCGIFFLAGS, &loop) == 0, "get loopback flags");
    if (!(loop.ifr_flags & IFF_UP)) {
        loop.ifr_flags |= IFF_UP;
        require(ioctl(rx, SIOCSIFFLAGS, &loop) == 0, "bring loopback up");
    }
    require(ioctl(rx, SIOCGIFINDEX, &loop) == 0, "get loopback index");
    int index = loop.ifr_ifindex;
    int ttl = 37;
    require(setsockopt(tx, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) == 0, "set TTL");
    struct timeval timeout = {.tv_sec = 1};
    require(setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0, "set timeout");
    struct sockaddr_in destination = {.sin_family = AF_INET};
    require(bind(rx, (void *)&destination, sizeof(destination)) == 0, "bind receiver");
    socklen_t address_size = sizeof(destination);
    require(getsockname(rx, (void *)&destination, &address_size) == 0, "get receiver port");
    destination.sin_addr.s_addr = htonl(0x7f000002);

    puts("ABI BEGIN 1");
    unsigned char enable = 1;
    int value = 0;
    socklen_t value_size = sizeof(value);
    scalar("set-pktinfo", setsockopt(rx, IPPROTO_IP, IP_PKTINFO, &enable, sizeof(enable)));
    int result = getsockopt(rx, IPPROTO_IP, IP_PKTINFO, &value, &value_size);
    record("get-pktinfo", result < 0 ? -errno : value, value_size, 0, NULL, 0);
    scalar("set-recvttl", setsockopt(rx, IPPROTO_IP, IP_RECVTTL, &enable, sizeof(enable)));
    require(sendto(tx, "ping", 5, 0, (void *)&destination, sizeof(destination)) == 5, "send baseline datagram");

    char bytes[8] = {0};
    struct iovec iov = {bytes, sizeof(bytes)};
    union ancillary control = {0};
    struct sockaddr_in peer = {0};
    struct msghdr message = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_name = &peer, .msg_namelen = sizeof(peer),
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    ssize_t length = recvmsg(rx, &message, MSG_PEEK);
    receive("peek-control", length, &message);
    require(length == 5 && !memcmp(bytes, "ping", 5), "peek payload");
    message.msg_controllen = CMSG_LEN(2);
    receive("short-control", recvmsg(rx, &message, 0), &message);

    unsigned int source = htonl(0x7f000003);
    length = send_info(tx, &destination, index, source, sizeof(struct in_pktinfo));
    scalar("send-pktinfo", (int)length);
    if (length == 5) {
        message.msg_controllen = sizeof(control.bytes);
        memset(&control, 0, sizeof(control));
        length = recvmsg(rx, &message, 0);
        receive("send-pktinfo-receive", length, &message);
    } else receive("send-pktinfo-receive", length, &message);
    record("send-pktinfo-source", length < 0 ? -errno : 0, 0, 0,
        (const unsigned char *)&peer.sin_addr, sizeof(peer.sin_addr));
    scalar("send-bad-ifindex", (int)send_info(tx, &destination, 300, source, sizeof(struct in_pktinfo)));
    scalar("send-nonlocal-source", (int)send_info(tx, &destination, 0,
        htonl(0xcb007101), sizeof(struct in_pktinfo)));
    scalar("send-multicast-source", (int)send_info(tx, &destination, index,
        htonl(0xe0000001), sizeof(struct in_pktinfo)));
    scalar("send-malformed-pktinfo", (int)send_info(tx, &destination, index, source,
        sizeof(struct in_pktinfo) - 1));

    uint32_t second_ttl = 51;
    require(setsockopt(tx, IPPROTO_IP, IP_TTL, &second_ttl, sizeof(second_ttl)) == 0, "set second TTL");
    require(sendto(tx, "ping", 5, 0, (void *)&destination, sizeof(destination)) == 5, "send first batched datagram");
    require(setsockopt(tx, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) == 0, "restore TTL");
    require(sendto(tx, "pong", 5, 0, (void *)&destination, sizeof(destination)) == 5, "send second batched datagram");
    union ancillary batch_controls[2] = {0};
    struct mmsghdr batch[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        batch[i].msg_hdr = message;
        batch[i].msg_hdr.msg_name = NULL;
        batch[i].msg_hdr.msg_control = batch_controls[i].bytes;
        batch[i].msg_hdr.msg_controllen = sizeof(batch_controls[i].bytes);
    }
    result = recvmmsg(rx, batch, 2, MSG_DONTWAIT, NULL);
    scalar("recvmmsg", result);
    receive("recvmmsg-first", result > 0 ? (ssize_t)batch[0].msg_len : -1, &batch[0].msg_hdr);
    receive("recvmmsg-second", result > 1 ? (ssize_t)batch[1].msg_len : -1, &batch[1].msg_hdr);
    scalar("clear-pktinfo", setsockopt(rx, IPPROTO_IP, IP_PKTINFO, NULL, 0));
    require(sendto(tx, "ping", 5, 0, (void *)&destination, sizeof(destination)) == 5, "send TTL-only datagram");
    message.msg_control = NULL;
    message.msg_controllen = 0;
    receive("no-control-buffer", recvmsg(rx, &message, 0), &message);

    /* A raw IPv4 listener disables headerless loopback delivery. The next
     * UDP datagram reaches the queue through the IPv4 input callback. */
    int observer = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
    require(observer >= 0, "open raw IPv4 observer");
    require(sendto(tx, "ping", 5, 0, (void *)&destination, sizeof(destination)) == 5,
        "send datagram before packet info enabled");
    scalar("enable-pktinfo-after-queue", setsockopt(rx, IPPROTO_IP, IP_PKTINFO, &enable, sizeof(enable)));
    message.msg_control = control.bytes;
    message.msg_controllen = sizeof(control.bytes);
    memset(&control, 0, sizeof(control));
    receive("queued-before-pktinfo", recvmsg(rx, &message, 0), &message);
    require(sendto(tx, "ping", 5, 0, (void *)&destination, sizeof(destination)) == 5,
        "send datagram with complete headers");
    message.msg_controllen = sizeof(control.bytes);
    memset(&control, 0, sizeof(control));
    receive("full-header-input", recvmsg(rx, &message, 0), &message);
    close(observer);
    close(tx);
    close(rx);
    printf("ABI END %u\n", records);
    fflush(stdout);
    return 42;
}
