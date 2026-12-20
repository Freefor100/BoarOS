#ifndef BOAROS_LWIPOPTS_H
#define BOAROS_LWIPOPTS_H

#include "boaros_lwip.h"
#define LWIP_HOOK_TCP_OUTPUT_PENDING(pcb) boaros_lwip_tcp_output(pcb)
#define LWIP_HOOK_NETIF_LOOPBACK_QUEUED(netif) boaros_lwip_work_ready()
#if BOAROS_USER_SMP
#define LWIP_HOOK_NETIF_LOOPBACK_PUBLISH(netif) do { \
    if (boaros_lwip_parallel_enabled()) boaros_lwip_loopback_publish(netif); \
} while(0)
#endif
#define LWIP_HOOK_MEMP_RELEASED(type) boaros_lwip_capacity_available(type)
#define LWIP_HOOK_MEM_AVAILABLE() boaros_lwip_capacity_available(-1)

#define NO_SYS 1
#if BOAROS_MAX_CPUS != 1
#define BOAROS_LWIP_TCP_CONTEXT 1
#define BOAROS_LWIP_SHARED_MEMORY 1
#endif
#ifdef BOAROS_LWIP_SHARED_MEMORY
#define SYS_LIGHTWEIGHT_PROT 1
#else
#define SYS_LIGHTWEIGHT_PROT 0
#endif
#define LWIP_TIMERS 1
#define LWIP_IPV4 1
#define IP_DEFAULT_TTL 64
#define LWIP_IPV6 1
#define LWIP_IPV6_MLD 1
#define MEMP_NUM_MLD6_GROUP 64
#define LWIP_IPV6_AUTOCONFIG 1
#define LWIP_IPV6_NUM_ADDRESSES 5
#define BOAROS_LWIP_STATIC_IP6_SLOTS 2
/* Reuse the bounded ND tables and timer for host router discovery. */
#define LWIP_IPV6_SEND_ROUTER_SOLICIT 1
#define BOAROS_LWIP_NO_REDIRECT 1
#define BOAROS_LWIP_STATIC_IPV6 1
#define LWIP_IPV6_REASS 0
#define LWIP_IPV6_FRAG 0
#define LWIP_TCP 1
#define BOAROS_LWIP_TCP_INFO 1
#define BOAROS_LWIP_TCP_WRITEV 1
#define SO_REUSE 1
#define TCP_LISTEN_BACKLOG 1
#define LWIP_TCP_KEEPALIVE 1
#define LWIP_UDP 1
#define LWIP_RAW 1
#define LWIP_MULTICAST_TX_OPTIONS 1
#define LWIP_NETCONN 0
#define LWIP_SOCKET 0
#define LWIP_DNS 0
#define LWIP_DHCP 0
#define LWIP_AUTOIP 0
#define LWIP_IGMP 1
#define LWIP_LOOPIF_MULTICAST 1
#define MEMP_NUM_IGMP_GROUP 0
#define BOAROS_LWIP_IGMP_GROUP_LIMIT 8192U
#define LWIP_ARP 1
/* Keep a full-size IPv4 datagram fragmented at MTU 552 during resolution. */
#define ARP_QUEUEING 1
#define ARP_QUEUE_LEN 192
#define MEMP_NUM_ARP_QUEUE 384
#define LWIP_ETHERNET 1
#define LWIP_SUPPORT_CUSTOM_PBUF 1
#define IP_REASSEMBLY 1
#define IP_REASS_MAX_PBUFS 256
#define IP_REASS_MAX_POOL_PBUFS (PBUF_POOL_SIZE * 3 / 4)
#define MEMP_NUM_REASSDATA 8
#define IP_FRAG 1
#define BOAROS_LWIP_LINUX_LOOPBACK 1
#define BOAROS_LWIP_UDP_ERROR_QUEUE 1
#define LWIP_PBUF_REF_T u32_t
#define BOAROS_LWIP_LOOPBACK_ACK_SLOTS 64U
#define BOAROS_LWIP_WIRE_BODY_SLOTS 256U
#define BOAROS_LWIP_SHARED_VIEW_SLOTS 256U
#define BOAROS_LWIP_SHARED_VIEW_SIZE 288U
#define LWIP_PBUF_CUSTOM_DATA unsigned char boaros_loopback_transfer, boaros_udp_rx_borrowed, \
    boaros_tcp_coalesced, boaros_tcp_progress;
#define LWIP_PBUF_CUSTOM_DATA_INIT(p) do { \
  (p)->boaros_loopback_transfer = 0; (p)->boaros_udp_rx_borrowed = 0; \
  (p)->boaros_tcp_coalesced = 0; (p)->boaros_tcp_progress = 0; \
} while (0)
#define LWIP_NETIF_LOOPBACK 1
#define LWIP_HAVE_LOOPIF 1
#define LWIP_NETIF_LOOPBACK_MULTITHREADING 0
/* Built-in lo keeps TCP packets in kernel memory; wire interfaces keep all checks. */
#define LWIP_CHECKSUM_CTRL_PER_NETIF 1
#define LWIP_INLINE_IP_CHKSUM 1
#define LWIP_CHECKSUM_ON_COPY 1
#define BOAROS_LWIP_LOOPBACK_CHECKSUM_FLAGS \
    (NETIF_CHECKSUM_ENABLE_ALL & ~(NETIF_CHECKSUM_GEN_TCP | NETIF_CHECKSUM_CHECK_TCP))

/* Keep packet pools bounded independently of full TCP control blocks. */
/* 独立构建目录中的实验覆盖；不传宏时保留生产预算。 */
#ifndef BOAROS_LWIP_WINDOW_MSS
#define BOAROS_LWIP_WINDOW_MSS 32
#endif
#ifndef BOAROS_LWIP_POOL_SCALE
#define BOAROS_LWIP_POOL_SCALE 4
#endif
#ifndef BOAROS_LWIP_MEM_SCALE
#define BOAROS_LWIP_MEM_SCALE 4
#endif
#ifndef BOAROS_LWIP_LOOPBACK_BODY_SLOTS
#define BOAROS_LWIP_LOOPBACK_BODY_SLOTS 64U
#endif
#if BOAROS_LWIP_WINDOW_MSS != 8 && BOAROS_LWIP_WINDOW_MSS != 16 && BOAROS_LWIP_WINDOW_MSS != 32
#error "BOAROS_LWIP_WINDOW_MSS must be 8, 16, or 32"
#endif
#if BOAROS_LWIP_POOL_SCALE != 1 && BOAROS_LWIP_POOL_SCALE != 2 && BOAROS_LWIP_POOL_SCALE != 4
#error "BOAROS_LWIP_POOL_SCALE must be 1, 2, or 4"
#endif
#if BOAROS_LWIP_MEM_SCALE != 1 && BOAROS_LWIP_MEM_SCALE != 2 && BOAROS_LWIP_MEM_SCALE != 4
#error "BOAROS_LWIP_MEM_SCALE must be 1, 2, or 4"
#endif
#define MEM_ALIGNMENT 8
#define MEM_SIZE (256U * 1024U * BOAROS_LWIP_MEM_SCALE)
/* One maximum IP packet plus room for pbuf headers and control traffic. */
#define BOAROS_UDP_RX_RESERVE (68U * 1024U)
#define MEM_LIBC_MALLOC 0
#define MEMP_MEM_MALLOC 0
#define MEMP_NUM_UDP_PCB 0
#define BOAROS_LWIP_UDP_PCB_LIMIT 8192U
#define MEMP_NUM_TCP_PCB 0
/* Charge full PCBs from creation through final disposal, including TIME_WAIT. */
#define BOAROS_LWIP_TCP_PCB_LIMIT 2048U
/* Keep the shared packet heap's ACK/FIN reserve independent of this quota. */
#define BOAROS_TCP_PROGRESS_RESERVE (8U * 1024U)
/* LISTEN holds a smaller, separately charged object. Converting a bound
 * socket must not consume the last slot needed for an accepted connection. */
#define MEMP_NUM_TCP_PCB_LISTEN 0
#define BOAROS_LWIP_LISTEN_LIMIT BOAROS_LWIP_TCP_PCB_LIMIT
#define MEMP_NUM_TCP_SEG (256 * BOAROS_LWIP_POOL_SCALE)
#define MEMP_NUM_PBUF (128 * BOAROS_LWIP_POOL_SCALE)
#define PBUF_POOL_SIZE (128 * BOAROS_LWIP_POOL_SCALE)
#define PBUF_POOL_BUFSIZE 1536
#define TCP_MSS 1460
#define TCP_WND (BOAROS_LWIP_WINDOW_MSS * TCP_MSS)
#define TCP_SND_BUF (BOAROS_LWIP_WINDOW_MSS * TCP_MSS)
#define BOAROS_LWIP_TCP_AUTO_SEND_MAX (256U * 1024U)
#define BOAROS_LWIP_TCP_AUTO_LOOPBACK_SEND_MAX (512U * 1024U)
#define BOAROS_LWIP_TCP_AUTO_RECV_MAX (256U * 1024U)
#define BOAROS_LWIP_TCP_AUTO_LOOPBACK_RECV_MAX (512U * 1024U)
#define TCP_SND_QUEUELEN 384
#define LWIP_WND_SCALE 1
#define TCP_RCV_SCALE 3
/* Only connections routed over lo may use the larger segment and window. */
#ifndef BOAROS_LWIP_LOOPBACK_MSS
#define BOAROS_LWIP_LOOPBACK_MSS 16384U
#endif
#define BOAROS_LWIP_LOOPBACK_WINDOW 49152U

#define LWIP_STATS 1
#if BOAROS_COST_DIAGNOSTICS || defined(BOAROS_LWIP_SHARED_MEMORY)
/* 诊断长窗口避免 16 位包计数反复回绕；release 仍用上游默认宽度。 */
#define LWIP_STATS_LARGE 1
#endif
#define LWIP_STATS_DISPLAY 0
#define LWIP_DEBUG 0

#endif
