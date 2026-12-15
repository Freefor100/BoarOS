#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) {fprintf(stderr,"SOCKET IDENTITY FAIL line %d: %s (errno %d)\n",__LINE__,#x,errno);exit(1);} } while (0)

static int get(int fd, int option, void *value, int *length)
{ return (int)syscall(SYS_getsockopt,fd,SOL_SOCKET,option,value,length); }

static int set(int fd, int option, const void *value, int length)
{ return (int)syscall(SYS_setsockopt,fd,SOL_SOCKET,option,value,length); }

static void check_option(int fd, int option, int expected)
{
    unsigned char payload[2*sizeof(int)], encoded[sizeof(int)];
    int capacity=sizeof(payload);
    memcpy(encoded,&expected,sizeof(expected));
    memset(payload,0xa5,sizeof(payload));
    CHECK(!get(fd,option,payload,&capacity) && capacity==(int)sizeof(int));
    CHECK(!memcmp(payload,encoded,sizeof(int)) && payload[sizeof(int)]==0xa5);
    capacity=1;
    memset(payload,0xa5,sizeof(payload));
    CHECK(!get(fd,option,payload,&capacity) && capacity==1);
    CHECK(payload[0]==encoded[0] && payload[1]==0xa5);
    capacity=0;
    CHECK(!get(fd,option,NULL,&capacity) && capacity==0);
    capacity=-1;
    CHECK(get(fd,option,NULL,&capacity)==-1 && errno==EINVAL);
    capacity=sizeof(payload);
    CHECK(get(fd,option,NULL,&capacity)==-1 && errno==EFAULT && capacity==(int)sizeof(payload));
    CHECK(get(fd,option,payload,NULL)==-1 && errno==EFAULT);

    CHECK(set(fd,option,NULL,0)==-1 && errno==EINVAL);
    CHECK(set(fd,option,NULL,sizeof(int))==-1 && errno==EFAULT);
    CHECK(set(fd,option,&expected,sizeof(int))==-1 && errno==ENOPROTOOPT);
}

static void identity(int fd,int domain,int protocol)
{
    CHECK(fd>=0);
    check_option(fd,SO_DOMAIN,domain);
    check_option(fd,SO_PROTOCOL,protocol);
}

static void enable_loopback(void)
{
    int fd=socket(AF_INET,SOCK_DGRAM,0);
    struct ifreq req={.ifr_name="lo"};
    CHECK(fd>=0 && !ioctl(fd,SIOCGIFFLAGS,&req));
    if (!(req.ifr_flags&IFF_UP)) {
        req.ifr_flags|=IFF_UP;
        CHECK(!ioctl(fd,SIOCSIFFLAGS,&req));
    }
    CHECK(!close(fd));
}

static void internet(int family)
{
    union {
        struct sockaddr sa;
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
    } address;
    memset(&address,0,sizeof(address));
    socklen_t length;
    if (family==AF_INET) {
        address.v4.sin_family=AF_INET;
        address.v4.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
        length=sizeof(address.v4);
    } else {
        address.v6.sin6_family=AF_INET6;
        address.v6.sin6_addr=in6addr_loopback;
        length=sizeof(address.v6);
    }

    int listener=socket(family,SOCK_STREAM,0);
    identity(listener,family,IPPROTO_TCP);
    CHECK(!bind(listener,&address.sa,length) && !listen(listener,1));
    CHECK(!getsockname(listener,&address.sa,&length));
    int client=socket(family,SOCK_STREAM,IPPROTO_TCP);
    CHECK(client>=0 && !connect(client,&address.sa,length));
    int accepted=accept(listener,NULL,NULL);
    identity(accepted,family,IPPROTO_TCP);
    identity(client,family,IPPROTO_TCP);
    CHECK(!close(listener));

    char data=0;
    CHECK(send(client,"A",1,0)==1 && !shutdown(client,SHUT_WR));
    CHECK(recv(accepted,&data,1,0)==1 && data=='A' && !recv(accepted,&data,1,0));
    CHECK(send(accepted,"B",1,0)==1 && !shutdown(accepted,SHUT_WR));
    CHECK(recv(client,&data,1,0)==1 && data=='B' && !recv(client,&data,1,0));
    CHECK(!close(accepted));
    identity(client,family,IPPROTO_TCP);
    CHECK(!close(client));

    int udp=socket(family,SOCK_DGRAM,0);
    identity(udp,family,IPPROTO_UDP);
    CHECK(!connect(udp,&address.sa,length));
    struct sockaddr disconnect={.sa_family=AF_UNSPEC};
    CHECK(!connect(udp,&disconnect,sizeof(disconnect)));
    identity(udp,family,IPPROTO_UDP);
    CHECK(!close(udp));
    printf("SOCKET IDENTITY %s TCP/UDP, accept, FIN, disconnect PASS\n",
        family==AF_INET?"IPv4":"IPv6");
}

int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);
    alarm(20);
    enable_loopback();
    internet(AF_INET);
    internet(AF_INET6);
    int descriptors[2];
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,AF_UNIX,descriptors));
    identity(descriptors[0],AF_UNIX,0);
    CHECK(!close(descriptors[1]));
    identity(descriptors[0],AF_UNIX,0);
    CHECK(!close(descriptors[0]));
    puts("SOCKET IDENTITY UNIX protocol 0, peer closed PASS");

    int fd=socket(AF_INET,SOCK_RAW,IPPROTO_ICMP);
    identity(fd,AF_INET,IPPROTO_ICMP);
    CHECK(!close(fd));
    puts("SOCKET IDENTITY RAW ICMP PASS");

    fd=socket(AF_NETLINK,SOCK_RAW,NETLINK_ROUTE);
    identity(fd,AF_NETLINK,NETLINK_ROUTE);
    CHECK(!close(fd));
    puts("SOCKET IDENTITY NETLINK_ROUTE PASS");

    fd=socket(AF_NETLINK,SOCK_RAW,NETLINK_SOCK_DIAG);
    if (fd<0) {
        CHECK(errno==EAFNOSUPPORT || errno==EPROTONOSUPPORT);
        puts("SOCKET IDENTITY NETLINK_SOCK_DIAG SKIP (kernel configuration)");
    } else {
        identity(fd,AF_NETLINK,NETLINK_SOCK_DIAG);
        CHECK(!close(fd));
        puts("SOCKET IDENTITY NETLINK_SOCK_DIAG PASS");
    }
    fd=socket(AF_PACKET,SOCK_DGRAM,htons(ETH_P_IP));
    if (fd<0) {
        CHECK(errno==EAFNOSUPPORT || errno==EPROTONOSUPPORT);
        puts("SOCKET IDENTITY PACKET SKIP (kernel configuration)");
    } else {
        identity(fd,AF_PACKET,0);
        struct sockaddr_ll address={.sll_family=AF_PACKET,.sll_protocol=htons(ETH_P_IPV6)};
        CHECK(!bind(fd,(struct sockaddr *)&address,sizeof(address)));
        identity(fd,AF_PACKET,0);
        CHECK(!close(fd));
        puts("SOCKET IDENTITY PACKET protocol 0, bind changes EtherType PASS");
    }
    puts("SOCKET IDENTITY ALL PASS OR EXPLICIT SKIP");
    if (getpid()==1) {CHECK(!reboot(RB_POWER_OFF));for(;;)pause();}
    return 0;
}
