#include <kernel/io_uring_zcrx.h>
#include <kernel/bpf.h>
#include <kernel/network.h>
#include <kernel/async_io.h>
#include <kernel/bpf_vm.h>
#include <kernel/credentials.h>
#include <kernel/io_context.h>
#include <kernel/socket.h>
#include <kernel/socket_control.h>
#include <kernel/socket_task.h>
#include <kernel/pid.h>
#include <kernel/tty_task.h>
#include "../fs/uaccess_iov_internal.h"
#include "socket_state.h"
#include "packet_ring.h"

#include <arch/context.h>
#include <arch/timer.h>
#include <arch/uaccess.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/fs_context.h>
#include <kernel/files.h>
#include <kernel/vfs.h>
#include <kernel/mm.h>
#include <kernel/open_file.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>

#include "lwip/init.h"
#include "lwip/inet_chksum.h"
#include "boaros_lwip.h"
#include "lwip/etharp.h"
#include "lwip/snmp.h"
#include "lwip/memp.h"
#include "lwip/ip.h"
#include "lwip/ip_addr.h"
#include "lwip/netif.h"
#include "lwip/igmp.h"
#include "lwip/nd6.h"
#include "lwip/mld6.h"
#include "lwip/priv/nd6_priv.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "lwip/priv/boaros_reuseport.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "lwip/raw.h"
#include "lwip/prot/icmp.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/udp.h"

#include <stddef.h>
#include <stdint.h>

#include "net_namespace_internal.h"
#include "rtnetlink.h"

#define SOCKET_DGRAM 2
#define SOCKET_STREAM 1
#define SOCKET_SEQPACKET 5
#define SOCKET_RAW 3
#define NETLINK_COOKIE_SIZE 32U
#define PACKET_ETH_HEADER 14U
#define PACKET_ETH_ALL 3U
#define PACKET_HOST 0U
#define PACKET_BROADCAST 1U
#define PACKET_MULTICAST 2U
#define PACKET_OTHERHOST 3U
#define PACKET_OUTGOING 4U
#define UDP_MAX_PAYLOAD 65507U
#define UDP_INLINE_COPY_LIMIT 2048U
#define UDP_RETIRE_BATCH 4U
#define UDP_RECEIVE_DEFAULT 212992U
#define UDP_RECEIVE_LIMIT (UDP_RECEIVE_DEFAULT * 2U)
#define UDP_RECEIVE_BURST_LIMIT (UDP_RECEIVE_LIMIT * 2U)
#define SOCKET_DEFAULT_SEND_LIMIT 65536U
#define UDP_ERROR_RECORD_LIMIT 64U
#define UDP_ERROR_HISTORY 32U
#define UDP_ERROR_HISTORY_MS 30000U
#define RAW_MAX_PAYLOAD 65515U
#define SOCKET_RAW_HDRINCL 0x20000000U
#define SOCKET_WRITE_BATCH 4U
#define SOCKET_WRITE_RETRY_MS 250U
#define UNIX_STREAM_SPARE_MIN 128U
#define UNIX_STREAM_SPARE_MAX 256U
#define UNIX_STREAM_SPARE_LIMIT 64U
#define UDP_LOOPBACK_INLINE_MAX 176U
#define UDP_INLINE_SPARE_LIMIT 8U
#define SOCKET_PACKET_LOOPBACK_INLINE 2U

struct socket_packet {
    struct socket_packet *next;
    struct pbuf *payload;
    uint32_t length;
    uint32_t ipv4_destination;
    struct kernel_socket_address address;
    uint32_t consumed;
    uint8_t loopback, ipv4_present, ipv4_ifindex, ipv4_ttl;
    struct kernel_socket *unix_sender;
    uint32_t send_charge;
    uint32_t ipv4_local;
    struct kernel_socket_control *control;
    unsigned char data[];
};
_Static_assert(sizeof(struct socket_packet)==80,"IPv4 ancillary metadata fits packet alignment gaps");

struct socket_pending {
    struct socket_pending *next;
    struct kernel_socket *child;
};

struct socket_udp_pending {
    struct pbuf *head, *tail;
    ip_addr_t remote;
    uint32_t bytes, charge;
    uint16_t port;
    uint8_t has_pktinfo;
    struct kernel_socket_ipv4_pktinfo pktinfo;
};

struct socket_udp_errors {
    struct kernel_socket_ipv4_error *head, *tail;
    uint32_t bytes;
    unsigned count, next_sent;
    struct {
        struct boaros_lwip_udp4_wire wire;
        uint32_t time;
    } sent[UDP_ERROR_HISTORY];
};

struct socket_packet_options {
    struct kernel_mutex configuration;
    struct packet_ring *ring;
    struct kernel_socket *timer_next, **timer_previous;
    uint32_t deadline, version, reserve;
    uint32_t packets, drops, freezes;
};

struct socket_link { struct kernel_socket *next, *previous; uint64_t epoch; unsigned queued; };
struct kernel_socket_name {
    struct kernel_heap *heap;
    uint32_t references;
    uint16_t length;
    struct kernel_vfs_path *path;
    unsigned char bytes[];
};
struct socket_ipv6_member {
    struct socket_ipv6_member *next;
    ip6_addr_t group;
    uint8_t index;
    uint8_t active; /* Owns a reference in the current IPv6 netif generation. */
};
struct socket_ipv4_source_filter {
    unsigned count, include;
    uint32_t addresses[];
};
struct socket_ipv4_member {
    struct socket_ipv4_member *next;
    struct socket_ipv4_source_filter *filter;
    ip4_addr_t group;
    uint32_t address;
    uint8_t index;
};
struct unix_credentials {
    struct kernel_pid *pid;
    uint32_t uid,gid;
};
static void unix_cred_release(struct unix_credentials *cred)
{
    if(cred->pid)kernel_task_identity_put(cred->pid);
    cred->pid=NULL;
}

struct kernel_socket {
    /* Keep the state sampled on each read-ready check together. */
    struct socket_packet *packets_head;
    struct kernel_socket_read_request *read_request;
    unsigned pending_live;
    int pending_error;
    uint8_t type;
    uint8_t domain;
    uint8_t listening;
    uint8_t connected;
    uint8_t read_closed;
    uint8_t write_closed;
    uint8_t peer_closed;
    uint8_t connecting;
    struct kernel_heap *heap;
    struct kernel_raw_lock endpoint_lock;
    struct kernel_net_namespace *net_namespace;
    uint64_t netns_tag;
    struct kernel_bpf_program *filter;
    unsigned filter_locked;
    struct kernel_wait_queue wait;
    struct kernel_wait_queue async_events;
    struct socket_packet *packets_tail;
    struct socket_packet *retired_head, *retired_tail;
    struct socket_packet *udp_spares;
    struct socket_packet *udp_inline_spares;
    uint32_t receive_credit;
    uint32_t tcp_drain_data_out;
    uint64_t receive_sequence;
    uint64_t disconnects;
    struct socket_pending *pending_head;
    struct socket_pending *pending_tail;
    struct kernel_socket_write_request *writes_head, *writes_tail;
    struct kernel_socket *write_retry_next;
    struct kernel_socket *inet_next, **inet_previous;
    struct socket_link work_links[4];
    struct kernel_socket *listener;
    unsigned work_flags;
    uint8_t pending_ready, destroying;
    struct udp_pcb *udp;
    struct socket_udp_pending *udp_pending;
    struct socket_udp_errors *udp_errors;
    struct raw_pcb *raw;
    struct tcp_pcb *tcp;
    struct kernel_socket *peer;
    uint64_t receive_timeout_ns;
    uint64_t send_timeout_ns;
    uint32_t tx_limit;
    uint32_t tx_reserved;
    uint32_t tx_budget;
    uint32_t tcp_send_pressure_tick;
    union { uint32_t tcp_recv_consumed, udp_recv_consumed; };
    uint8_t tcp_send_fixed, tcp_send_stalled, tcp_send_pressure, tcp_recv_fixed;
    uint32_t unix_packets;
    uint64_t unix_memory;
    struct socket_packet *unix_stream_spares[2];
    uint8_t reuseaddr, reuseport;
    uint8_t keepalive, udp_icmp_error; /* Positive errno, independent of generic endpoint errors. */
    uint32_t keep_idle, keep_intvl, keep_cnt;
    struct kernel_socket_tcp_info retired_info;
    uint32_t retired_info_ms;
    uint8_t nodelay, cork;
#if BOAROS_USER_SMP
    uint8_t tcp_unstarted, pending_handoff, tcp_before_write;
#endif
    uint8_t broadcast, ipv4_ttl, multicast_ttl, oobinline, dont_route;
    uint8_t ipv4_multicast_loop, ipv4_multicast_all, ipv4_control, ipv4_hdrincl, ipv4_mtu_discover;
    struct socket_ipv4_member *ipv4_members;
    uint8_t ipv6_multicast_index, ipv6_multicast_hops, ipv6_multicast_loop, ipv6_multicast_all;
    struct socket_ipv6_member *ipv6_members;
    uint8_t bound_device, multicast_index;
    ip_addr_t multicast_source;
    uint32_t rx_bytes;
    uint32_t rx_limit;
    uint8_t udp_spare_count, udp_inline_spare_count, udp_retire_pending;
    uint8_t udp_recv_fixed;
    int error;
    uint8_t family;
    uint8_t v6only;
    struct kernel_socket_address saved_local;
    struct kernel_socket_address saved_peer;
    ip_addr_t udp_bind_ip;
    uint8_t explicit_bind;
    uint16_t explicit_port;
    uint8_t bind_address_no_port;
    uint8_t receive_retry;
    uint8_t write_blocked;
    uint32_t write_retry_ms;
    struct kernel_socket_write_request *active_writes;
    uint32_t unix_references, unix_backlog, unix_queued, unix_reserved;
    struct kernel_socket_name *unix_name, *unix_peer_name;
    struct kernel_vfs_path *unix_path;
    struct kernel_socket *unix_hash_next;
    struct kernel_socket *unix_peers, *unix_peer_next, **unix_peer_previous;
    struct kernel_wait_node unix_space;
    unsigned unix_space_wait;
    struct unix_credentials peercred;
    struct kernel_socket_control *rights_head;
    struct kernel_open_file_description *gc_file;
    struct kernel_socket *gc_next, *gc_work;
    uint32_t gc_inflight;
    unsigned gc_mark, passcred;
    uint32_t netlink_references, record_memory, netlink_port;
    uint32_t diagnostic_inode, diagnostic_uid;
    uint8_t netlink_admin, protocol;
    struct kernel_socket *netlink_next;
    struct kernel_socket *packet_next, **packet_previous;
    struct socket_packet_options *packet_options;
    uint32_t packet_index;
    uint16_t packet_protocol;
#if BOAROS_USER_SMP
    unsigned tcp_cpu;
    uint16_t tcp_prepare_mss;
    uint8_t udp_output_active;
#endif
    uint8_t tcp_loopback;
};

/* Link-level taps and their bind configuration share the IP qualification.
 * The atomic count avoids entering the protocol path when no tap is active. */
static struct kernel_socket *packet_taps;
static struct kernel_socket *packet_timer_head;
static unsigned packet_tap_count;

static int packet_taps_active(void)
{ return __atomic_load_n(&packet_tap_count,__ATOMIC_ACQUIRE)!=0; }

static int packet_hooked(const struct kernel_socket *socket)
{ return socket->packet_protocol && socket->packet_index!=UINT32_MAX; }

static void packet_tap_unlink(struct kernel_socket *socket)
{
    if (!socket->packet_previous) return;
    if (socket->packet_next) socket->packet_next->packet_previous=socket->packet_previous;
    *socket->packet_previous=socket->packet_next;
    socket->packet_previous=NULL;
    socket->packet_next=NULL;
    if (packet_hooked(socket)) __atomic_sub_fetch(&packet_tap_count,1U,__ATOMIC_RELEASE);
}

static void packet_tap_update(struct kernel_socket *socket,uint32_t index,uint16_t protocol)
{
    BOAROS_LWIP_UDP_INDEX_WRITE(index_guard);
    int was_hooked=packet_hooked(socket);
    socket->packet_index=index;
    socket->packet_protocol=protocol;
    if (!socket->packet_previous) {
        socket->packet_previous=&packet_taps;
        socket->packet_next=packet_taps;
        if (packet_taps) packet_taps->packet_previous=&socket->packet_next;
        packet_taps=socket;
    }
    if (!was_hooked && packet_hooked(socket)) __atomic_add_fetch(&packet_tap_count,1U,__ATOMIC_RELEASE);
    else if (was_hooked && !packet_hooked(socket)) __atomic_sub_fetch(&packet_tap_count,1U,__ATOMIC_RELEASE);
}
static struct netif *loopback_netif(void);
static void socket_work_ready_locked(struct socket_state_guard *state);

static void packet_timer_disarm(struct socket_packet_options *options)
{
    if (!options->timer_previous) return;
    *options->timer_previous = options->timer_next;
    if (options->timer_next)
        options->timer_next->packet_options->timer_previous = options->timer_previous;
    options->timer_previous = NULL;
    options->timer_next = NULL;
}

static void packet_timer_update(struct kernel_socket *socket)
{
    struct socket_packet_options *options = socket->packet_options;
    uint32_t deadline;
    if (!packet_ring_deadline(options->ring, &deadline)) {
        packet_timer_disarm(options);
        return;
    }
    if (options->timer_previous && options->deadline == deadline) return;
    packet_timer_disarm(options);
    struct kernel_socket **link = &packet_timer_head;
    while (*link && (int32_t)((*link)->packet_options->deadline - deadline) <= 0)
        link = &(*link)->packet_options->timer_next;
    options->deadline = deadline;
    options->timer_previous = link;
    options->timer_next = *link;
    if (*link) (*link)->packet_options->timer_previous = &options->timer_next;
    *link = socket;
    if (link == &packet_timer_head) {
        SOCKET_STATE(state);
        socket_work_ready_locked(state.owner);
    }
}

/* UNIX packet publication also changes its peer's quota, reference graph and
 * names. INET and netlink endpoint transactions touch only their own socket. */
static struct kernel_raw_lock *socket_endpoint_lock(struct kernel_socket *socket)
{
    return socket->domain==KERNEL_SOCKET_DOMAIN_UNIX ? &socket_state_lock : &socket->endpoint_lock;
}
#define SOCKET_ENDPOINT(name,socket) \
    struct socket_state_guard name __attribute__((cleanup(socket_state_release))); \
    name.owner=0; \
    socket_state_acquire_lock(&name,socket_endpoint_lock(socket))

/* Registration can outlive its FD. Its independent endpoint reference permits
 * close to revoke the queue and wake quota waiters without waiting for a pin. */
struct kernel_netlink_cookie {
    struct kernel_heap *heap;
    struct kernel_socket *socket;
    struct kernel_open_file_description *pin;
    struct socket_packet *packet;
    struct kernel_wait_token token;
    unsigned reserved;
};

/* A socket reference protects the pointer; an invocation takes its own program
 * reference so replacement never waits for packet execution under state locks. */
static int socket_filter_attached(const struct kernel_socket *socket)
{
#if defined(__loongarch__)
    uintptr_t filter;
    __asm__ volatile("ld.d %0, %1" : "=r"(filter) : "m"(socket->filter));
    return filter!=0;
#else
    return __atomic_load_n(&socket->filter,__ATOMIC_RELAXED)!=NULL;
#endif
}

static __attribute__((noinline)) struct kernel_bpf_program *
socket_filter_get_attached(struct kernel_socket *socket)
{
    SOCKET_ENDPOINT(state,socket);
    struct kernel_bpf_program *program=socket->filter;
    if(program)kernel_bpf_program_get(program);
    return program;
}
struct kernel_bpf_program *kernel_socket_filter_get(struct kernel_socket *socket)
{
    return socket_filter_attached(socket)?socket_filter_get_attached(socket):NULL;
}
int kernel_socket_filter_locked(struct kernel_socket *socket)
{ SOCKET_ENDPOINT(state,socket);return socket->filter_locked; }
int kernel_socket_filter_lock(struct kernel_socket *socket,int value)
{
    SOCKET_ENDPOINT(state,socket);
    if(socket->filter_locked && !value)return -KERNEL_EPERM;
    socket->filter_locked=!!value;return 0;
}
int kernel_socket_filter_set(struct kernel_socket *socket,struct kernel_bpf_program *program)
{
    SOCKET_ENDPOINT(state,socket);
    if(socket->filter_locked)return -KERNEL_EPERM;
    if(!program && !socket->filter)return -KERNEL_ENOENT;
    struct kernel_bpf_program *old=socket->filter;
    __atomic_store_n(&socket->filter,program,__ATOMIC_RELEASE);
    socket_state_release(&state);
    if(old)kernel_bpf_program_put(old);
    return 0;
}
static uint32_t socket_filter_run(struct kernel_bpf_program *program,
                                  const struct kernel_bpf_packet *packet)
{
    uint32_t result=kernel_bpf_filter(program,packet);
    kernel_bpf_program_put(program);
    return result;
}
static void socket_filter_inherit_locked(struct kernel_socket *child,struct kernel_socket *parent)
{
    struct kernel_bpf_program *program=parent->filter;
    child->filter_locked=parent->filter_locked;
    if(program)kernel_bpf_program_get(program);
    __atomic_store_n(&child->filter,program,__ATOMIC_RELEASE);
}
struct socket_filter_packet {
    struct pbuf *packet;
    const unsigned char *network;
    uint16_t network_length;
};
static int socket_filter_read(void *object,int64_t offset,void *buffer,uint32_t length)
{
    struct socket_filter_packet *view=object;
    unsigned char *out=buffer;
    if(offset<0) {
        if(offset<-(int64_t)view->network_length)return -1;
        uint32_t count=(uint32_t)-offset;
        if(count>length)count=length;
        __builtin_memcpy(out,view->network+view->network_length+offset,count);
        out+=count;length-=count;offset+=count;
    }
    if(!length)return 0;
    if(offset<0 || (uint64_t)offset+length>view->packet->tot_len)return -1;
    return pbuf_copy_partial(view->packet,out,(u16_t)length,(u16_t)offset)==length?0:-1;
}
static __attribute__((noinline)) int socket_ingress_filter_run(
    struct kernel_bpf_program *program,struct pbuf *p,struct netif *input,int ipv6,
    const void *network,uint16_t network_length,uint16_t header)
{
    struct socket_filter_packet view={p,network,network_length};
    uint16_t index=netif_get_index(input);
    struct kernel_bpf_packet packet={.object=&view,.length=p->tot_len,
        .protocol=ipv6?0x86dd:0x0800,.ifindex=index,.ingress_ifindex=index,
        .packet_type=(p->flags&PBUF_FLAG_LLBCAST)?1:(p->flags&PBUF_FLAG_LLMCAST)?2:0,
        .hardware_type=input->hwaddr_len?1:772,.payload_offset=header,
        .network_offset=network_length?-(int32_t)network_length:INT32_MIN,
        .link_offset=INT32_MIN,.read=socket_filter_read};
    uint32_t length=kernel_bpf_filter(program,&packet);
    kernel_bpf_program_put(program);
    if(!length)return 0;
    if(length<header)length=header;
    if(length<p->tot_len)pbuf_realloc(p,(u16_t)length);
    return 1;
}
static int socket_ingress_filter(struct kernel_socket *socket,struct pbuf *p,struct netif *input,
    int ipv6,const void *network,uint16_t network_length,uint16_t header)
{
    if(!socket)return 1;
    struct kernel_bpf_program *program=kernel_socket_filter_get(socket);
    return program?socket_ingress_filter_run(program,p,input,ipv6,network,network_length,header):1;
}

static void socket_ipv4_members_release(struct kernel_socket *);
static void socket_ipv6_members_release(struct kernel_socket *);
static void udp_received(void *,struct udp_pcb *,struct pbuf *,const ip_addr_t *,u16_t);
static int udp_receive_fits_locked(const struct kernel_socket *, uint32_t);
static int udp_receive_admit_locked(struct kernel_socket *, uint32_t, const struct netif *);
static void tcp_failed(void *,err_t);
static void socket_tcp_output(struct tcp_pcb *pcb);
static void socket_tcp_info_retire(struct tcp_pcb *);
static err_t socket_tcp_accepted(void *,struct tcp_pcb *,err_t);

static struct kernel_socket *tcp_filter_socket(const struct tcp_pcb *pcb)
{
    /* Raw lwIP callers own their opaque arguments. Only our registered
     * callbacks establish a socket association; LISTEN PCBs are smaller. */
    if (pcb->state==LISTEN) {
        const struct tcp_pcb_listen *listener=(const struct tcp_pcb_listen *)pcb;
        return listener->accept==socket_tcp_accepted?listener->callback_arg:NULL;
    }
    if (pcb->errf==tcp_failed) return pcb->callback_arg;
    /* Before accept installs the child's callbacks, lwIP borrows the live
     * listener. Closing the listener clears this link on pending children. */
    if (pcb->state==SYN_RCVD && pcb->listener && pcb->listener->accept==socket_tcp_accepted)
        return pcb->listener->callback_arg;
    return NULL;
}

static unsigned tcp_body_limit(struct tcp_pcb *pcb, uint32_t bytes)
{
    struct kernel_socket *socket=pcb->errf==tcp_failed ? pcb->callback_arg : NULL;
    if (!socket) return 0;
    const struct physical_page_allocator *pages=socket->heap->page_allocator;
    uint64_t total=physical_page_total(pages);
    /* A full body is a large heap allocation rounded to a buddy order.
     * Leave the physical low watermark to reclaim and protocol control. */
    unsigned order=0;
    while (((uint64_t)BOAROS_PAGE_SIZE << order) < bytes) ++order;
    uint64_t frame_pages=UINT64_C(1)<<order;
    if (physical_page_available(pages) <= total/50U + frame_pages) return 0;
    uint64_t slots=(total/256U)>>order;
    uint64_t heap_slots=((uint64_t)MEM_SIZE>>BOAROS_PAGE_SHIFT)>>order;
    return (unsigned)(slots<heap_slots?slots:heap_slots);
}

static void *tcp_storage_allocate(struct tcp_pcb *pcb, uint32_t size, void **context)
{
    struct kernel_socket *socket=pcb->errf==tcp_failed ? pcb->callback_arg : NULL;
    void *allocation;
    if (!socket || kernel_heap_allocate_nosleep(socket->heap,size,&allocation)) return NULL;
    *context=socket->heap;
    return allocation;
}

static void tcp_storage_release(void *context, void *allocation)
{ kernel_heap_release(context,allocation); }

static int socket_udp_ingress_filter(struct udp_pcb *pcb,struct pbuf *p,struct netif *input,
    int ipv6,const void *network,uint16_t network_length,uint16_t header)
{
    struct kernel_socket *socket=pcb->recv==udp_received?pcb->recv_arg:NULL;
    if (!socket_ingress_filter(socket,p,input,ipv6,network,network_length,header)) return 0;
    if (p->boaros_udp_rx_borrowed && socket) {
        /* Filtering can shorten the packet. Only an admissible record
         * should be copied out of the transient receive slot. */
        uint32_t charge=p->tot_len>header?p->tot_len-header:1;
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        if (!udp_receive_admit_locked(socket,charge,input)) {
            UDP_STATS_INC(udp.memerr);
            return 0;
        }
    }
    return 1;
}
static int socket_tcp_ingress_filter(struct tcp_pcb *pcb,struct pbuf *p,struct netif *input,
    int ipv6,const void *network,uint16_t network_length,uint16_t header)
{
    return socket_ingress_filter(tcp_filter_socket(pcb),p,input,ipv6,network,network_length,header);
}

int boaros_lwip_tcp_socket_unfiltered(struct tcp_pcb *pcb)
{
    struct kernel_socket *socket=tcp_filter_socket(pcb);
    return socket && !socket_filter_attached(socket);
}

/* Connection lifetime and record boundaries are independent properties. */
static int socket_connection_oriented(const struct kernel_socket *socket)
{ return socket->type == SOCKET_STREAM || socket->type == SOCKET_SEQPACKET; }
int kernel_socket_preserves_messages(const struct kernel_socket *socket)
{ return socket && (socket->type == SOCKET_DGRAM || socket->type == SOCKET_SEQPACKET ||
                    socket->type == SOCKET_RAW ||
                    socket->domain == KERNEL_SOCKET_DOMAIN_NETLINK); }
int kernel_socket_is_stream(const struct kernel_socket *socket)
{ return socket && socket->type == SOCKET_STREAM; }
int kernel_socket_is_seqpacket(const struct kernel_socket *socket)
{ return socket && socket->type == SOCKET_SEQPACKET; }
int kernel_socket_is_udp(const struct kernel_socket *socket)
{ return socket && socket->domain == KERNEL_SOCKET_DOMAIN_INET && socket->type == SOCKET_DGRAM; }
int kernel_socket_is_ipv4_raw(const struct kernel_socket *socket)
{ return socket && socket->type == SOCKET_RAW && socket->family == KERNEL_SOCKET_AF_INET; }
static int udp_has_pending(const struct kernel_socket *socket)
{ return __atomic_load_n(&socket->udp_pending,__ATOMIC_RELAXED)!=NULL; }
static int socket_prepare_send_locked(struct kernel_socket *socket)
{
    if (!kernel_socket_is_seqpacket(socket)) return 0;
    int result=socket->pending_error;
    if(result)socket->pending_error=0;
    else if(!socket->connected)result=-KERNEL_ENOTCONN;
    return result;
}
int kernel_socket_prepare_send(struct kernel_socket *socket)
{
    if(!kernel_socket_is_seqpacket(socket))return 0;
    SOCKET_STATE(state);
    return socket_prepare_send_locked(socket);
}
int kernel_socket_prepare_receive(struct kernel_socket *socket)
{
    if(!kernel_socket_is_seqpacket(socket))return 0;
    SOCKET_STATE(state);
    return socket->connected?0:-KERNEL_ENOTCONN;
}

static void address_export(const struct kernel_socket *socket,
                           const ip_addr_t *ip, uint16_t port,
                           struct kernel_socket_address *address)
{
    *address = (struct kernel_socket_address){.family = socket->family, .port = port};
    if (IP_IS_V6(ip)) {
        __builtin_memcpy(address->bytes, ip_2_ip6(ip)->addr, 16);
        address->scope = ip6_addr_zone(ip_2_ip6(ip));
    } else if (socket->family == KERNEL_SOCKET_AF_INET6 && !ip_addr_isany(ip)) {
        address->bytes[10] = address->bytes[11] = 0xff;
        __builtin_memcpy(address->bytes + 12, &ip_2_ip4(ip)->addr, 4);
    } else {
        __builtin_memcpy(address->bytes, &ip_2_ip4(ip)->addr, 4);
    }
}

enum socket_address_use { SOCKET_ADDRESS_CONNECT, SOCKET_ADDRESS_BIND, SOCKET_ADDRESS_SEND };
static int address_import(const struct kernel_socket *socket,
                          const struct kernel_socket_address *address,
                          ip_addr_t *ip, enum socket_address_use use)
{
    int binding=use==SOCKET_ADDRESS_BIND;
    if (address->family != socket->family) return -KERNEL_EAFNOSUPPORT;
    ip_addr_set_zero(ip);
    if (address->family == KERNEL_SOCKET_AF_INET) {
        IP_SET_TYPE(ip, IPADDR_TYPE_V4);
        __builtin_memcpy(&ip_2_ip4(ip)->addr, address->bytes, 4);
        /* Linux treats an IPv4 destination of INADDR_ANY as loopback. */
        if (!binding && ip4_addr_isany_val(*ip_2_ip4(ip)))
            IP4_ADDR(ip_2_ip4(ip), 127, 0, 0, 1);
    } else {
        static const uint8_t mapped[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (__builtin_memcmp(address->bytes, mapped, 12) == 0) {
            if (socket->v6only) return binding ? -KERNEL_EINVAL : -KERNEL_ENETUNREACH;
            IP_SET_TYPE(ip, IPADDR_TYPE_V4);
            __builtin_memcpy(&ip_2_ip4(ip)->addr, address->bytes + 12, 4);
        } else {
            IP_SET_TYPE(ip, IPADDR_TYPE_V6);
            __builtin_memcpy(ip_2_ip6(ip)->addr, address->bytes, 16);
            if (ip6_addr_has_scope(ip_2_ip6(ip), IP6_UNKNOWN)) {
                uint32_t index=address->scope ? address->scope : socket->bound_device;
                if (use==SOCKET_ADDRESS_SEND && socket->bound_device)index=socket->bound_device;
                if (use==SOCKET_ADDRESS_CONNECT && address->scope && socket->bound_device &&
                    address->scope!=socket->bound_device)return -KERNEL_EINVAL;
                if (use!=SOCKET_ADDRESS_SEND && ip6_addr_islinklocal(ip_2_ip6(ip)) && !index)
                    return -KERNEL_EINVAL;
                /* SEND preparation runs on the caller with only its endpoint
                 * lock. Keep this a value snapshot; owner-side routing checks
                 * interface existence after copying, under protocol ownership. */
                if (index>255U || (use!=SOCKET_ADDRESS_SEND && index && !kernel_netns_interface(socket->netns_tag,index)))
                    return binding?-KERNEL_ENODEV:-KERNEL_ENETUNREACH;
                ip6_addr_set_zone(ip_2_ip6(ip), (u8_t)index);
            }
            if (binding && !socket->v6only && ip_addr_isany(ip))
                IP_SET_TYPE(ip, IPADDR_TYPE_ANY);
        }
    }
    return 0;
}

static struct kernel_socket *inet_sockets;
/* A diagnostic dump or device change owns the default protocol mutex for
 * the whole walk. Announce the walk before borrowing the head. Insertions
 * only prepend; a concurrent final close must then take the default mutex
 * before it can unlink an element. Never hold the list lock across a visit. */
#if BOAROS_USER_SMP
static struct kernel_raw_lock inet_list_lock = {
    .rank=KERNEL_RAW_RANK_OBJECT, .initialized=KERNEL_RAW_INITIALIZED
};
static unsigned inet_walkers;
static struct kernel_socket *inet_first(void)
{
    KERNEL_RAW_SCOPE(guard,&inet_list_lock);
    inet_walkers++;
    return inet_sockets;
}
static void inet_walk_end(struct kernel_socket **cursor)
{
    (void)cursor;
    KERNEL_RAW_SCOPE(guard,&inet_list_lock);
    inet_walkers--;
}
#define FOR_EACH_INET(it) for (struct kernel_socket *it __attribute__((cleanup(inet_walk_end)))=inet_first(); it; it=it->inet_next)
#else
#define FOR_EACH_INET(it) for (struct kernel_socket *it=inet_sockets; it; it=it->inet_next)
#endif
static void inet_register(struct kernel_socket *socket)
{
#if BOAROS_USER_SMP
    KERNEL_RAW_SCOPE(guard,&inet_list_lock);
#endif
    socket->inet_next=inet_sockets;
    socket->inet_previous=&inet_sockets;
    if (inet_sockets) inet_sockets->inet_previous=&socket->inet_next;
    inet_sockets=socket;
}
static bool inet_unregister(struct kernel_socket *socket, bool concurrent)
{
#if BOAROS_USER_SMP
    KERNEL_RAW_SCOPE(guard,&inet_list_lock);
    if (concurrent && (inet_walkers || socket->ipv4_members || socket->ipv6_members)) return false;
#else
    (void)concurrent;
#endif
    if (!socket->inet_previous || *socket->inet_previous!=socket) __builtin_trap();
    *socket->inet_previous=socket->inet_next;
    if (socket->inet_next) socket->inet_next->inet_previous=socket->inet_previous;
    socket->inet_next=NULL;socket->inet_previous=NULL;
    return true;
}
static uint8_t socket_initialized;
static uint8_t socket_timer_running;
static uint8_t socket_device_failed;
static uint8_t network_stopping;
static inline int network_is_stopping(void)
{ return __atomic_load_n(&network_stopping,__ATOMIC_RELAXED); }
static struct kernel_wait_queue *network_work_queue;
static int (*network_udp_capacity)(void *);
static unsigned (*network_receive_inline)(void *);
static void *network_context;
static struct kernel_socket *write_retry_head;

enum { SOCKET_WORK_OUTPUT = 1, SOCKET_WORK_RECEIVE = 2, SOCKET_WORK_REAP = 4,
       SOCKET_WORK_LISTENER = 8, SOCKET_WORK_PROMOTE = 16, SOCKET_WORK_DEVICE_FAILED = 32,
       SOCKET_WORK_PUSH = 64 };
struct socket_work_queue { struct kernel_socket *head, *tail; unsigned slot; };
static struct socket_work_queue ready_work, pool_wait = {.slot = 1}, nic_wait = {.slot = 2}, receive_wait = {.slot = 3};
static uint64_t pool_generation, nic_generation, receive_generation;
/* Protected by socket_state_lock. The per-PCB marker belongs to its TCP
 * context. These masks carry readiness without holding a PCB pointer. */
static unsigned orphan_nic_wait, orphan_nic_ready;
#if BOAROS_USER_SMP
static unsigned pool_has_waiters, receive_has_waiters;
#endif
enum { UDP_WIRE_DRAINING = 1U << 31 };
static struct udp_wire_borrows {
    _Alignas(64) unsigned state;
} udp_wire_copies[BOAROS_MAX_CPUS];
static unsigned loopback_pending, nic_blocked, protocol_depth, service_cursor, capacity_cursor;
enum { PROTOCOL_RX_LOOPBACK = 1U, PROTOCOL_RX_VETH = 2U };
static unsigned protocol_rx_notification_deferred;
static unsigned socket_work_notification_deferred;
static unsigned receive_pool_inline;
#if BOAROS_COST_DIAGNOSTICS
static unsigned polling_snapshot[BOAROS_MAX_CPUS];
static inline unsigned *socket_poll_depth(void)
{
#if BOAROS_MAX_CPUS > 1
    return &polling_snapshot[kernel_cpu_current()->logical_id];
#else
    return polling_snapshot;
#endif
}
#endif
static struct kernel_io_context *protocol_owner;

static struct kernel_mutex protocol_mutex;
static unsigned protocol_mutex_initialized;
static struct kernel_io_context *protocol_current_owner(void);
static int capacity_ready(const struct socket_work_queue *queue, uint64_t generation);

#if BOAROS_USER_SMP
/* TCP packets enter this ring after IP has checked and removed its header.
 * Ownership of the pbuf (and any DMA loan) transfers with the ring entry. */
#define TCP_RX_RING 256U
#define TCP_RX_BATCH 16U
#define TCP_RX_LOOPBACK_BATCH 8U
#define TCP_RX_INLINE_BUDGET 8U
#define TCP_ROUTE_BUCKETS 64U
struct socket_tcp_input {
    struct pbuf *packet;
    struct netif *interface;
    ip_addr_t src, dst;
    const void *network;
    uint16_t network_length;
    uint8_t route_bucket;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t queued_ticks;
#endif
};
enum { TCP_INPUT_WAKE_SLOTS = 4 };
struct socket_tcp_input_wake {
    struct kernel_socket *sockets[TCP_INPUT_WAKE_SLOTS];
    uint32_t events[TCP_INPUT_WAKE_SLOTS];
    unsigned count;
};
struct socket_tcp_input_notifications {
    struct kernel_wait_notification wakes[TCP_INPUT_WAKE_SLOTS];
    unsigned count;
};
struct socket_tcp_owner {
    struct kernel_mutex mutex;
    struct boaros_lwip_tcp_context context;
    /* Locally qualified lookup uses the same bucket number as dispatch. */
    struct tcp_pcb *input_buckets[TCP_ROUTE_BUCKETS];
    struct kernel_thread_join worker;
    struct kernel_wait_queue work;
    struct socket_work_queue ready;
    /* Ring producers and consumers do not share the endpoint lock. The
     * worker joins both locks when it prepares to sleep. */
    struct kernel_raw_lock ingress;
    struct socket_tcp_input ring[TCP_RX_RING];
    /* The protocol mutex protects the claimed prefix until the consumer
     * finishes. Producers can reuse its ring slots as soon as it is copied. */
    struct socket_tcp_input input_batch[TCP_RX_BATCH];
    struct pbuf *input_train[TCP_RX_BATCH];
    struct socket_tcp_input_wake *input_wake;
    unsigned index, head, count, depth, nic_blocked, timewait_count;
    uint8_t timer_running, stopping, waiting;
    /* While holding the protocol mutex, the sender can claim a FIFO prefix. */
    uint8_t defer_local_wake, local_input_queued, local_prefix;
};
static struct socket_tcp_owner tcp_owners[BOAROS_MAX_CPUS-1];
static unsigned tcp_owner_count;
/* lwIP owns the built-in lo for the entire boot. Its mutable eligibility and
 * the legacy queue's publication are serialized with direct ring admission. */
static struct netif *fast_loopback;
enum { LOOPBACK_AVAILABLE=1, LOOPBACK_LEGACY=2, LOOPBACK_GENERATION=4 };
static uint64_t fast_loopback_state;
static struct tcp_pcb *tcp_routes[TCP_ROUTE_BUCKETS];
/* The four-tuple hash cannot answer an ephemeral-port probe. Index the same
 * owners by local port through TIME_WAIT, until the route is retired. */
#define TCP_PORT_BUCKETS 512U
static struct tcp_pcb *tcp_ports[TCP_PORT_BUCKETS];
static unsigned tcp_owner_active[BOAROS_MAX_CPUS];
static struct kernel_raw_lock tcp_route_lock = {
    .rank=KERNEL_RAW_RANK_OBJECT, .initialized=KERNEL_RAW_INITIALIZED
};

static struct socket_tcp_owner *current_tcp_owner(void)
{ return kernel_io_context_inline()->socket_tcp_owner; }

static struct socket_tcp_owner *tcp_owner_at(unsigned cpu)
{
    if (!cpu || cpu >= BOAROS_MAX_CPUS) __builtin_trap();
    return &tcp_owners[cpu-1];
}

static unsigned tcp_socket_cpu(const struct kernel_socket *socket)
{
    /* A lock on the selected context is required before touching its PCB.
     * Queue callers already hold the lock used to publish the CPU number. */
    return __atomic_load_n(&socket->tcp_cpu,__ATOMIC_RELAXED);
}

static int tcp_owner_take_waiting(struct socket_tcp_owner *owner)
{
    /* Both producers synchronize with sleep registration, each under its own
     * lock. Exactly one consumes the shared notification hint. */
    return __atomic_load_n(&owner->waiting,__ATOMIC_RELAXED) &&
        __atomic_exchange_n(&owner->waiting,0,__ATOMIC_RELAXED);
}
static int tcp_owner_stopping(const struct socket_tcp_owner *owner)
{ return __atomic_load_n(&owner->stopping,__ATOMIC_RELAXED); }

static int tcp_owner_lock(struct kernel_socket_protocol_scope *scope,
                          struct socket_tcp_owner *owner,int try_only)
{
    struct kernel_io_context *io=kernel_io_context_inline();
    *scope=(struct kernel_socket_protocol_scope){.tcp_owner=owner};
    if (io->socket_tcp_owner==owner) {
        owner->depth++;
        return 1;
    }
    if (io->socket_tcp_owner) __builtin_trap();
    scope->interrupts=arch_interrupt_save();
    if (try_only) {
        if (!kernel_mutex_try_lock(&owner->mutex,&scope->guard)) {
            arch_interrupt_restore(scope->interrupts);
            return 0;
        }
    } else {
        COST_SCOPE(acquire, NETWORK_TCP_LOCK_TICKS);
        kernel_mutex_lock(&owner->mutex,&scope->guard);
    }
    if (owner->depth || io->allocation_depth==UINT32_MAX) __builtin_trap();
    owner->depth=1;
    io->socket_tcp_owner=owner;
    io->allocation_depth++;
    scope->outer=1;
    kernel_assert_can_block();
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    return 1;
}
#endif

static struct kernel_io_context *protocol_current_owner(void)
{
    return __atomic_load_n(&protocol_owner, __ATOMIC_RELAXED);
}

int kernel_socket_lock_interface_metadata(struct kernel_lock_guard *guard)
{
    if (!__atomic_load_n(&protocol_mutex_initialized, __ATOMIC_ACQUIRE)) return 0;
    if (protocol_current_owner() != kernel_io_context_current())
        kernel_mutex_lock(&protocol_mutex, guard);
    return 1;
}

static inline int protocol_lock(struct kernel_socket_protocol_scope *scope, int try_only)
{
    struct kernel_io_context *owner = kernel_io_context_current();
    if (protocol_current_owner() == owner) {
        if (!protocol_depth || protocol_depth == UINT32_MAX) __builtin_trap();
        /* 外层mutex随任务保活；抢占者不能改变深度，嵌套借用保留当前IRQ状态。 */
        scope->outer = 0;
        protocol_depth++;
        return 1;
    }
    scope->interrupts=arch_interrupt_save();
    scope->guard=(struct kernel_lock_guard){0};
    if (!__atomic_load_n(&protocol_mutex_initialized, __ATOMIC_RELAXED)) {
        /* 首次入口在 CPU0；远端只在看见发布后进入。 */
        kernel_mutex_init(&protocol_mutex, 25, (uintptr_t)&protocol_mutex);
#if BOAROS_USER_SMP
        boaros_lwip_ip_init(kernel_cpu_get_boot_count());
#endif
        __atomic_store_n(&protocol_mutex_initialized, 1, __ATOMIC_RELEASE);
    }
    /* 竞争者的 guard 留在自己的调用栈；mutex 可调度等待其他协议 owner。 */
    if (try_only) {
        if (!kernel_mutex_try_lock(&protocol_mutex, &scope->guard)) return 0;
    } else kernel_mutex_lock(&protocol_mutex, &scope->guard);
    if (protocol_depth || protocol_current_owner()) __builtin_trap();
    scope->outer = 1;
    __atomic_store_n(&protocol_owner, owner, __ATOMIC_RELAXED);
    if (owner->allocation_depth == UINT32_MAX) __builtin_trap();
    owner->allocation_depth++;
    protocol_depth = 1;
    /* 协议内部允许定时器抢占；任何 raw 临界区都不能越过这个入口。 */
    kernel_assert_can_block();
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    return 1;
}

static void socket_work_ready(void)
{
    SOCKET_STATE(state);
    socket_work_ready_locked(state.owner);
}

static __attribute__((noinline)) int take_deferred_socket_work(void)
{
    SOCKET_STATE(state);
    socket_work_notification_deferred = 0;
    return ready_work.head || capacity_ready(&pool_wait, pool_generation) ||
        write_retry_head;
}

/* Port assignment and listener management share the default context with
 * incoming handshakes. The caller can enter it without moving to CPU 0. */
static int tcp_control_local(struct kernel_socket_protocol_scope *scope,int need_ip)
{
#if BOAROS_USER_SMP
    if (boaros_lwip_parallel_enabled() && protocol_current_owner()!=kernel_io_context_current() &&
        __atomic_load_n(&protocol_mutex_initialized,__ATOMIC_ACQUIRE)) {
        *scope=(struct kernel_socket_protocol_scope){0};
        (void)protocol_lock(scope,0);
        if (need_ip) boaros_lwip_ip_lock(&scope->ip_guard);
        return 1;
    }
#else
    (void)scope;(void)need_ip;
#endif
    return 0;
}

static int protocol_enter(struct kernel_socket_protocol_scope *scope, int try_only, int local_only)
{
#if BOAROS_USER_SMP
    scope->tcp_owner=0;
    scope->ip_guard.lock=0;
    scope->service=(struct kernel_service_scope){0};
    /* Loopback packet taps can borrow a caller's UDP submission scope. */
    if (protocol_current_owner() == kernel_io_context_current()) return protocol_lock(scope, try_only);
    /* With only CPU 0 online, the protocol mutex suffices to keep the
     * caller in the right execution context across a preemption. */
    if (kernel_cpu_get_boot_count() > 1 && !kernel_service_scope_try_local(&scope->service)) {
        if (local_only) return 0;
        kernel_service_scope_begin(&scope->service);
    }
#else
#if BOAROS_MAX_CPUS > 1
    if (local_only && kernel_cpu_current()->logical_id) return 0;
#else
    (void)local_only;
#endif
#endif
    kernel_assert_service_context();
    int entered=protocol_lock(scope,try_only);
    if (!entered) {
#if BOAROS_USER_SMP
        kernel_service_scope_end(&scope->service);
#endif
        arch_interrupt_restore(scope->interrupts);
    }
#if BOAROS_USER_SMP
    else if (scope->outer && boaros_lwip_parallel_enabled()) boaros_lwip_ip_lock(&scope->ip_guard);
#endif
    return entered;
}
void kernel_socket_protocol_enter(struct kernel_socket_protocol_scope *scope)
{ (void)protocol_enter(scope, 0, 0); }
void kernel_socket_protocol_leave(struct kernel_socket_protocol_scope *scope)
{
#if BOAROS_USER_SMP
    if (scope->tcp_owner) {
        struct socket_tcp_owner *owner=scope->tcp_owner;
        struct kernel_io_context *io=kernel_io_context_inline();
        if (io->socket_tcp_owner!=owner || !owner->depth) __builtin_trap();
        if (--owner->depth) return;
        if (!scope->outer || !io->allocation_depth) __builtin_trap();
        (void)arch_interrupt_save();
        io->socket_tcp_owner=0;
        io->allocation_depth--;
        kernel_lock_release(&scope->guard);
        arch_interrupt_restore(scope->interrupts);
        return;
    }
    if (scope->outer && scope->ip_guard.lock) boaros_lwip_ip_unlock(&scope->ip_guard);
#endif
    if (!scope->outer) {
        if (protocol_depth <= 1 || protocol_current_owner() != kernel_io_context_current()) __builtin_trap();
        protocol_depth--;
        return;
    }
    (void)arch_interrupt_save();
    struct kernel_io_context *owner=protocol_current_owner();
    if (protocol_depth != 1 || owner != kernel_io_context_current() ||
        !owner->allocation_depth) __builtin_trap();
    unsigned rx = protocol_rx_notification_deferred;
    protocol_rx_notification_deferred = 0;
    int publish_work = ((rx & PROTOCOL_RX_LOOPBACK) && loopback_pending) ||
                       ((rx & PROTOCOL_RX_VETH) && kernel_veth_pending());
    if (socket_work_notification_deferred)
        publish_work |= take_deferred_socket_work();
    protocol_depth = 0;
    owner->allocation_depth--;
    __atomic_store_n(&protocol_owner, 0, __ATOMIC_RELAXED);
    kernel_lock_release(&scope->guard);
#if BOAROS_USER_SMP
    /* 先归还协议owner，再允许恢复用户CPU资格；不能带mutex等待迁移。 */
    kernel_service_scope_end(&scope->service);
#endif
    if (publish_work) socket_work_ready();
    arch_interrupt_restore(scope->interrupts);
}
void kernel_socket_pbuf_free(struct pbuf *payload)
{
#if BOAROS_USER_SMP
    if (boaros_lwip_parallel_enabled()) {
        pbuf_free(payload);
        return;
    }
#endif
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    pbuf_free(payload);
    kernel_socket_protocol_leave(&irq);
}

void kernel_socket_pbuf_free_batch(void *const *payloads, unsigned count)
{
    struct kernel_socket_protocol_scope scope;
    int serial = !boaros_lwip_parallel_enabled();
    if (serial) kernel_socket_protocol_enter(&scope);
    for (unsigned i = 0; i < count; i++) pbuf_free(payloads[i]);
    if (serial) kernel_socket_protocol_leave(&scope);
}
/* The protocol owner exclusively edits the chain. Admission only samples
 * whether a destination has already been selected for the datagram. */
static struct pbuf *udp_pending_take(struct kernel_socket *socket)
{
    struct socket_udp_pending *pending=socket->udp_pending;
    if (!pending) return NULL;
    __atomic_store_n(&socket->udp_pending,NULL,__ATOMIC_RELAXED);
    struct pbuf *payload=pending->head;
    kernel_heap_release(socket->heap,pending);
    return payload;
}

static void udp_pending_discard(struct kernel_socket *socket)
{
    struct pbuf *payload=udp_pending_take(socket);
    if (payload) kernel_socket_pbuf_free(payload);
}
static void socket_protocol_enter(struct kernel_socket_protocol_scope *scope,
                                  const struct kernel_socket *socket)
{
#if BOAROS_USER_SMP
    if (!socket) { kernel_socket_protocol_enter(scope); return; }
    for (;;) {
        unsigned cpu=tcp_socket_cpu(socket);
        if (cpu) (void)tcp_owner_lock(scope,tcp_owner_at(cpu),0);
        else if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET || socket->type!=SOCKET_STREAM ||
                 socket->netns_tag || !tcp_control_local(scope,1))
            kernel_socket_protocol_enter(scope);
        if (tcp_socket_cpu(socket)==cpu) return;
        kernel_socket_protocol_leave(scope);
    }
#else
    (void)socket;
    kernel_socket_protocol_enter(scope);
#endif
}
#if BOAROS_USER_SMP
static void tcp_control_enter(struct kernel_socket_protocol_scope *base,
                              struct kernel_socket_protocol_scope *remote,unsigned cpu)
{
    if (!base->outer) __builtin_trap();
    boaros_lwip_ip_unlock(&base->ip_guard);
    (void)tcp_owner_lock(remote,tcp_owner_at(cpu),0);
}

static void tcp_control_leave(struct kernel_socket_protocol_scope *base,
                              struct kernel_socket_protocol_scope *remote)
{
    kernel_socket_protocol_leave(remote);
    boaros_lwip_ip_lock(&base->ip_guard);
}
#endif
static void socket_work_ready_locked(struct socket_state_guard *state)
{
    if(!state->work_prepared && network_work_queue) {
        state->work_prepared=1;
        (void)kernel_wait_cursor_prepare(network_work_queue,&state->work);
    }
}

static int socket_defer_worker(void)
{
    struct kernel_io_context *owner = protocol_current_owner();
    if (!owner || owner != kernel_io_context_current() || boaros_lwip_parallel_enabled())
        return 0;
    /* The current owner can service this work before giving up the protocol. */
    socket_work_notification_deferred = 1;
    return 1;
}

static int caller_owns_protocol(void)
{
#if BOAROS_USER_SMP
    if (current_tcp_owner()) return 1;
#endif
    return protocol_current_owner()==kernel_io_context_current() && protocol_depth;
}

static unsigned orphan_nic_context(void)
{
#if BOAROS_USER_SMP
    struct socket_tcp_owner *owner = current_tcp_owner();
    if (owner) return owner->index;
#endif
    return 0;
}

static void orphan_nic_register_locked(struct socket_state_guard *state,
    struct tcp_pcb *pcb, uint64_t generation)
{
    if (!pcb || network_stopping || socket_device_failed) return;
    unsigned mask = 1U << orphan_nic_context();
    pcb->boaros_nic_retry = 1;
    orphan_nic_wait |= mask;
    if (generation != nic_generation) {
        orphan_nic_ready |= mask;
#if BOAROS_USER_SMP
        struct socket_tcp_owner *owner=current_tcp_owner();
        if (owner) {
            if (!tcp_owner_stopping(owner) && tcp_owner_take_waiting(owner))
                socket_state_notify(state,&owner->work);
            return;
        }
#endif
        socket_work_ready_locked(state);
    }
}

static struct socket_work_queue *socket_ready_queue(const struct kernel_socket *socket)
{
#if BOAROS_USER_SMP
    unsigned cpu=tcp_socket_cpu(socket);
    if (cpu) return &tcp_owner_at(cpu)->ready;
#else
    (void)socket;
#endif
    return &ready_work;
}

static void work_remove_locked(struct socket_work_queue *queue, struct kernel_socket *socket)
{
    struct socket_link *link = &socket->work_links[queue->slot];
    if (!link->queued) return;
    if (link->previous) link->previous->work_links[queue->slot].next = link->next;
    else queue->head = link->next;
    if (link->next) link->next->work_links[queue->slot].previous = link->previous;
    else queue->tail = link->previous;
    *link = (struct socket_link){0};
#if BOAROS_USER_SMP
    if (queue==&pool_wait && !queue->head) __atomic_store_n(&pool_has_waiters,0,__ATOMIC_RELEASE);
    if (queue==&receive_wait && !queue->head) __atomic_store_n(&receive_has_waiters,0,__ATOMIC_RELEASE);
#endif
}
/* Caller holds the shared work-list lock through membership publication. */
static void work_add_locked(struct socket_work_queue *queue, struct kernel_socket *socket, uint64_t epoch)
{
    if (socket->destroying || socket->domain != KERNEL_SOCKET_DOMAIN_INET) return;
    struct socket_link *link = &socket->work_links[queue->slot];
    if (link->queued) return;
    *link = (struct socket_link){.previous = queue->tail, .queued = 1, .epoch = epoch};
    if (queue->tail) queue->tail->work_links[queue->slot].next = socket;
    else queue->head = socket;
    queue->tail = socket;
#if BOAROS_USER_SMP
    if (queue==&pool_wait) __atomic_store_n(&pool_has_waiters,1,__ATOMIC_RELEASE);
    if (queue==&receive_wait) __atomic_store_n(&receive_has_waiters,1,__ATOMIC_RELEASE);
#endif
}
static void socket_schedule_locked(struct kernel_socket *socket,unsigned flags,
                                   struct socket_state_guard *notifications)
{
    if (socket->destroying || socket->domain != KERNEL_SOCKET_DOMAIN_INET) return;
#if BOAROS_USER_SMP
    unsigned cpu=tcp_socket_cpu(socket);
    if (cpu && tcp_owner_stopping(tcp_owner_at(cpu))) return;
#endif
    socket->work_flags |= flags;
#if BOAROS_USER_SMP
    if (socket->udp_output_active) return;
#endif
    struct socket_work_queue *queue=socket_ready_queue(socket);
    unsigned queued = socket->work_links[queue->slot].queued;
    work_add_locked(queue, socket, 0);
    if (!queued) {
#if BOAROS_USER_SMP
        if (cpu) {
            struct socket_tcp_owner *owner=tcp_owner_at(cpu);
            if (tcp_owner_take_waiting(owner)) socket_state_notify(notifications,&owner->work);
            return;
        }
#endif
        if (!socket_defer_worker()) socket_work_ready_locked(notifications);
    }
}
static void socket_schedule(struct kernel_socket *socket, unsigned flags)
{
    SOCKET_STATE(state);
    socket_schedule_locked(socket,flags,state.owner);
}
static int udp4_output_socket(const struct kernel_socket *socket)
{
    return socket->type == SOCKET_DGRAM && kernel_socket_family(socket) == KERNEL_SOCKET_AF_INET;
}

static void udp4_forget_path(struct kernel_socket *socket)
{
    if (!udp4_output_socket(socket)) return;
#if BOAROS_USER_SMP
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
#endif
    socket->udp->boaros_path4.ip.generation = 0;
}

#if BOAROS_USER_SMP
static int udp4_begin_output_locked(struct kernel_socket_write_request *request)
{
    /* The same qualification covers queued, synchronous and resolved sends.
     * Admission must not pass a request already published on the work list. */
    struct kernel_socket *socket=request->socket;
    if (socket->udp_output_active || socket->writes_head) return 0;
    socket->udp_output_active=1;
    request->udp_output_owned=1;
    return 1;
}

static void udp4_end_output_locked(struct kernel_socket_write_request *request,
    struct socket_state_guard *state)
{
    struct kernel_socket *socket=request->socket;
    socket->udp_output_active=0;
    request->udp_output_owned=0;
    if (socket->writes_head || socket->work_flags) socket_schedule_locked(socket,0,state);
}

static void udp4_end_output(struct kernel_socket_write_request *request)
{
    SOCKET_STATE(state);
    udp4_end_output_locked(request,state.owner);
}
#endif

static void socket_pool_wait(struct kernel_socket *socket)
{
    SOCKET_STATE(state);
    work_remove_locked(&pool_wait, socket);
    work_add_locked(&pool_wait,socket,__atomic_load_n(&pool_generation,__ATOMIC_RELAXED));
}
static void receive_capacity(void)
{
#if BOAROS_USER_SMP
    if (!__atomic_load_n(&receive_has_waiters,__ATOMIC_ACQUIRE)) return;
#endif
    SOCKET_STATE(irq);
    if (receive_wait.head) {
        receive_generation++;
        socket_work_ready_locked(irq.owner);
    }
}
static void protocol_work_ready(void)
{
    /* loopback队列只有协议owner生产/消费；已有待处理包时不重复通知。 */
    if(loopback_pending)return;
    loopback_pending=1;
    /* The serial owner may consume this packet in its current turn. Only
     * publish work that survives that turn, including packets sent by timers. */
    if (!boaros_lwip_parallel_enabled() &&
        protocol_current_owner()==kernel_io_context_current()) {
        protocol_rx_notification_deferred|=PROTOCOL_RX_LOOPBACK;
        return;
    }
    socket_work_ready();
}
void kernel_socket_veth_ready(void)
{
    if(!boaros_lwip_parallel_enabled() &&
       protocol_current_owner()==kernel_io_context_current())
        protocol_rx_notification_deferred|=PROTOCOL_RX_VETH;
    else socket_work_ready();
}
static void protocol_capacity(int pool)
{
    if (pool != -1 && pool != MEMP_TCP_SEG && pool != MEMP_PBUF && pool != MEMP_PBUF_POOL
#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
        && pool != MEMP_TCP_LOOPBACK_BODY
#endif
#if BOAROS_LWIP_WIRE_BODY_SLOTS
        && pool != MEMP_TCP_WIRE_BODY
#endif
#if BOAROS_LWIP_SHARED_VIEW_SLOTS
        && pool != MEMP_PBUF_SHARED_VIEW
#endif
        ) return;
    /* 协议池及其等待链归协议 owner；只在实际有等待者时触碰
     * 跨核端点状态与worker通知存储，真实归还仍逐次推进代次。 */
#if BOAROS_USER_SMP
    if (boaros_lwip_parallel_enabled()) {
        __atomic_fetch_add(&pool_generation,1,__ATOMIC_RELAXED);
        if (!__atomic_load_n(&pool_has_waiters,__ATOMIC_ACQUIRE)) return;
        SOCKET_STATE(state);
        if (pool_wait.head) socket_work_ready_locked(state.owner);
        return;
    }
#endif
    /* In serial mode the protocol owner also owns pool_wait. Publish each
     * return, and wake the worker only when the head first becomes eligible. */
    uint64_t previous = pool_generation++;
    struct kernel_socket *waiting = pool_wait.head;
    if (waiting && waiting->work_links[pool_wait.slot].epoch == previous && !receive_pool_inline &&
        !socket_defer_worker())
        socket_work_ready();
}
static struct kernel_socket_service_result socket_service_owned(
    struct kernel_socket_protocol_scope *scope, struct kernel_socket_service_budget budget,
    int report_pending);
static int service_capacity(int pool_only);

static void service_inline(struct kernel_socket_protocol_scope *scope)
{
    /* raw API已返回但outer资格尚未交接；同步回调借用scope时不重入服务。 */
    if (scope->outer
#if BOAROS_USER_SMP
        && !scope->tcp_owner
#endif
        )
        (void)socket_service_owned(scope, (struct kernel_socket_service_budget){8, 8, 1}, 0);
}

/* The list itself owns no socket reference.
 * A socket must remove its entry before its OFD frees it.  Entries stay
 * ordered by write_retry_ms so the earliest retry is the head. */
static void write_retry_disarm(struct kernel_socket *socket)
{
    /* Only this PCB's protocol owner arms a retry. A released pool wait or
     * deadline can clear the flag concurrently; recheck it under the list lock. */
    if (!__atomic_load_n(&socket->write_blocked,__ATOMIC_RELAXED)) return;
#if BOAROS_USER_SMP
    struct socket_state_guard state __attribute__((cleanup(socket_state_release)))={.owner=0};
    if (boaros_lwip_parallel_enabled()) socket_state_acquire(&state);
#endif
    struct kernel_socket **link;
    if (!socket->write_blocked) return;
    for (link = &write_retry_head; *link != 0;
         link = &(*link)->write_retry_next) {
        if (*link == socket) {
            *link = socket->write_retry_next;
            socket->write_retry_next = 0;
            __atomic_store_n(&socket->write_blocked,0,__ATOMIC_RELAXED);
            return;
        }
    }
    __builtin_trap();
}

static void write_retry_arm(struct kernel_socket *socket)
{
#if BOAROS_USER_SMP
    struct socket_state_guard state __attribute__((cleanup(socket_state_release)))={.owner=0};
    if (boaros_lwip_parallel_enabled()) socket_state_acquire(&state);
#endif
    write_retry_disarm(socket);
    socket->write_retry_ms = sys_now() + SOCKET_WRITE_RETRY_MS;
    struct kernel_socket **link = &write_retry_head;
    while (*link != 0 &&
           (int32_t)((*link)->write_retry_ms - socket->write_retry_ms) <= 0)
        link = &(*link)->write_retry_next;
    socket->write_retry_next = *link;
    *link = socket;
    __atomic_store_n(&socket->write_blocked,1,__ATOMIC_RELAXED);
#if BOAROS_USER_SMP
    if (link==&write_retry_head && tcp_socket_cpu(socket)) socket_work_ready_locked(state.owner);
#endif
}

static int lwip_error(err_t error)
{
    switch (error) {
    case ERR_OK: return 0;
    case ERR_MEM: return -KERNEL_ENOMEM;
    case ERR_USE: return -KERNEL_EADDRINUSE;
    case ERR_VAL: return -KERNEL_EINVAL;
    case ERR_RTE: return -KERNEL_ENETUNREACH;
    case ERR_INPROGRESS: return -KERNEL_EINPROGRESS;
    case ERR_WOULDBLOCK: return -KERNEL_EAGAIN;
    case ERR_ABRT: return -KERNEL_ECONNABORTED;
    case ERR_RST: return -KERNEL_ECONNRESET;
    case ERR_CONN: return -KERNEL_ENOTCONN;
    case ERR_MSGSIZE: return -KERNEL_EMSGSIZE;
    default: return -KERNEL_EIO;
    }
}

static void tcp_publish_capacity_locked(struct kernel_socket *socket);
static uint32_t tcp_admission_capacity_locked(const struct kernel_socket *socket);

static void wake_socket(struct kernel_socket *socket)
{
    struct socket_state_guard *state=socket_state_owner(socket_endpoint_lock(socket));
    if(socket->domain==KERNEL_SOCKET_DOMAIN_INET && socket->type==SOCKET_STREAM &&
       caller_owns_protocol()) {
#if BOAROS_USER_SMP
        /* CPU0 can wake shared-pool waiters; only the socket's own
         * protocol context may refresh capacity from its PCB. */
        unsigned cpu=tcp_socket_cpu(socket);
        if (current_tcp_owner()==(cpu?tcp_owner_at(cpu):NULL))
#endif
            tcp_publish_capacity_locked(socket);
    }
    socket_state_notify(state,&socket->wait);
}
static void unix_stream_ready(struct kernel_socket *socket, uint32_t events)
{ socket_state_notify_event(socket_state_owner(&socket_state_lock),&socket->wait,events); }

static void socket_async(struct kernel_socket *socket,unsigned reason)
{ socket_state_async(socket_state_owner(socket_endpoint_lock(socket)),&socket->async_events,reason); }
static void socket_async_close(struct kernel_socket *socket)
{
    if (kernel_wait_queue_close(&socket->async_events)) __builtin_trap();
    for (;;) {
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(&socket->async_events);
        if (!status) break;
        if (status!=KERNEL_SCHEDULER_STATUS_BUSY) __builtin_trap();
        kernel_wait_backend_quiesce();
    }
}
/* UNIX reference edges share one sleepable lock. Packet ownership, UID quota
 * and cleanup owners use socket state, including controls without graph edges.
 * No OFD final put or user access occurs in either lock domain. */
static struct kernel_mutex rights_mutex;
static unsigned rights_initialized, rights_dirty, rights_active, rights_retry_pending;
static unsigned rights_releasing;
static uint64_t rights_unix_inflight, rights_queued;
static uint32_t rights_retry_ms;
static struct kernel_socket *unix_sockets;
static struct kernel_socket_control *rights_retired;
static void rights_acquire(struct kernel_lock_guard *guard)
{
    if (!__atomic_load_n(&rights_initialized,__ATOMIC_ACQUIRE)) {
        KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
        if (!rights_initialized) {
            kernel_mutex_init(&rights_mutex,11,(uintptr_t)&rights_mutex);
            __atomic_store_n(&rights_initialized,1,__ATOMIC_RELEASE);
        }
    }
    kernel_mutex_lock(&rights_mutex,guard);
}
static void rights_activity_update(void)
{
    SOCKET_STATE(state);
    unsigned active=rights_unix_inflight!=0 || rights_retired!=NULL || rights_releasing;
    __atomic_store_n(&rights_active,active!=0,__ATOMIC_RELEASE);
    if(!active)rights_dirty=0;
}
void kernel_socket_rights_changed(void)
{
    if(!__atomic_load_n(&rights_unix_inflight,__ATOMIC_ACQUIRE))return;
    SOCKET_STATE(state);
    if(!rights_dirty) {rights_dirty=1;socket_work_ready_locked(state.owner);}
}
int kernel_socket_control_allocate(struct kernel_heap *heap,uint32_t capacity,
    struct kernel_socket_control **owner)
{
    if(*owner || capacity>KERNEL_SOCKET_SCM_MAX_FD)return -KERNEL_EINVAL;
    KERNEL_NO_RECLAIM_IO;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(heap,1,
        sizeof(**owner)+capacity*sizeof((*owner)->files[0]),(void **)owner);
    if(status==KERNEL_HEAP_STATUS_EMPTY)return -KERNEL_ENOMEM;
    if(status!=KERNEL_HEAP_STATUS_OK)__builtin_trap();
    (*owner)->heap=heap;(*owner)->capacity=capacity;return 0;
}
static int control_release_files(struct kernel_socket_control *control)
{
    int pending=0;
    for(unsigned i=0;i<control->count;i++)if(control->files[i]) {
        enum kernel_open_file_status status=kernel_open_file_release(&control->files[i]);
        if(status==KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED)pending=1;
        else if(status!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
    }
    return pending;
}
static void control_free(struct kernel_socket_control *control)
{
    if(control->pid)kernel_task_identity_put(control->pid);
    if(control->account)kernel_uid_account_put(control->account);
    kernel_heap_release(control->heap,control);
}
void kernel_socket_control_release(struct kernel_socket_control **owner)
{
    struct kernel_socket_control *control=*owner;if(!control)return;
    if(control->inflight || control->receiver_previous)__builtin_trap();
    unsigned first=0;
    while(first<control->count && !control->files[first])first++;
    if(first==control->count) {*owner=NULL;control_free(control);return;}
    /* The last put may sleep outside the graph lock. Shutdown must still see
     * that real cleanup owner until it is freed or returned to the retry list. */
    {SOCKET_STATE(state);
     if(rights_releasing==UINT32_MAX)__builtin_trap();
     rights_releasing++;rights_activity_update();}
    *owner=NULL;
    int pending=control_release_files(control);
    if(!pending)control_free(control);
    SOCKET_STATE(state);
    if(!rights_releasing)__builtin_trap();
    rights_releasing--;
    if(pending) {
        control->next=rights_retired;rights_retired=control;
        rights_retry_pending=1;rights_retry_ms=sys_now()+SOCKET_WRITE_RETRY_MS;socket_work_ready_locked(state.owner);
    }
    rights_activity_update();
}
static void control_unqueue(struct kernel_socket_control *control)
{
    if(!control || !control->inflight)return;
    SOCKET_STATE(state);
    if(!control->account || control->account->unix_inflight<control->count || !rights_queued)__builtin_trap();
    control->account->unix_inflight-=control->count;rights_queued--;control->inflight=0;
    if(!control->unix_count)return;
    if(!control->receiver_previous || *control->receiver_previous!=control)__builtin_trap();
    *control->receiver_previous=control->receiver_next;
    if(control->receiver_next)control->receiver_next->receiver_previous=control->receiver_previous;
    control->receiver_next=NULL;control->receiver_previous=NULL;control->receiver=NULL;control->packet=NULL;
    for(unsigned i=0;i<control->count;i++) {
        struct kernel_socket *socket=kernel_open_file_socket(control->files[i]);
        if(!kernel_socket_is_unix(socket))continue;
        if(!socket->gc_inflight)__builtin_trap();
        socket->gc_inflight--;
    }
    if(rights_unix_inflight<control->unix_count)__builtin_trap();
    __atomic_store_n(&rights_unix_inflight,rights_unix_inflight-control->unix_count,__ATOMIC_RELEASE);
    rights_activity_update();kernel_socket_rights_changed();
}
static void control_queue(struct kernel_socket_control *control,struct kernel_socket *receiver,struct socket_packet *packet)
{
    if(!control || !control->count)return;
    socket_state_owner(&socket_state_lock);
    if(control->inflight || !control->account || rights_queued==UINT64_MAX ||
        control->account->unix_inflight>UINT64_MAX-control->count)__builtin_trap();
    control->inflight=1;rights_queued++;control->account->unix_inflight+=control->count;
    if(!control->unix_count)return;
    control->receiver=receiver;control->packet=packet;
    control->receiver_next=receiver->rights_head;control->receiver_previous=&receiver->rights_head;
    if(receiver->rights_head)receiver->rights_head->receiver_previous=&control->receiver_next;
    receiver->rights_head=control;
    for(unsigned i=0;i<control->count;i++) {
        struct kernel_socket *socket=kernel_open_file_socket(control->files[i]);
        if(kernel_socket_is_unix(socket))socket->gc_inflight++;
    }
    __atomic_store_n(&rights_unix_inflight,rights_unix_inflight+control->unix_count,__ATOMIC_RELEASE);
    rights_activity_update();kernel_socket_rights_changed();
}
static int control_clone(struct kernel_socket_control *source,struct kernel_socket_control **owner,int rights)
{
    if(!source)return 0;
    int result=kernel_socket_control_allocate(source->heap,rights?source->count:0,owner);if(result)return result;
    struct kernel_socket_control *copy=*owner;
    copy->uid=source->uid;copy->gid=source->gid;copy->has_credentials=source->has_credentials;
    if(source->pid) {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);kernel_pid_get(source->pid);copy->pid=source->pid;}
    for(unsigned i=0;rights && i<source->count;i++) {
        if(kernel_open_file_acquire(source->files[i])!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
        copy->files[copy->count++]=source->files[i];
    }
    return 0;
}
void kernel_socket_attach_file(struct kernel_socket *socket,struct kernel_open_file_description *file)
{
    if (socket->domain==KERNEL_SOCKET_DOMAIN_INET) {
        const struct kernel_credentials *cred=kernel_open_file_credentials(file);
        socket->diagnostic_uid=cred->fsuid;
        __atomic_store_n(&socket->diagnostic_inode,(uint32_t)kernel_open_file_pseudo_identity(file),__ATOMIC_RELEASE);
        return;
    }
    if(!kernel_socket_is_unix(socket))return;
    KERNEL_LOCK_SCOPE(guard);rights_acquire(&guard);
    SOCKET_STATE(state);
    if(socket->gc_file && socket->gc_file!=file)__builtin_trap();
    socket->gc_file=file;
}
static int control_prepare(struct kernel_socket *socket,int credentials,
    struct kernel_socket_control **owner)
{
    struct kernel_socket_control *control=*owner;
    if(!control && !credentials)return 0;
    if(!control) {int error=kernel_socket_control_allocate(socket->heap,0,owner);if(error)return error;control=*owner;}
    const struct kernel_credentials *cred=kernel_credentials_current();
    if(credentials && !control->has_credentials) {
        const struct kernel_file_io_actor *actor=kernel_io_context_current()->file_actor;
        if (actor && actor->pid) {
            kernel_task_identity_retain(actor->pid);
            control->pid=actor->pid;
        } else {
            int error=kernel_task_identity_get(0,&control->pid);if(error)return error;
        }
        control->uid=cred->uid;control->gid=cred->gid;control->has_credentials=1;
    }
    control->unix_count=0;
    for(unsigned i=0;i<control->count;i++)
        if(kernel_socket_is_unix(kernel_open_file_socket(control->files[i])))control->unix_count++;
    if(control->count && !control->account) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        control->account=kernel_uid_account_get_locked(cred->account);
    }
    return 0;
}
static int control_limit(struct kernel_socket_control *control,
    const struct kernel_socket_message *message)
{
    if(!control || !control->count)return 0;
    const struct kernel_credentials *cred=kernel_credentials_current();
    if(kernel_credentials_capable(cred,KERNEL_CAP_SYS_RESOURCE) || kernel_credentials_capable(cred,KERNEL_CAP_SYS_ADMIN))return 0;
    struct kernel_rlimit64 limit;
    if (message && message->deferred) limit.current=message->deferred->nofile;
    else if(kernel_task_get_rlimit(kernel_task_current(),KERNEL_RLIMIT_NOFILE,&limit)!=KERNEL_TASK_STATUS_OK)__builtin_trap();
    return control->account->unix_inflight>limit.current?-KERNEL_ETOOMANYREFS:0;
}
static void rights_mark(struct kernel_socket *socket,struct kernel_socket **work)
{
    if(!socket || socket->gc_mark)return;
    socket->gc_mark=1;socket->gc_work=*work;*work=socket;
}
void kernel_socket_rights_service(void)
{
    if(!__atomic_load_n(&rights_active,__ATOMIC_ACQUIRE))return;
    struct kernel_socket_control *discard=NULL,*retired=NULL;
    KERNEL_LOCK_SCOPE(guard);
    int collect;
    unsigned releasing;
retry_graph:
    {SOCKET_STATE(state);
     if(rights_dirty && rights_unix_inflight && !guard.lock) {
         socket_state_release(&state);rights_acquire(&guard);goto retry_graph;
     }
     int retry=rights_retry_pending && (int32_t)(sys_now()-rights_retry_ms)>=0;
     collect=rights_dirty && rights_unix_inflight!=0;
     rights_dirty=0;
     if(!collect && !retry)return;
     if(retry) {
         retired=rights_retired;rights_retired=NULL;rights_retry_pending=0;
     }
     /* drain也用短锁：摘链前先登记整批owner，不能出现空链假成功。 */
     releasing=collect || retired!=NULL;
     if(releasing) {if(rights_releasing==UINT32_MAX)__builtin_trap();rights_releasing++;}
    }
    /* 图链只保存含UNIX引用的控制对象；普通FD由报文队列保持所有权。 */
    if(collect) {
        struct kernel_socket *work=NULL;
        for(struct kernel_socket *s=unix_sockets;s;s=s->gc_next)s->gc_mark=0;
        for(struct kernel_socket *s=unix_sockets;s;s=s->gc_next)
            if(s->gc_file && kernel_open_file_references(s->gc_file)>s->gc_inflight)rights_mark(s,&work);
        for(;;) {
            while(work) {
                struct kernel_socket *s=work;work=s->gc_work;s->gc_work=NULL;
                for(struct socket_pending *p=s->pending_head;p;p=p->next)rights_mark(p->child,&work);
                for(struct kernel_socket_control *c=s->rights_head;c;c=c->receiver_next)
                    for(unsigned i=0;i<c->count;i++) {
                        struct kernel_socket *target=kernel_open_file_socket(c->files[i]);
                        if(kernel_socket_is_unix(target))rights_mark(target,&work);
                    }
            }
            /* Acquiring a queued descriptor or accepting a child is serialized
             * here. Recheck external owners before detaching candidate edges. */
            for(struct kernel_socket *s=unix_sockets;s;s=s->gc_next)
                if(!s->gc_mark && s->gc_file && kernel_open_file_references(s->gc_file)>s->gc_inflight)
                    rights_mark(s,&work);
            if(!work)break;
        }
        for(struct kernel_socket *s=unix_sockets;s;s=s->gc_next)if(!s->gc_mark)
            while(s->rights_head) {
                struct kernel_socket_control *control=s->rights_head;
                {SOCKET_STATE(state);
                 struct socket_packet *packet=control->packet;
                 if(packet->control!=control)__builtin_trap();
                 packet->control=NULL;}
                control_unqueue(control);control->next=discard;discard=control;
            }
    }
    rights_activity_update();
    kernel_lock_scope_release(&guard);
    while(discard) {struct kernel_socket_control *next=discard->next;discard->next=NULL;kernel_socket_control_release(&discard);discard=next;}
    while(retired) {struct kernel_socket_control *next=retired->next;retired->next=NULL;kernel_socket_control_release(&retired);retired=next;}
    if(releasing) {
        SOCKET_STATE(state);
        if(rights_releasing<releasing)__builtin_trap();
        rights_releasing-=releasing;rights_activity_update();
    }
}

int kernel_socket_rights_drain(void)
{
    {SOCKET_STATE(state);
     if(!rights_queued && !rights_retired)return rights_releasing?-KERNEL_EBUSY:0;
     rights_dirty=rights_unix_inflight!=0;
     if(rights_retired) {rights_retry_pending=1;rights_retry_ms=sys_now();}}
    kernel_socket_rights_service();
    SOCKET_STATE(state);
    return rights_queued || rights_retired || rights_releasing?-KERNEL_EBUSY:0;
}

/* UNIX names are immutable; input views borrow the syscall snapshot, while
 * queued sources and exported addresses retain only this one stored name. */
static struct kernel_socket *unix_names[64];
static uint32_t unix_autoname;
static void unix_name_get_locked(struct kernel_socket_name *name)
{ if(name) { if(!name->references || name->references==UINT32_MAX)__builtin_trap();name->references++; } }
static int unix_name_put_locked(struct kernel_socket_name *name)
{
    if(!name)return 0;
    if(!name->references)__builtin_trap();
    return !--name->references;
}
static void unix_name_free(struct kernel_socket_name *name)
{
    if(!name)return;
    if(name->path && kernel_vfs_path_release(&name->path))__builtin_trap();
    kernel_heap_release(name->heap,name);
}
static void unix_name_put(struct kernel_socket_name *name)
{
    if(!name)return;
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
    int release=unix_name_put_locked(name);
    kernel_irq_lock_release(&state);
    if(release)unix_name_free(name);
}
void kernel_socket_address_release(struct kernel_socket_address *address)
{
    if(address->family==KERNEL_SOCKET_AF_UNIX)unix_name_put(address->unix_owner);
    *address=(struct kernel_socket_address){0};
}
int kernel_socket_is_unix(const struct kernel_socket *socket)
{ return socket && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX; }
int kernel_socket_is_unix_stream(const struct kernel_socket *socket)
{ return kernel_socket_is_unix(socket) && socket->type==SOCKET_STREAM; }
int kernel_socket_is_netlink(const struct kernel_socket *socket)
{ return socket && socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK; }
static void unix_export_locked(struct kernel_socket_name *name,struct kernel_socket_address *address)
{
    *address=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_UNIX};
    if(name) {
        unix_name_get_locked(name);address->unix_path=name->bytes;
        address->unix_length=name->length;address->unix_owner=name;
    }
}
static void unix_get_locked(struct kernel_socket *socket)
{
    if(!socket->unix_references || socket->unix_references==UINT32_MAX)__builtin_trap();
    socket->unix_references++;
}
static int unix_put_locked(struct kernel_socket *socket)
{
    if(!socket->unix_references)__builtin_trap();
    int release=!--socket->unix_references;
    if(release && (socket->destroying!=2 || socket->unix_packets || socket->unix_memory))__builtin_trap();
    return release;
}
static void socket_attach_namespace(struct kernel_socket *socket,struct kernel_net_namespace *ns)
{
    socket->netns_tag=kernel_netns_tag(ns);
    if(socket->netns_tag)socket->net_namespace=kernel_netns_get(ns);
}

static void socket_storage_free(struct kernel_socket *socket)
{
    kernel_netns_put(socket->net_namespace);
    kernel_heap_release(socket->heap,socket);
}

static void unix_storage_free(struct kernel_socket *socket)
{
    unix_name_put(socket->unix_name);
    unix_cred_release(&socket->peercred);
    socket_storage_free(socket);
}
static void unix_put(struct kernel_socket *socket)
{
    if(!socket)return;
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
    int release=unix_put_locked(socket);
    kernel_irq_lock_release(&state);
    if(release)unix_storage_free(socket);
}
static struct unix_credentials unix_current_cred(void)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    struct kernel_pid *pid=NULL;
    if(kernel_task_current() && kernel_task_identity_get(0,&pid))__builtin_trap();
    return (struct unix_credentials){.pid=pid,.uid=cred->euid,.gid=cred->egid};
}
int kernel_socket_peercred(struct kernel_socket *socket,struct kernel_socket_peercred *cred)
{
    SOCKET_ENDPOINT(state,socket);
    *cred=(struct kernel_socket_peercred){.pid=kernel_task_identity_user_number(socket->peercred.pid),
        .uid=socket->peercred.uid,.gid=socket->peercred.gid};
    return 0;
}
static unsigned unix_name_hash(const unsigned char *name,unsigned length,unsigned type)
{
    uint32_t hash=type;
    for(unsigned i=0;i<length;i++)hash=(hash^name[i])*16777619U;
    return hash&63U;
}
static unsigned unix_path_hash(struct kernel_vfs_path *path)
{
    uintptr_t mount=(uintptr_t)kernel_vfs_path_mount(path);
    return (unsigned)((mount>>4)^kernel_vfs_path_inode(path))&63U;
}
static unsigned unix_socket_hash(struct kernel_socket *socket)
{
    return socket->unix_path?unix_path_hash(socket->unix_path):
        unix_name_hash(socket->unix_name->bytes,socket->unix_name->length,socket->type);
}
static int unix_same_path(struct kernel_vfs_path *a,struct kernel_vfs_path *b)
{ return a && b && kernel_vfs_path_mount(a)==kernel_vfs_path_mount(b) && kernel_vfs_path_inode(a)==kernel_vfs_path_inode(b); }
static struct kernel_socket *unix_find_locked(const struct kernel_socket_address *address,
    struct kernel_vfs_path *path,unsigned type,uint64_t tag)
{
    unsigned slot=path?unix_path_hash(path):unix_name_hash(address->unix_path,address->unix_length,type);
    for(struct kernel_socket *socket=unix_names[slot];socket;socket=socket->unix_hash_next) {
        if(socket->destroying)continue;
        if(path?unix_same_path(socket->unix_path,path):
            !socket->unix_path && socket->netns_tag==tag && socket->type==type && socket->unix_name->length==address->unix_length &&
            !__builtin_memcmp(socket->unix_name->bytes,address->unix_path,address->unix_length))return socket;
    }
    return NULL;
}
static int unix_path_resolve(const unsigned char *name,int create,struct kernel_vfs_path **owner)
{
    const struct kernel_file_io_actor *actor=kernel_io_context_current()->file_actor;
    if (!create && actor && actor->paths)
        return kernel_vfs_socket_lookup_at(actor->paths->cwd,actor->paths->root,(const char *)name,owner);
    const struct kernel_fs_context *fs;
    struct kernel_task *task=kernel_task_current();
    if(!task || kernel_task_fs_context_borrow(task,&fs)!=KERNEL_TASK_STATUS_OK)return -KERNEL_ENOENT;
    KERNEL_FS_PATHS(paths,fs);
    return create?kernel_vfs_socket_bind_at(paths.cwd,paths.root,(const char *)name,0777U,owner,paths.umask):
        kernel_vfs_socket_lookup_at(paths.cwd,paths.root,(const char *)name,owner);
}
static int unix_address_validate(const struct kernel_socket_address *address,int binding)
{
    if(address->family!=KERNEL_SOCKET_AF_UNIX || address->unix_length>108 ||
        (!binding && !address->unix_length))return -KERNEL_EINVAL;
    return 0;
}
static int unix_lookup(struct kernel_socket *sender,const struct kernel_socket_address *address,struct kernel_socket **owner)
{
    int result=unix_address_validate(address,0);if(result)return result;
    struct kernel_vfs_path *path=NULL;
    unsigned char pathname[109];
    if(address->unix_path[0]) {
        __builtin_memcpy(pathname,address->unix_path,address->unix_length);pathname[address->unix_length]=0;
        result=unix_path_resolve(pathname,0,&path);if(result)return result;
    }
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
    struct kernel_socket *target=unix_find_locked(address,path,sender->type,sender->netns_tag);
    result=!target?-KERNEL_ECONNREFUSED:target->type!=sender->type?-KERNEL_EPROTOTYPE:0;
    if(!result) {unix_get_locked(target);*owner=target;}
    kernel_irq_lock_release(&state);
    if(path && kernel_vfs_path_release(&path))__builtin_trap();
    return result;
}
static int unix_bind(struct kernel_socket *socket,const struct kernel_socket_address *address)
{
    int result=unix_address_validate(address,1);if(result)return result;
    unsigned char auto_bytes[6]={0};
    struct kernel_socket_address normalized=*address;
    if(!address->unix_length) {
        static const char hex[]="0123456789abcdef";
        normalized.unix_path=auto_bytes;normalized.unix_length=6;
        unsigned attempts=0;
        for(;;) {
            SOCKET_STATE(state);uint32_t value=++unix_autoname;
            for(unsigned i=1;i<6;i++)auto_bytes[i]=(unsigned char)hex[(value>>((5-i)*4))&15];
            if(!unix_find_locked(&normalized,NULL,socket->type,socket->netns_tag))break;
            if(++attempts==0x100000U)return -KERNEL_ENOSPC;
        }
    }
    size_t length=normalized.unix_length;
    if(normalized.unix_path[0]) {
        length=0;while(length<normalized.unix_length && normalized.unix_path[length])length++;
        length++;
    }
    struct kernel_socket_name *name=NULL;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*name)+length,(void **)&name);
    if(status!=KERNEL_HEAP_STATUS_OK)return status==KERNEL_HEAP_STATUS_EMPTY?-KERNEL_ENOMEM:-KERNEL_EIO;
    name->heap=socket->heap;name->references=1;name->length=(uint16_t)length;
    __builtin_memcpy(name->bytes,normalized.unix_path,length>normalized.unix_length?normalized.unix_length:length);
    struct kernel_vfs_path *path=NULL;
    { SOCKET_STATE(state);result=socket->unix_name?-KERNEL_EINVAL:0; }
    if(!result && name->bytes[0])result=unix_path_resolve(name->bytes,1,&path);
    if(!result) {
        normalized.unix_path=name->bytes;normalized.unix_length=name->length;
        SOCKET_STATE(state);
        result=socket->unix_name?-KERNEL_EINVAL:unix_find_locked(&normalized,path,socket->type,socket->netns_tag)?-KERNEL_EADDRINUSE:0;
        if(!result) {
            name->path=path;socket->unix_name=name;socket->unix_path=path;socket->explicit_bind=1;name=NULL;path=NULL;
            unsigned slot=unix_socket_hash(socket);socket->unix_hash_next=unix_names[slot];unix_names[slot]=socket;
        }
    }
    if(path && kernel_vfs_path_release(&path))__builtin_trap();
    unix_name_put(name);
    return result==-KERNEL_EEXIST?-KERNEL_EADDRINUSE:result;
}
/* Peer links borrow no OFD: last user close still shuts the endpoint down.
 * Each connection owns peer storage, and its intrusive incoming edge lets
 * close disconnect exactly the users of that endpoint, including one-way DGRAM. */
static struct kernel_socket *unix_take_peer_locked(struct kernel_socket *socket)
{
    struct kernel_socket *old=socket->peer;
    if(!old)return NULL;
    if(!socket->unix_peer_previous || *socket->unix_peer_previous!=socket)__builtin_trap();
    *socket->unix_peer_previous=socket->unix_peer_next;
    if(socket->unix_peer_next)socket->unix_peer_next->unix_peer_previous=socket->unix_peer_previous;
    socket->unix_peer_previous=NULL;socket->unix_peer_next=NULL;socket->peer=NULL;socket->unix_space_wait=0;
    return old;
}
static void unix_link_peer_locked(struct kernel_socket *socket,struct kernel_socket *peer)
{
    if(socket->peer)__builtin_trap();
    unix_get_locked(peer);socket->peer=peer;socket->unix_peer_next=peer->unix_peers;
    socket->unix_peer_previous=&peer->unix_peers;
    if(socket->unix_peer_next)socket->unix_peer_next->unix_peer_previous=&socket->unix_peer_next;
    peer->unix_peers=socket;
}
static int unix_queue_full(const struct kernel_socket *sender,const struct kernel_socket *target)
{ return sender->type==SOCKET_DGRAM && target!=sender && target->peer!=sender && target->unix_queued+target->unix_reserved>10; }
static int unix_writable(const struct kernel_socket *sender);
static void unix_space_notify(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event;
    (void)reason;struct kernel_socket *sender=node->context;
    SOCKET_STATE(state);
    if(sender->unix_space_wait) {
        sender->unix_space_wait=0;wake_socket(sender);
        if (sender->peer && !unix_queue_full(sender,sender->peer) && unix_writable(sender))
            socket_async(sender,KERNEL_ASYNC_POLL_OUT);
    }
}
static void unix_watch_peer_locked(struct kernel_socket *socket)
{
    /* Reciprocal/self connections are exempt from the destination queue limit.
     * Their sender-budget changes already notify the owning endpoint. */
    if(socket->type==SOCKET_DGRAM && socket->peer && socket->peer!=socket &&
       socket->peer->peer!=socket) {
        kernel_wait_node_init_callback(&socket->unix_space,unix_space_notify,socket);
        kernel_wait_queue_add(&socket->peer->wait,&socket->unix_space);
    }
}
static void unix_unwatch_peer(struct kernel_socket *socket)
{ if(kernel_wait_node_remove_sync(&socket->unix_space)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap(); }
static int unix_wait_queue(struct kernel_socket *target,uint64_t deadline,uint32_t flags,struct kernel_lock_guard *gc)
{
    if(flags&KERNEL_SOCKET_MSG_DONTWAIT)return -KERNEL_EAGAIN;
    struct kernel_wait_token token={0};enum kernel_wait_wake_reason reason=KERNEL_WAIT_WOKEN;
    if(kernel_wait_prepare(&target->wait,deadline,1,&token)!=KERNEL_SCHEDULER_STATUS_OK)return -KERNEL_EIO;
    /* Caller has the endpoint state lock through prepare; notifications can
     * precede park, but cannot pass the condition/registration boundary. */
    struct socket_state_guard *state=socket_state_owner(&socket_state_lock);
    uintptr_t interrupts=socket_state_unlock_wait(state);
    if(gc)kernel_lock_release(gc);
    int result=kernel_wait_park_and_finish(&token,&reason)!=KERNEL_SCHEDULER_STATUS_OK?-KERNEL_EIO:0;
    if(result && kernel_wait_finish(&token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
    arch_interrupt_restore(interrupts);
    if(result)return result;
    if(reason==KERNEL_WAIT_TIMEOUT)return -KERNEL_EAGAIN;
    if(reason==KERNEL_WAIT_SIGNALLED) {
        if(deadline)return -KERNEL_EINTR;
        kernel_signal_note_syscall_restart(kernel_task_current());return -KERNEL_ERESTARTSYS;
    }
    return 0;
}
static uint64_t unix_deadline(struct kernel_socket *socket)
{
    uint64_t timeout=kernel_socket_send_timeout(socket),deadline=0;
    if(timeout) {
        uint64_t now=kernel_time_monotonic_ns();
        if(kernel_time_deadline_from_monotonic(UINT64_MAX-now<timeout?UINT64_MAX:now+timeout,&deadline))return UINT64_MAX;
    }
    return deadline;
}
/* A nonempty sender packet set holds one storage reference until its last packet leaves. */
static struct kernel_socket *unix_uncharge_amount_locked(struct kernel_socket *sender,
    uint32_t packets, uint64_t charge)
{
    if(sender->unix_packets<packets || sender->unix_memory<charge)__builtin_trap();
    sender->unix_memory-=charge;sender->unix_packets-=packets;
    int release=!sender->unix_packets && unix_put_locked(sender);
    if(!sender->destroying) {
        if (kernel_wait_queue_registrations(&sender->wait))
            unix_stream_ready(sender,KERNEL_POLLOUT|KERNEL_POLLWRNORM|KERNEL_POLLWRBAND);
        if (kernel_wait_queue_registrations(&sender->async_events) && unix_writable(sender))
            socket_async(sender,KERNEL_ASYNC_POLL_OUT);
    }
    return release?sender:NULL;
}
static struct kernel_socket *unix_uncharge_locked(struct socket_packet *packet)
{
    struct kernel_socket *sender=packet->unix_sender;
    if(!sender)return NULL;
    packet->unix_sender=NULL;
    return unix_uncharge_amount_locked(sender,1,packet->send_charge);
}
static void unix_uncharge(struct socket_packet *packet)
{
    if(!packet->unix_sender)return;
    SOCKET_STATE(irq);
    struct kernel_socket *sender=unix_uncharge_locked(packet);
    socket_state_release(&irq);
    if(sender)unix_storage_free(sender);
}
static uint32_t packet_charge(uint32_t size)
{ return (uint32_t)sizeof(struct socket_packet)+size; }
static void unix_publish_owner(struct kernel_socket *sender,struct socket_packet *packet,uint32_t charge)
{
    if(packet->unix_sender || sender->unix_packets==UINT32_MAX || sender->unix_memory>UINT64_MAX-charge)__builtin_trap();
    packet->unix_sender=sender;packet->send_charge=charge;
    /* Per-packet bytes stay charged individually; the shared reference covers their owner set. */
    if(!sender->unix_packets)unix_get_locked(sender);
    sender->unix_packets++;sender->unix_memory+=charge;
}
static int unix_writable(const struct kernel_socket *sender)
{ return sender->unix_memory+sender->tx_reserved<=sender->tx_limit/4U; }

/* Keep one clean retired buffer per sender and size class. Both classes match
 * the heap's rounded slot sizes. Bound the total retained slots across sockets. */
static unsigned unix_stream_spare_count;

static unsigned unix_stream_spare_index(size_t allocation)
{ return allocation > UNIX_STREAM_SPARE_MIN; }

static struct socket_packet *unix_stream_take_spare(struct kernel_socket *sender,
    uint32_t allocation)
{
    unsigned index = unix_stream_spare_index(allocation);
    struct socket_packet **slot = &sender->unix_stream_spares[index];
    struct socket_packet *packet = __atomic_load_n(slot,__ATOMIC_RELAXED)
        ? __atomic_exchange_n(slot,NULL,__ATOMIC_ACQUIRE) : NULL;
    if (packet) unix_stream_spare_count--;
    return packet;
}

static int unix_stream_keep_spare(struct kernel_socket *sender, struct socket_packet *packet)
{
    if (sender->destroying || packet->control || packet->send_charge > UNIX_STREAM_SPARE_MAX ||
        unix_stream_spare_count == UNIX_STREAM_SPARE_LIMIT)
        return 0;
    unsigned index = unix_stream_spare_index(packet->send_charge);
    if (__atomic_load_n(&sender->unix_stream_spares[index],__ATOMIC_RELAXED)) return 0;
    packet->unix_sender = NULL;
    unix_stream_spare_count++;
    __atomic_store_n(&sender->unix_stream_spares[index],packet,__ATOMIC_RELEASE);
    return 1;
}


static void retire_timewait(struct kernel_socket *socket)
{
    struct tcp_pcb *pcb = socket->tcp;
    if (!pcb || socket->listening || pcb->state != TIME_WAIT) return;
    /* 释放 hook 也走这里：只清借用与回调，不重入 raw API 或销毁堆 owner。 */
    socket_tcp_info_retire(pcb);
    pcb->callback_arg = 0; pcb->errf = 0;
    pcb->recv = 0; pcb->sent = 0; pcb->poll = 0; pcb->pollinterval = 0;
    pcb->connected = 0;
    { SOCKET_STATE(state);
      work_remove_locked(&pool_wait, socket); work_remove_locked(&nic_wait, socket); work_remove_locked(&receive_wait, socket);
      write_retry_disarm(socket);socket->receive_retry=0; }
    SOCKET_ENDPOINT(state,socket);
    socket->tcp = 0; socket->peer_closed = 1;
    wake_socket(socket);socket_async(socket,KERNEL_ASYNC_POLL_HUP);
}

static uint64_t socket_next_timer_deadline(void)
{
    uint64_t deadline = 0;
    uint64_t now;
    uint64_t delay;
    u32_t milliseconds;
    struct kernel_socket_protocol_scope old_status; kernel_socket_protocol_enter(&old_status);
    milliseconds = socket_initialized ? sys_timeouts_sleeptime()
                                      : SYS_TIMEOUTS_SLEEPTIME_INFINITE;
    u32_t current_ms = sys_now();
    u32_t cork_delay = boaros_lwip_tcp_cork_delay(current_ms);
    if (cork_delay < milliseconds) milliseconds = cork_delay;
    if (packet_timer_head) {
        int32_t remaining = (int32_t)(packet_timer_head->packet_options->deadline - current_ms);
        u32_t packet_delay = remaining <= 0 ? 1U : (u32_t)remaining;
        if (packet_delay < milliseconds) milliseconds = packet_delay;
    }
    {SOCKET_STATE(state);if(rights_retry_pending) {
        int32_t remaining=(int32_t)(rights_retry_ms-current_ms);
        u32_t retry=remaining<=0?1U:(u32_t)remaining;
        if(milliseconds==SYS_TIMEOUTS_SLEEPTIME_INFINITE || retry<milliseconds)milliseconds=retry;
    }}
    { SOCKET_STATE(state);
    if (write_retry_head != 0) {
        int32_t remaining =
            (int32_t)(write_retry_head->write_retry_ms - current_ms);
        u32_t retry = remaining <= 0 ? 1U : (u32_t)remaining;
        if (milliseconds == SYS_TIMEOUTS_SLEEPTIME_INFINITE ||
            retry < milliseconds) milliseconds = retry;
    }}
    kernel_socket_protocol_leave(&old_status);
    if (milliseconds == SYS_TIMEOUTS_SLEEPTIME_INFINITE) return 0;
    now = kernel_time_monotonic_ns();
    delay = (uint64_t)(milliseconds == 0U ? 1U : milliseconds) *
            UINT64_C(1000000);
    if (kernel_time_deadline_from_monotonic(
            UINT64_MAX - now < delay ? UINT64_MAX : now + delay,
            &deadline) != KERNEL_TIME_STATUS_OK)
        return 0;
    return deadline;
}

static const ip_addr_t *local_ip(const struct kernel_socket *socket)
{
    if (socket->udp != 0) return &socket->udp->local_ip;
    if (socket->raw != 0) return &socket->raw->local_ip;
    return socket->tcp != 0 ? &socket->tcp->local_ip : 0;
}
static struct ip_pcb *socket_ip_pcb(struct kernel_socket *socket)
{
    if(socket->raw)return (struct ip_pcb *)socket->raw;
    return socket->udp?(struct ip_pcb *)socket->udp:(struct ip_pcb *)socket->tcp;
}

static struct netif *ipv4_multicast_route(uint64_t tag,const ip4_addr_t *group)
{
    struct netif *selected=boaros_netns_ip4_route(tag,group);
    if (selected) return selected;
    /* BoarOS has no separate multicast route table. A configured Ethernet
     * network can transmit to an on-link group without a unicast gateway. */
    for (struct netif *n=netif_list;n;n=n->next) {
        if (n->boaros_netns!=tag || !(n->flags&NETIF_FLAG_IGMP) || !netif_is_up(n) || !netif_is_link_up(n) ||
            ip4_addr_isany(netif_ip4_addr(n))) continue;
        if (!selected || (n->hwaddr_len && !selected->hwaddr_len)) selected=n;
    }
    return selected;
}

static int ipv4_source_status(uint64_t tag,const ip4_addr_t *source)
{
    if (ip4_addr_ismulticast(source) || source->addr==PP_HTONL(0xffffffffU)) return -KERNEL_EINVAL;
    for (struct netif *n=netif_list;n;n=n->next)
        if (n->boaros_netns==tag && (boaros_ip4_owns(n,source->addr) ||
            (ip4_addr_isloopback(source) && ip4_addr_isloopback(netif_ip4_addr(n))))) return 0;
    return -KERNEL_ENETUNREACH;
}

/* Called with the shared IP/protocol qualification. Explicit interface choice
 * and broadcast permission apply equally to connected UDP and raw sends. */
static int socket_ip_route(struct kernel_socket *socket,const ip_addr_t *remote,
                         struct netif **selected,const ip_addr_t **source,
                         const ip_addr_t *source_override,uint32_t output_index)
{
    struct ip_pcb *pcb=socket_ip_pcb(socket);
    struct netif *interface=NULL;
    const ip_addr_t *local=source_override?source_override:&pcb->local_ip;
    int source_checked=source_override && !ip_addr_isany(source_override);
    if (source_checked) {
        int error=ipv4_source_status(socket->netns_tag,ip_2_ip4(source_override));
        if (error) return error;
    }
    int multicast=IP_IS_V4(remote) && ip_addr_ismulticast(remote);
    if(output_index) {
        if(output_index>UINT8_MAX || !(interface=kernel_netns_interface(socket->netns_tag,output_index)))
            return -KERNEL_ENODEV;
    } else if(pcb->netif_idx)interface=netif_get_by_index(pcb->netif_idx);
    else if(multicast && socket->multicast_index)
        interface=netif_get_by_index(socket->multicast_index);
    else if(multicast) interface=ipv4_multicast_route(socket->netns_tag,ip_2_ip4(remote));
    else if(IP_IS_V6(remote) && ip_addr_ismulticast(remote) && socket->ipv6_multicast_index)
        interface=netif_get_by_index(socket->ipv6_multicast_index);
    else if(IP_IS_V4(remote) && ip4_addr_get_u32(ip_2_ip4(remote))==PP_HTONL(0xffffffffU)) {
        for(struct netif *n=netif_list;n;n=n->next)
            if(n->boaros_netns==socket->netns_tag && n->hwaddr_len && netif_is_up(n) && netif_is_link_up(n) &&
               !ip4_addr_isany_val(*netif_ip4_addr(n)) &&
               (!interface || netif_get_index(n)<netif_get_index(interface)))interface=n;
    } else if (IP_IS_V4(remote) && ip_get_option(pcb,SOF_DONTROUTE)) {
        interface=boaros_netns_ip4_onlink(socket->netns_tag,ip_2_ip4(remote));
    } else interface=boaros_netns_ip_route(socket->netns_tag,local,remote);
    if(!interface || interface->boaros_netns!=socket->netns_tag || !netif_is_up(interface) || !netif_is_link_up(interface))return -KERNEL_ENETUNREACH;
    if(IP_IS_V4(remote) && ip_addr_isbroadcast(remote,interface) && !socket->broadcast)
        return -KERNEL_EACCES;
    if(ip_addr_isany(local) || ip_addr_ismulticast(local)) {
        if(multicast && !ip_addr_isany(&socket->multicast_source))local=&socket->multicast_source;
        else local=ip_netif_get_local_ip(interface,remote);
    }
    if(!local)return -KERNEL_ENETUNREACH;
    if(IP_IS_V6(remote)) {
        const ip6_addr_t *dst=ip_2_ip6(remote),*src=ip_2_ip6(local);
        if(ip6_addr_has_zone(dst) && !ip6_addr_test_zone(dst,interface))return -KERNEL_ENETUNREACH;
        if(interface->hwaddr_len && (ip6_addr_isloopback(src) || ip6_addr_isloopback(dst)))
            return -KERNEL_ENETUNREACH;
        if(!ip6_addr_ismulticast(dst) && !ip6_addr_islinklocal(dst) &&
           ip6_addr_isloopback(src) && !ip6_addr_isloopback(dst))
            return -KERNEL_ENETUNREACH;
        int valid=0;
        for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
            if(ip6_addr_isvalid(netif_ip6_addr_state(interface,i)) &&
               ip6_addr_zoneless_eq(src,netif_ip6_addr(interface,i)))valid=1;
        if(!valid)return -KERNEL_ENETUNREACH;
        if(!ip6_addr_ismulticast(dst) && !ip6_addr_has_scope(dst,IP6_UNKNOWN) &&
           boaros_lwip_ip6_onlink(interface,dst)<0 && ip6_addr_isany(&interface->ip6_gateway) && !nd6_default_gateway(interface))
            return -KERNEL_ENETUNREACH;
    }
    if(IP_IS_V6(remote) && ip6_addr_islinklocal(ip_2_ip6(remote)) &&
        (!IP_IS_V6(local) || ip6_addr_isloopback(ip_2_ip6(local))))return -KERNEL_ENETUNREACH;
    if(!source_checked && IP_IS_V4(local) && !ip_addr_isany(local)) {
        /* An indexed IP_MULTICAST_IF may retain any requested address, but
         * ordinary send still requires a current local source. Lookup may
         * find another interface; Linux permits that, including 127/8 aliases. */
        int error=ipv4_source_status(socket->netns_tag,ip_2_ip4(local));
        if (error) return error;
    }
    *selected=interface;*source=local;return 0;
}

static __attribute__((noinline)) int socket_ipv4_mtu(struct kernel_socket *socket,int *value)
{
    if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) return -KERNEL_ENOPROTOOPT;
    struct kernel_socket_protocol_scope scope;
    socket_protocol_enter(&scope,socket);
    int result=-KERNEL_ENOTCONN;
    struct ip_pcb *pcb=socket_ip_pcb(socket);
    if (pcb && (socket->connected || socket->connecting)) {
        BOAROS_LWIP_IP_SCOPE(ip);
        struct netif *route;
        const ip_addr_t *remote=&pcb->remote_ip,*source;
        if (!socket_ip_route(socket,remote,&route,&source,NULL,0)) {
            if (IP_IS_V4(remote)) {
                u16_t mtu=boaros_ipv4_socket_mtu(route,ip_2_ip4(remote),BOAROS_IPV4_PMTUDISC_WANT,NULL);
                *value=mtu?mtu:UINT16_MAX;
            } else {
                *value=route->mtu?nd6_get_destination_mtu(ip_2_ip6(remote),route):65536;
            }
            result=0;
        }
    }
    kernel_socket_protocol_leave(&scope);
    return result;
}

/* Output history is qualified by the protocol owner, while the endpoint lock
 * protects queue publication, pending error, and transfer to a syscall. */
static void socket_udp4_sent(struct udp_pcb *pcb,const struct boaros_lwip_udp4_wire *wire)
{
    if (pcb->recv!=udp_received) return;
    struct kernel_socket *socket=pcb->recv_arg;
    struct socket_udp_errors *errors=socket->udp_errors;
    if (!errors) return;
    unsigned slot=errors->next_sent++ % UDP_ERROR_HISTORY;
    errors->sent[slot].wire=*wire;
    errors->sent[slot].time=sys_now();
}

static int socket_udp4_error_match(struct udp_pcb *pcb,const struct boaros_lwip_udp4_wire *wire)
{
    if (pcb->recv!=udp_received) return 0;
    struct kernel_socket *socket=pcb->recv_arg;
    const struct socket_udp_errors *errors=socket->udp_errors;
    if (!errors) return 0;
    uint32_t now=sys_now();
    for (unsigned i=0;i<UDP_ERROR_HISTORY;i++) {
        const struct boaros_lwip_udp4_wire *sent=&errors->sent[i].wire;
        if (sent->id==wire->id && sent->source_port==wire->source_port &&
            sent->destination_port==wire->destination_port && sent->source==wire->source &&
            sent->destination==wire->destination && sent->length==wire->length &&
            sent->checksum==wire->checksum && now-errors->sent[i].time<=UDP_ERROR_HISTORY_MS)
            return sent->output_ifindex;
    }
    return 0;
}

static void socket_udp_error_publish(struct kernel_socket *socket,
    const struct kernel_socket_ipv4_error *value, const struct pbuf *quote, uint16_t offset)
{
    struct socket_udp_errors *errors=socket->udp_errors;
    int icmp=value->extended.origin==KERNEL_SOCKET_IPV4_ERROR_ICMP;
    struct kernel_socket_ipv4_error *record=NULL;
    size_t charge=sizeof(*record)+value->length;
    if (errors) {
        enum kernel_heap_status status=kernel_heap_allocate_nosleep(socket->heap,charge,(void **)&record);
        if (status!=KERNEL_HEAP_STATUS_OK && status!=KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
        if (record) {
            *record=*value;
            record->heap=socket->heap;
            if (record->length && pbuf_copy_partial(quote,record->payload,record->length,offset)!=record->length)
                __builtin_trap();
        }
    }
    {
        SOCKET_ENDPOINT(state,socket);
        if (record && errors->count<UDP_ERROR_RECORD_LIMIT && charge<socket->rx_limit &&
            errors->bytes<socket->rx_limit-charge) {
            if (errors->tail) errors->tail->next=record;
            else errors->head=record;
            errors->tail=record;
            errors->bytes+=(uint32_t)charge;
            errors->count++;
            record=NULL;
        }
        if (icmp) socket->udp_icmp_error=(uint8_t)value->extended.error;
        if (icmp || (errors && errors->head)) {
            wake_socket(socket);
            socket_async(socket,KERNEL_ASYNC_POLL_ERR);
        }
    }
    if (record) kernel_heap_release(record->heap,record);
}

static void socket_udp_error_purge(struct socket_udp_errors *errors,struct kernel_heap *heap)
{
    if (!errors) return;
    while (errors->head) {
        struct kernel_socket_ipv4_error *record=errors->head;
        errors->head=record->next;
        kernel_heap_release(record->heap,record);
    }
    kernel_heap_release(heap,errors);
}

int kernel_socket_ipv4_error_dequeue(struct kernel_socket *socket,struct kernel_socket_message *message)
{
    SOCKET_ENDPOINT(state,socket);
    struct socket_udp_errors *errors=socket->udp_errors;
    if (!errors || !errors->head) return -KERNEL_EAGAIN;
    struct kernel_socket_ipv4_error *record=errors->head;
    struct kernel_socket_ipv4_error *next=record->next;
    errors->head=next;
    if (!next) errors->tail=NULL;
    errors->bytes-=(uint32_t)(sizeof(*record)+record->length);
    errors->count--;
    record->next=NULL;
    if (record->extended.origin==KERNEL_SOCKET_IPV4_ERROR_ICMP)
        record->control_flags=socket->ipv4_control;
    if (next && next->extended.origin==KERNEL_SOCKET_IPV4_ERROR_ICMP)
        socket->udp_icmp_error=(uint8_t)next->extended.error;
    else if (record->extended.origin==KERNEL_SOCKET_IPV4_ERROR_ICMP)
        socket->udp_icmp_error=0;
    if (next) {
        wake_socket(socket);
        socket_async(socket,KERNEL_ASYNC_POLL_ERR);
    }
    message->ipv4_error=record;
    return 0;
}

static int socket_ipv4_learn_mtu(const struct ip_pcb *pcb,const ip_addr_t *local,
                                const ip_addr_t *remote,uint16_t mtu,uint8_t output_ifindex)
{
    if (pcb->boaros_ipv4_mtu_discover>=BOAROS_IPV4_PMTUDISC_INTERFACE) return 0;
    uint8_t index=output_ifindex?output_ifindex:pcb->netif_idx;
    struct netif *route=index?netif_get_by_index(index):boaros_netns_ip_route(pcb->boaros_netns,local,remote);
    if (!route || route->boaros_netns!=pcb->boaros_netns || !netif_is_up(route) || !netif_is_link_up(route)) return 0;
    boaros_ipv4_pmtu_update(route,ip_2_ip4(remote),mtu);
    return 1;
}

struct socket_ipv4_redirect {
    ip4_addr_t sender, gateway;
};

static void socket_tcp4_feedback(struct netif *,const ip_addr_t *,const ip_addr_t *,
    const uint16_t [2],uint32_t,uint16_t,const struct socket_ipv4_redirect *);

static void socket_icmp4_error(struct pbuf *p,struct netif *input,uint8_t type)
{
    static const struct { int error; uint8_t hard; } unreachable[] = {
        {KERNEL_ENETUNREACH,0}, {KERNEL_EHOSTUNREACH,0}, {KERNEL_ENOPROTOOPT,1},
        {KERNEL_ECONNREFUSED,1}, {KERNEL_EMSGSIZE,1}, {KERNEL_EOPNOTSUPP,0},
        {KERNEL_ENETUNREACH,1}, {KERNEL_EHOSTDOWN,1}, {KERNEL_ENONET,1},
        {KERNEL_ENETUNREACH,1}, {KERNEL_EHOSTUNREACH,1}, {KERNEL_ENETUNREACH,0},
        {KERNEL_EHOSTUNREACH,0}, {KERNEL_EHOSTUNREACH,1}, {KERNEL_EHOSTUNREACH,1},
        {KERNEL_EHOSTUNREACH,1},
    };
    struct icmp_hdr icmp;
    struct ip_hdr inner;
    struct udp_hdr udp;
    if (pbuf_copy_partial(p,&icmp,sizeof(icmp),0)!=sizeof(icmp) ||
        pbuf_copy_partial(p,&inner,sizeof(inner),sizeof(icmp))!=sizeof(inner)) return;
    unsigned hlen=IPH_HL_BYTES(&inner);
    uint16_t inner_len=lwip_ntohs(IPH_LEN(&inner));
    unsigned fragments=lwip_ntohs(IPH_OFFSET(&inner));
    if (IPH_V(&inner)!=4 || hlen<IP_HLEN || (fragments & IP_OFFMASK) ||
        inner_len<hlen+sizeof(udp) ||
        pbuf_copy_partial(p,&udp,sizeof(udp),(uint16_t)(sizeof(icmp)+hlen))!=sizeof(udp)) return;
    uint32_t local=ip4_addr_get_u32(ip4_current_dest_addr());
    ip4_addr_t destination={ip4_addr_get_u32(&inner.dest)};
    if (inner.src.addr!=local ||
        ip4_addr_ismulticast(&destination) || ip4_addr_isbroadcast(&destination,input)) return;

    int pmtu=type==ICMP_DUR && icmp.code==ICMP_DUR_FRAG;
    uint16_t mtu=pmtu?(uint16_t)lwip_ntohl(icmp.data):0;
    ip_addr_t local_ip, remote_ip;
    struct socket_ipv4_redirect redirect;
    int redirected=type==ICMP_RD;
    if (redirected) {
        if ((icmp.code & 7)>3) return;
        redirect=(struct socket_ipv4_redirect){*ip4_current_src_addr(),{icmp.data}};
    }
    if (pmtu || redirected) {
        ip_addr_set_ip4_u32_val(local_ip,local);
        ip_addr_set_ip4_u32_val(remote_ip,destination.addr);
    }
    if (IPH_PROTO(&inner)!=IP_PROTO_UDP) {
        if (!redirected && (!pmtu || !(fragments & IP_DF))) return;
        if (IPH_PROTO(&inner)==IP_PROTO_TCP) {
            uint32_t seq;
            const uint16_t ports[]={lwip_ntohs(udp.src),lwip_ntohs(udp.dest)};
            __builtin_memcpy(&seq,&udp.len,sizeof(seq));
            socket_tcp4_feedback(input,&local_ip,&remote_ip,ports,lwip_ntohl(seq),mtu,
                                 redirected?&redirect:NULL);
            if (redirected) return;
        }
        FOR_EACH_INET(entry) {
            const struct raw_pcb *raw=entry->raw;
            if (!raw || raw->boaros_netns!=input->boaros_netns || raw->protocol!=IPH_PROTO(&inner) ||
                (raw->netif_idx && raw->netif_idx!=netif_get_index(input)) ||
                ((raw->flags & RAW_FLAGS_CONNECTED) && !ip_addr_eq(&raw->remote_ip,&remote_ip)) ||
                (!ip_addr_isany(&raw->local_ip) && !ip_addr_eq(&raw->local_ip,&local_ip))) continue;
            if (redirected) {
                if (ip_get_option(raw,SOF_DONTROUTE)) continue;
                boaros_ipv4_redirect_update(input,&destination,&redirect.sender,&redirect.gateway);
                break;
            }
            if (socket_ipv4_learn_mtu((const struct ip_pcb *)raw,&local_ip,&remote_ip,mtu,0))
                break;
        }
        return;
    }
    unsigned udp_len=lwip_ntohs(udp.len);
    if (udp_len<sizeof(udp) || !udp.src || !udp.dest) return;

    const struct boaros_lwip_udp4_wire wire={.source=inner.src.addr,.destination=destination.addr,
        .source_port=udp.src,.destination_port=udp.dest,.id=IPH_ID(&inner),
        .length=udp.len,.checksum=udp.chksum};
    uint8_t output_ifindex=0;
    if (redirected) {
        const struct udp_pcb *pcb=boaros_lwip_udp4_error_target(input,&wire,0,1,&output_ifindex);
        if (pcb && pcb->recv==udp_received && !ip_get_option(pcb,SOF_DONTROUTE) &&
            (!output_ifindex || output_ifindex==netif_get_index(input)))
            boaros_ipv4_redirect_update(input,&destination,&redirect.sender,&redirect.gateway);
        return;
    }

    int error,hard=0;
    uint32_t info=0;
    if (type==ICMP_DUR) {
        if (icmp.code>=sizeof(unreachable)/sizeof(unreachable[0])) return;
        error=unreachable[icmp.code].error;
        hard=unreachable[icmp.code].hard;
        if (pmtu) info=mtu;
    } else if (type==ICMP_PP) {
        error=KERNEL_EPROTO;
        hard=1;
        info=lwip_ntohl(icmp.data)>>24;
    } else {
        if (icmp.code!=0) return;
        error=KERNEL_EHOSTUNREACH;
    }

    struct udp_pcb *pcb=boaros_lwip_udp4_error_target(input,&wire,hard,pmtu,&output_ifindex);
    if (!pcb || pcb->recv!=udp_received) return;
    struct kernel_socket *socket=pcb->recv_arg;
    if (pmtu) {
        if (fragments & IP_DF)
            socket_ipv4_learn_mtu((struct ip_pcb *)pcb,&local_ip,&remote_ip,mtu,output_ifindex);
        if (pcb->boaros_ipv4_mtu_discover==BOAROS_IPV4_PMTUDISC_DONT ||
            (!socket->connected && !socket->udp_errors)) return;
    }
    if (socket->family!=KERNEL_SOCKET_AF_INET) return;
    unsigned offset=sizeof(icmp)+hlen+sizeof(udp);
    unsigned length=p->tot_len-offset;
    if (length>inner_len-hlen-sizeof(udp)) length=inner_len-hlen-sizeof(udp);
    if (length>udp_len-sizeof(udp)) length=udp_len-sizeof(udp);
    const struct kernel_socket_ipv4_error record={
        .extended={.error=(uint32_t)error,.origin=KERNEL_SOCKET_IPV4_ERROR_ICMP,
            .type=type,.code=icmp.code,.info=info},
        .pktinfo={.ifindex=netif_get_index(input),.destination=local},
        .destination=destination.addr,.offender=ip4_addr_get_u32(ip4_current_src_addr()),
        .port=lwip_ntohs(udp.dest),.length=(uint16_t)length,.ttl=IPH_TTL(ip4_current_header()),
    };
    socket_udp_error_publish(socket,&record,p,(uint16_t)offset);
}

static void socket_udp_local_mtu(struct kernel_socket *socket,const ip_addr_t *remote,uint32_t mtu)
{
    const struct kernel_socket_ipv4_error record={
        .extended={.error=KERNEL_EMSGSIZE,.origin=KERNEL_SOCKET_IPV4_ERROR_LOCAL,.info=mtu},
        .destination=ip4_addr_get_u32(ip_2_ip4(remote)),.port=socket->udp->remote_port,
    };
    socket_udp_error_publish(socket,&record,NULL,0);
}

static int socket_ipv4_strict_pmtu(uint8_t mode)
{
    return mode>=BOAROS_IPV4_PMTUDISC_DO && mode<=BOAROS_IPV4_PMTUDISC_INTERFACE;
}

static uint16_t socket_ipv4_oversize(struct netif *route,const ip_addr_t *remote,
                                     uint8_t mode,uint64_t wire_size)
{
    if (!IP_IS_V4(remote) || !socket_ipv4_strict_pmtu(mode)) return 0;
    uint16_t mtu=boaros_ipv4_socket_mtu(route,ip_2_ip4(remote),mode,NULL);
    return mtu && wire_size>mtu?mtu:0;
}

/* Route and wire length validation precede asynchronous errors, which are
 * delivered before the caller imports payload. Valid error-free datagrams
 * reach route selection once, in the ordinary output path. */
static __attribute__((noinline)) int socket_udp_send_error(struct kernel_socket *socket,uint64_t length,
    const struct kernel_socket_address *destination,const struct kernel_socket_message *message)
{
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int result=0;
    struct socket_udp_pending *pending=socket->udp_pending;
    const ip_addr_t *remote=&socket->udp->remote_ip;
    unsigned port=socket->udp->remote_port;
    const struct kernel_socket_ipv4_pktinfo *pktinfo=message &&
        (message->ipv4_flags&KERNEL_SOCKET_IPV4_CONTROL_PKTINFO)?&message->ipv4:NULL;
    ip_addr_t requested,requested_source;
    if (pending) {
        remote=&pending->remote;
        port=pending->port;
        pktinfo=pending->has_pktinfo?&pending->pktinfo:NULL;
        length+=pending->bytes;
    } else if (destination) {
        {
            KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
            result=address_import(socket,destination,&requested,SOCKET_ADDRESS_SEND);
        }
        if (result) goto out;
        remote=&requested;
        port=destination->port;
    }
    if (!port) { result=destination?-KERNEL_EINVAL:-KERNEL_EDESTADDRREQ; goto out; }
    struct netif *route;
    const ip_addr_t *source;
    if (pktinfo && IP_IS_V4(remote)) ip_addr_set_ip4_u32_val(requested_source,pktinfo->local);
    else pktinfo=NULL;
    result=socket_ip_route(socket,remote,&route,&source,pktinfo?&requested_source:NULL,
        pktinfo?(uint32_t)pktinfo->ifindex:0);
    if (result) goto out;
    uint8_t mode=socket->udp->boaros_ipv4_mtu_discover;
    uint16_t mtu=socket_ipv4_oversize(route,remote,mode,length+UDP_HLEN+IP_HLEN);
    if (length>UDP_MAX_PAYLOAD || mtu) {
        if (socket->udp_errors) socket_udp_local_mtu(socket,remote,
            mtu?mtu:route->mtu?route->mtu:UINT16_MAX);
        if (pending) udp_pending_discard(socket);
        result=-KERNEL_EMSGSIZE;
    } else {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        result=-socket->udp_icmp_error;
        socket->udp_icmp_error=0;
    }
out:
    kernel_socket_protocol_leave(&scope);
    return result;
}
static uint16_t local_port(const struct kernel_socket *socket)
{
    if (socket->udp != 0) return socket->udp->local_port;
    return socket->tcp != 0 ? socket->tcp->local_port : 0;
}
static int address_overlap(const ip_addr_t *a, const ip_addr_t *b)
{
    if (IP_IS_ANY_TYPE_VAL(*a) || IP_IS_ANY_TYPE_VAL(*b)) return 1;
    if (IP_GET_TYPE(a) != IP_GET_TYPE(b)) return 0;
    return ip_addr_isany(a) || ip_addr_isany(b) || ip_addr_cmp(a, b);
}
#if BOAROS_USER_SMP
static uint32_t tcp_address_hash(const ip_addr_t *ip)
{
    if (IP_IS_V4(ip)) return ip4_addr_get_u32(ip_2_ip4(ip));
    const ip6_addr_t *v6=ip_2_ip6(ip);
    return v6->addr[0]^v6->addr[1]^v6->addr[2]^v6->addr[3];
}

static uint32_t tcp_flow_hash(const ip_addr_t *a,unsigned ap,const ip_addr_t *b,unsigned bp)
{
    /* Reverse-direction packets must land on the same CPU. */
    uint32_t h=(tcp_address_hash(a)+ap*UINT32_C(0x9e3779b9))^
               (tcp_address_hash(b)+bp*UINT32_C(0x9e3779b9));
    h^=h>>16;
    h*=UINT32_C(0x85ebca6b);
    return h^(h>>13);
}

static uint32_t tcp_pcb_hash(const struct tcp_pcb *pcb)
{ return tcp_flow_hash(&pcb->local_ip,pcb->local_port,&pcb->remote_ip,pcb->remote_port); }

static unsigned tcp_route(const ip_addr_t *src,uint16_t sport,const ip_addr_t *dst,
                          uint16_t dport,const struct netif *input,uint8_t *route_bucket,
                          int *state)
{
    unsigned bucket=tcp_flow_hash(src,sport,dst,dport)%TCP_ROUTE_BUCKETS;
    *route_bucket=(uint8_t)bucket;
    KERNEL_RAW_SCOPE(guard,&tcp_route_lock);
    for (const struct tcp_pcb *p=tcp_routes[bucket];p;p=p->boaros_route_next)
        if (p->local_port==dport && p->remote_port==sport &&
            ip_addr_cmp(&p->local_ip,dst) && ip_addr_cmp(&p->remote_ip,src) &&
            (p->netif_idx==NETIF_NO_INDEX || p->netif_idx==netif_get_index(input))) {
            *state = tcp_get_state(p);
            return p->boaros_owner;
        }
    return 0;
}

static unsigned tcp_packet_cpu(struct pbuf *p,const struct netif *input,
                               const ip_addr_t *src,const ip_addr_t *dst,uint8_t *route_bucket,
                               int *state)
{
    if (p->len<TCP_HLEN) return 0;
    const struct tcp_hdr *hdr=p->payload;
    return tcp_route(src,lwip_ntohs(hdr->src),dst,lwip_ntohs(hdr->dest),input,route_bucket,state);
}

static int tcp_queue_input_locked(struct socket_tcp_owner *owner,struct pbuf *p,struct netif *input,
                                  const ip_addr_t *src,const ip_addr_t *dst,uint8_t bucket,
                                  struct kernel_wait_cursor *wake)
{
    unsigned count=owner->count;
    if (tcp_owner_stopping(owner) || count>=TCP_RX_RING) return 0;
    /* Only the inline consumer may append to its own prefix. An older
     * ring entry, or a full prefix, forces subsequent input into the ring. */
    int direct=!wake && !count && owner->defer_local_wake && !owner->local_input_queued &&
        owner->local_prefix<TCP_RX_INLINE_BUDGET;
    struct socket_tcp_input *entry=direct?&owner->input_batch[owner->local_prefix]:
        &owner->ring[(owner->head+count)%TCP_RX_RING];
    *entry=(struct socket_tcp_input){.packet=p,.interface=input,.src=*src,.dst=*dst,
                                     .route_bucket=bucket};
#if BOAROS_COST_DIAGNOSTICS
    entry->queued_ticks=kernel_cost_clock();
    COST_ADD(TCP_INPUT_QUEUE_DEPTH,count+1);
#endif
    if (direct) { owner->local_prefix++; return 1; }
    if (!wake && owner->defer_local_wake) owner->local_input_queued=1;
    __atomic_store_n(&owner->count,count+1,__ATOMIC_RELAXED);
    if (wake && !count && tcp_owner_take_waiting(owner))
        (void)kernel_wait_cursor_prepare(&owner->work,wake);
    return 1;
}

static void tcp_mark_legacy_loopback(struct netif *netif)
{
    if (netif!=fast_loopback) return;
    /* The IP guard excludes the drain. Mark before lwIP links this packet. */
    uint64_t state=__atomic_load_n(&fast_loopback_state,__ATOMIC_RELAXED);
    if (!(state&LOOPBACK_LEGACY))
        __atomic_store_n(&fast_loopback_state,state|LOOPBACK_LEGACY,__ATOMIC_RELEASE);
}

static void tcp_owner_receive(struct socket_tcp_owner *owner,const struct socket_tcp_input *input)
{
    COST_SCOPE(input_cost, TCP_INPUT_PROCESS_TICKS);
    boaros_lwip_tcp_input_packet(input->packet,input->interface,&input->src,&input->dst,
                                input->network,input->network_length,
                                &owner->input_buckets[input->route_bucket]);
}

static int tcp_defer_input_wake(struct kernel_socket *socket, uint32_t events)
{
    struct socket_tcp_owner *owner=current_tcp_owner();
    struct socket_tcp_input_wake *pending=owner?owner->input_wake:NULL;
    if (!pending) return 0;
    for (unsigned i = 0; i < pending->count; i++) {
        if (pending->sockets[i] == socket) {
            if (pending->events[i] & events & KERNEL_POLLOUT) COST_ADD(TCP_ACK_COALESCED, 1);
            pending->events[i] |= events;
            return 1;
        }
    }
    if (pending->count >= TCP_INPUT_WAKE_SLOTS) return 0;
    if (kernel_wait_queue_registrations(&socket->wait)) {
        pending->sockets[pending->count] = socket;
        pending->events[pending->count] = events;
        pending->count++;
    }
    return 1;
}

static void tcp_prepare_input_wake(const struct socket_tcp_input_wake *pending,
                                   struct socket_tcp_input_notifications *notifications)
{
    notifications->count = 0;
    for (unsigned i = 0; i < pending->count; i++) {
        struct kernel_socket *socket = pending->sockets[i];
        if (!socket) continue;
        /* Protocol ownership pins the endpoint until the cursor has
         * borrowed its subscribers. The socket condition was published
         * under the endpoint lock. Only the wait queue is sampled here. */
        if (kernel_wait_notification_prepare(&socket->wait,
                &notifications->wakes[notifications->count], pending->events[i]))
            notifications->count++;
    }
}

static void tcp_notify_input_waiters(struct socket_tcp_input_notifications *notifications)
{
    if (!notifications->count) return;
    uintptr_t interrupts = arch_interrupt_save();
    for (unsigned i = 0; i < notifications->count; i++)
        kernel_wait_notification_wake(&notifications->wakes[i]);
    arch_interrupt_restore(interrupts);
}

static unsigned tcp_owner_receive_batch(struct socket_tcp_owner *owner,unsigned limit,int stopping
#if BOAROS_COST_DIAGNOSTICS
                                       ,uint64_t locking,uint64_t locked
#endif
                                       );
static void tcp_drain_local_input(struct socket_tcp_owner *owner);

static unsigned tcp_receive_prefix(struct socket_tcp_owner *owner,int try_only)
{
    struct kernel_socket_protocol_scope scope;
    struct socket_tcp_input_notifications wake;
    wake.count = 0;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t locking=kernel_cost_clock();
#endif
    if (!tcp_owner_lock(&scope,owner,try_only)) return 0;
    unsigned count=0;
    if (!tcp_owner_stopping(owner) && !network_is_stopping()) {
        struct socket_tcp_input_wake pending;
        pending.count = 0;
        owner->input_wake=&pending;
        count=tcp_owner_receive_batch(owner,TCP_RX_BATCH,0
#if BOAROS_COST_DIAGNOSTICS
                                     ,locking,kernel_cost_clock()
#endif
                                     );
        owner->input_wake=NULL;
        tcp_prepare_input_wake(&pending,&wake);
    }
    kernel_socket_protocol_leave(&scope);
    tcp_notify_input_waiters(&wake);
    return count;
}

static unsigned tcp_try_receive_prefix(struct socket_tcp_owner *owner)
{ return tcp_receive_prefix(owner,1); }

/* A short reply can run here when the receiving CPU would otherwise wake
 * an idle worker. Backlogged flows stay on their parallel receive queues. */
static int tcp_inline_eligible(struct socket_tcp_owner *owner,const struct pbuf *p,
                               int state,unsigned flags,unsigned head)
{
    if (p->tot_len>TCP_HLEN+256U+40U || (p->flags & PBUF_FLAG_BOAROS_RX_BACKLOG) ||
        !__atomic_load_n(&owner->waiting,__ATOMIC_RELAXED)) return 0;
    if (head==p->tot_len) return flags==TCP_ACK || flags==(TCP_ACK|TCP_FIN);
    return state==ESTABLISHED && (flags&~TCP_PSH)==TCP_ACK && head>=TCP_HLEN &&
           head<p->tot_len && p->tot_len-head<=256;
}

static int tcp_try_inline_input(struct socket_tcp_owner *owner, const struct socket_tcp_input *input)
{
    /* An established flow can use its idle owner's qualification on the
     * receiving CPU. Do not wait for a busy owner from the shared IP path. */
    struct kernel_socket_protocol_scope scope;
    struct socket_tcp_input_notifications wake;
    wake.count = 0;
    int ordered = 0;
    if (tcp_owner_lock(&scope, owner, 1)) {
        {
            KERNEL_RAW_SCOPE(ingress, &owner->ingress);
            ordered = !owner->count && !tcp_owner_stopping(owner);
        }
        if (ordered) {
            struct socket_tcp_input_wake pending;
            pending.count = 0;
            owner->input_wake = &pending;
            const struct tcp_hdr *header=input->packet->payload;
            if (TCPH_FLAGS(header)==TCP_ACK && TCPH_HDRLEN_BYTES(header)==input->packet->tot_len)
                COST_ADD(TCP_INPUT_INLINE_ACK,1);
            tcp_owner_receive(owner, input);
            owner->input_wake = NULL;
            tcp_prepare_input_wake(&pending, &wake);
        }
        kernel_socket_protocol_leave(&scope);
    }
    tcp_notify_input_waiters(&wake);
    if (!ordered) COST_ADD(TCP_INPUT_INLINE_MISS,1);
    return ordered;
}

static unsigned tcp_enqueue_wire(struct socket_tcp_owner *owner,struct pbuf **frames,
    struct netif *input,const ip_addr_t *local,const uint8_t *next,const uint8_t *buckets,
    unsigned cursor)
{
    struct kernel_wait_cursor wake={0};
    KERNEL_RAW_SCOPE(guard,&owner->ingress);
    while (cursor) {
        unsigned i=cursor-1;
        struct pbuf *p=frames[i];
        const struct ip_hdr *hdr=(const void *)((const unsigned char *)p->payload-IP_HLEN);
        ip_addr_t src;
        ip_addr_copy_from_ip4(src,hdr->src);
        if (!tcp_queue_input_locked(owner,p,input,&src,local,buckets[i],&wake)) break;
        struct socket_tcp_input *entry=&owner->ring[(owner->head+owner->count-1)%TCP_RX_RING];
        entry->network=hdr;
        entry->network_length=IP_HLEN;
#if BOAROS_COST_DIAGNOSTICS
        const struct tcp_hdr *header=p->payload;
        if (TCPH_FLAGS(header)==TCP_ACK && TCPH_HDRLEN_BYTES(header)==p->tot_len)
            COST_ADD(TCP_INPUT_ACK_ONLY,1);
#endif
        frames[i]=NULL;
        cursor=next[i];
        COST_ADD(TCP_INPUT_QUEUED,1);
    }
    kernel_raw_lock_release(&guard);
    if (wake.queue) {
        COST_ADD(TCP_INPUT_WAKE,1);
        kernel_wait_cursor_wake(&wake,1);
    }
    return cursor;
}

/* A bucket which already has a packet awaiting ordinary IP input cannot
 * pass another packet in this batch. Other owners can proceed independently.
 * The IP mutex guards interface configuration; no PCB escapes the index lock. */
void kernel_socket_tcp_input_batch(struct netif *input,struct pbuf **frames,unsigned count)
{
    _Static_assert(KERNEL_NETWORK_RECEIVE_BATCH<=32 && TCP_ROUTE_BUCKETS<=64,
                   "TCP dispatch links and order mask");
    uint8_t first[BOAROS_MAX_CPUS]={0},last[BOAROS_MAX_CPUS];
    uint8_t next[KERNEL_NETWORK_RECEIVE_BATCH],buckets[KERNEL_NETWORK_RECEIVE_BATCH];
    uint64_t deferred=0;
    uint32_t immediate=0;
    ip_addr_t local;
    unsigned index;
    if (count>KERNEL_NETWORK_RECEIVE_BATCH ||
        !__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE) || network_is_stopping()) return;
    {
        BOAROS_LWIP_IP_SCOPE(ip);
        if (input->boaros_netns || !netif_is_up(input) || !netif_is_link_up(input) ||
            !(input->flags&NETIF_FLAG_ETHARP) || !boaros_lwip_raw_input_idle() ||
            ip4_addr_isany(netif_ip4_addr(input))) return;
        ip_addr_copy_from_ip4(local,*netif_ip4_addr(input));
        index=netif_get_index(input);
        for (unsigned i=0;i<count;i++) {
            struct pbuf *p=frames[i];
            if (!p) continue;
            const unsigned char *wire=p->payload;
            const struct ip_hdr *hdr=(const void *)(wire+PACKET_ETH_HEADER);
            const struct tcp_hdr *tcp=(const void *)(wire+PACKET_ETH_HEADER+IP_HLEN);
            unsigned len=lwip_ntohs(IPH_LEN(hdr));
            ip_addr_t src;
            ip_addr_copy_from_ip4(src,hdr->src);
            if (len<IP_HLEN+TCP_HLEN || len+PACKET_ETH_HEADER>p->len ||
                hdr->dest.addr!=ip_2_ip4(&local)->addr || ip_addr_isbroadcast(&src,input) ||
                ip_addr_ismulticast(&src)) break;
#if CHECKSUM_CHECK_IP
            IF__NETIF_CHECKSUM_ENABLED(input,NETIF_CHECKSUM_CHECK_IP) {
                if (inet_chksum(hdr,IP_HLEN)) break;
            }
#endif
            int state;
            unsigned cpu=tcp_route(&src,lwip_ntohs(tcp->src),&local,lwip_ntohs(tcp->dest),
                                   input,&buckets[i],&state);
            uint64_t bit=UINT64_C(1)<<buckets[i];
            if (!cpu || (deferred&bit) ||
                (state==TIME_WAIT && (TCPH_FLAGS(tcp)&(TCP_SYN|TCP_ACK|TCP_RST|TCP_FIN))==TCP_SYN)) {
                deferred |= bit;
                continue;
            }
            if (first[cpu]) next[last[cpu]]=i+1;
            else first[cpu]=i+1;
            next[i]=0;last[cpu]=i;
            p->if_idx=index;
            pbuf_remove_header(p,PACKET_ETH_HEADER+IP_HLEN);
            p->tot_len=p->len=(u16_t)(len-IP_HLEN);
            if (first[cpu]==i+1) {
                if (tcp_inline_eligible(tcp_owner_at(cpu),p,state,TCPH_FLAGS(tcp),TCPH_HDRLEN_BYTES(tcp)))
                    immediate|=1U<<i;
            }
            IP_STATS_INC(ip.recv);
            MIB2_STATS_INC(mib2.ipinreceives);
            MIB2_STATS_INC(mib2.ipindelivers);
        }
    }
    /* First offer every shard its FIFO prefix. The device worker holds
     * only the receive token here: other receivers try it but never wait.
     * Do not delay unrelated shards behind the first full ring. */
    unsigned full=0;
    for (unsigned cpu=1;cpu<BOAROS_MAX_CPUS;cpu++) {
        unsigned cursor=first[cpu];
        if (!cursor) continue;
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        unsigned head=cursor-1;
        if ((immediate&(1U<<head)) && !next[head]) {
            struct pbuf *p=frames[head];
            const struct ip_hdr *hdr=(const void *)((const unsigned char *)p->payload-IP_HLEN);
            struct socket_tcp_input packet={.packet=p,.interface=input,.dst=local,.network=hdr,
                .route_bucket=buckets[head],.network_length=IP_HLEN};
            ip_addr_copy_from_ip4(packet.src,hdr->src);
            if (tcp_try_inline_input(owner,&packet)) {
                frames[head]=NULL;
                continue;
            }
        }
        cursor=tcp_enqueue_wire(owner,frames,input,&local,next,buckets,cursor);
        if (cursor) {
            first[cpu]=cursor;
            full|=1U<<cpu;
        }
    }
    /* With no device, IP or protocol lock held we can join a busy shard.
     * Recheck first: its worker may have made room in the meantime. */
    /* A mixed ring yields at least the loopback prefix per full turn.
     * Bound assistance even if another producer takes the slots first. */
    const unsigned passes=(KERNEL_NETWORK_RECEIVE_BATCH+TCP_RX_LOOPBACK_BATCH-1)/TCP_RX_LOOPBACK_BATCH;
    for (unsigned cpu=1;full;cpu++) {
        if (!(full & (1U<<cpu))) continue;
        full &= ~(1U<<cpu);
        unsigned cursor=first[cpu];
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        for (unsigned pass=0;cursor && pass<passes;pass++) {
            if (network_is_stopping() || tcp_owner_stopping(owner)) break;
            if (__atomic_load_n(&owner->count,__ATOMIC_RELAXED)>TCP_RX_RING-KERNEL_NETWORK_RECEIVE_BATCH)
                (void)tcp_receive_prefix(owner,0);
            cursor=tcp_enqueue_wire(owner,frames,input,&local,next,buckets,cursor);
        }
        while (cursor) {
            unsigned i=cursor-1;
            pbuf_free(frames[i]);frames[i]=NULL;
            cursor=next[i];
        }
    }
}

static void tcp_relieve_ingress(struct socket_tcp_owner *owner)
{
    if (current_tcp_owner()) return;
    struct kernel_lock_guard *ip=boaros_lwip_ip_drop_current();
    if (!ip) return;
    /* Drain an existing FIFO prefix without waiting for the connection owner. */
    (void)tcp_try_receive_prefix(owner);
    boaros_lwip_ip_lock(ip);
}

/* The default owner keeps the listener and input packet stable. Drop the IP
 * lock before entering the shard, just as for connection promotion. Only
 * the sequence number crosses back, never a pointer to a retired PCB. */
static int tcp_reopen(unsigned cpu,struct tcp_input_state *rx,int listening,uint32_t *iss)
{
    struct kernel_lock_guard *ip=boaros_lwip_ip_drop_current();
    if (!ip) return 0;
    struct kernel_socket_protocol_scope scope;
    (void)tcp_owner_lock(&scope,tcp_owner_at(cpu),0);
    int open=boaros_lwip_tcp_timewait_syn(rx,listening,iss);
    kernel_socket_protocol_leave(&scope);
    boaros_lwip_ip_lock(ip);
    return open;
}

static int tcp_dispatch(struct pbuf *p,struct netif *input,const ip_addr_t *src,const ip_addr_t *dst)
{
    if (input->boaros_netns || kernel_veth_is_interface(input) ||
        !__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE)) return 0;
    uint8_t bucket;
    int state;
    unsigned cpu=tcp_packet_cpu(p,input,src,dst,&bucket,&state);
    if (!cpu) return 0;
    const struct tcp_hdr *header = p->payload;
    unsigned flags=TCPH_FLAGS(header), head_bytes=TCPH_HDRLEN_BYTES(header);
#if BOAROS_COST_DIAGNOSTICS
    int ack_only=flags==TCP_ACK && head_bytes==p->tot_len;
#endif
    if (state==TIME_WAIT && (flags & (TCP_SYN|TCP_ACK|TCP_RST|TCP_FIN))==TCP_SYN)
        return -(int)cpu;
    struct socket_tcp_owner *owner=tcp_owner_at(cpu);
    if (input->hwaddr_len && tcp_inline_eligible(owner,p,state,flags,head_bytes)) {
        struct socket_tcp_input packet = {.packet=p, .interface=input, .src=*src, .dst=*dst,
            .route_bucket=bucket, .network_length=ip_current_header_tot_len()};
        packet.network = (const unsigned char *)ip_next_header_ptr() - packet.network_length;
        struct kernel_lock_guard *ip=boaros_lwip_ip_drop_current();
        if (ip) {
            int handled=tcp_try_inline_input(owner,&packet);
            boaros_lwip_ip_lock(ip);
            if (handled) return 1;
        }
    }
    int queued;
    struct kernel_wait_cursor wake={0};
    uint16_t network_length=ip_current_header_tot_len();
    const void *network=(const unsigned char *)ip_next_header_ptr()-network_length;
    ip_addr_t saved_src,saved_dst;
    for (unsigned attempt=0;;attempt++) {
        {
            KERNEL_RAW_SCOPE(ingress,&owner->ingress);
            queued=tcp_queue_input_locked(owner,p,input,src,dst,bucket,&wake);
            if (queued) {
                struct socket_tcp_input *entry=&owner->ring[(owner->head+owner->count-1)%TCP_RX_RING];
                entry->network=network;
                entry->network_length=network_length;
            }
        }
        if (queued || attempt || tcp_owner_stopping(owner)) break;
        /* The decoder's scratch belongs to the IP scope. */
        saved_src=*src;
        saved_dst=*dst;
        src=&saved_src;
        dst=&saved_dst;
        tcp_relieve_ingress(owner);
    }
    if (queued) {
        COST_ADD(TCP_INPUT_QUEUED, 1);
#if BOAROS_COST_DIAGNOSTICS
        if (ack_only) COST_ADD(TCP_INPUT_ACK_ONLY, 1);
#endif
    }
    if (wake.queue) {
        COST_ADD(TCP_INPUT_WAKE, 1);
        kernel_wait_cursor_wake(&wake,1);
    }
    if (!queued) pbuf_free(p);
    return 1;
}

static int tcp_local_output(const struct tcp_pcb *pcb,struct pbuf *p,struct netif *netif,
                             const ip_addr_t *src,const ip_addr_t *dst,int *result)
{
    /* The headerless shortcut cannot supply packet sockets with an IP header. */
    if (packet_taps_active()) return 0;
    if (!pcb || !pcb->boaros_owner || netif!=fast_loopback ||
        !__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE)) return 0;
    struct socket_tcp_owner *owner=current_tcp_owner();
    if (!owner || owner->index!=pcb->boaros_owner) return 0;
    /* Ordinary data and ACK use the PCB's exact tuple. Both peers live
     * under this owner, which also clears the link before either is freed. */
    const struct tcp_pcb *peer=pcb->boaros_loopback_peer;
    if (!peer || src!=&pcb->local_ip || dst!=&pcb->remote_ip || p->len<TCP_HLEN ||
        (peer->netif_idx!=NETIF_NO_INDEX && peer->netif_idx!=netif_get_index(netif))) return 0;
    /* Filtered packets need the real IP header, including negative-offset
     * loads. Use normal IP output instead of the headerless local shortcut. */
    struct kernel_socket *receiver=tcp_filter_socket(peer);
    if (receiver && socket_filter_attached(receiver)) return 0;
    const struct tcp_hdr *tcp=p->payload;
    if (tcp->src!=lwip_htons(pcb->local_port) || tcp->dest!=lwip_htons(pcb->remote_port)) return 0;
    const int transfer = p->boaros_loopback_transfer == BOAROS_LOOPBACK_SHARD_TRANSFER;
    struct kernel_wait_cursor wake={0};
    struct kernel_wait_cursor *notify=owner->defer_local_wake?NULL:&wake;
    /* The protocol mutex keeps both peers stable during preparation.
     * Only publication competes with other ingress producers. */
    uint64_t state=__atomic_load_n(&fast_loopback_state,__ATOMIC_ACQUIRE);
    if ((state&(LOOPBACK_AVAILABLE|LOOPBACK_LEGACY))!=LOOPBACK_AVAILABLE) return 0;
    struct pbuf *input=p;
    if (!transfer) {
        u16_t header=TCPH_HDRLEN_BYTES(tcp);
        if (header<TCP_HLEN || header>p->len) __builtin_trap();
        input=pbuf_clone_shared(PBUF_RAW,p,header);
        if (!input) { *result=ERR_MEM; return 1; }
    }
    int queued=0, error=ERR_OK;
    {
        KERNEL_RAW_SCOPE(ingress,&owner->ingress);
        uint64_t current=__atomic_load_n(&fast_loopback_state,__ATOMIC_ACQUIRE);
        if (tcp_owner_stopping(owner) || network_is_stopping()) error=ERR_IF;
        else if ((current^state)&~(uint64_t)LOOPBACK_LEGACY) error=ERR_RTE;
        else if (current==state &&
                 tcp_queue_input_locked(owner,input,netif,src,dst,peer->boaros_route_bucket,notify)) {
            input->if_idx=netif_get_index(netif);
            if (transfer) p->boaros_loopback_transfer=BOAROS_LOOPBACK_QUEUED;
            queued=1;
        }
    }
    if (!queued) {
        if (transfer) return 0;
        pbuf_free(input);
        if (error) { *result=error; return 1; }
        return 0;
    }
    if (wake.queue) kernel_wait_cursor_wake(&wake,1);
    *result=ERR_OK;
    return 1;
}

static void tcp_pcb_forget(struct tcp_pcb *pcb)
{
    if (!pcb->boaros_owner) return;
    struct socket_tcp_owner *owner=current_tcp_owner();
    if (!owner || owner->index!=pcb->boaros_owner) __builtin_trap();
    unsigned bucket=pcb->boaros_route_bucket;
    struct tcp_pcb **input_link=&owner->input_buckets[bucket];
    while (*input_link!=pcb) {
        if (!*input_link) __builtin_trap();
        input_link=&(*input_link)->boaros_input_next;
    }
    *input_link=pcb->boaros_input_next;
    pcb->boaros_input_next=0;
    KERNEL_RAW_SCOPE(guard,&tcp_route_lock);
    struct tcp_pcb **link=&tcp_routes[bucket];
    while (*link!=pcb) {
        if (!*link) __builtin_trap();
        link=&(*link)->boaros_route_next;
    }
    *link=pcb->boaros_route_next;
    pcb->boaros_route_next=0;
    *pcb->boaros_port_previous=pcb->boaros_port_next;
    if (pcb->boaros_port_next)
        pcb->boaros_port_next->boaros_port_previous=pcb->boaros_port_previous;
    pcb->boaros_port_previous=NULL;
    pcb->boaros_port_next=NULL;
    if (tcp_get_state(pcb) == TIME_WAIT)
        __atomic_sub_fetch(&owner->timewait_count, 1, __ATOMIC_RELAXED);
    else tcp_owner_active[pcb->boaros_owner]--;
    if (pcb->boaros_loopback_peer) {
        struct tcp_pcb *peer=pcb->boaros_loopback_peer;
        if (peer->boaros_owner!=pcb->boaros_owner || peer->boaros_loopback_peer!=pcb)
            __builtin_trap();
        peer->boaros_loopback_peer=0;
        pcb->boaros_loopback_peer=0;
    }
    pcb->boaros_owner=0;
}

/* TIME_WAIT keeps the tuple routed, but no longer competes for data work. */
static void tcp_pcb_timewait(struct tcp_pcb *pcb)
{
    if (!pcb->boaros_owner) return;
    KERNEL_RAW_SCOPE(guard,&tcp_route_lock);
    tcp_owner_active[pcb->boaros_owner]--;
    __atomic_add_fetch(&tcp_owner_at(pcb->boaros_owner)->timewait_count, 1, __ATOMIC_RELAXED);
}

static struct tcp_pcb *tcp_reclaim_remote_timewait(void)
{
    unsigned count = __atomic_load_n(&tcp_owner_count, __ATOMIC_ACQUIRE);
    if (!count || current_tcp_owner() || protocol_current_owner() != kernel_io_context_current())
        return 0;
    struct tcp_pcb *reclaimed = NULL;
    unsigned busy = 0;
    struct kernel_lock_guard *ip = NULL;
    /* Prefer an available shard. If all eligible ones are busy, wait in
     * promotion lock order before refusing a new SYN. The default mutex
     * keeps the listener and the incoming packet live while IP is dropped. */
    for (unsigned pass=0; pass<2 && !reclaimed; pass++) {
        if (pass && !busy) break;
        for (unsigned cpu=1; cpu<=count && !reclaimed; cpu++) {
            if (pass && !(busy & (1U<<cpu))) continue;
            struct socket_tcp_owner *owner=tcp_owner_at(cpu);
            if (!__atomic_load_n(&owner->timewait_count,__ATOMIC_RELAXED)) continue;
            if (!ip && !(ip=boaros_lwip_ip_drop_current())) {
                struct kernel_lock_guard *outer=kernel_io_context_current()->locks;
                if (!outer || outer->lock!=&protocol_mutex.lock) return 0;
            }
            struct kernel_socket_protocol_scope scope;
            if (!tcp_owner_lock(&scope,owner,!pass)) {
                busy |= 1U<<cpu;
                continue;
            }
            if (!tcp_owner_stopping(owner)) reclaimed=boaros_lwip_tcp_take_timewait();
            kernel_socket_protocol_leave(&scope);
        }
    }
    if (ip) boaros_lwip_ip_lock(ip);
    return reclaimed;
}

/* Promotion is serialized by the default TCP protocol mutex. Look up a
 * published owner before taking its mutex, keeping the route lock innermost. */
static unsigned tcp_pick_owner(const struct tcp_pcb *pcb,unsigned count,uint32_t hash,unsigned *peers)
{
    *peers=0;
    if (count==1) return 1;
    KERNEL_RAW_SCOPE(guard,&tcp_route_lock);
    for (const struct tcp_pcb *p=tcp_routes[hash%TCP_ROUTE_BUCKETS];p;p=p->boaros_route_next) {
        if (p->boaros_netns!=pcb->boaros_netns)continue;
        if (p->local_port==pcb->local_port && p->remote_port==pcb->remote_port &&
            ip_addr_cmp(&p->local_ip,&pcb->local_ip) && ip_addr_cmp(&p->remote_ip,&pcb->remote_ip))
            return p->boaros_owner;
        if (p->local_port==pcb->remote_port && p->remote_port==pcb->local_port &&
            ip_addr_cmp(&p->local_ip,&pcb->remote_ip) &&
            ip_addr_cmp(&p->remote_ip,&pcb->local_ip))
            return p->boaros_owner;
    }
    unsigned chosen=1+hash%count;
    /* The reverse tuple follows the existing pair above. An unrelated
     * connection can use a less loaded owner without splitting that pair. */
    for (unsigned cpu=1;cpu<=count && tcp_owner_active[chosen];cpu++)
        if (tcp_owner_active[cpu]<tcp_owner_active[chosen]) chosen=cpu;
    if (!pcb->boaros_loopback) {
        for (unsigned cpu=1;cpu<=count;cpu++)
            if (cpu!=chosen && tcp_owner_active[cpu]<=tcp_owner_active[chosen]+1)
                *peers|=1U<<cpu;
    }
    return chosen;
}

/* Both tuples have the same owner. Re-read the actual peer after acquiring
 * that owner's mutex, since the previous peer may have retired meanwhile. */
static void tcp_link_loopback_peer(struct tcp_pcb *pcb,unsigned bucket)
{
    if (!pcb->boaros_loopback) return;
    for (struct tcp_pcb *peer=tcp_routes[bucket];peer;peer=peer->boaros_route_next) {
        if (!peer->boaros_loopback || peer->boaros_netns!=pcb->boaros_netns || peer->local_port!=pcb->remote_port ||
            peer->remote_port!=pcb->local_port || !ip_addr_cmp(&peer->local_ip,&pcb->remote_ip) ||
            !ip_addr_cmp(&peer->remote_ip,&pcb->local_ip) ||
            (peer->netif_idx && pcb->netif_idx && peer->netif_idx!=pcb->netif_idx)) continue;
        if (peer->boaros_owner!=pcb->boaros_owner) __builtin_trap();
        if (!peer->boaros_loopback_peer) {
            peer->boaros_loopback_peer=pcb;
            pcb->boaros_loopback_peer=peer;
        }
        return;
    }
}

static int tcp_route_conflict(const struct tcp_pcb *pcb,const ip_addr_t *local,
                             uint16_t port,const ip_addr_t *remote,uint16_t remote_port)
{
    if (!__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE)) return 0;
    unsigned bucket=remote ? tcp_flow_hash(local,port,remote,remote_port)%TCP_ROUTE_BUCKETS :
        port%TCP_PORT_BUCKETS;
    KERNEL_RAW_SCOPE(guard,&tcp_route_lock);
    for (const struct tcp_pcb *p=remote ? tcp_routes[bucket] : tcp_ports[bucket];
         p; p=remote ? p->boaros_route_next : p->boaros_port_next) {
        if (p==pcb || p->boaros_netns!=pcb->boaros_netns || p->local_port!=port ||
            (pcb->netif_idx && p->netif_idx && pcb->netif_idx!=p->netif_idx)) continue;
        if (!local) return 1;
        if (remote) {
            if (p->remote_port==remote_port && ip_addr_cmp(&p->local_ip,local) &&
                ip_addr_cmp(&p->remote_ip,remote)) return 1;
        } else if (address_overlap(local,&p->local_ip) &&
                   !(ip_get_option(pcb,SOF_REUSEADDR) &&
                     (ip_get_option(p,SOF_REUSEADDR) || tcp_get_state(p)==TIME_WAIT)) &&
                   !boaros_reuseport_tcp_bind((const struct ip_pcb *)pcb,
                       (const struct ip_pcb *)p, tcp_get_state(p)==TIME_WAIT)) return 1;
    }
    return 0;
}

static struct boaros_lwip_tcp_context *tcp_context(void)
{
    struct socket_tcp_owner *owner=current_tcp_owner();
    return owner?&owner->context:0;
}

static void tcp_publish_owner(struct kernel_socket *socket,struct socket_tcp_owner *owner,
                              unsigned hash,int rearm)
{
    unsigned cpu=owner->index;
    struct tcp_pcb *pcb=socket->tcp;
    /* The receiver acquires the owner mutex before using this bucket.
     * The queued packet carries its number, never a reference to a PCB. */
    unsigned bucket=hash%TCP_ROUTE_BUCKETS;
    pcb->boaros_route_bucket=(uint8_t)bucket;
    pcb->boaros_input_next=owner->input_buckets[bucket];
    owner->input_buckets[bucket]=pcb;
    /* A published route never owns a pointer past tcp_free(). */
    { KERNEL_RAW_SCOPE(route_guard,&tcp_route_lock);
      pcb->boaros_owner=(uint8_t)cpu;
      tcp_link_loopback_peer(pcb,bucket);
      pcb->boaros_route_next=tcp_routes[bucket];
      tcp_routes[bucket]=pcb;
      struct tcp_pcb **head=&tcp_ports[pcb->local_port%TCP_PORT_BUCKETS];
      pcb->boaros_port_previous=head;
      pcb->boaros_port_next=*head;
      if (*head) (*head)->boaros_port_previous=&pcb->boaros_port_next;
      *head=pcb;
      tcp_owner_active[cpu]++; }
    SOCKET_STATE(state);
    int queued=socket->work_links[ready_work.slot].queued;
    if (queued) work_remove_locked(&ready_work,socket);
    socket->work_flags &= ~SOCKET_WORK_PROMOTE;
    __atomic_store_n(&socket->tcp_prepare_mss,boaros_lwip_tcp_detached_mss(pcb),__ATOMIC_RELAXED);
    __atomic_store_n(&socket->tcp_cpu,cpu,__ATOMIC_RELEASE);
    if (queued && (pcb->unsent || (pcb->flags&TF_ACK_NOW))) socket->work_flags|=SOCKET_WORK_OUTPUT;
    if (queued && (socket->work_flags || socket->writes_head))
        socket_schedule_locked(socket,0,state.owner);
    else if (rearm && tcp_owner_take_waiting(owner)) socket_state_notify(state.owner,&owner->work);
}

/* Finish the current input/accept callback before changing ownership.
 * Unpublished flows still enter via the default owner. Drop the IP guard before
 * taking the destination shard mutex to preserve the lock order. */
static int tcp_promote(struct kernel_socket *socket,struct kernel_socket_protocol_scope *scope)
{
    unsigned count=__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE);
    struct tcp_pcb *pcb=socket->tcp;
    if (!count || !scope->outer || !pcb || socket->netns_tag ||
        (pcb->state!=ESTABLISHED && pcb->state!=CLOSE_WAIT && pcb->state!=SYN_SENT) || tcp_socket_cpu(socket)) return 0;
    if(!socket->tcp_loopback) {
        struct netif *via=pcb->netif_idx ? netif_get_by_index(pcb->netif_idx) :
            boaros_netns_ip_route(0,&pcb->local_ip,&pcb->remote_ip);
        if(!via || kernel_veth_is_interface(via))return 0;
    }
    uint32_t hash=tcp_pcb_hash(pcb);
    unsigned peers;
    unsigned cpu=tcp_pick_owner(pcb,count,hash,&peers);
    struct socket_tcp_owner *owner=tcp_owner_at(cpu);
    boaros_lwip_ip_unlock(&scope->ip_guard);
    struct kernel_lock_guard guard={0};
    /* While assigning a new flow, avoid making every listener wait behind
     * an unrelated busy shard. A paired tuple has exactly one legal owner. */
    if (!peers || !kernel_mutex_try_lock(&owner->mutex,&guard)) {
        for (unsigned alternative=1;peers && alternative<=count;alternative++) {
            if (!(peers & (1U<<alternative))) continue;
            if (kernel_mutex_try_lock(&tcp_owner_at(alternative)->mutex,&guard)) {
                cpu=alternative;
                owner=tcp_owner_at(cpu);
                break;
            }
        }
        if (!guard.lock) kernel_mutex_lock(&owner->mutex,&guard);
    }
    /* A second connection shares the already armed periodic timer. A
     * pending cork can introduce an earlier, connection-specific deadline. */
    int rearm=!owner->context.timer_armed || pcb->boaros_cork_pending;
    /* A child can leave the default context before accept. Transfer its
     * backlog credit, without carrying a listener PCB into another context. */
    struct tcp_pcb_listen *listener=socket->listener ? pcb->listener : NULL;
    if (listener) tcp_backlog_accepted(pcb);
    int moved=boaros_lwip_tcp_context_move_active(&boaros_lwip_tcp_default_context,&owner->context,pcb);
    if (listener) {
        if (moved) __atomic_fetch_add(&listener->boaros_handed_off,1,__ATOMIC_RELAXED);
        else tcp_backlog_delayed(pcb);
    }
    if (moved) {
        tcp_publish_owner(socket,owner,hash,rearm);
    }
    kernel_lock_release(&guard);
    if (!moved) boaros_lwip_ip_lock(&scope->ip_guard);
    return moved;
}
#endif

static void socket_tcp4_feedback_owner(struct tcp_pcb *pcb,int bucketed,struct netif *input,
    const ip_addr_t *local,const ip_addr_t *remote,const uint16_t ports[2],uint32_t seq,
    uint16_t mtu,const struct socket_ipv4_redirect *redirect)
{
    for (;pcb;) {
        if (pcb->boaros_netns==input->boaros_netns && pcb->state!=TIME_WAIT && pcb->local_port==ports[0] && pcb->remote_port==ports[1] &&
            ip_addr_eq(local,&pcb->local_ip) && ip_addr_eq(remote,&pcb->remote_ip) &&
            (!pcb->netif_idx || pcb->netif_idx==netif_get_index(input)) &&
            TCP_SEQ_BETWEEN(seq,pcb->lastack,pcb->snd_nxt)) {
            BOAROS_LWIP_IP_SCOPE(ip);
            if (!redirect) socket_ipv4_learn_mtu((const struct ip_pcb *)pcb,local,remote,mtu,0);
            else if (!ip_get_option(pcb,SOF_DONTROUTE))
                boaros_ipv4_redirect_update(input,ip_2_ip4(remote),&redirect->sender,&redirect->gateway);
            return;
        }
#if BOAROS_USER_SMP
        pcb=bucketed?pcb->boaros_input_next:pcb->next;
#else
        (void)bucketed;
        pcb=pcb->next;
#endif
    }
}

static void socket_tcp4_feedback(struct netif *input,const ip_addr_t *local,const ip_addr_t *remote,
    const uint16_t ports[2],uint32_t seq,uint16_t mtu,const struct socket_ipv4_redirect *redirect)
{
#if BOAROS_USER_SMP
    uint8_t bucket;
    int state;
    unsigned cpu=tcp_route(remote,ports[1],local,ports[0],input,&bucket,&state);
    if (cpu) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        struct kernel_lock_guard *ip=boaros_lwip_ip_drop_current();
        if (!ip) return;
        struct kernel_socket_protocol_scope scope;
        /* The default protocol lock pins the interface and excludes promotion.
         * Re-lookup the tuple under its actual TCP owner before using its seq. */
        (void)tcp_owner_lock(&scope,owner,0);
        socket_tcp4_feedback_owner(owner->input_buckets[bucket],1,input,local,remote,ports,seq,mtu,redirect);
        kernel_socket_protocol_leave(&scope);
        boaros_lwip_ip_lock(ip);
        return;
    }
#endif
    socket_tcp4_feedback_owner(tcp_active_pcbs,0,input,local,remote,ports,seq,mtu,redirect);
}

static int port_conflict(struct kernel_socket *socket, const ip_addr_t *ip,
                         uint16_t port, int listening)
{
    /* udp_bind checks the destination port bucket, including dual-stack binds. */
    if (port == 0 || socket->type==SOCKET_DGRAM) return 0;
    /* lwIP 的 TCP bind 不检查 ANY 与纯 IPv6 的交集；补齐 Linux 双栈资格。 */
    COST_ADD(NETWORK_GLOBAL_SCANS, 1);
    FOR_EACH_INET(other) {
#if BOAROS_USER_SMP
        if (tcp_socket_cpu(other)) continue; /* Remote TCP tuples are checked by tcp_bind(). */
#endif
        if (other == socket || other->netns_tag!=socket->netns_tag || other->type != socket->type ||
            (socket->bound_device && other->bound_device && socket->bound_device!=other->bound_device) ||
            local_port(other) != port || local_ip(other) == 0 ||
            !address_overlap(ip, local_ip(other))) continue;
        if (listening ? !other->listening :
            (socket->reuseaddr && other->reuseaddr && !other->listening)) continue;
        if (!boaros_reuseport_share(socket_ip_pcb(socket), socket_ip_pcb(other)))
            return -KERNEL_EADDRINUSE;
    }
    return 0;
}

static void purge_dead_pending(struct kernel_socket *listener)
{
    /* The default context owns embryonic PCBs. Detach failed children from the FIFO
     * before their destruction can run callbacks or release the protocol scope. */
    struct socket_pending *dead=NULL;
    {
        SOCKET_ENDPOINT(state,listener);
        struct socket_pending **link=&listener->pending_head;
        struct socket_pending *last=NULL;
        while (*link) {
            struct socket_pending *entry=*link;
            if (!entry->child->pending_ready) {
                *link=entry->next;
                entry->next=dead;dead=entry;
            } else {
                last=entry;link=&entry->next;
            }
        }
        listener->pending_tail=last;
    }
    while (dead) {
        struct socket_pending *entry=dead;dead=entry->next;
        kernel_socket_destroy(entry->child);
        kernel_heap_release(listener->heap,entry);
    }
}

/* 端点锁只发布队列和额度；载荷分配、复制及回收均在保护外完成。 */
static void packet_publish_locked(struct kernel_socket *socket, struct socket_packet *packet, uint32_t charge)
{
    if (socket->rx_bytes > UINT32_MAX - charge) __builtin_trap();
    socket->rx_bytes += charge;
    if (socket->packets_tail) socket->packets_tail->next = packet;
    else socket->packets_head = packet;
    socket->packets_tail = packet;
    struct socket_state_guard *state=socket_state_owner(socket_endpoint_lock(socket));
    int tcp = kernel_socket_is_tcp(socket);
    /* A receive reservation hides the queue from other readers. Its
     * owner publishes the remaining data when it releases the reservation.
     * Async subscribers still see the arrival of each packet. */
    int udp = !tcp && kernel_socket_is_udp(socket);
    int suppress_wake = (tcp || udp) && socket->read_request;
#if BOAROS_USER_SMP
    if (tcp && !suppress_wake && tcp_defer_input_wake(socket,KERNEL_POLLIN | KERNEL_POLLRDNORM))
        suppress_wake = 1;
#endif
    if (!suppress_wake)
        socket_state_notify_event(state,&socket->wait,(tcp || udp) ? KERNEL_POLLIN | KERNEL_POLLRDNORM : 0);
    socket_state_async(state,&socket->async_events,KERNEL_ASYNC_POLL_IN);
}

static void packet_publish(struct kernel_socket *socket, struct socket_packet *packet, uint32_t charge)
{
    SOCKET_ENDPOINT(state,socket);
    packet_publish_locked(socket,packet,charge);
}

struct packet_frame {
    const struct pbuf *pbuf;
    const unsigned char *bytes;
    const unsigned char *prefix;
    uint32_t length, start;
};

static int packet_frame_read(void *object,int64_t offset,void *buffer,uint32_t length)
{
    struct packet_frame *view=object;
    offset+=view->start;
    if (offset<0 || (uint64_t)offset+length>view->length) return -1;
    unsigned char *out=buffer;
    if (view->prefix) {
        if (offset<PACKET_ETH_HEADER) {
            unsigned take=PACKET_ETH_HEADER-(unsigned)offset;
            if (take>length) take=length;
            __builtin_memcpy(out,view->prefix+offset,take);
            out+=take;length-=take;offset+=take;
        }
        offset-=PACKET_ETH_HEADER;
    }
    if (!length) return 0;
    if (view->pbuf)
        return pbuf_copy_partial(view->pbuf,out,(u16_t)length,(u16_t)offset)==length ? 0 : -1;
    __builtin_memcpy(out,view->bytes+offset,length);
    return 0;
}

static void packet_tap(struct netif *interface,struct packet_frame *view,
    const unsigned char *header,unsigned type,struct kernel_socket *sender)
{
    uint16_t protocol=(uint16_t)header[12]<<8|header[13];
    uint32_t index=kernel_netns_interface_index(interface);
    uint16_t hardware=view->prefix || !interface->hwaddr_len ? 772 : 1;
    for (struct kernel_socket *socket=packet_taps;socket;socket=socket->packet_next) {
        if (!packet_hooked(socket) || socket==sender || socket->netns_tag!=interface->boaros_netns ||
            (socket->packet_index && socket->packet_index!=index)) continue;
        if (socket->packet_protocol!=PACKET_ETH_ALL &&
            (type==PACKET_OUTGOING || socket->packet_protocol!=protocol)) continue;
        view->start=socket->type==SOCKET_RAW ? 0 : PACKET_ETH_HEADER;
        uint32_t original_length=view->length-view->start;
        uint32_t length=original_length;
        struct kernel_bpf_program *program=kernel_socket_filter_get(socket);
        if (program) {
            struct kernel_bpf_packet filter={
                .object=view,.length=length,.protocol=protocol,.packet_type=type,
                .ifindex=index,.ingress_ifindex=type==PACKET_OUTGOING ? 0 : index,
                .hardware_type=hardware,.network_offset=PACKET_ETH_HEADER-view->start,
                .link_offset=-(int32_t)view->start,.payload_offset=PACKET_ETH_HEADER-view->start,
                .read=packet_frame_read
            };
            uint32_t kept=socket_filter_run(program,&filter);
            if (!kept) continue;
            if (kept<length) length=kept;
        }
        struct kernel_socket_address address={
            .family=KERNEL_SOCKET_AF_PACKET,.port=protocol,.scope=index,.link_type=hardware,
            .link_packet_type=(uint8_t)type,.link_length=6,.link_size=20
        };
        __builtin_memcpy(address.link_address,header+6,6);
        struct socket_packet_options *options=socket->packet_options;
        if (options->ring) {
            unsigned events=packet_ring_receive(options->ring,&address,original_length,length,
                PACKET_ETH_HEADER-view->start,packet_frame_read,view,sys_now(),
                kernel_time_realtime_ns());
            if (events & PACKET_RING_RECEIVED) options->packets++;
            else options->drops++;
            if (events & PACKET_RING_FROZEN) options->freezes++;
            packet_timer_update(socket);
            if (events & PACKET_RING_PUBLISHED) {
                SOCKET_ENDPOINT(state,socket);
                wake_socket(socket);
                socket_async(socket,KERNEL_ASYNC_POLL_IN);
            }
            continue;
        }
        uint32_t charge=packet_charge(length);
        {
            SOCKET_ENDPOINT(state,socket);
            if (charge>socket->rx_limit || socket->record_memory>socket->rx_limit-charge) {
                options->drops++;
                continue;
            }
        }
        /* The frame's original owner may recycle it as soon as the tap returns. */
        struct socket_packet *packet=NULL;
        if (kernel_heap_allocate_zeroed(socket->heap,1,charge,(void **)&packet)) {
            options->drops++;
            continue;
        }
        packet->length=length;
        packet->address=address;
        if (packet_frame_read(view,0,packet->data,length)) __builtin_trap();
        SOCKET_ENDPOINT(state,socket);
        if (charge<=socket->rx_limit && socket->record_memory<=socket->rx_limit-charge) {
            socket->record_memory+=charge;
            packet_publish_locked(socket,packet,length ? length : 1);
            options->packets++;
            packet=NULL;
        }
        socket_state_release(&state);
        if (packet) {
            options->drops++;
            kernel_heap_release(socket->heap,packet);
        }
    }
}

static void packet_capture_ethernet(struct netif *interface,const struct pbuf *pbuf,
    const void *bytes,uint16_t size,int outgoing)
{
    KERNEL_NO_RECLAIM_IO;
    struct packet_frame view={.pbuf=pbuf,.bytes=bytes,.length=size};
    unsigned char scratch[PACKET_ETH_HEADER];
    const unsigned char *header=pbuf ?
        pbuf_get_contiguous(pbuf,scratch,sizeof(scratch),sizeof(scratch),0) : bytes;
    if (!header) return;
    unsigned type=PACKET_OUTGOING;
    if (!outgoing) {
        static const unsigned char broadcast[6]={255,255,255,255,255,255};
        type=!__builtin_memcmp(header,broadcast,6) ? PACKET_BROADCAST :
            (header[0]&1U) ? PACKET_MULTICAST :
            __builtin_memcmp(header,interface->hwaddr,6) ? PACKET_OTHERHOST : PACKET_HOST;
    }
    packet_tap(interface,&view,header,type,NULL);
}

void kernel_socket_packet_ethernet(struct netif *interface,const struct pbuf *pbuf,
    const void *bytes,uint16_t size,int outgoing)
{
    if (!packet_taps_active() || size<PACKET_ETH_HEADER) return;
#if BOAROS_USER_SMP
    if (boaros_lwip_parallel_enabled()) {
        BOAROS_LWIP_IP_SCOPE(ip);
        packet_capture_ethernet(interface,pbuf,bytes,size,outgoing);
        return;
    }
#endif
    struct kernel_socket_protocol_scope protocol;
    kernel_socket_protocol_enter(&protocol);
    packet_capture_ethernet(interface,pbuf,bytes,size,outgoing);
    kernel_socket_protocol_leave(&protocol);
}

void kernel_socket_packet_loopback(struct netif *interface,const struct pbuf *pbuf)
{
    if (!packet_taps_active()) return;
    unsigned char version=pbuf_get_at(pbuf,0)>>4;
    if (version!=4 && version!=6) return;
    unsigned char header[PACKET_ETH_HEADER]={0};
    header[12]=version==4 ? 0x08 : 0x86;
    header[13]=version==4 ? 0 : 0xdd;
    struct kernel_socket_protocol_scope protocol;
    kernel_socket_protocol_enter(&protocol);
    KERNEL_NO_RECLAIM_IO;
    /* IP delivered locally uses the loopback device in the socket address. */
    struct netif *loop=kernel_netns_interface(interface->boaros_netns,1);
    if (loop) interface=loop;
    struct packet_frame view={.pbuf=pbuf,.prefix=header,.length=pbuf->tot_len+sizeof(header)};
    packet_tap(interface,&view,header,PACKET_OUTGOING,NULL);
    packet_tap(interface,&view,header,PACKET_HOST,NULL);
    kernel_socket_protocol_leave(&protocol);
}

void kernel_socket_packet_detach(struct netif *interface)
{
    /* Called before netif_remove under the IP qualification; this index can
     * no longer be used for either filtering or sending on the old interface. */
    uint32_t index=kernel_netns_interface_index(interface);
    for (struct kernel_socket *socket=packet_taps;socket;socket=socket->packet_next) {
        if (socket->netns_tag!=interface->boaros_netns || socket->packet_index!=index) continue;
        packet_tap_update(socket,UINT32_MAX,socket->packet_protocol);
        SOCKET_ENDPOINT(state,socket);
        socket->pending_error=-KERNEL_ENODEV;
        wake_socket(socket);
        socket_async(socket,KERNEL_ASYNC_POLL_ERR);
    }
}

enum udp_capacity { UDP_RX_FULL, UDP_RX_READY, UDP_RX_NEAR_LIMIT };

static enum udp_capacity udp_receive_capacity(const struct pbuf *payload)
{
    /* A heap-backed datagram is already charged. Unused NIC receive slots
     * cannot supply storage for the next allocation from the protocol heap. */
    if (network_udp_capacity && !pbuf_match_allocsrc(payload,PBUF_RAM))
        return network_udp_capacity(network_context) ? UDP_RX_READY : UDP_RX_FULL;
    const uint32_t limit = MEM_SIZE - BOAROS_UDP_RX_RESERVE;
    uint32_t used = STATS_GET(mem.used);
    if (used > limit) return UDP_RX_FULL;
    return limit - used < payload->tot_len ? UDP_RX_NEAR_LIMIT : UDP_RX_READY;
}

static struct socket_packet *udp_packet_allocate(struct kernel_socket *socket)
{
    struct socket_packet *packet;
    enum kernel_heap_status status = kernel_heap_allocate(socket->heap,
        sizeof(*packet), (void **)&packet);
    if (status == KERNEL_HEAP_STATUS_EMPTY) return NULL;
    if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
    return packet;
}

static int ipv4_multicast_accept(const struct kernel_socket *socket,struct netif *input,
    const ip4_addr_t *group,const ip_addr_t *source)
{
    for (const struct socket_ipv4_member *m=socket->ipv4_members;m;m=m->next) {
        if (m->index!=netif_get_index(input) || !ip4_addr_eq(&m->group,group)) continue;
        if (!m->filter) return 1;
        uint32_t address=ip4_addr_get_u32(ip_2_ip4(source));
        for (unsigned i=0;i<m->filter->count;i++)
            if (m->filter->addresses[i]==address) return m->filter->include;
        return !m->filter->include;
    }
    return socket->ipv4_multicast_all;
}

static int udp_receive_fits_locked(const struct kernel_socket *socket, uint32_t charge)
{
    return charge<=socket->rx_limit && socket->rx_bytes<=socket->rx_limit-charge;
}

static int udp_receive_admit_locked(struct kernel_socket *socket, uint32_t charge,
    const struct netif *input)
{
    if (udp_receive_fits_locked(socket,charge)) return 1;
    /* A second increase requires the application to have drained at least
     * one default queue's worth in this same burst. The shared receive
     * reserve is checked before the endpoint may retain any packet. */
    if (!input || !input->hwaddr_len || socket->udp_recv_fixed || socket->read_closed ||
        !socket->udp_recv_consumed || !socket->rx_bytes) return 0;
    uint32_t limit;
    if (socket->rx_limit == UDP_RECEIVE_DEFAULT) limit = UDP_RECEIVE_LIMIT;
    else if (socket->rx_limit == UDP_RECEIVE_LIMIT && socket->udp_recv_consumed >= UDP_RECEIVE_DEFAULT)
        limit = UDP_RECEIVE_BURST_LIMIT;
    else return 0;
    if (charge > limit || socket->rx_bytes > limit - charge) return 0;
    socket->rx_limit = limit;
    return 1;
}

enum udp_delivery { UDP_NEEDS_HEADERS, UDP_CONSUMED, UDP_RECEIVER_BACKLOG };

/* The caller owns the unpublished record and holds the endpoint lock. IP's
 * current header and input netif are borrowed only while posting the record. */
static void packet_set_ipv4(struct kernel_socket *socket, struct socket_packet *packet,
    struct netif *input, const ip4_addr_t *destination, uint8_t ttl)
{
    packet->ipv4_present=1;
    packet->ipv4_destination=ip4_addr_get_u32(destination);
    packet->ipv4_ttl=ttl;
    if (socket->ipv4_control & KERNEL_SOCKET_IPV4_CONTROL_PKTINFO) {
        packet->ipv4_ifindex=netif_get_index(input);
        packet->ipv4_local=ip4_addr_ismulticast(destination) || ip4_addr_isbroadcast(destination,input) ?
            ip4_addr_get_u32(netif_ip4_addr(input)) : packet->ipv4_destination;
    }
}

static enum udp_delivery udp_queue_received(struct kernel_socket *socket, struct pbuf *payload,
    const ip_addr_t *peer, u16_t port, struct netif *input,
    const ip4_addr_t *headerless_destination, uint8_t headerless_ttl)
{
    int headerless=headerless_destination!=NULL;
    uint32_t charge = payload->tot_len ? payload->tot_len : 1U;
    enum udp_capacity capacity = udp_receive_capacity(payload);
    if (capacity != UDP_RX_FULL) {
        SOCKET_ENDPOINT(state,socket);
        if (headerless && socket->filter) return UDP_NEEDS_HEADERS;
        if (udp_receive_admit_locked(socket,charge,input)) {
            struct socket_packet *packet=socket->udp_spares;
            if (packet) {
                socket->udp_spares=packet->next;
                socket->udp_spare_count--;
            } else {
                socket_state_release(&state);
                packet=udp_packet_allocate(socket);
                if (!packet) {
                    kernel_socket_pbuf_free(payload);
                    return UDP_CONSUMED;
                }
                socket_state_acquire_lock(&state,socket_endpoint_lock(socket));
                if (headerless && socket->filter) {
                    socket_state_release(&state);
                    kernel_heap_release(socket->heap,packet);
                    return UDP_NEEDS_HEADERS;
                }
                if (!udp_receive_admit_locked(socket,charge,input)) {
                    socket_state_release(&state);
                    kernel_heap_release(socket->heap,packet);
                    goto drop;
                }
            }
            *packet=(struct socket_packet){
                .payload=payload, .loopback=headerless || (input && input==netif_get_loopif()),
            };
            address_export(socket,peer,port,&packet->address);
            if (headerless) packet_set_ipv4(socket,packet,input,headerless_destination,headerless_ttl);
            else if (input && !ip_current_is_v6() && ip4_current_header())
                packet_set_ipv4(socket,packet,input,ip4_current_dest_addr(),IPH_TTL(ip4_current_header()));
            int backlog = 0;
            if (headerless && socket->rx_bytes) {
                uint32_t high_water = socket->rx_limit - socket->rx_limit / 4U;
                uint32_t left = socket->rx_limit - socket->rx_bytes - charge;
                backlog = socket->rx_bytes < high_water &&
                    charge >= high_water - socket->rx_bytes;
                /* If the first handoff did not reach the reader, this
                 * datagram may be the last one of its size that fits. */
                backlog |= left < charge || capacity == UDP_RX_NEAR_LIMIT;
            }
            packet_publish_locked(socket,packet,charge);
            return backlog ? UDP_RECEIVER_BACKLOG : UDP_CONSUMED;
        }
    }
drop:
    UDP_STATS_INC(udp.memerr);
    kernel_socket_pbuf_free(payload);
    return UDP_CONSUMED;
}

static void udp_received(void *context, struct udp_pcb *pcb,
                         struct pbuf *payload, const ip_addr_t *peer,
                         u16_t port)
{
    (void)pcb;
    struct netif *input=ip_current_input_netif();
    (void)udp_queue_received(context,payload,peer,port,input,NULL,0);
}

/* UDP multicast keeps one immutable pbuf including its UDP header. Each
 * queue owns a reference, a separate logical end (BPF snap length), and offset.
 * Publishing one recipient never mutates storage another CPU may be reading. */
static int socket_udp_multicast_receive(struct udp_pcb *pcb,struct pbuf *p,struct netif *input,
    const void *network,uint16_t network_length,uint16_t port)
{
    if(pcb->boaros_netns!=input->boaros_netns || pcb->recv!=udp_received)return 0;
    struct kernel_socket *socket=pcb->recv_arg;
    int ipv6=ip_current_is_v6();
    int broadcast=!ipv6 && !ip4_addr_ismulticast(ip4_current_dest_addr());
    int member;
    if(ipv6) {
        member=socket->ipv6_multicast_all;
        for(struct socket_ipv6_member *m=socket->ipv6_members;!member && m;m=m->next)
            if(m->active && m->index==netif_get_index(input) &&
                ip6_addr_zoneless_eq(&m->group,ip6_current_dest_addr()))member=1;
    } else member=broadcast || ipv4_multicast_accept(socket,input,ip4_current_dest_addr(),ip_current_src_addr());
    if(!member)return 1;
    uint32_t kept=p->tot_len;
    struct kernel_bpf_program *program=kernel_socket_filter_get(socket);
    if (program) {
        struct socket_filter_packet view={p,network,network_length};
        unsigned interface_index=netif_get_index(input);
        struct kernel_bpf_packet filter={.object=&view,.length=kept,.protocol=ipv6?0x86dd:0x0800,
            .ifindex=interface_index,.ingress_ifindex=interface_index,
            .packet_type=broadcast ? PACKET_BROADCAST : PACKET_MULTICAST,
            .hardware_type=input->hwaddr_len?1:772,.payload_offset=8,
            .network_offset=network_length?-(int32_t)network_length:INT32_MIN,
            .link_offset=INT32_MIN,.read=socket_filter_read};
        kept=socket_filter_run(program,&filter);
    }
    if(!kept)return 1;
    if(kept<8)kept=8;
    if(kept>p->tot_len)kept=p->tot_len;
    uint32_t charge=kept>8?kept-8:1;
    if (udp_receive_capacity(p)==UDP_RX_FULL) return 1;
    struct socket_packet *packet = udp_packet_allocate(socket);
    if (!packet) return 1;
    pbuf_ref(p);
    *packet=(struct socket_packet){.length=kept,.consumed=8,.payload=p};
    address_export(socket,ip_current_src_addr(),port,&packet->address);
    {SOCKET_ENDPOINT(state,socket);
      if(charge<=socket->rx_limit && socket->rx_bytes<=socket->rx_limit-charge) {
        if (!ipv6) packet_set_ipv4(socket,packet,input,ip4_current_dest_addr(),IPH_TTL(ip4_current_header()));
        packet_publish_locked(socket,packet,charge);return 1;
      }}
    kernel_socket_pbuf_free(p);
    kernel_heap_release(socket->heap,packet);
    return 1;
}

/* Raw input precedes ICMP processing, which can strip headers and rewrite an
 * echo request in place. Queue an independent version and leave the original
 * with IP so other raw endpoints and the ICMP responder still receive it. */
static u8_t raw_received(void *context,struct raw_pcb *pcb,struct pbuf *input,
                         const ip_addr_t *peer)
{
    struct kernel_socket *socket=context;
    (void)pcb;
    struct netif *interface=ip_current_input_netif();
    if(ip4_addr_ismulticast(ip4_current_dest_addr()) &&
        !ipv4_multicast_accept(socket,interface,ip4_current_dest_addr(),peer))return 0;
    uint32_t kept=input->tot_len;
    struct kernel_bpf_program *program=kernel_socket_filter_get(socket);
    if (program) {
        struct socket_filter_packet view={.packet=input};
        unsigned interface_index=netif_get_index(interface);
        struct kernel_bpf_packet filter={.object=&view,.length=kept,
            .protocol=0x0800,.ifindex=interface_index,
            .ingress_ifindex=interface_index,
            .packet_type=(input->flags&PBUF_FLAG_LLBCAST)?1:(input->flags&PBUF_FLAG_LLMCAST)?2:0,
            .hardware_type=interface->hwaddr_len?1:772,
            .payload_offset=ip_current_header_tot_len()+8U,.network_offset=0,
            .link_offset=INT32_MIN,.read=socket_filter_read};
        kept=socket_filter_run(program,&filter);
    }
    if(!kept)return 0;
    if(kept>input->tot_len)kept=input->tot_len;
    uint32_t charge=kept?kept:1U;
    { SOCKET_ENDPOINT(state,socket);
      if(socket->destroying || socket->read_closed || charge>socket->rx_limit ||
         socket->rx_bytes>socket->rx_limit-charge)return 0; }
    if((network_udp_capacity && !network_udp_capacity(network_context)) ||
       STATS_GET(mem.used)>MEM_SIZE-BOAROS_UDP_RX_RESERVE)return 0;
    struct socket_packet *packet=NULL;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,
        sizeof(*packet),(void **)&packet);
    if(status==KERNEL_HEAP_STATUS_EMPTY)return 0;
    if(status!=KERNEL_HEAP_STATUS_OK)__builtin_trap();
    struct pbuf *copy=pbuf_alloc(PBUF_RAW,(u16_t)kept,PBUF_RAM);
    if(!copy) {kernel_heap_release(socket->heap,packet);return 0;}
    if(pbuf_copy_partial(input,copy->payload,(u16_t)kept,0)!=kept)__builtin_trap();
    packet->payload=copy;
    address_export(socket,peer,0,&packet->address);
    { SOCKET_ENDPOINT(state,socket);
      if(!socket->destroying && !socket->read_closed && charge<=socket->rx_limit &&
         socket->rx_bytes<=socket->rx_limit-charge) {
          packet_set_ipv4(socket,packet,interface,ip4_current_dest_addr(),IPH_TTL(ip4_current_header()));
          packet_publish_locked(socket,packet,charge);return 0;
      } }
    kernel_socket_pbuf_free(copy);kernel_heap_release(socket->heap,packet);
    return 0;
}

static err_t tcp_connected(void *context, struct tcp_pcb *pcb, err_t error)
{
    struct kernel_socket *socket = context;
#if BOAROS_USER_SMP
    if (boaros_lwip_parallel_enabled() && !tcp_socket_cpu(socket)) {
        /* tcp_input attempts the handshake ACK after this callback.
         * Promotion rechecks unsent data before notifying the new owner. */
        socket_schedule(socket,error==ERR_OK ? SOCKET_WORK_PROMOTE :
            SOCKET_WORK_OUTPUT | SOCKET_WORK_REAP);
    }
#endif
    SOCKET_ENDPOINT(irq,socket);
    socket->connecting = 0U;
    socket->connected = error == ERR_OK;
    if (error == ERR_OK) {
        socket->tcp_loopback=pcb->boaros_loopback;
        address_export(socket, &pcb->local_ip, pcb->local_port, &socket->saved_local);
        address_export(socket, &pcb->remote_ip, pcb->remote_port, &socket->saved_peer);
    }
    socket->error = lwip_error(error);
    wake_socket(socket);
    socket_async(socket,error==ERR_OK?KERNEL_ASYNC_POLL_OUT:KERNEL_ASYNC_POLL_ERR);
    socket_state_release(&irq);
    return ERR_OK;
}

static err_t tcp_data_received(void *context, struct tcp_pcb *pcb,
                               struct pbuf *payload, err_t error)
{
    struct kernel_socket *socket = context;
    struct socket_packet *packet = 0;
    enum kernel_heap_status status;
    (void)pcb;
    if (payload == 0) {
        SOCKET_ENDPOINT(state,socket);socket->peer_closed = 1U;
        wake_socket(socket);
        socket_async(socket,socket->write_closed?KERNEL_ASYNC_POLL_HUP:KERNEL_ASYNC_POLL_IN);
        return ERR_OK;
    }
    if (error != ERR_OK) return error;
    /* TCP already charged the advertised receive credit, including bytes
     * promised before SO_RCVBUF was lowered. Only real memory can fail here. */
    SOCKET_ENDPOINT(state,socket);
    if (socket->udp_spares) {
        packet=socket->udp_spares;
        socket->udp_spares=packet->next;
        socket->udp_spare_count--;
    } else {
        socket_state_release(&state);
        status=kernel_heap_allocate(socket->heap,sizeof(*packet),(void **)&packet);
        if (status == KERNEL_HEAP_STATUS_EMPTY) {
            {
                KERNEL_IRQ_LOCK_SCOPE(retry,&socket_state_lock);
                socket->receive_retry=1;
                work_remove_locked(&receive_wait, socket);
                work_add_locked(&receive_wait, socket, receive_generation);
            }
#if BOAROS_USER_SMP
            /* A reader may have returned a packet before seeing this waiter.
             * Recheck the heap after publication, with the work-list lock free. */
            status=kernel_heap_allocate(socket->heap,sizeof(*packet),(void **)&packet);
            if (status == KERNEL_HEAP_STATUS_EMPTY) return ERR_MEM;
#else
            return ERR_MEM;
#endif
        }
        if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
        if (socket->receive_retry) {
            KERNEL_IRQ_LOCK_SCOPE(retry,&socket_state_lock);
            socket->receive_retry=0;
            work_remove_locked(&receive_wait, socket);
        }
        socket_state_acquire_lock(&state,socket_endpoint_lock(socket));
    }
    *packet=(struct socket_packet){.payload=payload};
    if (socket->receive_retry) {
        KERNEL_IRQ_LOCK_SCOPE(retry,&socket_state_lock);
        socket->receive_retry=0;
        work_remove_locked(&receive_wait, socket);
    }
    packet_publish_locked(socket,packet,payload->tot_len);
    return ERR_OK;
}

static err_t tcp_send_idle(void *context, struct tcp_pcb *pcb)
{
    struct kernel_socket *socket=context;
    SOCKET_ENDPOINT(state,socket);
    if (pcb->boaros_sndbuf_extra && !socket->active_writes && !socket->tx_reserved &&
        pcb->snd_buf==tcp_sndbuf_limit(pcb)) {
        boaros_lwip_tcp_shrink_send_buffer(pcb);
        if (!socket->tcp_send_fixed) socket->tx_limit=SOCKET_DEFAULT_SEND_LIMIT;
        socket->tcp_send_pressure=0;
        tcp_publish_capacity_locked(socket);
    }
#ifdef BOAROS_LWIP_TCP_AUTO_RECV_MAX
    if (pcb->boaros_rcvbuf_extra && !socket->packets_head && !socket->read_request &&
        !socket->receive_credit && pcb->rcv_wnd==pcb->boaros_rcv_capacity) {
        boaros_lwip_tcp_shrink_receive_window(pcb);
        if (!socket->tcp_recv_fixed) socket->rx_limit=65536U;
        socket->tcp_recv_consumed=0;
    }
    if (!pcb->boaros_sndbuf_extra && !pcb->boaros_rcvbuf_extra)
        tcp_poll(pcb,NULL,0);
#else
    if (!pcb->boaros_sndbuf_extra) tcp_poll(pcb,NULL,0);
#endif
    return ERR_OK;
}

static __attribute__((noinline)) void tcp_tune_send(struct kernel_socket *socket,
                                                    struct tcp_pcb *pcb,u16_t returned)
{
    socket->tcp_send_stalled=0;
    /* Only a writer that exhausted the byte budget and then made ACK
     * progress supplies a sample. Pool and peer-window stalls have their
     * own recovery paths. */
    if ((pcb->snd_buf > returned && pcb->snd_buf - returned >= pcb->mss) ||
        LWIP_MIN(pcb->snd_wnd,pcb->cwnd)<tcp_default_sndbuf_limit(pcb)/2U) {
        socket->tcp_send_pressure=0;
        return;
    }
    u32_t tick=tcp_ticks;
    if (!socket->tcp_send_pressure || (u32_t)(tick-socket->tcp_send_pressure_tick)>1U) {
        socket->tcp_send_pressure=1;
        socket->tcp_send_pressure_tick=tick;
        return;
    }
    socket->tcp_send_pressure=0;
    if (boaros_lwip_tcp_grow_send_buffer(pcb)) {
        socket->tx_limit=LWIP_MAX(SOCKET_DEFAULT_SEND_LIMIT,tcp_sndbuf_limit(pcb));
        tcp_poll(pcb,tcp_send_idle,4);
    }
}

#ifdef BOAROS_LWIP_TCP_AUTO_RECV_MAX
static __attribute__((noinline)) void tcp_tune_receive(struct kernel_socket *socket,
                                                       struct tcp_pcb *pcb, uint32_t credit)
{
    if (socket->tcp_recv_fixed || pcb->boaros_rcv_limit || !(pcb->flags & TF_WND_SCALE))
        return;
    u32_t cap = pcb->boaros_rcv_capacity;
    if (pcb->rcv_wnd > cap / 2U && credit < cap / 4U) {
        socket->tcp_recv_consumed = 0;
        return;
    }
    if (socket->tcp_recv_consumed > UINT32_MAX - credit) socket->tcp_recv_consumed = UINT32_MAX;
    else socket->tcp_recv_consumed += credit;
    if (socket->tcp_recv_consumed < cap) return;
    socket->tcp_recv_consumed = 0;
    if (boaros_lwip_tcp_grow_receive_window(pcb)) {
        SOCKET_ENDPOINT(state, socket);
        if (!socket->tcp_recv_fixed && pcb->boaros_rcv_capacity > socket->rx_limit)
            socket->rx_limit = pcb->boaros_rcv_capacity;
        socket_state_release(&state);
        tcp_poll(pcb, tcp_send_idle, 4);
    }
}
#endif

static err_t tcp_data_sent(void *context, struct tcp_pcb *pcb, u16_t length)
{
    struct kernel_socket *socket = context;
    COST_ADD(TCP_ACK_CREDIT_EVENTS, 1);
    write_retry_disarm(socket);
    SOCKET_ENDPOINT(state,socket);
    uint32_t previous=tcp_admission_capacity_locked(socket);
    if (socket->tcp_send_stalled) tcp_tune_send(socket,pcb,length);
    tcp_publish_capacity_locked(socket);
    uint32_t available=tcp_admission_capacity_locked(socket);
    if (available>previous) {
        COST_ADD(TCP_ACK_PUBLICATIONS, 1);
        COST_ADD(TCP_ACK_PUBLISHED_BYTES, available-previous);
#if BOAROS_COST_DIAGNOSTICS
        if (kernel_wait_queue_registrations(&socket->wait))
            COST_ADD(TCP_ACK_WAITER_PRESENT, 1);
#endif
        /* Stream writers can accept a prefix. Only restoration of the first
         * usable byte makes a blocked writer or a poll observer runnable. */
        if (!previous) {
#if BOAROS_USER_SMP
            if (!tcp_defer_input_wake(socket,KERNEL_POLLOUT | KERNEL_POLLWRNORM))
#endif
                socket_state_notify_event(state.owner,&socket->wait,KERNEL_POLLOUT | KERNEL_POLLWRNORM);
        }
        socket_async(socket,KERNEL_ASYNC_POLL_OUT);
    }
    return ERR_OK;
}

/* The listener endpoint lock protects both the FIFO and the transfer of
 * its credit. After promotion only the listener pointer is shared with reset. */
static void tcp_pending_remove(struct kernel_socket *child,struct kernel_socket *listener)
{
#if BOAROS_USER_SMP
    if (child->pending_handoff) child->pending_handoff=0;
    else
#endif
    {
        if (!listener->pending_live) __builtin_trap();
        listener->pending_live--;
    }
    child->pending_ready=0;
#if BOAROS_USER_SMP
    if (tcp_socket_cpu(child)) {
        struct tcp_pcb_listen *pcb=(struct tcp_pcb_listen *)listener->tcp;
        __atomic_fetch_sub(&pcb->boaros_handed_off,1,__ATOMIC_RELAXED);
    }
#endif
}

static void tcp_failed(void *context, err_t error)
{
    struct kernel_socket *socket = context;
    { SOCKET_STATE(state);
      write_retry_disarm(socket);
      socket->receive_retry=0;
      work_remove_locked(&pool_wait,socket);work_remove_locked(&nic_wait,socket);work_remove_locked(&receive_wait,socket); }
    /* A reset that claims the child first leaves it in the FIFO until
     * purged. Parent teardown must acquire this child's shard before free. */
#if BOAROS_USER_SMP
    struct kernel_socket *listener=__atomic_exchange_n(&socket->listener,NULL,__ATOMIC_ACQ_REL);
#else
    struct kernel_socket *listener=socket->listener;
    socket->listener=NULL;
#endif
    if (listener) {
        KERNEL_IRQ_LOCK_SCOPE(backlog,socket_endpoint_lock(listener));
        tcp_pending_remove(socket,listener);
        kernel_irq_lock_release(&backlog);
        socket_schedule(listener,SOCKET_WORK_LISTENER);
    }
    SOCKET_ENDPOINT(irq,socket);
    if (error == ERR_CLSD) {
        socket->tcp = 0; socket->peer_closed = 1; wake_socket(socket);socket_async(socket,KERNEL_ASYNC_POLL_HUP); socket_state_release(&irq); return;
    }
    int timer,device;
#if BOAROS_USER_SMP
    struct socket_tcp_owner *owner=current_tcp_owner();
    if (owner) {
        timer=owner->timer_running;
        device=socket->pending_error==-KERNEL_EIO;
    } else
#endif
    { timer=socket_timer_running; device=socket_device_failed; }
    socket->error = device ? -KERNEL_EIO : error == ERR_RST && socket->connecting
        ? -KERNEL_ECONNREFUSED : error == ERR_ABRT && timer
            ? -KERNEL_ETIMEDOUT : lwip_error(error);
    socket->pending_error = socket->error;
    socket->tcp = 0;
    socket->connecting = 0U;
    socket->connected = 0U;
    socket->peer_closed = 1U;
    wake_socket(socket);
    socket_async(socket,KERNEL_ASYNC_POLL_ERR);
    socket_async(socket,KERNEL_ASYNC_POLL_HUP);
    socket_state_release(&irq);
}

static void protocol_timewait_free(struct tcp_pcb *pcb)
{
    /* raw 的 opaque 参数不一定是 socket；本层回调配对会在 destroy 前清除。 */
    if (!pcb->callback_arg || pcb->errf != tcp_failed) return;
    struct kernel_socket *socket = pcb->callback_arg;
    if (pcb->state != TIME_WAIT || socket->tcp != pcb || socket->destroying || socket->listening)
        __builtin_trap();
    retire_timewait(socket);
}

static err_t socket_tcp_accepted(void *context, struct tcp_pcb *pcb,
                                 err_t error)
{
    struct kernel_socket *listener = context;
    struct kernel_socket *child = 0;
    struct socket_pending *entry = 0;

    enum kernel_heap_status status;
    if (error != ERR_OK || pcb == 0) {
        if (pcb != 0) tcp_abort(pcb);
        return ERR_ABRT;
    }
#if BOAROS_USER_SMP
    struct kernel_lock_guard *ip __attribute__((cleanup(boaros_lwip_ip_restore))) =
        pcb->boaros_path4.generation ? boaros_lwip_ip_drop_current() : NULL;
#endif
    status = kernel_heap_allocate_zeroed(listener->heap, 1U, sizeof(*child),
                                         (void **)&child);
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        if (pcb != 0) tcp_abort(pcb);
        return ERR_ABRT;
    }
    if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
    status = kernel_heap_allocate_zeroed(listener->heap, 1U, sizeof(*entry),
                                         (void **)&entry);
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        kernel_heap_release(listener->heap, child);
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
    kernel_raw_lock_init(&child->endpoint_lock,KERNEL_RAW_RANK_OBJECT-1);
    { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(listener));
      socket_filter_inherit_locked(child,listener);
      child->receive_timeout_ns=kernel_socket_receive_timeout(listener);
      child->send_timeout_ns=kernel_socket_send_timeout(listener);
      child->ipv4_control=listener->ipv4_control;
      child->oobinline=listener->oobinline; }
    child->listener = listener; child->pending_ready = 1;
    child->heap = listener->heap;
    child->peercred=(struct unix_credentials){.uid=UINT32_MAX,.gid=UINT32_MAX};
    child->family = listener->family;
    child->protocol = listener->protocol;
    child->v6only = listener->v6only;
    child->bind_address_no_port = listener->bind_address_no_port;
    if (listener->explicit_bind) {
        child->explicit_bind=1;
        ip_addr_copy(child->udp_bind_ip,listener->udp_bind_ip);
    }
    child->rx_limit = listener->rx_limit;
    child->tx_limit = listener->tx_limit;
    child->tcp_send_fixed = listener->tcp_send_fixed;
    child->tcp_recv_fixed = listener->tcp_recv_fixed;
    child->reuseaddr = listener->reuseaddr;
    child->reuseport = !!ip_get_option(pcb, SOF_REUSEPORT);
    child->keepalive = listener->keepalive;
    child->keep_idle = listener->keep_idle;
    child->keep_intvl = listener->keep_intvl;
    child->keep_cnt = listener->keep_cnt;
    pcb->keep_idle = child->keep_idle;
    pcb->keep_intvl = child->keep_intvl;
    pcb->keep_cnt = child->keep_cnt;
    child->nodelay = listener->nodelay;
    child->cork = listener->cork;
    child->broadcast=listener->broadcast;child->ipv4_ttl=listener->ipv4_ttl;
    child->dont_route=listener->dont_route;
    child->multicast_ttl=listener->multicast_ttl;child->bound_device=pcb->netif_idx;
    child->ipv4_multicast_loop=listener->ipv4_multicast_loop;
    child->ipv4_multicast_all=listener->ipv4_multicast_all;
    child->ipv4_mtu_discover=pcb->boaros_ipv4_mtu_discover;
    child->multicast_index=listener->multicast_index;
    ip_addr_copy(child->multicast_source,listener->multicast_source);
    pcb->ttl=IP_IS_V4(&pcb->remote_ip)?child->ipv4_ttl:64;
    socket_attach_namespace(child,listener->net_namespace);
    child->type = SOCKET_STREAM;
    child->tcp = pcb;
    if (child->nodelay) tcp_nagle_disable(pcb);
    pcb->boaros_cork = child->cork;
    child->connected = 1U;
    child->tcp_loopback=pcb->boaros_loopback;
#if BOAROS_USER_SMP
    child->tcp_before_write=boaros_lwip_parallel_enabled();
#endif
    address_export(child, &pcb->local_ip, pcb->local_port, &child->saved_local);
    address_export(child, &pcb->remote_ip, pcb->remote_port, &child->saved_peer);
    kernel_wait_queue_init(&child->wait);kernel_wait_queue_init(&child->async_events);
    tcp_arg(pcb, child);
    tcp_err(pcb, tcp_failed);
    tcp_recv(pcb, tcp_data_received);
    tcp_sent(pcb, tcp_data_sent);
    tcp_publish_capacity_locked(child);
    inet_register(child);
    tcp_backlog_delayed(pcb);
#if BOAROS_USER_SMP
    bool promote=!child->tcp_loopback && !child->netns_tag &&
        __atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE) && boaros_lwip_parallel_enabled();
    if (promote) {
        child->pending_handoff=1;
        socket_schedule(child,SOCKET_WORK_PROMOTE);
    }
#endif
    entry->child = child;
    SOCKET_ENDPOINT(state,listener);
    if (listener->pending_tail != 0) {
        listener->pending_tail->next = entry;
    } else {
        listener->pending_head = entry;
    }
    listener->pending_tail = entry;
#if BOAROS_USER_SMP
    if (promote) return ERR_OK;
#endif
    listener->pending_live++;
    socket_async(listener,KERNEL_ASYNC_POLL_IN);
    wake_socket(listener);
    return ERR_OK;
}

static struct kernel_mutex unix_control;
static unsigned unix_control_initialized;
static void unix_control_acquire(struct kernel_lock_guard *guard)
{
    uintptr_t irq=arch_interrupt_save();
    if(!unix_control_initialized) {kernel_mutex_init(&unix_control,10,(uintptr_t)&unix_control);unix_control_initialized=1;}
    arch_interrupt_restore(irq);
    kernel_mutex_lock(&unix_control,guard);
}
static int unix_autobind_if_needed(struct kernel_socket *socket)
{
    int bind;
    {SOCKET_STATE(state);bind=socket->passcred && !socket->unix_name;}
    if(!bind)return 0;
    KERNEL_LOCK_SCOPE(control);unix_control_acquire(&control);
    {SOCKET_STATE(state);if(socket->unix_name)return 0;}
    struct kernel_socket_address address={.family=KERNEL_SOCKET_AF_UNIX};
    return unix_bind(socket,&address);
}
static void unix_initialize(struct kernel_socket *socket,struct kernel_heap *heap,int type)
{
    socket->heap=heap;socket->type=(uint8_t)type;socket->family=KERNEL_SOCKET_AF_UNIX;
    socket->domain=KERNEL_SOCKET_DOMAIN_UNIX;socket->unix_references=1;
    socket->rx_limit=socket->tx_limit=212992;socket->peercred=(struct unix_credentials){.uid=UINT32_MAX,.gid=UINT32_MAX};
    kernel_wait_queue_init(&socket->wait);kernel_wait_queue_init(&socket->async_events);
    {KERNEL_LOCK_SCOPE(gc);rights_acquire(&gc);socket->gc_next=unix_sockets;unix_sockets=socket;}
}

#if BOAROS_USER_SMP
/* Independent unbound endpoints can use any owner. Prefer local storage
 * and try each other owner once before joining the original wait queue. */
static struct socket_tcp_owner *tcp_claim_unbound(struct kernel_socket_protocol_scope *scope,
                                                  unsigned count)
{
    unsigned cpu=kernel_cpu_current()->logical_id;
    unsigned start=cpu && cpu<=count?cpu:1;
    cpu=start;
    do {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        if (tcp_owner_lock(scope,owner,1)) return owner;
        if (++cpu>count) cpu=1;
    } while (cpu!=start);
    struct socket_tcp_owner *owner=tcp_owner_at(start);
    (void)tcp_owner_lock(scope,owner,0);
    return owner;
}

/* An unbound PCB belongs to no lookup or timer list. A shard can allocate
 * it and, at the global quota, retire one of its own closed connections.
 * Bind, listen and the initial port selection still use the default clock. */
static struct tcp_pcb *tcp_new_on_shard(struct kernel_socket_protocol_scope *scope,u8_t type)
{
    unsigned count=__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE);
    if (!count || !boaros_lwip_parallel_enabled() || caller_owns_protocol() ||
        !__atomic_load_n(&socket_initialized,__ATOMIC_ACQUIRE)) return NULL;
    struct socket_tcp_owner *owner=tcp_claim_unbound(scope,count);
    struct tcp_pcb *pcb=tcp_owner_stopping(owner) ? NULL : tcp_new_ip_type(type);
    if (!pcb) {
        kernel_socket_protocol_leave(scope);
        /* The pool is shared. Try a donor without nesting shard locks.
         * The default context handles busy donors and its own TIME_WAIT. */
        for (unsigned n=1;n<=count;n++) {
            struct socket_tcp_owner *donor=tcp_owner_at(n);
            if (donor==owner || !__atomic_load_n(&donor->timewait_count,__ATOMIC_RELAXED) ||
                !tcp_owner_lock(scope,donor,1)) continue;
            if (!tcp_owner_stopping(donor)) pcb=tcp_new_ip_type(type);
            if (pcb) break;
            kernel_socket_protocol_leave(scope);
        }
        if (!pcb) return NULL;
    }
    struct boaros_lwip_tcp_context *base=&boaros_lwip_tcp_default_context;
    pcb->tmr=__atomic_load_n(&base->ticks,__ATOMIC_RELAXED);
    pcb->last_timer=__atomic_load_n(&base->timer_ctr,__ATOMIC_RELAXED);
    pcb->boaros_last_sent=pcb->boaros_last_recv=pcb->boaros_last_ack=pcb->tmr;
    return pcb;
}
#endif

int kernel_socket_create(struct kernel_heap *heap, int family, int type, int protocol,
                         struct kernel_socket **owner)
{
    struct kernel_socket *socket = 0;
    struct kernel_socket_protocol_scope old_status;

    if (heap == 0 || owner == 0 || *owner != 0 ||
        (type != SOCKET_DGRAM && type != SOCKET_STREAM &&
         !(type == SOCKET_RAW && (family == KERNEL_SOCKET_AF_NETLINK || family == KERNEL_SOCKET_AF_PACKET ||
             (family==KERNEL_SOCKET_AF_INET && (protocol==1 || protocol==2)))) &&
         !(type == SOCKET_SEQPACKET && family == KERNEL_SOCKET_AF_UNIX)) ||
        ((family == KERNEL_SOCKET_AF_NETLINK || family == KERNEL_SOCKET_AF_PACKET) &&
         type != SOCKET_RAW && type != SOCKET_DGRAM) ||
        (family != KERNEL_SOCKET_AF_UNIX && family != KERNEL_SOCKET_AF_INET &&
         family != KERNEL_SOCKET_AF_INET6 && family != KERNEL_SOCKET_AF_NETLINK &&
         family != KERNEL_SOCKET_AF_PACKET)) {
        return -KERNEL_EINVAL;
    }
    enum kernel_heap_status status =
        kernel_heap_allocate_zeroed(heap, 1U, sizeof(*socket),
                                    (void **)&socket);
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        return -KERNEL_ENOMEM;
    }
    if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
    kernel_raw_lock_init(&socket->endpoint_lock,KERNEL_RAW_RANK_OBJECT-1);
    socket->heap=heap;
    socket_attach_namespace(socket,kernel_netns_current());
    if(family==KERNEL_SOCKET_AF_UNIX) {unix_initialize(socket,heap,type);*owner=socket;return 0;}
    if (family==KERNEL_SOCKET_AF_NETLINK || family==KERNEL_SOCKET_AF_PACKET) {
        socket->heap=heap;socket->type=(uint8_t)type;socket->family=(uint8_t)family;
        socket->domain=family==KERNEL_SOCKET_AF_NETLINK ?
            KERNEL_SOCKET_DOMAIN_NETLINK : KERNEL_SOCKET_DOMAIN_PACKET;
        if (family==KERNEL_SOCKET_AF_PACKET) {
            struct socket_packet_options *options;
            if (kernel_heap_allocate_zeroed(heap,1,sizeof(*options),(void **)&options)) {
                socket_storage_free(socket);
                return -KERNEL_ENOMEM;
            }
            kernel_mutex_init(&options->configuration,12,(uintptr_t)options);
            socket->packet_options=options;
        }
        socket->netlink_references=1;
        if(family==KERNEL_SOCKET_AF_NETLINK) {
            socket->protocol=(uint8_t)protocol;
            socket->netlink_admin=kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN);
        }
        socket->rx_limit=socket->tx_limit=212992;
        socket->peercred=(struct unix_credentials){.uid=UINT32_MAX,.gid=UINT32_MAX};
        kernel_wait_queue_init(&socket->wait);kernel_wait_queue_init(&socket->async_events);
        if (socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
            kernel_socket_protocol_enter(&old_status);
            if (!socket_initialized) kernel_socket_network_initialize();
            packet_tap_update(socket,0,lwip_ntohs((uint16_t)protocol));
            kernel_socket_protocol_leave(&old_status);
        }
        *owner=socket;return 0;
    }
    socket->peercred=(struct unix_credentials){.uid=UINT32_MAX,.gid=UINT32_MAX};
    socket->type = (uint8_t)type;
    socket->family = (uint8_t)family;
    socket->domain = KERNEL_SOCKET_DOMAIN_INET;
    socket->protocol = type==SOCKET_STREAM ? IP_PROTO_TCP :
        type==SOCKET_DGRAM ? IP_PROTO_UDP : (uint8_t)protocol;
    socket->rx_limit = type==SOCKET_DGRAM ? UDP_RECEIVE_DEFAULT : 65536U;
    socket->tx_limit = SOCKET_DEFAULT_SEND_LIMIT;
    socket->ipv4_ttl=64;socket->multicast_ttl=1;
    socket->ipv6_multicast_hops=1;socket->ipv6_multicast_loop=1;socket->ipv6_multicast_all=1;
    socket->ipv4_multicast_loop=1;socket->ipv4_multicast_all=1;
    kernel_wait_queue_init(&socket->wait);kernel_wait_queue_init(&socket->async_events);
    /* The private endpoint has no protocol observers until PCB creation. */
    boaros_lwip_object_bind_heap(heap);
    u8_t ip_type=family==KERNEL_SOCKET_AF_INET ? IPADDR_TYPE_V4 : IPADDR_TYPE_ANY;
#if BOAROS_USER_SMP
    if (type==SOCKET_STREAM && !socket->netns_tag)
        socket->tcp=tcp_new_on_shard(&old_status,ip_type);
#endif
    if (!socket->tcp) {
        if (type!=SOCKET_STREAM || socket->netns_tag || !tcp_control_local(&old_status,1))
            kernel_socket_protocol_enter(&old_status);
        if (!socket_initialized) kernel_socket_network_initialize();
    }
    if(type==SOCKET_RAW) {
        socket->raw=raw_new_ip_type(IPADDR_TYPE_V4,(u8_t)protocol);
        if(socket->raw) {socket->raw->ttl=64;raw_set_multicast_ttl(socket->raw,1);raw_recv(socket->raw,raw_received,socket);}
    } else if (type == SOCKET_DGRAM) {
        socket->udp = udp_new_ip_type(family == KERNEL_SOCKET_AF_INET ?
                                      IPADDR_TYPE_V4 : IPADDR_TYPE_ANY);
        if (socket->udp != 0) {socket->udp->ttl=64;udp_set_multicast_ttl(socket->udp,1);udp_recv(socket->udp, udp_received, socket);}
    } else {
        if (!socket->tcp) socket->tcp=tcp_new_ip_type(ip_type);
        if (socket->tcp != 0) {
#if BOAROS_USER_SMP
            socket->tcp_unstarted=boaros_lwip_parallel_enabled();
#endif
            socket->tcp->ttl=64;
            socket->keep_idle=socket->tcp->keep_idle;
            socket->keep_intvl=socket->tcp->keep_intvl;
            socket->keep_cnt=socket->tcp->keep_cnt;
            tcp_arg(socket->tcp, socket);
            tcp_err(socket->tcp, tcp_failed);
            tcp_recv(socket->tcp, tcp_data_received);
            tcp_sent(socket->tcp, tcp_data_sent);
        }
    }
    if ((type == SOCKET_DGRAM && socket->udp == 0) ||
        (type == SOCKET_RAW && socket->raw == 0) ||
        (type == SOCKET_STREAM && socket->tcp == 0)) {
        kernel_socket_protocol_leave(&old_status);
        socket_storage_free(socket);
        return -KERNEL_ENOMEM;
    }
    struct ip_pcb *pcb = socket_ip_pcb(socket);
    pcb->boaros_netns=socket->netns_tag;
    pcb->boaros_reuseport_uid = kernel_credentials_current()->fsuid;
    pcb->boaros_reuseport_v6 = family == KERNEL_SOCKET_AF_INET6;
    pcb->boaros_ipv4_mtu_discover = socket->ipv4_mtu_discover = BOAROS_IPV4_PMTUDISC_WANT;
    inet_register(socket);
    kernel_socket_protocol_leave(&old_status);
    *owner = socket;
    return 0;
}

int kernel_socket_pair(struct kernel_heap *heap,int type,
    struct kernel_socket **owner_a,struct kernel_socket **owner_b)
{
    if(!heap || !owner_a || !owner_b || *owner_a || *owner_b)return -KERNEL_EINVAL;
    struct kernel_socket *a=NULL,*b=NULL;
    int result=kernel_socket_create(heap,KERNEL_SOCKET_AF_UNIX,type, 0,&a);
    if(result)return result;
    result=kernel_socket_create(heap,KERNEL_SOCKET_AF_UNIX,type, 0,&b);
    if(result) {kernel_socket_destroy(a);return result;}
    struct unix_credentials cred=unix_current_cred();
    if(cred.pid)kernel_task_identity_retain(cred.pid);
    SOCKET_STATE(state);
    a->connected=b->connected=1;a->peercred=b->peercred=cred;
    unix_link_peer_locked(a,b);unix_link_peer_locked(b,a);
    unix_watch_peer_locked(a);unix_watch_peer_locked(b);
    *owner_a=a;*owner_b=b;return 0;
}

enum { TCP_PACKET_SPARE_LIMIT = 16 };

static unsigned packet_spare_limit(const struct kernel_socket *socket)
{
    if (socket->destroying) return 0;
    if (socket->udp) return KERNEL_NETWORK_RECEIVE_BATCH;
    if (kernel_socket_is_tcp(socket) && !__atomic_load_n(&receive_wait.head, __ATOMIC_RELAXED))
        return TCP_PACKET_SPARE_LIMIT;
    return 0;
}

static void udp_recycle_locked(struct kernel_socket *socket, struct socket_packet *packet)
{
    packet->payload=NULL;
    packet->next=socket->udp_spares;
    socket->udp_spares=packet;
    socket->udp_spare_count++;
}

static void udp_inline_recycle_locked(struct kernel_socket *socket, struct socket_packet *packet)
{
    packet->payload=NULL;
    packet->next=socket->udp_inline_spares;
    socket->udp_inline_spares=packet;
    socket->udp_inline_spare_count++;
}

static void release_inet_packets(struct kernel_socket *socket, struct socket_packet *packets)
{
    if (!packets) return;
    struct socket_packet *spares=NULL;
    unsigned limit=packet_spare_limit(socket);
    unsigned remaining=limit;
    do {
        struct socket_packet *next = packets->next;
        if (packets->payload) pbuf_free(packets->payload);
        if (packets->loopback != SOCKET_PACKET_LOOPBACK_INLINE && remaining) {
            remaining--;
            packets->next=spares;
            spares=packets;
        } else kernel_heap_release(socket->heap,packets);
        packets = next;
    } while (packets);
    if (spares) {
        SOCKET_ENDPOINT(state,socket);
        unsigned cap=packet_spare_limit(socket);
        while (spares && socket->udp_spare_count<cap) {
            struct socket_packet *packet=spares;
            spares=packet->next;
            udp_recycle_locked(socket,packet);
        }
    }
    while (spares) {
        struct socket_packet *next=spares->next;
        kernel_heap_release(socket->heap,spares);
        spares=next;
    }
    receive_capacity();
}

static __attribute__((noinline)) void retire_udp_batch(struct kernel_socket *socket,
    struct socket_packet *packets, unsigned limit, kernel_irq_lock_guard *guard)
{
    struct pbuf *payloads[UDP_RETIRE_BATCH];
    unsigned count = 0;
    /* Reuse each descriptor only after saving the payload reference. */
    do {
        struct socket_packet *packet = packets;
        packets = packet->next;
        payloads[count++] = packet->payload;
        udp_recycle_locked(socket, packet);
    } while (packets && count < UDP_RETIRE_BATCH &&
             socket->udp_spare_count < limit);
    kernel_irq_lock_release(guard);
    for (unsigned i = 0; i < count; i++)
        if (payloads[i]) pbuf_free(payloads[i]);
    if (packets) release_inet_packets(socket, packets);
    else receive_capacity();
}

static void retire_received(struct kernel_socket *socket)
{
    KERNEL_IRQ_LOCK_SCOPE(irq,socket_endpoint_lock(socket));
    struct socket_packet *packets = socket->retired_head;
    struct pbuf *udp_payload = NULL;
    uint32_t credit = socket->receive_credit;
    socket->retired_head = socket->retired_tail = 0;
    socket->udp_retire_pending = 0;
    socket->receive_credit = 0;
    unsigned limit = packet_spare_limit(socket);
    if (packets && limit && socket->udp_spare_count < limit) {
        if (packets->next) {
            retire_udp_batch(socket, packets, limit, &irq);
            goto credit_tcp;
        }
        udp_payload = packets->payload;
        udp_recycle_locked(socket, packets);
        packets = NULL;
    }
    kernel_irq_lock_release(&irq);
    if (udp_payload) {
        pbuf_free(udp_payload);
        receive_capacity();
    } else release_inet_packets(socket, packets);
credit_tcp:
    if (socket->tcp && !socket->listening && credit) {
#ifdef BOAROS_LWIP_TCP_AUTO_RECV_MAX
        tcp_tune_receive(socket, socket->tcp, credit);
#endif
        bool small_loopback = socket->tcp_loopback && credit < tcp_mss(socket->tcp);
        while (credit) {
            u16_t part = credit > UINT16_MAX ? UINT16_MAX : (u16_t)credit;
            tcp_recved(socket->tcp, part); credit -= part;
        }
        /* Minshall may hold the peer's next short write until this ACK.
         * If the application drained the window and tcp_recved did not
         * already announce it, waiting for a second segment stalls both
         * endpoints until the delayed ACK timer runs. */
        struct tcp_pcb *pcb = socket->tcp;
        if (small_loopback && pcb && pcb->rcv_wnd == TCP_WND_MAX(pcb)) {
            /* On alternating request/reply traffic, preserve piggybacking
             * whenever this endpoint sent data since the preceding drain. */
            if (socket->tcp_drain_data_out != pcb->boaros_data_out) {
                socket->tcp_drain_data_out = pcb->boaros_data_out;
            } else if (pcb->flags & TF_ACK_DELAY) {
#if BOAROS_USER_SMP
                /* With Nagle disabled the peer can send the next segment
                 * without this ACK. Keep the normal delayed ACK when both
                 * flow control and the retransmission queue have room. */
                struct tcp_pcb *peer=pcb->boaros_loopback_peer;
                if (peer && peer->state==ESTABLISHED && (peer->flags & TF_NODELAY) &&
                    !(peer->flags & (TF_NAGLEMEMERR|TF_INFR|TF_RTO|TF_FIN)) &&
                    !peer->unsent && !peer->boaros_cork && peer->snd_buf >= tcp_mss(peer) &&
                    peer->snd_queuelen + 2 < TCP_SND_QUEUELEN &&
                    LWIP_MIN(peer->cwnd,peer->snd_wnd) >= peer->snd_nxt - peer->lastack + tcp_mss(peer))
                    return;
#endif
                tcp_ack_now(pcb);
                boaros_lwip_tcp_output(pcb);
            }
        }
    }
}

#if BOAROS_USER_SMP
/* An SMP TCP reader can return receive credit and send window updates inline
 * when the connection's shard owner is idle, avoiding a cross-CPU worker hop. */
static __attribute__((noinline)) int try_retire_tcp_smp(struct kernel_socket *socket)
{
    unsigned cpu = tcp_socket_cpu(socket);
    if (!cpu) return 0;
    struct socket_tcp_owner *owner = tcp_owner_at(cpu);
    /* If the shard already has queued input, let its worker retire credit
     * in the same turn instead of contending on the shard mutex. */
    if (__atomic_load_n(&owner->count, __ATOMIC_RELAXED)) return 0;
    struct kernel_socket_protocol_scope scope;
    if (!tcp_owner_lock(&scope, owner, 1)) return 0;
    int done = 0;
    struct socket_tcp_input_notifications wakes;
    wakes.count = 0;
    if (tcp_socket_cpu(socket) == cpu && !tcp_owner_stopping(owner) &&
        !network_is_stopping() && !socket->receive_retry) {
        struct socket_tcp_input_wake pending;
        pending.count = 0;
        int inline_loop = scope.outer && socket->tcp_loopback;
        if (scope.outer) owner->input_wake = &pending;
        if (inline_loop) owner->defer_local_wake = 1;
        retire_received(socket);
        if (inline_loop) {
            if (owner->local_prefix || owner->local_input_queued) tcp_drain_local_input(owner);
            owner->local_input_queued = 0;
            owner->defer_local_wake = 0;
        }
        if (scope.outer) {
            owner->input_wake = NULL;
            tcp_prepare_input_wake(&pending, &wakes);
        }
        done = 1;
    }
    kernel_socket_protocol_leave(&scope);
    tcp_notify_input_waiters(&wakes);
    return done;
}
#endif

#if !defined(BOAROS_ARCH_LOONGARCH)
static void service_loopback(struct kernel_socket_service_result *, unsigned);
#endif

/* A serial reader can return credit and receive buffers before the
 * reader gives up its OFD pin. A contended owner keeps the queued path. */
static __attribute__((noinline)) int try_retire_received(struct kernel_socket *socket, int need_input)
{
    struct kernel_socket_protocol_scope scope;
    if (!protocol_enter(&scope, 1, 1)) return 0;
    if (socket->receive_retry || network_is_stopping()) {
        kernel_socket_protocol_leave(&scope);
        return 0;
    }
    uint64_t generation = 0;
    int assist_pool = 0;
    if (scope.outer && socket->tcp_loopback && pool_wait.head) {
        generation = pool_generation;
        assist_pool = pool_wait.head->work_links[pool_wait.slot].epoch == generation;
    }
    if (assist_pool) receive_pool_inline = 1;
    retire_received(socket);
#if !defined(BOAROS_ARCH_LOONGARCH)
    if (scope.outer && socket->tcp_loopback &&
        (protocol_rx_notification_deferred & PROTOCOL_RX_LOOPBACK)) {
        /* Finish the window update this scope put on the empty queue. */
        struct kernel_socket_service_result result={0};
        service_loopback(&result,4);
    }
#endif
    if (assist_pool) {
        /* The reader returned the real buffers. Publish at most one writer
         * here and let the worker handle any remaining eligible entries. */
        if (generation != pool_generation) (void)service_capacity(1);
        receive_pool_inline = 0;
        if (generation != pool_generation && capacity_ready(&pool_wait,pool_generation))
            socket_work_notification_deferred = 1;
    }
    if (need_input && scope.outer && network_receive_inline)
        (void)network_receive_inline(network_context);
    kernel_socket_protocol_leave(&scope);
    return 1;
}

/* A pending child can be destroyed recursively. Keep the UNIX graph and
 * notification frames off the stack of the other families' shutdown paths. */
static __attribute__((noinline)) void unix_destroy(struct kernel_socket *socket)
{
    KERNEL_LOCK_SCOPE(control);unix_control_acquire(&control);
    KERNEL_LOCK_SCOPE(gc);rights_acquire(&gc);
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
    if(socket->read_request || socket->tx_reserved || socket->active_writes || socket->destroying)__builtin_trap();
    socket->destroying=1;
    struct socket_packet *small_spare = unix_stream_take_spare(socket, UNIX_STREAM_SPARE_MIN);
    struct socket_packet *large_spare = unix_stream_take_spare(socket, UNIX_STREAM_SPARE_MAX);
    struct kernel_socket **gc_link=&unix_sockets;
    while(*gc_link!=socket) {if(!*gc_link)__builtin_trap();gc_link=&(*gc_link)->gc_next;}
    *gc_link=socket->gc_next;socket->gc_next=NULL;socket->gc_file=NULL;
    struct kernel_socket_name *name=socket->unix_name,*peer_name=socket->unix_peer_name;
    socket->unix_peer_name=NULL;
    if(name && socket->explicit_bind) {
        struct kernel_socket **link=&unix_names[unix_socket_hash(socket)];
        while(*link!=socket) {if(!*link)__builtin_trap();link=&(*link)->unix_hash_next;}
        *link=socket->unix_hash_next;socket->unix_hash_next=NULL;
    }
    kernel_irq_lock_release(&state);
    for(struct socket_packet *p=socket->packets_head;p;p=p->next)control_unqueue(p->control);
    unix_unwatch_peer(socket);
    SOCKET_STATE(own);
    struct kernel_socket *peer=unix_take_peer_locked(socket);
    if(peer && socket_connection_oriented(socket) && (socket->packets_head || socket->listener))peer->pending_error=-KERNEL_ECONNRESET;
    /* The reciprocal-edge removal below publishes the peer's async hangup. */
    if(peer && !peer->destroying)wake_socket(peer);
    socket_state_release(&own);unix_put(peer);
    for(;;) {
        KERNEL_IRQ_LOCK_SCOPE(incoming,&socket_state_lock);
        struct kernel_socket *sender=socket->unix_peers;
        if(!sender)break;
        unix_get_locked(sender);kernel_irq_lock_release(&incoming);
        unix_unwatch_peer(sender);
        SOCKET_STATE(detach);
        struct kernel_socket *target=unix_take_peer_locked(sender);
        if(target!=socket)__builtin_trap();
        sender->peer_closed=1;
        if(socket_connection_oriented(socket)) {
            if(sender->unix_peer_name)__builtin_trap();
            sender->unix_peer_name=name;unix_name_get_locked(name);
            if(socket->packets_head || socket->listener)sender->pending_error=-KERNEL_ECONNRESET;
            sender->read_closed=sender->write_closed=1;
        }
        if(!sender->destroying) {
            wake_socket(sender);
            if (socket_connection_oriented(socket)) socket_async(sender,KERNEL_ASYNC_POLL_HUP);
        }
        socket_state_release(&detach);unix_put(target);unix_put(sender);
    }
    kernel_lock_release(&gc);
    kernel_lock_release(&control);
    if (small_spare) kernel_heap_release(socket->heap, small_spare);
    if (large_spare) kernel_heap_release(socket->heap, large_spare);
    if (small_spare || large_spare) receive_capacity();
    unix_name_put(peer_name);
    while(socket->packets_head) {
        struct socket_packet *packet=socket->packets_head;socket->packets_head=packet->next;
        unix_uncharge(packet);kernel_socket_control_release(&packet->control);kernel_heap_release(socket->heap,packet);
    }
    while(socket->pending_head) {
        struct socket_pending *entry=socket->pending_head;socket->pending_head=entry->next;
        /* The queued child still records its embryonic connection at close. */
        entry->child->pending_ready=0;
        kernel_socket_destroy(entry->child);kernel_heap_release(socket->heap,entry);
    }
    uintptr_t irq=arch_interrupt_save();
    socket_async_close(socket);
    if(kernel_wait_queue_close(&socket->wait)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
    for(;;) {
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(&socket->wait);
        if(status==KERNEL_SCHEDULER_STATUS_OK)break;
        if(status!=KERNEL_SCHEDULER_STATUS_BUSY)__builtin_trap();
        kernel_wait_backend_quiesce();
    }
    arch_interrupt_restore(irq);
    KERNEL_IRQ_LOCK_SCOPE(done,&socket_state_lock);socket->destroying=2;kernel_irq_lock_release(&done);
    unix_put(socket);
}

/* Binding is control-plane only. Registry ownership never nests endpoint locks. */
static struct kernel_socket *netlink_ports;
static uint32_t netlink_next_port=0x80000000U;
static int netlink_bind(struct kernel_socket *socket,uint32_t port,int automatic)
{
    kernel_pid_t pid=0;
    if(!port && kernel_task_current())(void)kernel_task_user_tgid(kernel_task_current(),&pid);
    uint32_t preferred=(uint32_t)pid;
    SOCKET_STATE(state);
    if(socket->netlink_port)return automatic || !port || socket->netlink_port==port?0:-KERNEL_EINVAL;
    uint32_t selected=port?port:preferred;
    for(;;) {
        int used=!selected;
        for(struct kernel_socket *p=netlink_ports;p;p=p->netlink_next)
            if(p->netns_tag==socket->netns_tag && p->protocol==socket->protocol &&
               p->netlink_port==selected) {used=1;break;}
        if(!used)break;
        if(port)return -KERNEL_EADDRINUSE;
        selected=netlink_next_port++;
        if(!netlink_next_port)netlink_next_port=0x80000000U;
    }
    socket->netlink_port=selected;socket->netlink_next=netlink_ports;netlink_ports=socket;
    return 0;
}
static void netlink_unbind(struct kernel_socket *socket)
{
    SOCKET_STATE(state);
    struct kernel_socket **p=&netlink_ports;
    while(*p && *p!=socket)p=&(*p)->netlink_next;
    if(*p)*p=socket->netlink_next;
}
static int netlink_put_locked(struct kernel_socket *socket)
{
    if(!socket->netlink_references)__builtin_trap();
    int release=!--socket->netlink_references;
    if(release && (!socket->destroying || socket->record_memory))__builtin_trap();
    return release;
}
static void netlink_storage_free(struct kernel_socket *socket)
{
    uintptr_t interrupts=arch_interrupt_save();
    for(;;) {
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(&socket->wait);
        if(status==KERNEL_SCHEDULER_STATUS_OK)break;
        if(status!=KERNEL_SCHEDULER_STATUS_BUSY)__builtin_trap();
        kernel_wait_backend_quiesce();
    }
    arch_interrupt_restore(interrupts);
    socket_storage_free(socket);
}

int kernel_socket_packet_option_set(struct kernel_socket *socket, unsigned option, int value)
{
    struct socket_packet_options *options=socket->packet_options;
    if (!options) return -KERNEL_ENOPROTOOPT;
    if (option==KERNEL_PACKET_VERSION) {
        if (value<0 || value>(int)PACKET_VERSION_V3) return -KERNEL_EINVAL;
    } else if (option==KERNEL_PACKET_RESERVE) {
        /* Leave room for link offsets in the packet header's uint16_t fields. */
        if (value<0 || value>UINT16_MAX-96) return -KERNEL_EINVAL;
    } else return -KERNEL_ENOPROTOOPT;
    KERNEL_LOCK_SCOPE(configuration);
    kernel_mutex_lock(&options->configuration,&configuration);
    if (options->ring) return -KERNEL_EBUSY;
    if (option==KERNEL_PACKET_VERSION) options->version=(uint32_t)value;
    else options->reserve=(uint32_t)value;
    return 0;
}

int kernel_socket_packet_option_get(struct kernel_socket *socket, unsigned option, uint32_t selection,
    uint32_t values[3], unsigned *count)
{
    struct socket_packet_options *options=socket->packet_options;
    if (!options) return -KERNEL_ENOPROTOOPT;
    /* PACKET_STATISTICS samples and clears the counts under the packet producer
     * qualification. Start the service before taking the configuration lock. */
    KERNEL_SERVICE_SCOPE_IF(service,option==KERNEL_PACKET_STATISTICS);
    KERNEL_LOCK_SCOPE(configuration);
    kernel_mutex_lock(&options->configuration,&configuration);
    *count=1;
    switch (option) {
    case KERNEL_PACKET_VERSION: values[0]=options->version;return 0;
    case KERNEL_PACKET_RESERVE: values[0]=options->reserve;return 0;
    case KERNEL_PACKET_HDRLEN:
        if (selection>PACKET_VERSION_V3) return -KERNEL_EINVAL;
        values[0]=selection==PACKET_VERSION_V3 ? PACKET_V3_HEADER_LENGTH : 52U;
        return 0;
    case KERNEL_PACKET_STATISTICS: {
        struct kernel_socket_protocol_scope protocol;
        kernel_socket_protocol_enter(&protocol);
        values[0]=options->packets+options->drops;
        values[1]=options->drops;
        values[2]=options->freezes;
        options->packets=options->drops=options->freezes=0;
        kernel_socket_protocol_leave(&protocol);
        *count=options->version==PACKET_VERSION_V3 ? 3 : 2;
        return 0;
    }
    default: return -KERNEL_ENOPROTOOPT;
    }
}

int kernel_socket_packet_ring_configure(struct kernel_socket *socket,
    const struct kernel_socket_packet_ring_request *request)
{
    struct socket_packet_options *options=socket->packet_options;
    if (!options) return -KERNEL_ENOPROTOOPT;
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(configuration);
    kernel_mutex_lock(&options->configuration,&configuration);
    struct packet_ring *old=options->ring;
    if (old && (request->block_count ||
        __atomic_load_n(packet_ring_map_count(old),__ATOMIC_ACQUIRE))) return -KERNEL_EBUSY;
    if (options->version!=PACKET_VERSION_V3) return -KERNEL_EOPNOTSUPP;
    struct packet_ring *new_ring=NULL;
    if (request->block_count) {
        int error=packet_ring_create(socket->heap,request,options->reserve,&new_ring);
        if (error) return error;
    } else if (request->frame_count) return -KERNEL_EINVAL;

    struct kernel_socket_protocol_scope protocol;
    kernel_socket_protocol_enter(&protocol);
    SOCKET_ENDPOINT(state,socket);
    if (socket->read_request) {
        socket_state_release(&state);
        kernel_socket_protocol_leave(&protocol);
        packet_ring_destroy(new_ring);
        return -KERNEL_EBUSY;
    }
    struct socket_packet *packet=socket->packets_head;
    socket->packets_head=socket->packets_tail=NULL;
    socket->rx_bytes=socket->record_memory=0;
    options->ring=new_ring;
    packet_timer_disarm(options);
    socket_state_release(&state);
    kernel_socket_protocol_leave(&protocol);
    kernel_lock_release(&configuration);
    packet_ring_destroy(old);
    while (packet) {
        struct socket_packet *next=packet->next;
        kernel_heap_release(socket->heap,packet);
        packet=next;
    }
    return 0;
}

int kernel_socket_packet_ring_mmap_begin(struct kernel_socket *socket, uint64_t offset,
    uint64_t aligned_length, struct kernel_lock_guard *guard, uint64_t **mapped_bytes)
{
    struct socket_packet_options *options=socket->packet_options;
    if (!options) return -KERNEL_ENODEV;
    kernel_mutex_lock(&options->configuration,guard);
    struct packet_ring *ring=options->ring;
    if (!ring || offset || aligned_length!=packet_ring_bytes(ring)) {
        kernel_lock_release(guard);
        return -KERNEL_EINVAL;
    }
    *mapped_bytes=packet_ring_map_count(ring);
    return 0;
}

int kernel_socket_packet_ring_mmap_page(struct kernel_socket *socket, uint64_t offset,
    uint64_t *physical)
{
    struct socket_packet_options *options=socket->packet_options;
    if (!options) return -KERNEL_ENODEV;
    /* The caller holds the configure guard until mapping publication. A live
     * mapping's charge and file reference also prevent ring replacement. */
    struct packet_ring *ring=options->ring;
    return ring ? packet_ring_page(ring,offset,physical) : -KERNEL_EINVAL;
}

static void record_endpoint_destroy(struct kernel_socket *socket)
{
    struct socket_packet_options *packet_options=NULL;
    if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) netlink_unbind(socket);
    else {
        struct kernel_socket_protocol_scope protocol;
        kernel_socket_protocol_enter(&protocol);
        packet_tap_unlink(socket);
        SOCKET_ENDPOINT(state,socket);
        packet_options=socket->packet_options;
        packet_timer_disarm(packet_options);
        socket->packet_options=NULL;
        socket_state_release(&state);
        kernel_socket_protocol_leave(&protocol);
    }
    SOCKET_ENDPOINT(state,socket);
    if(socket->destroying || socket->read_request || socket->active_writes)__builtin_trap();
    socket->destroying=1;
    struct socket_packet *packets=socket->packets_head;
    /* Pending registrations keep their own charges and storage references. */
    uint64_t queued_memory=0;
    for(struct socket_packet *p=packets;p;p=p->next)queued_memory+=packet_charge(p->length);
    if(socket->record_memory<queued_memory)__builtin_trap();
    socket->record_memory-=(uint32_t)queued_memory;
    socket->packets_head=socket->packets_tail=NULL;socket->rx_bytes=0;
    socket_state_release(&state);
    if (packet_options) {
        packet_ring_destroy(packet_options->ring);
        kernel_heap_release(socket->heap,packet_options);
    }
    while(packets) {
        struct socket_packet *next=packets->next;
        kernel_heap_release(socket->heap,packets);packets=next;
    }
    /* Retain the file's storage reference through all close callbacks. Queue
     * storage is destroyed by the last real user, after its wait has ended. */
    socket_async_close(socket);
    if(kernel_wait_queue_close(&socket->wait)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
    SOCKET_ENDPOINT(done,socket);int release=netlink_put_locked(socket);socket_state_release(&done);
    if(release)netlink_storage_free(socket);
}

void kernel_socket_destroy(struct kernel_socket *socket)
{
    struct kernel_socket_protocol_scope old_status;
    if (socket == 0) __builtin_trap();
    if (socket_filter_attached(socket)) {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        struct kernel_bpf_program *program=socket->filter;
        __atomic_store_n(&socket->filter,NULL,__ATOMIC_RELEASE);
        kernel_irq_lock_release(&state);
        if (program) kernel_bpf_program_put(program);
    }
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {unix_destroy(socket);return;}
    if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK || socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
        record_endpoint_destroy(socket);return;
    }
    bool detached=false;
#if BOAROS_USER_SMP
    struct kernel_socket_protocol_scope remote;
    struct kernel_lock_guard *parent_ip=NULL;
    unsigned cpu=tcp_socket_cpu(socket);
    if (cpu && boaros_lwip_parallel_enabled() && !caller_owns_protocol() &&
        inet_unregister(socket,true)) {
        /* A promoted socket keeps its shard through final close. Its
         * tuple stays indexed until the protocol actually retires it. */
        detached=true;
        (void)tcp_owner_lock(&remote,tcp_owner_at(cpu),0);
    } else {
        kernel_socket_protocol_enter(&old_status);
        cpu=tcp_socket_cpu(socket);
        if (cpu) {
            /* A listener may be draining children under its own IP guard. */
            if (!old_status.outer) parent_ip=boaros_lwip_ip_drop_current();
            else boaros_lwip_ip_unlock(&old_status.ip_guard);
            (void)tcp_owner_lock(&remote,tcp_owner_at(cpu),0);
        }
    }
#else
    kernel_socket_protocol_enter(&old_status);
#endif
    bool retire;
    {
        SOCKET_ENDPOINT(endpoint,socket);
        KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
        if (socket->read_request != 0 || socket->tx_reserved || socket->writes_head || socket->active_writes) __builtin_trap();
        socket->destroying = 1;
        retire=socket->retired_head || socket->receive_credit || socket->udp_retire_pending;
        work_remove_locked(socket_ready_queue(socket),socket);
        work_remove_locked(&pool_wait,socket);
        const struct socket_link *retry=&socket->work_links[nic_wait.slot];
        /* Capture on the outer guard: notify only after both locks drop. */
        if (retry->queued) orphan_nic_register_locked(endpoint.owner,socket->tcp,retry->epoch);
        work_remove_locked(&nic_wait,socket);
        work_remove_locked(&receive_wait,socket);
    }
    if (socket->listener && socket->pending_ready) {
        KERNEL_IRQ_LOCK_SCOPE(backlog,socket_endpoint_lock(socket->listener));
        tcp_pending_remove(socket,socket->listener);
    }
    socket->listener = 0; socket->pending_ready = 0;
    write_retry_disarm(socket);
    if (socket->ipv4_members) {
        /* During remote TCP close the shared IP lock is dropped to acquire
         * the TCP owner. Restore IP protection for interface state changes. */
#if BOAROS_USER_SMP
        if (cpu) boaros_lwip_ip_lock(&old_status.ip_guard);
#endif
        socket_ipv4_members_release(socket);
#if BOAROS_USER_SMP
        if (cpu) boaros_lwip_ip_unlock(&old_status.ip_guard);
#endif
    }
    socket_ipv6_members_release(socket);
    if (retire) retire_received(socket);
    if (!detached) inet_unregister(socket,false);
    while (socket->packets_head != 0) {
        struct socket_packet *packet = socket->packets_head;
        socket->packets_head = packet->next;
        if (packet->payload != 0) {
            kernel_socket_pbuf_free(packet->payload);
        }
        unix_uncharge(packet);
        kernel_heap_release(socket->heap, packet);
        receive_capacity();
    }
    while (socket->pending_head != 0) {
        struct socket_pending *entry = socket->pending_head;
        socket->pending_head = entry->next;
        kernel_socket_destroy(entry->child);
        kernel_heap_release(socket->heap, entry);
    }
    if (socket->udp != 0) {
        socket_udp_error_purge(socket->udp_errors,socket->heap);
        udp_pending_discard(socket);
        udp_remove(socket->udp);
    }
    if (socket->raw != 0) {raw_recv(socket->raw,NULL,NULL);raw_remove(socket->raw);socket->raw=NULL;}
    if (socket->tcp != 0) {
        if (!socket->listening) {
            boaros_lwip_tcp_push(socket->tcp);
            tcp_arg(socket->tcp, 0);
            tcp_err(socket->tcp, 0);
            tcp_recv(socket->tcp, 0);
            tcp_sent(socket->tcp, 0);
            tcp_poll(socket->tcp, 0, 0);
            socket->tcp->connected = 0;
        } else {
            tcp_arg(socket->tcp, 0);
            tcp_accept(socket->tcp, 0);
        }
        if (tcp_close(socket->tcp) != ERR_OK) tcp_abort(socket->tcp);
    }
#if BOAROS_USER_SMP
    /* inet_unregister excluded walkers, and closing the PCB detached its
     * callbacks. No shard state is needed to return spare packets or to
     * wait for consumers of already captured readiness notifications. */
    if (detached) kernel_socket_protocol_leave(&remote);
#endif
    while (socket->udp_spares) {
        struct socket_packet *packet=socket->udp_spares;
        socket->udp_spares=packet->next;
        kernel_heap_release(socket->heap,packet);
    }
    socket->udp_spare_count=0;
    while (socket->udp_inline_spares) {
        struct socket_packet *packet=socket->udp_inline_spares;
        socket->udp_inline_spares=packet->next;
        kernel_heap_release(socket->heap,packet);
    }
    socket->udp_inline_spare_count=0;
    uintptr_t wait_irq=arch_interrupt_save();
    socket_async_close(socket);
    if(kernel_wait_queue_close(&socket->wait)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
    for(;;) {
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(&socket->wait);
        if(status==KERNEL_SCHEDULER_STATUS_OK)break;
        if(status!=KERNEL_SCHEDULER_STATUS_BUSY)__builtin_trap();
        kernel_wait_backend_quiesce();
    }
    arch_interrupt_restore(wait_irq);
#if BOAROS_USER_SMP
    if (cpu && !detached) kernel_socket_protocol_leave(&remote);
    if (parent_ip) boaros_lwip_ip_lock(parent_ip);
#endif
    if (!detached) kernel_socket_protocol_leave(&old_status);
    socket_storage_free(socket);
    receive_capacity();
}

int kernel_socket_bind(struct kernel_socket *socket,
                       const struct kernel_socket_address *address)
{
    if (socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
        if (!address || address->family!=KERNEL_SOCKET_AF_PACKET) return -KERNEL_EINVAL;
        struct kernel_socket_protocol_scope protocol;
        kernel_socket_protocol_enter(&protocol);
        uint32_t index=address->scope;
        int error=index && (index>255 || !kernel_netns_interface(socket->netns_tag,index)) ? -KERNEL_ENODEV : 0;
        if (!error) packet_tap_update(socket,index,address->port ? address->port : socket->packet_protocol);
        kernel_socket_protocol_leave(&protocol);
        return error;
    }
    if(socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) {
        if(!address || address->family!=KERNEL_SOCKET_AF_NETLINK)return -KERNEL_EINVAL;
        uint32_t groups;__builtin_memcpy(&groups,address->bytes,4);
        if(groups)return -KERNEL_EOPNOTSUPP;
        return netlink_bind(socket,address->scope,0);
    }
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        KERNEL_LOCK_SCOPE(control);unix_control_acquire(&control);return unix_bind(socket,address);
    }
    struct kernel_socket_protocol_scope scope; socket_protocol_enter(&scope,socket);
    ip_addr_t local;
    if (socket->domain != KERNEL_SOCKET_DOMAIN_INET) { kernel_socket_protocol_leave(&scope); return -KERNEL_EINVAL; }
    int result = address_import(socket, address, &local, SOCKET_ADDRESS_BIND);
    if (result != 0) { kernel_socket_protocol_leave(&scope); return result; }
    struct ip_pcb *pcb=socket_ip_pcb(socket);
    if (!pcb) { kernel_socket_protocol_leave(&scope); return -KERNEL_EINVAL; }
    if ((socket->udp != 0 && socket->udp->local_port != 0) ||
        (socket->tcp != 0 && socket->tcp->local_port != 0)) { kernel_socket_protocol_leave(&scope); return -KERNEL_EINVAL; }
    if (IP_IS_V6(&local) && ip6_addr_islinklocal(ip_2_ip6(&local))) {
        /* Like IPv6 bind, an explicit address scope selects the bound device;
         * connect checks conflicts, while sendto retains an existing device. */
        SOCKET_ENDPOINT(state,socket);socket->bound_device=ip6_addr_zone(ip_2_ip6(&local));
        pcb->netif_idx=socket->bound_device;
    }
    int low_port_denied=!socket->raw && address->port && address->port<1024 &&
        !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_BIND_SERVICE);
    if(socket->family==KERNEL_SOCKET_AF_INET6 && low_port_denied) {
        kernel_socket_protocol_leave(&scope);return -KERNEL_EACCES;
    }
    if (!ip_addr_isany(&local) &&
        !(socket->type==SOCKET_DGRAM && IP_IS_V6(&local) && ip6_addr_ismulticast(ip_2_ip6(&local))) &&
        !(IP_IS_V4(&local) ? ip4_addr_isloopback(ip_2_ip4(&local)) : ip6_addr_isloopback(ip_2_ip6(&local)))) {
        int found = 0;
        for (struct netif *n = netif_list; n; n = n->next) {
            if(n->boaros_netns!=socket->netns_tag)continue;
            if (IP_IS_V4(&local) && boaros_ip4_owns(n,ip_2_ip4(&local)->addr)) found = 1;
            if (IP_IS_V6(&local)) for (unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
                if (ip6_addr_isvalid(netif_ip6_addr_state(n,i)) &&
                    ip6_addr_eq(ip_2_ip6(&local),netif_ip6_addr(n,i))) found=1;
        }
        if (!found) { kernel_socket_protocol_leave(&scope); return -KERNEL_EADDRNOTAVAIL; }
    }

    if(low_port_denied) {
        kernel_socket_protocol_leave(&scope);return -KERNEL_EACCES;
    }
    if(socket->raw) {
        if(socket->connected) {kernel_socket_protocol_leave(&scope);return -KERNEL_EINVAL;}
        err_t error=raw_bind(socket->raw,&local);
        if(!error) {socket->explicit_bind=1;ip_addr_copy(socket->udp_bind_ip,local);}
        kernel_socket_protocol_leave(&scope);return lwip_error(error);
    }
    if (!address->port && socket->bind_address_no_port) {
        /* Keep the source address. The first connect, send or listen owns
         * port allocation and registration in the transport's bind table. */
        ip_addr_copy(pcb->local_ip,local);
        ip_addr_copy(socket->udp_bind_ip,local);
        socket->explicit_bind=1;
        socket->explicit_port=0;
        socket->saved_local.port=0;
        if (IP_IS_V6(&local) && !ip_addr_isany(&local)) {
            SOCKET_ENDPOINT(state,socket);
            socket->v6only=1;
        }
        kernel_socket_protocol_leave(&scope);
        return 0;
    }
    result = port_conflict(socket, &local, address->port, 0);
    if (result != 0) { kernel_socket_protocol_leave(&scope); return result; }
    err_t error = socket->type == SOCKET_DGRAM
        ? udp_bind(socket->udp, &local, address->port)
        : tcp_bind(socket->tcp, &local, address->port);
    if (error == ERR_OK) {
        socket->explicit_bind = 1;
        socket->explicit_port = address->port;
        ip_addr_copy(socket->udp_bind_ip, pcb->local_ip);
        if (IP_IS_V6(&local) && !ip_addr_isany(&local)) { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->v6only = 1; }
    }
    kernel_socket_protocol_leave(&scope);
    return lwip_error(error);
}

int kernel_socket_getname(struct kernel_socket *socket,
                          struct kernel_socket_address *address)
{
    if (socket && socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
        if (!address) return -KERNEL_EINVAL;
        struct kernel_socket_protocol_scope protocol;
        kernel_socket_protocol_enter(&protocol);
        *address=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_PACKET,
            .scope=socket->packet_index,.port=socket->packet_protocol,.link_size=12};
        struct netif *interface=socket->packet_index && socket->packet_index<=255 ?
            kernel_netns_interface(socket->netns_tag,socket->packet_index) : NULL;
        if (interface) {
            address->link_length=6;
            address->link_size=18;
            address->link_type=!interface->hwaddr_len ? 772 : 1;
            if (interface->hwaddr_len==6) __builtin_memcpy(address->link_address,interface->hwaddr,6);
        }
        kernel_socket_protocol_leave(&protocol);
        return 0;
    }
    if(socket && socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) {
        if(!address)return -KERNEL_EINVAL;
        SOCKET_STATE(state);
        *address=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_NETLINK,.scope=socket->netlink_port};return 0;
    }
    if(socket && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        SOCKET_STATE(state);unix_export_locked(socket->unix_name,address);return 0;
    }
    struct kernel_socket_protocol_scope scope; socket_protocol_enter(&scope,socket);
    if (socket == 0 || address == 0) { kernel_socket_protocol_leave(&scope); return -KERNEL_EINVAL; }
    if (socket->tcp == 0 && socket->connected && socket->type == SOCKET_STREAM) {
        *address = socket->saved_local;
        kernel_socket_protocol_leave(&scope); return 0;
    }
    if(socket->raw) {
        address_export(socket,&socket->raw->local_ip,socket->raw->protocol,address);
    } else if (socket->type == SOCKET_DGRAM) {
        address_export(socket, &socket->udp->local_ip, socket->udp->local_port, address);
    } else {
        if (socket->tcp == 0) { int result = socket->error != 0 ? socket->error : -KERNEL_ENOTCONN; kernel_socket_protocol_leave(&scope); return result; }
        if (socket->listening) {
            struct tcp_pcb_listen *pcb = (struct tcp_pcb_listen *)socket->tcp;
            address_export(socket, &pcb->local_ip, pcb->local_port, address);
        } else {
            /* After disconnect the last ephemeral port remains observable
             * through getsockname, but does not reserve the next bind. */
            uint16_t port=socket->tcp->local_port;
            if (!port && socket->tcp->state==CLOSED) port=socket->saved_local.port;
            address_export(socket, &socket->tcp->local_ip, port, address);
        }
    }
    kernel_socket_protocol_leave(&scope);
    return 0;
}

int kernel_socket_getpeer(struct kernel_socket *socket,struct kernel_socket_address *address)
{
    if(!socket || !address)return -KERNEL_EINVAL;
    if (socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) return -KERNEL_EOPNOTSUPP;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) {
        *address=(struct kernel_socket_address){.family=KERNEL_SOCKET_AF_NETLINK};return 0;
    }
    KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
    if(!socket->connected)return -KERNEL_ENOTCONN;
    if(socket->type==SOCKET_RAW && socket->domain==KERNEL_SOCKET_DOMAIN_INET &&
       !socket->saved_peer.port)return -KERNEL_ENOTCONN;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        if(!socket->peer && !socket_connection_oriented(socket))return -KERNEL_ENOTCONN;
        unix_export_locked(socket->peer?socket->peer->unix_name:socket->unix_peer_name,address);
    } else *address=socket->saved_peer;
    return 0;
}

/* Path lookup can fault and pending-child rollback can close sockets. Keep
 * these frames separate from the PCB control path in kernel_socket_connect. */
static __attribute__((noinline)) int unix_connect(struct kernel_socket *socket,const struct kernel_socket_address *address,int nonblocking)
{
    int autobind=unix_autobind_if_needed(socket);if(autobind)return autobind;
    if(socket->type==SOCKET_DGRAM) {
        if(address->family && unix_address_validate(address,0))return -KERNEL_EINVAL;
        KERNEL_LOCK_SCOPE(control);unix_control_acquire(&control);
        struct kernel_socket *target=NULL;
        int result=address->family?unix_lookup(socket,address,&target):0;
        if(result)return result;
        { KERNEL_IRQ_LOCK_SCOPE(check,&socket_state_lock);
          result=target && target->destroying?-KERNEL_ECONNREFUSED:
                 target && target->peer && target->peer!=socket?-KERNEL_EPERM:0;
        }
        if(result) {unix_put(target);return result;}
        unix_unwatch_peer(socket);
        /* Becoming reciprocal removes the target's former queue-space
         * subscription. Control owns topology; finish old callback borrows
         * outside the endpoint lock before publishing the new relation. */
        if(target && target!=socket && target->peer==socket)unix_unwatch_peer(target);
        KERNEL_LOCK_SCOPE(gc);rights_acquire(&gc);
        SOCKET_STATE(state);
        struct kernel_socket *old=unix_take_peer_locked(socket);
        if(target) {unix_link_peer_locked(socket,target);unix_watch_peer_locked(socket);target->connected=1;}
        int notify_old=old && old!=target && old!=socket && old->peer==socket;
        int notify_target=target && target!=socket && target->peer==socket;
        if(notify_old)unix_watch_peer_locked(old);
        if(notify_target)target->unix_space_wait=0;
        struct socket_packet *discard=NULL;int report_error=0;
        if(old && old!=target) {
            if(socket->read_request) {
                struct socket_packet *reserved=socket->packets_head;
                discard=reserved->next;reserved->next=NULL;socket->packets_tail=reserved;
                socket->rx_bytes=reserved->length?reserved->length:1;socket->unix_queued=1;
            } else {
                discard=socket->packets_head;socket->packets_head=socket->packets_tail=NULL;
                socket->rx_bytes=socket->unix_queued=0;
            }
            if(discard && !old->destroying && old->peer==socket) {
                old->pending_error=-KERNEL_ECONNRESET;report_error=1;
            }
        }
        socket->connected=target!=NULL;socket->peer_closed=0;socket->pending_error=0;
        wake_socket(socket);
        socket_state_release(&state);
        /* Each notification guard holds at most two queues. The peer refs
         * above survive this separate delivery of changed queue eligibility. */
        { SOCKET_STATE(changed);
          if(notify_old && !old->destroying) {
              wake_socket(old);if(report_error)socket_async(old,KERNEL_ASYNC_POLL_ERR);
          }
          if(notify_target && !target->destroying)wake_socket(target);
        }
        for(struct socket_packet *p=discard;p;p=p->next)control_unqueue(p->control);
        kernel_lock_release(&gc);kernel_lock_release(&control);
        while(discard) {struct socket_packet *next=discard->next;unix_uncharge(discard);kernel_socket_control_release(&discard->control);kernel_heap_release(socket->heap,discard);discard=next;}
        unix_put(old);unix_put(target);return 0;
    }
    int result=unix_address_validate(address,0);if(result)return result;
    struct kernel_socket *target=NULL;
    /* Hold the resolved listener across allocation, then recheck its live state. */
    result=unix_lookup(socket,address,&target);if(result)return result;
    struct kernel_socket *child=NULL;
    result=kernel_socket_create(socket->heap,KERNEL_SOCKET_AF_UNIX,socket->type, 0,&child);
    if(!result && child->netns_tag!=target->netns_tag) {
        kernel_netns_put(child->net_namespace);child->net_namespace=NULL;
        socket_attach_namespace(child,target->net_namespace);
    }
    if(result) {unix_put(target);return result;}
    struct socket_pending *entry=NULL;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*entry),(void **)&entry);
    if(status!=KERNEL_HEAP_STATUS_OK) {unix_put(target);kernel_socket_destroy(child);return -KERNEL_ENOMEM;}
    uint64_t deadline=unix_deadline(socket);
    struct unix_credentials cred __attribute__((cleanup(unix_cred_release)))=unix_current_cred();
    struct unix_credentials retired __attribute__((cleanup(unix_cred_release)))={0};
    for(;;) {
        KERNEL_LOCK_SCOPE(gc);rights_acquire(&gc);
        SOCKET_STATE(state);
        result=socket->connected?-KERNEL_EISCONN:socket->listening?-KERNEL_EINVAL:
            target->destroying || !target->listening || target->read_closed?-KERNEL_ECONNREFUSED:0;
        if(!result && target->pending_live>target->unix_backlog) {
            result=unix_wait_queue(target,deadline,nonblocking?KERNEL_SOCKET_MSG_DONTWAIT:0,&gc);
            socket_state_release(&state);unix_put(target);target=NULL;
            if(!result)result=unix_lookup(socket,address,&target);
            if(!result)continue;
            break;
        }
        if(!result) {
            child->unix_name=target->unix_name;unix_name_get_locked(child->unix_name);
            child->unix_path=child->unix_name->path;
            child->passcred=target->passcred;
            child->peercred=cred;cred.pid=NULL;
            retired=socket->peercred;socket->peercred=target->peercred;
            if(socket->peercred.pid)kernel_task_identity_retain(socket->peercred.pid);
            child->connected=socket->connected=1;socket->peer_closed=0;
            unix_link_peer_locked(socket,child);unix_link_peer_locked(child,socket);
            child->listener=target;child->pending_ready=1;entry->child=child;
            if(target->pending_tail)target->pending_tail->next=entry;else target->pending_head=entry;
            target->pending_tail=entry;target->pending_live++;
            wake_socket(target);socket_async(target,KERNEL_ASYNC_POLL_IN);child=NULL;entry=NULL;
        }
        socket_state_release(&state);unix_put(target);break;
    }
    if(entry)kernel_heap_release(socket->heap,entry);
    if(child)kernel_socket_destroy(child);
    return result;
}

int kernel_socket_listen(struct kernel_socket *socket, int backlog)
{
    unsigned limit=(unsigned)backlog>4096U?4096U:(unsigned)backlog;
    if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK || socket->domain==KERNEL_SOCKET_DOMAIN_PACKET)
        return -KERNEL_EOPNOTSUPP;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        struct unix_credentials cred __attribute__((cleanup(unix_cred_release)))=unix_current_cred();
        struct unix_credentials retired __attribute__((cleanup(unix_cred_release)))={0};
        SOCKET_STATE(state);
        if(!socket_connection_oriented(socket))return -KERNEL_EOPNOTSUPP;
        if(!socket->unix_name || socket->connected)return -KERNEL_EINVAL;
        bool opened=!socket->listening || limit>socket->unix_backlog;
        socket->listening=1;socket->unix_backlog=limit;
        retired=socket->peercred;socket->peercred=cred;cred.pid=NULL;
        if (opened) wake_socket(socket);
        return 0;
    }
    struct kernel_socket_protocol_scope scope; socket_protocol_enter(&scope,socket);
    err_t error = ERR_OK;
    struct tcp_pcb *replacement;
    if (!socket_connection_oriented(socket)) { kernel_socket_protocol_leave(&scope); return -KERNEL_EOPNOTSUPP; }
    if (socket->tcp == 0) { kernel_socket_protocol_leave(&scope); return -KERNEL_ENOTCONN; }
    if (socket->listening) {
        /* Resizing affects future admissions. Existing children keep their credits. */
        {
            SOCKET_ENDPOINT(state,socket);
            tcp_backlog_set(socket->tcp,limit);
        }
        kernel_socket_protocol_leave(&scope);
        return 0;
    }
    if (!socket->tcp->local_port) {
        ip_addr_t ip=socket->tcp->local_ip;
        error=tcp_bind(socket->tcp,&ip,0);
        if (error) { kernel_socket_protocol_leave(&scope); return lwip_error(error); }
    }
    int conflict = port_conflict(socket, local_ip(socket), local_port(socket), 1);
    if (conflict != 0) { kernel_socket_protocol_leave(&scope); return conflict; }
    replacement = tcp_listen_with_backlog_and_err(socket->tcp,(u16_t)limit,&error);
    if (replacement != 0) {
        tcp_arg(replacement, socket);tcp_accept(replacement, socket_tcp_accepted);
        SOCKET_ENDPOINT(state,socket);socket->tcp=replacement;socket->listening=1;
        socket->pending_error=0;
#if BOAROS_USER_SMP
        __atomic_store_n(&socket->tcp_unstarted,0,__ATOMIC_RELAXED);
#endif
    }
    kernel_socket_protocol_leave(&scope);
    return replacement != 0 ? 0 : lwip_error(error);
}

#if BOAROS_USER_SMP
/* A private endpoint has no link on the default TCP lists. Bind, listen
 * and other controls take the IP guard before inspecting it and recheck
 * tcp_cpu. Hold the shard through publication and the first wire output. */
static int tcp_open_on_shard(struct kernel_socket *socket,
                             const struct kernel_socket_address *address,uint64_t *generation)
{
    unsigned count=__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE);
    if (!count || socket->netns_tag || kernel_socket_family(socket)!=KERNEL_SOCKET_AF_INET ||
        address->family!=KERNEL_SOCKET_AF_INET || caller_owns_protocol()) return 0;
    ip_addr_t remote;
    int status=address_import(socket,address,&remote,SOCKET_ADDRESS_CONNECT);
    if (status) return status;
    if (ip4_addr_isloopback(ip_2_ip4(&remote))) return 0;
    struct kernel_socket_protocol_scope shard;
    struct socket_tcp_owner *owner=tcp_claim_unbound(&shard,count);
    int result=0;
    {
        BOAROS_LWIP_IP_SCOPE(ip);
        if (tcp_owner_stopping(owner) || network_is_stopping() || tcp_socket_cpu(socket) ||
            !__atomic_load_n(&socket->tcp_unstarted,__ATOMIC_RELAXED)) goto out;
        struct tcp_pcb *pcb=socket->tcp;
        if (!pcb || pcb->local_port || pcb->netif_idx || pcb->state!=CLOSED) goto out;
        int rearm=!owner->context.timer_armed;
        pcb->ttl=socket->ipv4_ttl;
        err_t error=boaros_lwip_tcp_prepare_open(pcb,&remote,address->port,tcp_connected);
        if (error!=ERR_OK) {
            if (error!=ERR_IF) result=error==ERR_USE ? -KERNEL_EADDRNOTAVAIL : lwip_error(error);
            goto out;
        }
        pcb->tmr=pcb->boaros_last_sent=pcb->boaros_last_recv=pcb->boaros_last_ack=owner->context.ticks;
        pcb->last_timer=owner->context.timer_ctr;
        {
            SOCKET_ENDPOINT(state,socket);
            __atomic_store_n(&socket->tcp_unstarted,0,__ATOMIC_RELAXED);
            if (socket->nodelay) tcp_nagle_disable(pcb);
            if (generation) *generation=socket->disconnects;
            socket->pending_error=0;
            socket->connecting=1;
        }
        tcp_publish_owner(socket,owner,tcp_pcb_hash(pcb),rearm);
    }
    socket_tcp_output(socket->tcp);
    result=-KERNEL_EINPROGRESS;
out:
    kernel_socket_protocol_leave(&shard);
    return result;
}
#endif

/* An AF_UNSPEC disconnect keeps the open file and its socket options.
 * Retire the connected PCB in its original shard. Bind and listen on the
 * replacement must see an unconnected PCB in the default context. */
static int tcp_disconnect_socket(struct kernel_socket *socket)
{
    struct kernel_socket_protocol_scope base;
    kernel_socket_protocol_enter(&base);
    int result=0;
    struct tcp_pcb *fresh=NULL;
    int retained=0;
#if BOAROS_USER_SMP
    struct kernel_socket_protocol_scope remote;
    unsigned cpu=tcp_socket_cpu(socket);
    if (cpu) tcp_control_enter(&base,&remote,cpu);
#endif
    if (socket->listening) {result=-KERNEL_EINVAL;goto out;}
    if (socket->tcp && socket->tcp->state==CLOSED) goto out;
    fresh=tcp_new_ip_type(socket->family==KERNEL_SOCKET_AF_INET ? IPADDR_TYPE_V4 :
                          socket->v6only ? IPADDR_TYPE_V6 : IPADDR_TYPE_ANY);
    if (!fresh) {result=-KERNEL_ENOMEM;goto out;}
    struct tcp_pcb *old=socket->tcp;
    struct socket_packet *packets,*retired;
    {
        SOCKET_ENDPOINT(endpoint,socket);
        if (socket->read_request || socket->active_writes) {
            result=-KERNEL_EBUSY;
            goto out;
        }
        if (old) {
            fresh->so_options=old->so_options;
            fresh->tos=old->tos;
            fresh->boaros_reuseport_uid=old->boaros_reuseport_uid;
            socket->saved_local.port=old->local_port;
            /* An explicitly bound port remains owned across disconnect.
             * Transfer its charge before abort can make it available to
             * a simultaneous ephemeral connect on another shard. */
            if (socket->explicit_port) {
                retained=1;
                fresh->local_port=old->local_port;
#if BOAROS_USER_SMP
                fresh->boaros_counted_port=old->boaros_counted_port;
                old->boaros_counted_port=0;
#endif
            }
        } else {
            /* tcp_failed() can retire the transport before AF_UNSPEC. */
            fresh->boaros_reuseport_uid=socket->diagnostic_uid;
            if (socket->reuseaddr) ip_set_option(fresh,SOF_REUSEADDR|SOF_SHARED_BIND);
            if (socket->reuseport) ip_set_option(fresh,SOF_REUSEPORT|SOF_SHARED_BIND);
            if (socket->keepalive) ip_set_option(fresh,SOF_KEEPALIVE);
            if (socket->broadcast) ip_set_option(fresh,SOF_BROADCAST);
            if (socket->dont_route) ip_set_option(fresh,SOF_DONTROUTE);
        }
        fresh->netif_idx=socket->bound_device;
        fresh->boaros_netns=socket->netns_tag;
        fresh->boaros_reuseport_v6=socket->family==KERNEL_SOCKET_AF_INET6;
        fresh->boaros_ipv4_mtu_discover=socket->ipv4_mtu_discover;
        fresh->ttl=socket->ipv4_ttl;
        fresh->keep_idle=socket->keep_idle;
        fresh->keep_intvl=socket->keep_intvl;
        fresh->keep_cnt=socket->keep_cnt;
        fresh->boaros_cork=socket->cork;
        if (socket->explicit_bind) ip_addr_copy(fresh->local_ip,socket->udp_bind_ip);
        if (socket->nodelay) tcp_nagle_disable(fresh);
        if (socket->tcp_send_fixed) boaros_lwip_tcp_set_send_limit(fresh,socket->tx_limit);
        if (socket->tcp_recv_fixed) tcp_set_receive_limit(fresh,socket->rx_limit);
        tcp_arg(fresh,socket);
        tcp_recv(fresh,tcp_data_received);
        tcp_sent(fresh,tcp_data_sent);
        tcp_err(fresh,tcp_failed);
        packets=socket->packets_head;
        retired=socket->retired_head;
        socket->packets_head=socket->packets_tail=NULL;
        socket->retired_head=socket->retired_tail=NULL;
        socket->receive_credit=socket->rx_bytes=socket->tx_budget=0;
        socket->disconnects++;
        socket->receive_sequence++;
        socket->error=0;
        if (old && (old->state==SYN_SENT || old->state==SYN_RCVD || old->state==ESTABLISHED ||
                    old->state==CLOSE_WAIT || old->state==FIN_WAIT_1 || old->state==FIN_WAIT_2 ||
                    ((old->state==CLOSING || old->state==LAST_ACK) && old->unsent)))
            socket->pending_error=-KERNEL_ECONNRESET;
        socket->read_closed=socket->write_closed=socket->peer_closed=0;
        socket->connected=socket->connecting=socket->tcp_loopback=0;
        socket->tcp_recv_consumed=socket->tcp_drain_data_out=0;
        socket->tcp_send_stalled=socket->tcp_send_pressure=0;
        socket->tcp=fresh;
        socket->retired_info=(struct kernel_socket_tcp_info){0};
        {
            KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
            work_remove_locked(socket_ready_queue(socket),socket);
            work_remove_locked(&pool_wait,socket);
            work_remove_locked(&nic_wait,socket);
            work_remove_locked(&receive_wait,socket);
            socket->work_flags=socket->receive_retry=0;
#if BOAROS_USER_SMP
            __atomic_store_n(&socket->tcp_before_write,0,__ATOMIC_RELAXED);
            __atomic_store_n(&socket->tcp_prepare_mss,0,__ATOMIC_RELAXED);
            __atomic_store_n(&socket->tcp_cpu,0,__ATOMIC_RELEASE);
#endif
        }
        wake_socket(socket);
    }
    write_retry_disarm(socket);
    if (old) {
        tcp_arg(old,NULL);
        tcp_err(old,NULL);
        tcp_abort(old);
    }
    release_inet_packets(socket,packets);
    release_inet_packets(socket,retired);
out:
    if (fresh && result) {tcp_abort(fresh);fresh=NULL;}
#if BOAROS_USER_SMP
    if (cpu) tcp_control_leave(&base,&remote);
#endif
    if (fresh) {
        if (retained) TCP_REG(&tcp_bound_pcbs,fresh);
        else if (socket->explicit_port) {
            /* A transport error had already released the old binding. */
            result=port_conflict(socket,&socket->udp_bind_ip,socket->explicit_port,0);
            if (!result) result=lwip_error(tcp_bind(fresh,&socket->udp_bind_ip,socket->explicit_port));
            if (result) {
                { SOCKET_ENDPOINT(endpoint,socket);socket->tcp=NULL;socket->error=result; }
                tcp_arg(fresh,NULL);tcp_err(fresh,NULL);tcp_abort(fresh);
            }
        }
#if BOAROS_USER_SMP
        else __atomic_store_n(&socket->tcp_unstarted,boaros_lwip_parallel_enabled(),__ATOMIC_RELAXED);
#endif
    }
    kernel_socket_protocol_leave(&base);
    return result;
}

int kernel_socket_connect_tracked(struct kernel_socket *socket,
    const struct kernel_socket_address *address,int nonblocking,uint64_t *generation)
{
    if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK || socket->domain==KERNEL_SOCKET_DOMAIN_PACKET)
        return -KERNEL_EOPNOTSUPP;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX)return unix_connect(socket,address,nonblocking);
    if (!address->family && socket->type==SOCKET_STREAM) return tcp_disconnect_socket(socket);
#if BOAROS_USER_SMP
    if (__atomic_load_n(&socket->tcp_unstarted,__ATOMIC_RELAXED)) {
        int status=tcp_open_on_shard(socket,address,generation);
        if (status) return status;
    }
#endif
    ip_addr_t remote;
    err_t error;
    struct kernel_socket_protocol_scope old_status;
    socket_protocol_enter(&old_status,socket);
    if(socket->raw) {
        if(address->family==0) {
            raw_disconnect(socket->raw);
            if(socket->explicit_bind)ip_addr_copy(socket->raw->local_ip,socket->udp_bind_ip);
            else ip_addr_set_zero_ip4(&socket->raw->local_ip);
            {SOCKET_ENDPOINT(state,socket);socket->connected=0;}
            kernel_socket_protocol_leave(&old_status);return 0;
        }
        int result=address_import(socket,address,&remote,SOCKET_ADDRESS_CONNECT);
        struct netif *route=NULL;const ip_addr_t *source=NULL;
        if(!result)result=socket_ip_route(socket,&remote,&route,&source,NULL,0);
        if(result) {kernel_socket_protocol_leave(&old_status);return result;}
        error=raw_connect(socket->raw,&remote);
        if(!error) {
            if(ip_addr_isany(&socket->raw->local_ip))ip_addr_copy(socket->raw->local_ip,*source);
            SOCKET_ENDPOINT(state,socket);socket->connected=1;
            address_export(socket,&remote,address->port,&socket->saved_peer);
        }
        kernel_socket_protocol_leave(&old_status);return lwip_error(error);
    }
    if (socket->udp != 0) {
        udp4_forget_path(socket);
        if (address->family == 0) {
            udp_disconnect(socket->udp);
            {
                BOAROS_LWIP_UDP_INDEX_WRITE(index_guard);
                socket->udp->netif_idx=socket->bound_device;
                if (socket->explicit_bind) ip_addr_copy(socket->udp->local_ip, socket->udp_bind_ip);
                else {
                    ip_addr_set_zero(&socket->udp->local_ip);
                    IP_SET_TYPE(&socket->udp->local_ip, socket->family == KERNEL_SOCKET_AF_INET ? IPADDR_TYPE_V4 :
                                 socket->v6only ? IPADDR_TYPE_V6 : IPADDR_TYPE_ANY);
                }
            }
            { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->connected=0; }
            if (!socket->explicit_port) boaros_lwip_udp_release_port(socket->udp);
            error = ERR_OK;
        } else {
            int result = address_import(socket, address, &remote, SOCKET_ADDRESS_CONNECT);
            if (result != 0) { kernel_socket_protocol_leave(&old_status); return result; }
            struct netif *route=NULL;const ip_addr_t *source=NULL;
            result=socket_ip_route(socket,&remote,&route,&source,NULL,0);
            if(result) {kernel_socket_protocol_leave(&old_status);return result;}
            error = udp_connect(socket->udp, &remote, address->port);
            if (error == ERR_OK) {
                {
                    BOAROS_LWIP_UDP_INDEX_WRITE(index_guard);
                    if (ip_addr_isany(&socket->udp->local_ip))
                        ip_addr_copy(socket->udp->local_ip, *source);
                }
                { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->connected=1;
                  address_export(socket,&socket->udp->remote_ip,socket->udp->remote_port,&socket->saved_peer); }
            }
        }
        kernel_socket_protocol_leave(&old_status);
        return lwip_error(error);
    }
    if (socket->type != SOCKET_STREAM) { int failure = (-KERNEL_EOPNOTSUPP); kernel_socket_protocol_leave(&old_status); return failure; }
    if (socket->tcp == 0) { int failure = (socket->error != 0 ? socket->error
                                                     : -KERNEL_ENOTCONN); kernel_socket_protocol_leave(&old_status); return failure; }
    if (socket->listening) { int failure = (-KERNEL_EINVAL); kernel_socket_protocol_leave(&old_status); return failure; }
    if (socket->connected) { int failure = (-KERNEL_EISCONN); kernel_socket_protocol_leave(&old_status); return failure; }
    if (socket->connecting) { int failure = (-KERNEL_EALREADY); kernel_socket_protocol_leave(&old_status); return failure; }
    int result = address_import(socket, address, &remote, SOCKET_ADDRESS_CONNECT);
    if (result != 0) { int failure = (result); kernel_socket_protocol_leave(&old_status); return failure; }
    if (IP_IS_V6(&remote)) {
        struct netif *route=NULL;const ip_addr_t *source=NULL;
        result=socket_ip_route(socket,&remote,&route,&source,NULL,0);
        if (result) {kernel_socket_protocol_leave(&old_status);return result;}
    }
    socket->tcp->ttl=IP_IS_V4(&remote)?socket->ipv4_ttl:64;
#if BOAROS_USER_SMP
    if (__atomic_load_n(&socket->tcp_unstarted,__ATOMIC_RELAXED)) {
        SOCKET_ENDPOINT(state,socket);
        __atomic_store_n(&socket->tcp_unstarted,0,__ATOMIC_RELAXED);
        if (socket->nodelay) tcp_nagle_disable(socket->tcp);
    }
#endif
    error = tcp_connect(socket->tcp, &remote, address->port, tcp_connected);
    if (error==ERR_OK) {
        SOCKET_ENDPOINT(state,socket);
        if (generation) *generation=socket->disconnects;
        socket->pending_error=0;
        socket->connecting=1;
    }
#if BOAROS_USER_SMP
    /* Port selection and SYN submission are complete. Route the reply to
     * the connection owner before the default input path can receive it. */
    if (error==ERR_OK && !socket->tcp->boaros_loopback && tcp_promote(socket,&old_status)) {
        kernel_socket_protocol_leave(&old_status);
        return -KERNEL_EINPROGRESS;
    }
#endif
    if (error == ERR_OK) service_inline(&old_status);
    int status = socket->error ? socket->error : socket->connected ? 0 : -KERNEL_EINPROGRESS;
    kernel_socket_protocol_leave(&old_status);
    if (error != ERR_OK) return error == ERR_USE ? -KERNEL_EADDRNOTAVAIL : lwip_error(error);
    return nonblocking && status ? -KERNEL_EINPROGRESS : status;
}

int kernel_socket_connect(struct kernel_socket *socket,
                          const struct kernel_socket_address *address, int nonblocking)
{
    return kernel_socket_connect_tracked(socket,address,nonblocking,NULL);
}

static int connection_result_locked(struct kernel_socket *socket)
{
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX)return socket->connected?0:-KERNEL_ECONNREFUSED;
    return socket->error ? socket->error : socket->connected ? 0 : -KERNEL_EINPROGRESS;
}

int kernel_socket_connection_result(struct kernel_socket *socket)
{
    KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
    return connection_result_locked(socket);
}

#if BOAROS_USER_SMP
/* Once the owner has published the child, accepting it no longer touches
 * TCP state. Only an in-flight reset needs to finish under the shard lock. */
static int tcp_accept_shard(struct kernel_socket *listener,struct kernel_socket **accepted)
{
    for (;;) {
        SOCKET_ENDPOINT(state,listener);
        if (network_is_stopping()) return -KERNEL_EIO;
        if (!listener->listening) return -KERNEL_EINVAL;
        struct socket_pending *entry=listener->pending_head;
        if (!entry || entry->child->pending_handoff) return -KERNEL_EAGAIN;
        struct kernel_socket *child=entry->child;
        unsigned cpu=tcp_socket_cpu(child);
        if (!cpu || !child->pending_ready) return 0;
        if (!__atomic_exchange_n(&child->listener,NULL,__ATOMIC_ACQ_REL)) {
            socket_state_release(&state);
            struct kernel_socket_protocol_scope shard;
            (void)tcp_owner_lock(&shard,tcp_owner_at(cpu),0);
            kernel_socket_protocol_leave(&shard);
            continue;
        }
        listener->pending_head=entry->next;
        if (!listener->pending_head) listener->pending_tail=NULL;
        tcp_pending_remove(child,listener);
        socket_state_release(&state);
        *accepted=child;
        kernel_heap_release(listener->heap,entry);
        return 0;
    }
}
#endif

int kernel_socket_accept(struct kernel_socket *socket,
                         struct kernel_socket **owner, struct kernel_open_file_description *file)
{
    struct socket_pending *entry;
    struct kernel_socket_protocol_scope old_status;
    if (owner == 0 || *owner != 0) return -KERNEL_EINVAL;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        KERNEL_LOCK_SCOPE(gc);rights_acquire(&gc);
        SOCKET_STATE(state);
        if(!socket->listening)return -KERNEL_EINVAL;
        entry=socket->pending_head;
        if(!entry)return -KERNEL_EAGAIN;
        socket->pending_head=entry->next;if(!socket->pending_head)socket->pending_tail=NULL;
        if(!socket->pending_live)__builtin_trap();
        socket->pending_live--;
        entry->child->gc_file=file;
        entry->child->listener=NULL;entry->child->pending_ready=0;*owner=entry->child;
        wake_socket(socket);socket_state_release(&state);kernel_heap_release(socket->heap,entry);return 0;
    }
#if BOAROS_USER_SMP
retry:
    if (boaros_lwip_parallel_enabled() && !socket->netns_tag) {
        int result=tcp_accept_shard(socket,owner);
        if (result || *owner) return result;
    }
#endif
    int assisted=!socket->netns_tag && tcp_control_local(&old_status,1);
    if (!assisted) kernel_socket_protocol_enter(&old_status);
    if (network_is_stopping()) {
        kernel_socket_protocol_leave(&old_status);return -KERNEL_EIO;
    }
    if (!socket->listening) { kernel_socket_protocol_leave(&old_status); return -KERNEL_EINVAL; }
    for (;;) {
        SOCKET_ENDPOINT(state,socket);
        entry=socket->pending_head;
        if (!entry) {
            socket_state_release(&state);
            /* Accept a completed handshake before doing unrelated work.
             * With no queued child, the caller can still advance input once. */
            if (!assisted) {
                assisted=1;
                service_inline(&old_status);
                continue;
            }
            kernel_socket_protocol_leave(&old_status);return -KERNEL_EAGAIN;
        }
#if BOAROS_USER_SMP
        if (entry->child->pending_handoff || (entry->child->pending_ready && tcp_socket_cpu(entry->child))) {
            socket_state_release(&state);
            kernel_socket_protocol_leave(&old_status);
            goto retry;
        }
#endif
        socket->pending_head=entry->next;
        if (!socket->pending_head) socket->pending_tail=NULL;
        if (entry->child->pending_ready) {
            tcp_pending_remove(entry->child,socket);
            entry->child->listener=NULL;
            break;
        }
        socket_state_release(&state);
        kernel_socket_destroy(entry->child);
        kernel_heap_release(socket->heap,entry);
    }
    tcp_backlog_accepted(entry->child->tcp);
#if BOAROS_USER_SMP
    (void)tcp_promote(entry->child,&old_status);
#endif
    *owner = entry->child;
    kernel_socket_protocol_leave(&old_status);
    kernel_heap_release(socket->heap, entry);
    return 0;
}

int kernel_socket_accept_check(struct kernel_socket *socket)
{
    if (!socket_connection_oriented(socket)) return -KERNEL_EOPNOTSUPP;
    KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
    return socket->listening ? 0 : -KERNEL_EINVAL;
}

static int socket_receive_empty(const struct kernel_socket *, int);
static uint32_t socket_poll_locked(struct kernel_socket *, uint32_t);

static int socket_receive_ready_locked(const struct kernel_socket *socket)
{
    return socket->read_request == 0 &&
        (socket->listening || socket->packets_head != 0 ||
         socket_receive_empty(socket, 0) != -KERNEL_EAGAIN);
}

#if BOAROS_USER_SMP
static void tcp_owner_receive_before_wait(struct socket_tcp_owner *owner);
#endif

static void socket_receive_before_wait(struct kernel_socket *socket)
{
    struct kernel_socket_protocol_scope scope;
    if (!protocol_enter(&scope, 1, 1)) return;
    if (scope.outer && !network_is_stopping() && network_receive_inline) {
        for (unsigned batch = 0; batch < 4; batch++) {
            if (network_receive_inline(network_context) < KERNEL_NETWORK_RECEIVE_BATCH) break;
            SOCKET_ENDPOINT(state,socket);
            if (tcp_admission_capacity_locked(socket) || socket->pending_error || socket->write_closed)
                break;
        }
    }
    kernel_socket_protocol_leave(&scope);
}

static enum kernel_scheduler_status datagram_reader_wait(struct kernel_socket *socket,
    uint64_t target_ns, uint32_t flags, struct kernel_wait_token *token)
{
    uint32_t input = KERNEL_POLLIN | KERNEL_POLLRDNORM;
    uint32_t mask = input | KERNEL_POLLERR | KERNEL_POLLHUP;
    /* Peeks and poll observe readiness without consuming a record. Close,
     * errors and changes to more than one direction still reach everyone. */
    if (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX && !(flags & KERNEL_SOCKET_MSG_PEEK))
        return kernel_wait_prepare_consumer(&socket->wait, target_ns, mask, input, token);
    return kernel_wait_prepare_poll(&socket->wait, target_ns, mask, token);
}

static int socket_wait_ready(struct kernel_socket *socket, uint32_t events,
    uint64_t target_ns, uint32_t flags, struct kernel_socket_read_request *request,
    const uint64_t *connecting)
{
    uint64_t deadline = 0;
    int timed = target_ns == 0;
    int assisted = 0;
    for (;;) {
        SOCKET_ENDPOINT(state,socket);
        int ready=0;
        if (connecting) {
            /* A disconnect can be followed by another handshake before the
             * original waiter runs. Check identity and result under one lock. */
            if (socket->disconnects!=*connecting) return -KERNEL_EPIPE;
            int result=connection_result_locked(socket);
            if (result!=-KERNEL_EINPROGRESS) return result;
            if (network_is_stopping()) return -KERNEL_EIO;
        } else ready = events == KERNEL_POLLIN && !socket->listening
            ? socket_receive_ready_locked(socket)
            : socket_poll_locked(socket, events | KERNEL_POLLERR | KERNEL_POLLHUP) != 0;
        if (request && request->peek_offset) {
            /* Already peeked bytes are still POLLIN, but cannot satisfy this
             * continuation. A consuming reader invalidates the peek cursor. */
            ready = !socket->read_request &&
                (socket->receive_sequence != request->peek_sequence ||
                 socket->rx_bytes > request->peek_offset ||
                 socket_receive_empty(socket, 0) != -KERNEL_EAGAIN);
        }
        if (ready) return (events & KERNEL_POLLOUT) ? kernel_socket_unix_wait_error(socket) : 0;
        if (flags & KERNEL_SOCKET_MSG_DONTWAIT) return -KERNEL_EAGAIN;
        if (!timed) {
            enum kernel_time_status status = kernel_time_deadline_from_monotonic(target_ns, &deadline);
            if (status != KERNEL_TIME_STATUS_OK)
                return status == KERNEL_TIME_STATUS_DEADLINE_PASSED ? -KERNEL_EAGAIN : -KERNEL_EIO;
            timed = 1;
        }
#if BOAROS_USER_SMP
        unsigned cpu=tcp_socket_cpu(socket);
        if (!assisted && cpu && (events != KERNEL_POLLIN || !socket->read_request)) {
            struct socket_tcp_owner *owner=tcp_owner_at(cpu);
            /* A hint only. The consumer rechecks the ring under ingress. */
            if (__atomic_load_n(&owner->count,__ATOMIC_RELAXED)) {
                assisted=1;
                socket_state_release(&state);
                tcp_owner_receive_before_wait(owner);
                continue;
            }
        }
#endif
        /* On one CPU the writer can process queued acknowledgments before
         * registering to wait. Bound that work even if other flows keep
         * producing input; the worker owns any remainder. */
        if (!assisted && (events & KERNEL_POLLOUT) && kernel_socket_is_tcp(socket) &&
            !boaros_lwip_parallel_enabled()) {
            assisted = 1;
            socket_state_release(&state);
            socket_receive_before_wait(socket);
            continue;
        }
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
        uint32_t wait_mask = 0;
        if ((socket->type == SOCKET_DGRAM &&
             (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX || kernel_socket_is_udp(socket))) ||
            (kernel_socket_is_tcp(socket) && socket->connected)) {
            if (events == KERNEL_POLLIN)
                wait_mask = KERNEL_POLLIN | KERNEL_POLLRDNORM | KERNEL_POLLERR | KERNEL_POLLHUP;
            else if (events == KERNEL_POLLOUT)
                wait_mask = KERNEL_POLLOUT | KERNEL_POLLWRNORM | KERNEL_POLLWRBAND | KERNEL_POLLERR | KERNEL_POLLHUP;
        }
        enum kernel_scheduler_status prep = request && socket->type == SOCKET_DGRAM &&
            socket->domain == KERNEL_SOCKET_DOMAIN_UNIX
            ? datagram_reader_wait(socket, target_ns, flags, &token) : wait_mask
            ? kernel_wait_prepare_poll(&socket->wait, target_ns, wait_mask, &token)
            : kernel_wait_prepare(&socket->wait, deadline, 1, &token);
        if (prep != KERNEL_SCHEDULER_STATUS_OK)
            return -KERNEL_EIO;
        /* State cannot change before registration; notification may precede park. */
        uintptr_t interrupts = socket_state_unlock_wait(&state);
        enum kernel_scheduler_status status = kernel_wait_park_and_finish(&token, &reason);
        if (status && kernel_wait_finish(&token)) __builtin_trap();
        arch_interrupt_restore(interrupts);
        if (status != KERNEL_SCHEDULER_STATUS_OK) return -KERNEL_EIO;
        if (reason == KERNEL_WAIT_TIMEOUT && target_ns && kernel_time_monotonic_ns() >= target_ns)
            return -KERNEL_EAGAIN;
        if (reason == KERNEL_WAIT_SIGNALLED) {
            if (target_ns || (request && request->progressed)) return -KERNEL_EINTR;
            kernel_signal_note_syscall_restart(kernel_task_current());
            return -KERNEL_ERESTARTSYS;
        }
        /* The receive reservation will check readiness under this lock before
         * claiming data. An intervening reader can take it in either case. */
        if (reason == KERNEL_WAIT_WOKEN && request && !request->peek_offset &&
            (kernel_socket_is_udp(socket) || kernel_socket_is_tcp(socket) ||
             (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX &&
              (socket->type == SOCKET_STREAM || socket->type == SOCKET_DGRAM))))
            return 0;
    }
}

int kernel_socket_wait_ready(struct kernel_socket *socket, uint32_t events,
    uint64_t target_ns, uint32_t flags)
{
    return socket_wait_ready(socket, events, target_ns, flags, NULL, NULL);
}

int kernel_socket_wait_connected(struct kernel_socket *socket,uint64_t target_ns,uint64_t generation)
{
    return socket_wait_ready(socket,KERNEL_POLLOUT|KERNEL_POLLERR,target_ns,0,NULL,&generation);
}

int kernel_socket_wait_read(struct kernel_socket *socket,
    struct kernel_socket_read_request *request, uint64_t target_ns, uint32_t flags)
{
    return socket_wait_ready(socket, KERNEL_POLLIN, target_ns, flags, request, NULL);
}

/* 无队首数据时的状态；查询不消费错误，reservation入口负责交付。 */
static int socket_receive_empty(const struct kernel_socket *socket, int nonblocking)
{
    if (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX && socket_connection_oriented(socket) &&
        !socket->connected) return socket->type==SOCKET_SEQPACKET?-KERNEL_ENOTCONN:-KERNEL_EINVAL;
    if (socket->pending_error) return socket->pending_error;
    if (socket->udp_icmp_error) return -socket->udp_icmp_error;
    if (socket->domain == KERNEL_SOCKET_DOMAIN_INET && network_is_stopping()) return -KERNEL_EIO;
    if (kernel_socket_preserves_messages(socket) && !socket_connection_oriented(socket) &&
        socket->read_closed && nonblocking)
        return -KERNEL_EAGAIN;
    if (socket->read_closed ||
        (socket_connection_oriented(socket) && socket->peer_closed))
        return 0;
    if (socket->domain == KERNEL_SOCKET_DOMAIN_INET && socket->type == SOCKET_STREAM &&
        !socket->connected && !socket->connecting)
        return -KERNEL_ENOTCONN;
    return -KERNEL_EAGAIN;
}

int kernel_socket_receive_ready(struct kernel_socket *socket)
{
    SOCKET_ENDPOINT(saved,socket);
    return socket_receive_ready_locked(socket);
}

static uint32_t packet_available(const struct socket_packet *packet)
{
    return (packet->payload && !packet->length?packet->payload->tot_len:packet->length)-packet->consumed;
}

int kernel_socket_zcrx_receive(struct kernel_open_file_description **owner,
    struct kernel_io_uring_zcrx *area, uint32_t count, uint64_t *offset)
{
    struct kernel_socket *socket = kernel_open_file_socket(*owner);
    if (!socket) return -KERNEL_ENOTSOCK;
    if (!kernel_socket_is_tcp(socket)) return -KERNEL_EPROTONOSUPPORT;
    struct kernel_socket_read_request request = {0};
    int ready = kernel_socket_reserve_read(socket, kernel_task_current(), &request,
        owner, count, 1, NULL);
    if (ready <= 0) return ready;

    const struct socket_packet *packet = request.packet;
    const struct pbuf *segment = packet->payload;
    unsigned skip = packet->consumed;
    while (segment && skip >= segment->len) {
        skip -= segment->len;
        segment = segment->next;
    }
    unsigned take = segment ? segment->len - skip : 0;
    if (take > (unsigned)ready) take = (unsigned)ready;
    int result = take ? kernel_io_uring_zcrx_capture(area, segment, skip, take, offset) :
        -KERNEL_EXDEV;
    if (result) {
        kernel_socket_finish_read(&request, 1);
        return result == -KERNEL_EAGAIN ? -KERNEL_ENOBUFS : result;
    }
    request.bytes = request.completed_bytes = take;
    kernel_socket_finish_read(&request, 0);
    return (int)take;
}

static inline void udp_record_consumed_locked(struct kernel_socket *socket, uint32_t charge)
{
    if (socket->udp_recv_fixed) return;
    if (!socket->rx_bytes) {
        socket->udp_recv_consumed = 0;
        socket->rx_limit = UDP_RECEIVE_DEFAULT;
    } else if (socket->udp_recv_consumed < UDP_RECEIVE_DEFAULT)
        socket->udp_recv_consumed += charge;
}

static void udp_wire_put_payload(struct kernel_socket_read_request *request)
{
    struct pbuf *payload = request->packet;
    if (!payload) return;
    request->packet = NULL;
    kernel_network_virtio_rx_release_owned(payload);
    unsigned *state = &udp_wire_copies[request->udp_wire_cpu - 1].state;
    if (__atomic_fetch_sub(state, 1U, __ATOMIC_RELEASE) == (UDP_WIRE_DRAINING | 1U))
        socket_work_ready();
}

int kernel_socket_try_recv_udp_wire(struct kernel_socket *socket,
    struct kernel_open_file_description **pin_owner, struct kernel_mm *mm,
    uint64_t destination, uint32_t capacity, uint32_t flags,
    int (*output)(void *, const struct kernel_socket_address *), void *context, int64_t *result)
{
    if (!socket->udp) return 0;
    struct kernel_task *task = kernel_task_current();
    if (!task) return 0;
    struct kernel_socket_read_request request;
    struct kernel_socket_address address;
    uint32_t available;
    {
        KERNEL_IRQ_LOCK_SCOPE(state,&socket->endpoint_lock);
        if (network_is_stopping() || socket->udp_icmp_error || socket->pending_error)
            return 0;
        struct socket_packet *packet = socket->packets_head;
        if (socket->read_request || !packet) {
            if (!(flags & KERNEL_SOCKET_MSG_DONTWAIT) &&
                !(kernel_open_file_flags(*pin_owner) & KERNEL_FILES_O_NONBLOCK))
                return 0;
            *result = -KERNEL_EAGAIN;
            return 1;
        }
        /* On UP, leave the final queued packet for the regular reader so
         * empty_external_queue triggers inline NIC harvest without waking worker. */
        if ((!boaros_lwip_parallel_enabled() && !packet->next) ||
            packet->loopback || packet->consumed || packet->length || packet->control ||
            !packet->payload || socket->udp_spare_count >= KERNEL_NETWORK_RECEIVE_BATCH ||
            !kernel_network_virtio_rx_owned(packet->payload))
            return 0;
#if BOAROS_MAX_CPUS > 1
        unsigned cpu = kernel_cpu_current()->logical_id;
#else
        unsigned cpu = 0U;
#endif
        available = packet->payload->tot_len;
        uint32_t charge = available ? available : 1;
        request = (struct kernel_socket_read_request){.socket=socket,.task=task,
            .packet=packet->payload,.pin=*pin_owner,.pin_owner=pin_owner,.udp_wire_cpu=(uint8_t)(cpu+1)};
        if (kernel_task_socket_read_register(task, &request)) __builtin_trap();
        *pin_owner = NULL;
        __atomic_fetch_add(&udp_wire_copies[cpu].state,1U,__ATOMIC_RELAXED);
        if (output) address = packet->address;
        /* Dequeue owns the record even if the user copy faults. The task
         * holds the payload separately, so other readers can take the next
         * record and ingress can immediately reuse this queue node. */
        socket->packets_head = packet->next;
        if (!socket->packets_head) socket->packets_tail = NULL;
        if (socket->rx_bytes < charge) __builtin_trap();
        socket->rx_bytes -= charge;
        udp_record_consumed_locked(socket,charge);
        udp_recycle_locked(socket,packet);
    }
    uint32_t length = capacity < available ? capacity : available;
    size_t copied = 0;
    enum kernel_uaccess_status access = length ? kernel_copy_to_user(mm,destination,
        ((struct pbuf *)request.packet)->payload,length,&copied) : KERNEL_UACCESS_STATUS_OK;
    if ((access && access != KERNEL_UACCESS_STATUS_FAULT) || (!access && copied != length))
        __builtin_trap();
    udp_wire_put_payload(&request);
    int error = access ? -KERNEL_EFAULT : (output ? output(context,&address) : 0);
    *result = error ? (int64_t)error : (flags & KERNEL_SOCKET_MSG_TRUNC ? available : length);
    if (kernel_task_socket_read_clear(task,&request)) __builtin_trap();
    *pin_owner = request.pin;
    return 1;
}

int kernel_socket_try_recv_dgram(struct kernel_socket *socket,
    struct kernel_mm *mm, uint64_t user_buffer, uint32_t capacity,
    uint32_t flags, struct kernel_socket_address *peer,
    uint32_t *message_size, uint64_t *deadline, int *timeout_captured, int64_t *result)
{
    int is_unix = socket->domain == KERNEL_SOCKET_DOMAIN_UNIX && socket->type == SOCKET_DGRAM;
    int is_udp = socket->domain == KERNEL_SOCKET_DOMAIN_INET && socket->udp != NULL;
    if (!is_unix && !is_udp) return 0;
    if (is_unix && peer) return 0;

    enum { DGRAM_INLINE_COPY_MAX = 256U };
    unsigned char copy[DGRAM_INLINE_COPY_MAX];
    uint64_t target = *deadline;
    int nonblocking = (flags & KERNEL_SOCKET_MSG_DONTWAIT) != 0;

    for (;;) {
        struct socket_state_guard state __attribute__((cleanup(socket_state_release)));
        state.owner = 0;
        socket_state_acquire_lock(&state, socket_endpoint_lock(socket));
        if (is_udp && network_is_stopping()) return 0;
        if (socket->listening || socket->read_request ||
            socket->udp_icmp_error || socket->pending_error)
            return 0;
        struct socket_packet *packet = socket->packets_head;
        if (!packet) {
            int empty = socket_receive_empty(socket, nonblocking);
            if (empty != -KERNEL_EAGAIN || nonblocking) {
                *result = empty;
                return 1;
            }
            if (!*timeout_captured) {
                uint64_t timeout = kernel_socket_receive_timeout(socket);
                if (timeout) {
                    uint64_t now = kernel_time_monotonic_ns();
                    target = UINT64_MAX - now < timeout ? UINT64_MAX : now + timeout;
                }
                *deadline = target;
                *timeout_captured = 1;
            }
            struct kernel_wait_token token;
            enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
            enum kernel_scheduler_status prep = datagram_reader_wait(socket, target, flags, &token);
            if (prep != KERNEL_SCHEDULER_STATUS_OK) {
                *result = -KERNEL_EIO;
                return 1;
            }
            uintptr_t interrupts = socket_state_unlock_wait(&state);
            enum kernel_scheduler_status status = kernel_wait_park_and_finish(&token, &reason);
            if (status && kernel_wait_finish(&token)) __builtin_trap();
            arch_interrupt_restore(interrupts);
            if (status != KERNEL_SCHEDULER_STATUS_OK) {
                *result = -KERNEL_EIO;
                return 1;
            }
            if (reason == KERNEL_WAIT_TIMEOUT && target && kernel_time_monotonic_ns() >= target) {
                *result = -KERNEL_EAGAIN;
                return 1;
            }
            if (reason == KERNEL_WAIT_SIGNALLED) {
                if (target) {
                    *result = -KERNEL_EINTR;
                    return 1;
                }
                kernel_signal_note_syscall_restart(kernel_task_current());
                *result = -KERNEL_ERESTARTSYS;
                return 1;
            }
            continue;
        }
        if (packet->control || packet->consumed) return 0;
        uint32_t available = packet_available(packet);
        if (available > DGRAM_INLINE_COPY_MAX) return 0;
        if (packet->payload &&
            (!boaros_lwip_parallel_enabled() || !packet->loopback || packet->payload->next))
            return 0;

        uint32_t length = available < capacity ? available : capacity;
        size_t copied = 0;
        if (length) {
            const void *src = packet->payload
                ? (const void *)packet->payload->payload
                : (const void *)packet->data;
#if ARCH_UACCESS_NATIVE
            /* UDP owns only this endpoint. UNIX peers share the state lock,
             * so their user access belongs after unlock, including faults. */
            if (is_udp) copied = kernel_copy_to_user_nofault(mm, user_buffer, src, length);
#endif
            if (copied != length)
                __builtin_memcpy(copy, (const unsigned char *)src + copied, length - copied);
        }
        if (peer) *peer = packet->address;
        if (message_size) *message_size = available;

        socket->packets_head = packet->next;
        if (!socket->packets_head) socket->packets_tail = NULL;
        packet->next = NULL;
        uint32_t charge = available ? available : 1U;
        if (socket->rx_bytes < charge) __builtin_trap();
        socket->rx_bytes -= charge;

        struct kernel_socket *released_sender = NULL;
        struct pbuf *free_payload = NULL;
        if (is_unix) {
            if (!socket->unix_queued) __builtin_trap();
            int was_full = socket->unix_queued + socket->unix_reserved > 10U;
            socket->unix_queued--;
            struct kernel_socket *sender = packet->unix_sender;
            released_sender = unix_uncharge_locked(packet);
            if (sender && !released_sender && unix_stream_keep_spare(sender, packet))
                packet = NULL;
            if (was_full)
                unix_stream_ready(socket, KERNEL_POLLOUT | KERNEL_POLLWRNORM);
            if (socket->packets_head)
                unix_stream_ready(socket, KERNEL_POLLIN | KERNEL_POLLRDNORM);
        } else {
            udp_record_consumed_locked(socket, charge);
            free_payload = packet->payload;
            if (packet->loopback == SOCKET_PACKET_LOOPBACK_INLINE) {
                if (socket->udp_inline_spare_count < UDP_INLINE_SPARE_LIMIT) {
                    udp_inline_recycle_locked(socket, packet);
                    packet = NULL;
                }
            } else if (socket->udp_spare_count < KERNEL_NETWORK_RECEIVE_BATCH) {
                udp_recycle_locked(socket, packet);
                packet = NULL;
            }
            if (socket->packets_head)
                socket_state_notify_event(state.owner, &socket->wait,
                    KERNEL_POLLIN | KERNEL_POLLRDNORM);
        }
        socket_state_release(&state);
        if (released_sender) unix_storage_free(released_sender);
        if (free_payload) {
            pbuf_free(free_payload);
            receive_capacity();
        }
        if (packet) {
            kernel_heap_release(socket->heap, packet);
            receive_capacity();
        }
        if (copied != length) {
            size_t rest = 0;
            enum kernel_uaccess_status access = kernel_copy_to_user(mm,
                user_buffer + copied, copy, length - copied, &rest);
            if (access == KERNEL_UACCESS_STATUS_FAULT) {
                *result = -KERNEL_EFAULT;
                return 1;
            }
            if (access != KERNEL_UACCESS_STATUS_OK || copied + rest != length) __builtin_trap();
        }
        *result = (int64_t)length;
        return 1;
    }
}

static int unix_credentials_equal(const struct kernel_socket_control *a,
    const struct kernel_socket_control *b)
{
    if (!a || !a->has_credentials) return !b || !b->has_credentials;
    return b && b->has_credentials && a->pid==b->pid && a->uid==b->uid && a->gid==b->gid;
}

int kernel_socket_reserve_read(struct kernel_socket *socket,
                              struct kernel_task *task,
                              struct kernel_socket_read_request *request,
                              struct kernel_open_file_description **pin_owner,
                              uint32_t capacity, int nonblocking, struct kernel_socket_message *message)
{
    struct socket_packet *packet;
    uint32_t length = 0;
    /* acquire只检查lock并随后填满guard；无UNIX图边不清零未使用的锁记录。 */
    struct kernel_lock_guard gc __attribute__((cleanup(kernel_lock_scope_release)));gc.lock=0;
    struct socket_state_guard old_status __attribute__((cleanup(socket_state_release)));
    old_status.owner=0;
    if (request == 0 || request->socket != 0 ||
        pin_owner == 0 || *pin_owner == 0 ||
        (BOAROS_LOCK_DEBUG && kernel_open_file_socket(*pin_owner) != socket))
        __builtin_trap();
retry:
    socket_state_acquire_lock(&old_status,socket_endpoint_lock(socket));
    if(socket->domain==KERNEL_SOCKET_DOMAIN_INET && network_is_stopping())return -KERNEL_EIO;
    if (socket->listening) {
        return socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && socket->type==SOCKET_STREAM?-KERNEL_EINVAL:-KERNEL_ENOTCONN;
    }
    if (socket->udp_icmp_error) {
        int result=-socket->udp_icmp_error;
        socket->udp_icmp_error=0;
        return result;
    }
    if (socket->read_request != 0) {
        if(message && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && socket->type==SOCKET_STREAM && socket->connected)
            message->receive_state=KERNEL_SOCKET_RECEIVE_STREAM_EMPTY;
        return -KERNEL_EAGAIN;
    }
    int continuing_peek = request->waitall && message &&
        (message->flags & KERNEL_SOCKET_MSG_PEEK);
    if (!continuing_peek || socket->receive_sequence != request->peek_sequence)
        request->peek_offset = 0;
    request->peek_sequence = socket->receive_sequence;
    packet = socket->packets_head;
    if (packet == 0 || (continuing_peek && request->peek_offset == socket->rx_bytes)) {
        if(message && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && socket->type==SOCKET_STREAM && socket->connected)
            message->receive_state=KERNEL_SOCKET_RECEIVE_STREAM_EMPTY;
        int result = socket_receive_empty(socket, nonblocking);
        if(message && !result && socket->type==SOCKET_SEQPACKET)message->receive_state=KERNEL_SOCKET_RECEIVE_EOF;
        if (socket->pending_error && (!request->progressed || request->unix_waitall))
            socket->pending_error = 0;
        return result;
    }
    /* UNIX recv(0)仍检查队首控制消息；INET保留原来的空范围处理。 */
    if (capacity == 0U && socket->type == SOCKET_STREAM && socket->domain!=KERNEL_SOCKET_DOMAIN_UNIX) {
        return 0;
    }
    if (capacity > (uint32_t)__INT_MAX__) capacity = __INT_MAX__;
    int datagram = kernel_socket_preserves_messages(socket);
    uint32_t available = datagram ? packet_available(packet) : socket->rx_bytes;
    if (continuing_peek) available -= request->peek_offset;
    struct socket_packet *control_packet=packet;
    uint32_t control_offset=0;
    int unix_check_credentials=0, unix_boundary=0;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && socket->type==SOCKET_STREAM) {
        available=0;
        struct kernel_socket_control *first=packet->control;
        if (request->unix_check_credentials && !unix_credentials_equal(message->control,first))
            return 0; /* A progressed WAITALL leaves the next sender's bytes queued. */
        unix_check_credentials=socket->passcred || request->unix_check_credentials;
        for(struct socket_packet *p=packet;p && available<capacity;p=p->next) {
            struct kernel_socket_control *c=p->control;
            if(p!=packet && unix_check_credentials && !unix_credentials_equal(first,c)) {
                unix_boundary=1;
                break;
            }
            uint32_t offset=available;available+=packet_available(p);
            if(c && c->count) {
                control_packet=p;control_offset=offset;unix_boundary=1;
                break;
            }
        }
    }
    struct kernel_socket_control *source=control_packet->control;
    unsigned rights=source && source->unix_count;
    if(rights && !gc.lock) {
        socket_state_release(&old_status);rights_acquire(&gc);goto retry;
    }
    length = available < capacity ? available : capacity;
    request->rights=rights;
    request->peek_control=NULL;
    request->message=message;
    if(message && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX)
        message->receive_state=KERNEL_SOCKET_RECEIVE_RECORD;
    if (message && socket->ipv4_control && packet->ipv4_present) {
        message->ipv4_flags=socket->ipv4_control;
        message->ipv4=(struct kernel_socket_ipv4_pktinfo){
            .ifindex=packet->ipv4_ifindex, .local=packet->ipv4_local,
            .destination=packet->ipv4_destination,
        };
        message->ipv4_ttl=packet->ipv4_ttl;
    }
    request->socket = socket;
    request->task = task;
    request->packet = packet;
    request->bytes = length;
    request->completed_bytes = 0;
    request->datagram = datagram;
    request->pin = *pin_owner;
    request->pin_owner = pin_owner;
    *pin_owner = 0;
    if (task != 0 &&
        kernel_task_socket_read_register(task, request) != KERNEL_TASK_STATUS_OK)
        __builtin_trap();
    socket->read_request = request;
    if(source) {
        socket_state_release(&old_status);
        struct kernel_socket_control *copy=NULL;
        int peek=message && (message->flags&KERNEL_SOCKET_MSG_PEEK);
        int preserve=!request->datagram && source->count && source->has_credentials &&
            length>=control_offset && length-control_offset<packet_available(control_packet);
        int error=0;
        int capture=message && source->has_credentials &&
            (!request->unix_waitall || (unix_check_credentials && !request->unix_check_credentials));
        if(peek || capture || preserve)
            error=control_clone(source,&copy,peek);
        if(error) {
            socket_state_acquire_lock(&old_status,socket_endpoint_lock(socket));socket->read_request=NULL;wake_socket(socket);
            if(task && kernel_task_socket_read_clear(task,request)!=KERNEL_TASK_STATUS_OK)__builtin_trap();
            *pin_owner=request->pin;request->pin=NULL;request->socket=NULL;return error;
        }
        request->peek_control=copy;
    }
    if (request->unix_waitall) {
        request->unix_check_credentials=unix_check_credentials;
        request->unix_control_boundary=unix_boundary;
    }
    return (int)length;
}

void kernel_socket_read_info(const struct kernel_socket_read_request *request,
                             struct kernel_socket_address *address, uint32_t *length)
{
    const struct socket_packet *packet = request->packet;
    if (request->socket == 0 || packet == 0) __builtin_trap();
    if (address != 0) {
        if(request->socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
            /* The packet's sender reference retains its current stable name,
             * including a bind after send and logical close before receive. */
            SOCKET_STATE(state);
            if(!packet->unix_sender)__builtin_trap();
            if(packet->unix_sender->unix_name)unix_export_locked(packet->unix_sender->unix_name,address);
            else *address=(struct kernel_socket_address){0};
        } else *address=packet->address;
    }
    if (length != 0) *length = packet_available(packet);
}

void kernel_socket_copy_read(const struct kernel_socket_read_request *request,
                             uint32_t offset, void *buffer, uint32_t length)
{
    const struct socket_packet *packet = request->packet;
    if (request->socket == 0 || request->socket->read_request != request ||
        offset > request->bytes || length > request->bytes - offset)
        __builtin_trap();
    offset += request->peek_offset;
    unsigned char *destination = buffer;
    while (length) {
        if (!packet) __builtin_trap();
        uint32_t available = packet_available(packet);
        if (offset >= available) { offset -= available; packet = packet->next; continue; }
        uint32_t take = available - offset < length ? available - offset : length;
        if (packet->payload) {
            if (pbuf_copy_partial(packet->payload, destination, (u16_t)take,
                                  packet->consumed + offset) != take) __builtin_trap();
        } else __builtin_memcpy(destination, packet->data + packet->consumed + offset, take);
        destination += take; length -= take; offset = 0; if(length)packet = packet->next;
    }
}

int kernel_socket_read_user(struct kernel_socket_read_request *request,
    struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor)
{
    const struct socket_packet *packet = request->packet;
    if (!request->socket || request->socket->read_request != request || !packet)
        __builtin_trap();
    uint32_t remaining = request->bytes, skip = request->peek_offset;
    while (skip && packet && skip >= packet_available(packet)) {
        skip -= packet_available(packet); packet = packet->next;
    }
    struct kernel_uaccess_write_cursor pages = {0};
    int result = 0;
    request->completed_bytes = 0;
    /* bytes固定本次借用的队列前缀；后来追加的packet不扩充本次用户复制。 */
    while (remaining) {
        if (!packet) __builtin_trap();
        uint32_t take = packet_available(packet) - skip;
        if (take > remaining) take = remaining;
        const struct pbuf *part = packet->payload;
        int coalesced = part && part->boaros_tcp_coalesced;
        uint32_t offset = packet->consumed + skip, pending = take, good_prefix = 0;
        skip = 0;
        while (pending) {
            const void *source;
            size_t length = pending, copied = 0;
            if (part) {
                while (offset >= part->len) {
                    offset -= part->len; part = part->next;
                    if (!part) __builtin_trap();
                }
                if (length > (size_t)(part->len - offset)) length = part->len - offset;
                source = (const unsigned char *)part->payload + offset;
            } else {
                if (packet->payload) __builtin_trap();
                source = packet->data + offset;
            }
            enum kernel_uaccess_status status = kernel_copy_to_user_iov_cursor(mm, cursor, &pages, source, length, &copied);
            if (status == KERNEL_UACCESS_STATUS_FAULT) { result = -KERNEL_EFAULT; goto out; }
            if (status || copied != length) __builtin_trap();
            pending -= (uint32_t)length; offset += (uint32_t)length;
            if (coalesced && offset == part->len) {
                request->completed_bytes += (uint32_t)length;
                good_prefix += (uint32_t)length;
            }
        }
        /* A TCP train still has one pbuf per wire segment. Keep exactly the
         * completed prefix if a later segment faults. */
        request->completed_bytes += take - good_prefix;
        remaining -= take; if(remaining)packet = packet->next;
    }
out:
    kernel_uaccess_write_cursor_finish(&pages);
    return result;
}

uint32_t kernel_socket_finish_read(struct kernel_socket_read_request *request, int user_fault)
{
    struct kernel_socket *socket = request->socket;
    if (!socket || socket->read_request != request || socket->packets_head != request->packet ||
        request->completed_bytes > request->bytes ||
        (!request->datagram && !request->bytes && socket->domain!=KERNEL_SOCKET_DOMAIN_UNIX)) __builtin_trap();
    struct kernel_lock_guard gc __attribute__((cleanup(kernel_lock_scope_release)));gc.lock=0;
    if(request->rights)rights_acquire(&gc);
    struct kernel_socket_message *message=request->message;
    int unix_stream=socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && !request->datagram;
    int zero_stream=unix_stream && !request->bytes && !user_fault;
    if(message && unix_stream)message->receive_state=user_fault?
        KERNEL_SOCKET_RECEIVE_STREAM_FAULT:KERNEL_SOCKET_RECEIVE_RECORD;
    int peek=message && (message->flags&KERNEL_SOCKET_MSG_PEEK);
    struct kernel_socket_control *received=request->peek_control,*discard_control=NULL;
    request->peek_control=NULL;
    uint32_t bytes = user_fault && !request->datagram ? request->completed_bytes : request->bytes;
    uint32_t remaining = bytes, charge = bytes;
    struct socket_packet *retired = 0, *tail = 0;
#if BOAROS_USER_SMP
    int loan_returned = 0;
#endif
    struct kernel_socket *released_sender = NULL;
    if (request->datagram) {
        charge = packet_available(socket->packets_head);
        if (!charge) charge = 1;
    }
    /* The reservation owns this fixed prefix. Find its boundary with IRQs on;
     * an appender may change only the final next link, read below at detach. */
    struct socket_packet *packet = socket->packets_head;
    uint32_t partial = 0;
    uint32_t stream_packets = 0;
    uint64_t stream_charge = 0;
    while (!peek && (remaining || request->datagram || zero_stream)) {
        if (!packet) __builtin_trap();
        uint32_t available = packet_available(packet);
        uint32_t take = remaining < available ? remaining : available;
        if((take || request->datagram || zero_stream) && packet->control && packet->control->count) {
            struct kernel_socket_control *c=packet->control;control_unqueue(c);
            packet->control=received;received=c;
        }
        if (request->datagram || take == available) {
            tail = packet;
            if (unix_stream) {
                stream_packets++;
                stream_charge+=packet->send_charge;
            }
        }
        else { partial = take; break; }
        remaining -= take;
        if (request->datagram || !remaining) break;
        packet = packet->next;
    }
    if(peek)charge=0;
    /* Release this state before disposing of detached controls and packets. */
    struct socket_state_guard scope;
    scope.owner = NULL;
    socket_state_acquire_lock(&scope, socket_endpoint_lock(socket));
    if (tail) {
        retired = socket->packets_head;
        socket->packets_head = tail->next;
        tail->next = 0;
        if (!socket->packets_head) socket->packets_tail = 0;
    }
    if (partial) packet->consumed += partial;
    if (socket->rx_bytes < charge) __builtin_trap();
    socket->rx_bytes -= charge;
    if (kernel_socket_is_tcp(socket)) socket->receive_sequence += charge;
    if (!peek && request->datagram && (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK ||
        socket->domain==KERNEL_SOCKET_DOMAIN_PACKET)) {
        uint32_t memory=packet_charge(retired->length);
        if(socket->record_memory<memory)__builtin_trap();
        socket->record_memory-=memory;
    }
    int unix_dgram_was_full = 0;
    if(!peek && request->datagram && socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        if(!socket->unix_queued)__builtin_trap();
        unix_dgram_was_full = socket->unix_queued + socket->unix_reserved > 10U;
        socket->unix_queued--;
        /* 单个报文出队与其发送额度/源名引用一起提交；对象实际销毁仍在锁外。 */
        struct kernel_socket *sender = retired->unix_sender;
        released_sender=unix_uncharge_locked(retired);
        if (socket->type == SOCKET_DGRAM && sender && !released_sender &&
            unix_stream_keep_spare(sender, retired))
            retired = NULL;
    }
    int stream_credited=0;
    if (stream_packets) {
        /* A stream's retired prefix has one immutable sender. Keep per-packet
         * delivery when that sender has asynchronous signal subscribers. */
        struct kernel_socket *sender=retired->unix_sender;
        if (stream_packets==1 || !kernel_wait_queue_registrations(&sender->async_events)) {
            released_sender=unix_uncharge_amount_locked(sender,stream_packets,stream_charge);
            stream_credited=1;
            if (stream_packets == 1 && unix_stream_keep_spare(sender, retired))
                retired = NULL;
        }
    }
    if (socket->domain == KERNEL_SOCKET_DOMAIN_INET) {
        int needs_reap=!socket->receive_credit && !socket->retired_head;
        int has_udp_return=retired && socket->udp;
        int udp_loopback=has_udp_return && retired->loopback;
#if BOAROS_USER_SMP
        uint32_t old_credit = socket->receive_credit;
#endif
        if (socket->receive_credit > UINT32_MAX - bytes) __builtin_trap();
        if (!peek && !request->datagram) socket->receive_credit += bytes;
        int parallel = boaros_lwip_parallel_enabled();
        int empty_external_queue = request->datagram && !socket->packets_head &&
            retired && !retired->loopback;
#if BOAROS_USER_SMP
        int release_owned_loan = parallel && has_udp_return && !udp_loopback &&
            kernel_network_virtio_rx_owned(retired->payload);
        if (release_owned_loan) empty_external_queue = 0;
#endif
        if (retired && retired->payload && (empty_external_queue ||
            (!parallel && !(has_udp_return && !udp_loopback &&
                kernel_network_virtio_rx_owned(retired->payload))))) {
            if (socket->retired_tail) socket->retired_tail->next = retired;
            else socket->retired_head = retired;
            socket->retired_tail = tail;
            /* Small loopback payloads stay charged to the protocol heap
             * until the reader returns a bounded prefix under one scope. */
            if (!parallel && udp_loopback &&
                !retired->payload->next && retired->payload->tot_len <= UDP_INLINE_COPY_LIMIT &&
                socket->packets_head && (needs_reap || socket->udp_retire_pending) &&
                ++socket->udp_retire_pending < UDP_RETIRE_BATCH) {
                needs_reap=0;
            } else if (socket->udp_retire_pending) {
                socket->udp_retire_pending=0;
                needs_reap=1;
            }
            retired = 0;
        }
#if BOAROS_USER_SMP
        bool tcp = kernel_socket_is_tcp(socket);
        unsigned tcp_cpu = parallel && tcp ? tcp_socket_cpu(socket) : 0;
        if (tcp_cpu && !socket->tcp_loopback) {
            uint32_t threshold = socket->rx_limit / 4U;
            if (threshold > 8192U) threshold = 8192U;
            if (!threshold) threshold = 1U;
            /* A drained input queue has no later reader to return credit. */
            needs_reap = !peek && bytes && (!socket->packets_head ||
                socket->receive_retry ||
                (old_credit < threshold && socket->receive_credit >= threshold));
        }
        /* A loopback window update can also drive the peer's queued sends.
         * While more bytes are readable, let the shard process that work
         * in parallel with the next read. A drained queue still gets the
         * inline attempt before the reader may have to sleep. */
        bool try_tcp_retire = needs_reap && tcp_cpu && socket->receive_credit &&
            (!socket->tcp_loopback || !socket->packets_head) &&
            !socket->receive_retry && !network_is_stopping() && !kernel_io_context_inline()->locks;
#endif
        /* On SMP TCP, return consumed payload buffers (and recycle packet
         * descriptors) before sending window updates so pools are refilled
         * before the peer can transmit new segments. */
#if BOAROS_USER_SMP
        if (retired && parallel && tcp) {
            struct pbuf *payloads[TCP_PACKET_SPARE_LIMIT];
            unsigned count = 0;
            unsigned limit = packet_spare_limit(socket);
            while (retired && count < TCP_PACKET_SPARE_LIMIT &&
                   socket->udp_spare_count < limit) {
                struct socket_packet *p = retired;
                retired = p->next;
                payloads[count++] = p->payload;
                udp_recycle_locked(socket, p);
            }
            struct socket_packet *rest = retired;
            retired = NULL;
            socket_state_release(&scope);
            for (unsigned i = 0; i < count; i++)
                if (payloads[i]) pbuf_free(payloads[i]);
            if (rest) release_inet_packets(socket, rest);
            else if (count) receive_capacity();
            /* Retire credit in the same unlocked interval as the payload.
             * The active read request still pins the socket for both. */
            if (try_tcp_retire) {
                if (try_retire_tcp_smp(socket)) needs_reap = 0;
                try_tcp_retire = false;
            }
            socket_state_acquire_lock(&scope, socket_endpoint_lock(socket));
        }
#endif
        /* Only consumption owns work here. tcp_recved sends its own window
         * update; a peek, failed copy or zero-byte read creates no credit. */
        if (needs_reap && (socket->receive_credit || socket->retired_head)) {
            if ((has_udp_return || kernel_socket_is_tcp(socket)) && !parallel &&
                !socket->receive_retry && !network_is_stopping() &&
                !kernel_io_context_inline()->locks) {
                /* Splice still holds its pipe write lease here. Leave the
                 * credit and NIC work to the existing protocol owner. */
                int need_input = !udp_loopback && !socket->tcp_loopback && !socket->packets_head && !socket->peer_closed &&
                    !socket->read_closed && !socket->pending_error;
                socket_state_release(&scope);
                int done = try_retire_received(socket, need_input);
                socket_state_acquire_lock(&scope,socket_endpoint_lock(socket));
                if (done) needs_reap = 0;
            }
#if BOAROS_USER_SMP
            else if (try_tcp_retire) {
                socket_state_release(&scope);
                int done = try_retire_tcp_smp(socket);
                socket_state_acquire_lock(&scope, socket_endpoint_lock(socket));
                if (done) needs_reap = 0;
            }
#endif
            if (needs_reap && (socket->receive_credit || socket->retired_head)) {
                /* Publish the first retirement before clearing the request. Stop
                 * drains both under the endpoint lock; callbacks must see neither lock. */
                KERNEL_IRQ_LOCK_SCOPE(work,&socket_state_lock);
                unsigned flags=SOCKET_WORK_REAP | (socket->receive_retry?SOCKET_WORK_RECEIVE:0);
                socket_schedule_locked(socket,flags,scope.owner);
            }
        }
        if (retired) {
            if (socket->udp && retired->loopback == SOCKET_PACKET_LOOPBACK_INLINE) {
                if (socket->udp_inline_spare_count < UDP_INLINE_SPARE_LIMIT) {
                    udp_inline_recycle_locked(socket, retired);
                    retired = NULL;
                } else {
                    struct socket_packet *drop = retired;
                    retired = NULL;
                    socket_state_release(&scope);
                    kernel_heap_release(socket->heap, drop);
                    socket_state_acquire_lock(&scope, socket_endpoint_lock(socket));
                }
            }
        }
        if (retired) {
            /* During a UDP burst the reader returns buffers while more
             * datagrams are queued. Keep the request visible to network stop
             * until the underlying buffers have actually returned. */
            struct pbuf *reuse_payload=NULL;
            if (socket->udp && socket->udp_spare_count<KERNEL_NETWORK_RECEIVE_BATCH) {
                reuse_payload=retired->payload;
                udp_recycle_locked(socket,retired);
                retired=NULL;
            }
            /* The endpoint ranks before the device lock. A quiet return
             * publishes no wait callbacks while the endpoint is held. */
#if BOAROS_USER_SMP
            loan_returned = reuse_payload && release_owned_loan &&
                kernel_network_virtio_rx_release_owned_quiet(reuse_payload);
            if (!loan_returned)
#endif
            {
                socket_state_release(&scope);
                if (reuse_payload) {
#if BOAROS_USER_SMP
                    if (release_owned_loan) kernel_network_virtio_rx_release_owned(reuse_payload);
                    else
#endif
                        pbuf_free(reuse_payload);
                    receive_capacity();
                } else release_inet_packets(socket,retired);
                socket_state_acquire_lock(&scope,socket_endpoint_lock(socket));
            }
            retired=NULL;
        }
    }
    socket->read_request = 0;
    if (request->task && kernel_task_socket_read_clear(request->task, request) != KERNEL_TASK_STATUS_OK)
        __builtin_trap();
    if (*request->pin_owner || !request->pin) __builtin_trap();
    *request->pin_owner = request->pin;
    request->pin = 0;
    request->socket = 0;
    if (kernel_socket_is_tcp(socket) && !network_is_stopping()) {
        /* Releasing a read reservation only makes input visible again. */
        if (socket_receive_empty(socket,0)!=-KERNEL_EAGAIN)
            socket_state_notify_event(scope.owner,&socket->wait,
                KERNEL_POLLIN | KERNEL_POLLRDNORM | KERNEL_POLLERR | KERNEL_POLLHUP);
        else if (socket->packets_head)
            socket_state_notify_event(scope.owner,&socket->wait,KERNEL_POLLIN | KERNEL_POLLRDNORM);
    } else if (kernel_socket_is_udp(socket)) {
        udp_record_consumed_locked(socket,charge);
        uint32_t events = 0;
        if (socket->packets_head || socket->read_closed) events |= KERNEL_POLLIN | KERNEL_POLLRDNORM;
        if (socket->pending_error || socket->udp_icmp_error ||
            (socket->udp_errors && socket->udp_errors->head) || network_is_stopping()) events |= KERNEL_POLLERR;
        if (events) socket_state_notify_event(scope.owner,&socket->wait,events);
    } else if (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX &&
               (unix_stream || socket->type == SOCKET_DGRAM)) {
        if (socket_receive_empty(socket,0)!=-KERNEL_EAGAIN) wake_socket(socket);
        else {
            if (unix_dgram_was_full) unix_stream_ready(socket,KERNEL_POLLOUT|KERNEL_POLLWRNORM);
            if (socket->packets_head) unix_stream_ready(socket,KERNEL_POLLIN|KERNEL_POLLRDNORM);
        }
    } else wake_socket(socket);
    uint32_t delivered = user_fault && request->datagram ? 0 : bytes;
    if (request->waitall && delivered) {
        request->progressed = 1;
        if (peek) request->peek_offset += delivered;
    }
    socket_state_release(&scope);
#if BOAROS_USER_SMP
    if (loan_returned) receive_capacity();
#endif
    /* STREAM在载荷actor失败前已经捕获凭据；零字节recv也可接收rights。 */
    if(received && (!message || (!unix_stream &&
        ((user_fault && (peek || request->datagram || !bytes)) || (!bytes && !request->datagram))))) {
        discard_control=received;received=NULL;
    }
    if (message && (!request->unix_waitall || received)) {
        if (message->control) {
            /* A later packet replaces saved credentials only when delivering
             * rights, or when preserving a partially consumed rights packet. */
            if (!request->unix_waitall || discard_control || message->control->count)
                __builtin_trap();
            discard_control=message->control;
        }
        message->control=received;
    }
    /* The consumed-prefix walk detached every rights owner before retirement. */
    kernel_lock_scope_release(&gc);
    if(discard_control)kernel_socket_control_release(&discard_control);
    if(released_sender)unix_storage_free(released_sender);
    int freed = retired != 0;
    while (retired) {
        struct socket_packet *next = retired->next;
        if (!stream_credited) unix_uncharge(retired);
        if(retired->control)kernel_socket_control_release(&retired->control);
        kernel_heap_release(socket->heap, retired);
        retired = next;
    }
    if (freed) receive_capacity();
    return delivered;
}

void kernel_socket_abort_read(struct kernel_socket_read_request *request)
{
    struct kernel_socket *socket;
    struct kernel_open_file_description *pin;
    if (request == 0 || request->socket == 0) __builtin_trap();
    if (request->udp_wire_cpu) {
        udp_wire_put_payload(request);
        if (kernel_task_socket_read_clear(request->task,request) ||
            kernel_open_file_release(&request->pin)) __builtin_trap();
        return;
    }
    socket = request->socket;
    SOCKET_ENDPOINT(old_status,socket);
    if (socket->read_request != request ||
        socket->packets_head != request->packet ||
        (request->task != 0 &&
         kernel_task_socket_read_clear(request->task, request) !=
             KERNEL_TASK_STATUS_OK)) __builtin_trap();
    socket->read_request = 0;
    pin = request->pin;
    if (pin == 0 || *request->pin_owner != 0) __builtin_trap();
    request->pin = 0;
    request->socket = 0;
    wake_socket(socket);
    socket_state_release(&old_status);
    struct kernel_socket_control *control=request->peek_control;request->peek_control=NULL;
    kernel_socket_control_release(&control);
    if (kernel_open_file_release(&pin) != KERNEL_OPEN_FILE_STATUS_OK)
        __builtin_trap();
}

enum {
    SOCKET_WRITE_ACCEPTED=1U, SOCKET_WRITE_DEFERRED=2U,
    SOCKET_WRITE_LOOPBACK_INLINE=4U, SOCKET_WRITE_RECEIVER_BACKLOG=8U,
};
enum socket_protocol_operation { SOCKET_PROTOCOL_STREAM, SOCKET_PROTOCOL_DATAGRAM_PREPARE,
    SOCKET_PROTOCOL_DATAGRAM_SEND, SOCKET_PROTOCOL_DATAGRAM_CANCEL,
    SOCKET_PROTOCOL_DISPOSE, SOCKET_PROTOCOL_FLUSH };
static int protocol_request(struct kernel_socket_write_request *,enum socket_protocol_operation);
static int datagram_send_owned(struct kernel_socket_write_request *, int caller_only);

static void socket_link_active_write(struct kernel_socket_write_request *request)
{
    struct kernel_socket *socket=request->socket;
    request->active_next=socket->active_writes;request->active_previous=&socket->active_writes;
    if(request->active_next)request->active_next->active_previous=&request->active_next;
    socket->active_writes=request;
}

static void socket_write_start(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner,struct kernel_socket *socket)
{
    *request=(struct kernel_socket_write_request){.socket=socket,
        .task=kernel_task_current(),.pin=*pin_owner,.pin_owner=pin_owner};
    *pin_owner=0;
    if(request->task && kernel_task_socket_write_register(request->task,request)!=KERNEL_TASK_STATUS_OK)__builtin_trap();
}
static void socket_write_begin_locked(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner,struct kernel_socket *socket)
{
    socket_write_start(request,pin_owner,socket);
    socket_link_active_write(request);
}
static void socket_unlink_active_write(struct kernel_socket_write_request *request)
{
    if(request->queued || !request->active_previous || *request->active_previous!=request)__builtin_trap();
    *request->active_previous=request->active_next;
    if(request->active_next)request->active_next->active_previous=request->active_previous;
    request->active_next=0;request->active_previous=0;
    if(request->task && kernel_task_socket_write_clear(request->task,request)!=KERNEL_TASK_STATUS_OK)__builtin_trap();
}
static struct kernel_socket *socket_write_end_locked(struct kernel_socket_write_request *request)
{
    socket_unlink_active_write(request);
    struct kernel_socket *destination=request->unix_destination;
    request->unix_destination=NULL;
    int release=destination && unix_put_locked(destination);
    /* 请求摘除不改变正常就绪状态；停止网络才等待活动链归还。
     * OFD pin仍保证最后关闭晚于本请求解除登记。 */
    if(request->socket->domain==KERNEL_SOCKET_DOMAIN_INET && network_is_stopping())wake_socket(request->socket);
    return release?destination:NULL;
}
static void socket_write_end(struct kernel_socket_write_request *request)
{
    SOCKET_ENDPOINT(state,request->socket);
    struct kernel_socket *released=socket_write_end_locked(request);
    socket_state_release(&state);
    if(released)unix_storage_free(released);
}
static void tcp_flush_output(struct kernel_socket *socket);

#if BOAROS_USER_SMP
static void discard_tcp_prepared(struct kernel_socket_write_request *request)
{
    struct tcp_seg *segments=request->tcp_prepared;
    request->tcp_prepared=0;
    request->tcp_prepare_size=0;
    request->tcp_prepare_failed=0;
    if (segments) tcp_segs_free(segments);
}
#endif

static void free_write_packet(struct kernel_socket_write_request *request)
{
    if (request->protocol_payload) {
        if (boaros_lwip_parallel_enabled()) {
            pbuf_free(request->protocol_payload);request->protocol_payload=NULL;
        } else if(protocol_request(request,SOCKET_PROTOCOL_DISPOSE))__builtin_trap();
    }
    struct socket_packet *packet = request->packet;
    if (!packet) return;
    kernel_heap_release(request->socket->heap, packet);
    request->packet = 0;
    receive_capacity();
}
static void clear_write_request(struct kernel_socket_write_request *request)
{
#if BOAROS_USER_SMP
    discard_tcp_prepared(request);
#endif
    free_write_packet(request);
#if BOAROS_USER_SMP
    if (request->udp_output_owned) udp4_end_output(request);
#endif
    if(request->unix_receive_reserved) {
        SOCKET_STATE(state);
        if(!request->unix_destination->unix_reserved)__builtin_trap();
        request->unix_destination->unix_reserved--;request->unix_receive_reserved=0;
        if(!request->unix_destination->destroying)wake_socket(request->unix_destination);
    }
    if(request->socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        if(request->reserved) {
            SOCKET_STATE(state);
            if(request->socket->tx_reserved<request->reserved)__builtin_trap();
            request->socket->tx_reserved-=request->reserved;request->reserved=0;
            /* UNIX reservations charge sender memory, not TCP tx_budget.
             * Return that credit before notifying writers and pollers. */
            unix_stream_ready(request->socket,KERNEL_POLLOUT|KERNEL_POLLWRNORM|KERNEL_POLLWRBAND);
            if (unix_writable(request->socket)) socket_async(request->socket,KERNEL_ASYNC_POLL_OUT);
        }
    }else kernel_socket_stream_cancel(request);
    if(request->progressed & SOCKET_WRITE_DEFERRED)
        (void)protocol_request(request,SOCKET_PROTOCOL_FLUSH);
    socket_write_end(request);
    if(request->automatic_control)kernel_socket_control_release(&request->automatic_control);
}
void kernel_socket_abort_write(struct kernel_socket_write_request *request)
{
    clear_write_request(request);
    struct kernel_open_file_description *pin = request->pin;
    request->pin = 0;
    if (kernel_open_file_release(&pin) != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
}

static void netlink_cookie_finish(struct kernel_netlink_cookie **owner,unsigned reason)
{
    if(!owner || !*owner)return;
    struct kernel_netlink_cookie *cookie=*owner;*owner=NULL;
    if(cookie->token.task) {
        if(cookie->token.task==kernel_wait_current_task()) {
            if(kernel_wait_finish(&cookie->token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        } else {
            /* Forced exit drains the task's token before aborting I/O. The
             * reaper must not finish a token belonging to another task. */
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            struct kernel_wait_record *record=kernel_wait_record_of(cookie->token.task);
            if(kernel_wait_record_phase(record)!=KERNEL_WAIT_FINISHED || record->nodes || kernel_wait_record_borrows(record))__builtin_trap();
            cookie->token=(struct kernel_wait_token){0};
        }
    }
    if(cookie->pin && kernel_open_file_release(&cookie->pin)!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
    struct kernel_socket *socket=cookie->socket;
    if(socket) {
        SOCKET_ENDPOINT(state,socket);
        int publish=cookie->reserved && reason && !socket->destroying;
        if(publish) {
            cookie->packet->data[NETLINK_COOKIE_SIZE-1]=(unsigned char)reason;
            packet_publish(socket,cookie->packet,NETLINK_COOKIE_SIZE);
            cookie->packet=NULL;
        } else if(cookie->reserved) {
            uint32_t charge=packet_charge(NETLINK_COOKIE_SIZE);
            if(socket->record_memory<charge)__builtin_trap();
            socket->record_memory-=charge;
            if(!socket->destroying)wake_socket(socket);
        }
        int release=netlink_put_locked(socket);
        socket_state_release(&state);
        if(cookie->packet)kernel_heap_release(socket->heap,cookie->packet);
        if(release)netlink_storage_free(socket);
    }
    kernel_heap_release(cookie->heap,cookie);
}
int kernel_socket_mqueue_cookie_prepare(struct kernel_task *task,int64_t fd,
    const unsigned char bytes[NETLINK_COOKIE_SIZE],struct kernel_netlink_cookie **owner)
{
    if(!owner || *owner || !bytes)__builtin_trap();
    struct kernel_files *files=NULL;
    enum kernel_task_status task_status=kernel_task_files_borrow(task,&files);
    if(task_status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE)return -KERNEL_EBADF;
    if(task_status!=KERNEL_TASK_STATUS_OK)__builtin_trap();
    for(;;) {
        struct kernel_netlink_cookie *cookie=NULL;
        enum kernel_heap_status allocated=kernel_heap_allocate_zeroed(files->heap,1,sizeof(*cookie),(void **)&cookie);
        if(allocated!=KERNEL_HEAP_STATUS_OK) {
            if(allocated!=KERNEL_HEAP_STATUS_EMPTY)__builtin_trap();
            return -KERNEL_ENOMEM;
        }
        cookie->heap=files->heap;*owner=cookie;
        int64_t result;
        if(kernel_files_pin(files,fd,&cookie->pin,&result)!=KERNEL_FILES_STATUS_OK)__builtin_trap();
        if(result) {netlink_cookie_finish(owner,0);return (int)result;}
        struct kernel_socket *socket=kernel_open_file_socket(cookie->pin);
        if(!socket || socket->domain!=KERNEL_SOCKET_DOMAIN_NETLINK) {
            result=socket?-KERNEL_EINVAL:-KERNEL_ENOTSOCK;
            netlink_cookie_finish(owner,0);return (int)result;
        }
        {
            SOCKET_ENDPOINT(state,socket);
            if(socket->netlink_references==UINT32_MAX)__builtin_trap();
            socket->netlink_references++;cookie->socket=socket;
        }
        allocated=kernel_heap_allocate_zeroed(socket->heap,1,
            sizeof(struct socket_packet)+NETLINK_COOKIE_SIZE,(void **)&cookie->packet);
        if(allocated!=KERNEL_HEAP_STATUS_OK) {
            if(allocated!=KERNEL_HEAP_STATUS_EMPTY)__builtin_trap();
            netlink_cookie_finish(owner,0);return -KERNEL_ENOMEM;
        }
        cookie->packet->length=NETLINK_COOKIE_SIZE;
        cookie->packet->address.family=KERNEL_SOCKET_AF_NETLINK;
        __builtin_memcpy(cookie->packet->data,bytes,NETLINK_COOKIE_SIZE);
        /* A quota wait must not keep the last OFD alive: close revokes the
         * endpoint, while this cookie keeps only its storage alive. */
        if(kernel_open_file_release(&cookie->pin)!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
        SOCKET_ENDPOINT(state,socket);
        if(socket->destroying) {
            socket_state_release(&state);netlink_cookie_finish(owner,0);continue;
        }
        uint32_t charge=packet_charge(NETLINK_COOKIE_SIZE);
        if(!socket->record_memory || (charge<=socket->rx_limit &&
            socket->record_memory<=socket->rx_limit-charge)) {
            socket->record_memory+=charge;cookie->reserved=1;return 0;
        }
        if(kernel_wait_prepare(&socket->wait,0,1,&cookie->token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        uintptr_t interrupts=socket_state_unlock_wait(&state);
        enum kernel_wait_wake_reason reason=KERNEL_WAIT_WOKEN;
        result=kernel_wait_park(&cookie->token,&reason)==KERNEL_SCHEDULER_STATUS_OK?0:-KERNEL_EIO;
        if(kernel_wait_finish(&cookie->token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        arch_interrupt_restore(interrupts);
        netlink_cookie_finish(owner,0);
        if(result)return (int)result;
        if(reason==KERNEL_WAIT_SIGNALLED)return -KERNEL_ERESTARTSYS;
        /* Lookup again after wake: a closed or reused descriptor is observable. */
    }
}
void kernel_socket_mqueue_cookie_send(struct kernel_netlink_cookie **owner,unsigned reason)
{
    if(reason!=1 && reason!=2)__builtin_trap();
    netlink_cookie_finish(owner,reason);
}
void kernel_socket_mqueue_cookie_cancel(struct kernel_netlink_cookie **owner)
{ netlink_cookie_finish(owner,0); }
static int unix_peer_failure(struct kernel_socket *socket)
{
    if(socket->write_closed)return -KERNEL_EPIPE;
    if(socket->type==SOCKET_DGRAM && !socket->peer && socket->peer_closed) {
        if(socket->connected) {socket->connected=0;return -KERNEL_ECONNREFUSED;}
        return -KERNEL_ENOTCONN;
    }
    return socket->type==SOCKET_DGRAM?-KERNEL_ENOTCONN:-KERNEL_EPIPE;
}
int kernel_socket_unix_wait_error(struct kernel_socket *socket)
{
    if (socket->domain!=KERNEL_SOCKET_DOMAIN_UNIX) return 0;
    SOCKET_STATE(irq);
    int error=socket->pending_error;
    if(error)socket->pending_error=0;
    socket_state_release(&irq);return error;
}
/* Called under the same endpoint lock as the failed admission. A named
 * destination can fill without ever becoming the sender's connected peer.
 * Watch the actual constraint and also observe shutdown of the other end. */
static int unix_defer_send(struct kernel_socket_write_request *request,
    struct kernel_socket_message *message, struct kernel_socket *full)
{
    struct kernel_socket_send_wait *wait=message ? message->deferred : NULL;
    if (wait && wait->space) {
        struct kernel_socket *sender=request->socket, *peer=request->unix_destination;
        unix_get_locked(peer);
        wait->peer=peer;
        wait->space->readiness_mask=KERNEL_POLLOUT|KERNEL_POLLWRNORM|KERNEL_POLLERR|KERNEL_POLLHUP;
        kernel_wait_queue_add(&full->wait, wait->space);
        if (peer!=sender) {
            wait->shutdown->readiness_mask=KERNEL_POLLERR|KERNEL_POLLHUP;
            kernel_wait_queue_add(full==peer ? &sender->wait : &peer->wait, wait->shutdown);
        }
    }
    return -KERNEL_EAGAIN;
}

void kernel_socket_finish_send_wait(struct kernel_socket_send_wait *wait)
{
    if (!wait->peer) return;
    if (kernel_wait_node_remove_sync(wait->space) || kernel_wait_node_remove_sync(wait->shutdown))
        __builtin_trap();
    unix_put(wait->peer);
    wait->peer=NULL;
}

static int unix_reserve_packet(struct kernel_socket_write_request *request,
    struct socket_state_guard *state,uint32_t count,uint32_t flags,int *credentials,
    struct kernel_socket_message *message)
{
    uint64_t deadline=0;
    int waiting=0;
    for(;;) {
        struct kernel_socket *sender=request->socket,*peer=request->unix_destination;
        if(sender->write_closed)return -KERNEL_EPIPE;
        if(!peer || peer->destroying)
            return sender->type==SOCKET_DGRAM?-KERNEL_ECONNREFUSED:-KERNEL_EPIPE;
        if(!kernel_socket_preserves_messages(sender) && peer->read_closed)return -KERNEL_EPIPE;
        if(sender->unix_memory+sender->tx_reserved<sender->tx_limit) {
            request->reserved=packet_charge(count);
            if(sender->tx_reserved>UINT32_MAX-request->reserved)__builtin_trap();
            sender->tx_reserved+=request->reserved;
            /* 同一接纳快照读取两端选项；真实凭据仍在锁外、载荷复制前取得。 */
            *credentials=sender->passcred || peer->passcred || peer->listener!=NULL;
            return 0;
        }
        if (peer->read_closed) return -KERNEL_EPIPE;
        if(flags&KERNEL_SOCKET_MSG_DONTWAIT)return unix_defer_send(request,message,sender);
        if(!waiting) {
            deadline=unix_deadline(sender);
            waiting=1;
        }
        int result=unix_wait_queue(sender,deadline,flags,NULL);
        if(result)return result;
        socket_state_acquire(state);
    }
}
/* Sender memory is reserved before copying. Receiver queue admission follows
 * filtering: a dropped datagram succeeds even when the peer queue is full. */
static int unix_admit_receive(struct kernel_socket_write_request *request,
    struct socket_state_guard *state,struct kernel_socket_message *message)
{
    uint64_t deadline=0;
    int waiting=0;
    for(;;) {
        struct kernel_socket *sender=request->socket,*peer=request->unix_destination;
        if(sender->write_closed)return -KERNEL_EPIPE;
        if(peer->destroying)return sender->type==SOCKET_DGRAM?-KERNEL_ECONNREFUSED:-KERNEL_EPIPE;
        if(peer->read_closed)return -KERNEL_EPIPE;
        if(sender->type==SOCKET_DGRAM && peer->peer && peer->peer!=sender)return -KERNEL_EPERM;
        if(!unix_queue_full(sender,peer))return 0;
        if(request->flags&KERNEL_SOCKET_MSG_DONTWAIT)return unix_defer_send(request,message,peer);
        if(!waiting) {
            deadline=unix_deadline(sender);
            waiting=1;
        }
        int result=unix_wait_queue(peer,deadline,request->flags,NULL);
        if(result)return result;
        socket_state_acquire(state);
    }
}
/* Publication has no user access. Keep its state guard off the stack while
 * a payload copy may recurse through an ELF/page-cache/block read fault. */
static int unix_filter_read(void *object,int64_t offset,void *buffer,uint32_t length)
{
    struct socket_packet *packet=object;
    if(offset<0 || (uint64_t)offset+length>packet->length)return -1;
    __builtin_memcpy(buffer,packet->data+offset,length);return 0;
}

static void unix_queue_packet(struct kernel_socket *sender,struct kernel_socket *peer,
    struct socket_packet *packet,uint32_t charge)
{
    unix_publish_owner(sender,packet,charge);
    if(peer->packets_tail)peer->packets_tail->next=packet;else peer->packets_head=packet;
    peer->packets_tail=packet;
    uint32_t payload=packet->length ? packet->length : 1U;
    if(peer->rx_bytes>UINT32_MAX-payload)__builtin_trap();
#if BOAROS_MAX_CPUS == 1
    bool handoff = !peer->rx_bytes && charge<=UNIX_STREAM_SPARE_MAX;
#endif
    peer->rx_bytes+=payload;
    if (peer->type==SOCKET_STREAM || peer->type==SOCKET_DGRAM) {
#if BOAROS_MAX_CPUS == 1
        struct kernel_wait_notification *notification = socket_state_notify_event(
            socket_state_owner(&socket_state_lock), &peer->wait, KERNEL_POLLIN|KERNEL_POLLRDNORM);
        /* An empty receive queue gained one small packet. The scheduler
         * may run its direct waiter if that thread is already owed CPU time. */
        if (handoff && notification && notification->direct == KERNEL_WAIT_DELIVERY_DIRECT)
            notification->direct = KERNEL_WAIT_DELIVERY_HANDOFF;
#else
        unix_stream_ready(peer,KERNEL_POLLIN|KERNEL_POLLRDNORM);
#endif
    } else wake_socket(peer);
    if (__builtin_expect(kernel_wait_queue_registrations(&peer->async_events) != 0, 0))
        socket_async(peer,KERNEL_ASYNC_POLL_IN);
}

static int unix_commit_packet_locked(
    struct kernel_socket_write_request *request,uint32_t count,struct kernel_socket_control **control)
{
    struct kernel_socket *peer=request->unix_destination;
    struct socket_packet *packet=request->packet;
    uint32_t charge=request->reserved;
    if(!charge || request->socket->tx_reserved<charge)__builtin_trap();
    request->socket->tx_reserved-=charge;request->reserved=0;
    if(kernel_socket_preserves_messages(request->socket))peer->unix_queued++;
    if(*control) {
        packet->control=*control;*control=NULL;
        if(packet->control->count)control_queue(packet->control,peer,packet);
    }
    unix_queue_packet(request->socket,peer,packet,charge);
    request->packet=NULL;
    if(socket_write_end_locked(request))__builtin_trap();
    return (int)count;
}

static __attribute__((noinline)) int unix_publish_packet(
    struct kernel_socket_write_request *request,uint32_t count,struct kernel_socket_control **control,
    struct kernel_socket_message *message)
{
    struct kernel_lock_guard gc __attribute__((cleanup(kernel_lock_scope_release)));gc.lock=0;
    int result=0;
    if(*control && (*control)->unix_count)rights_acquire(&gc);
    SOCKET_STATE(endpoint);
    result=control_limit(*control,message);if(result)return result;
    struct kernel_socket *peer=request->unix_destination;
    if(!peer || peer->destroying || request->socket->write_closed || peer->read_closed) {
        result=request->socket->type==SOCKET_DGRAM && peer && peer->destroying?-KERNEL_ECONNREFUSED:-KERNEL_EPIPE;
    } else if(request->socket->type==SOCKET_DGRAM && peer->peer && peer->peer!=request->socket) {
        result=-KERNEL_EPERM;
    } else {
        if(kernel_socket_preserves_messages(request->socket)) {
            if(!request->unix_receive_reserved || !peer->unix_reserved)__builtin_trap();
            peer->unix_reserved--;request->unix_receive_reserved=0;
        }
        return unix_commit_packet_locked(request,count,control);
    }
    return result;
}

static __attribute__((noinline)) int unix_stream_send_spare(struct kernel_socket *socket,
    struct kernel_mm *mm,struct kernel_uaccess_iov_cursor *cursor,const void *buffer,
    uint32_t count,unsigned index)
{
    struct socket_packet *packet;
    {
        KERNEL_IRQ_SCOPE(irq);
        struct socket_packet **slot=&socket->unix_stream_spares[index];
        packet=__atomic_exchange_n(slot,NULL,__ATOMIC_ACQUIRE);
        if (!packet) return 0;
        size_t copied=count;
        uint32_t charge=packet_charge(count);
        /* The counted spare is now private. An access fault can be resolved by
         * the regular writer after returning the spare to this sender. */
        if (buffer) __builtin_memcpy(packet->data,buffer,count);
        else {
#if ARCH_UACCESS_NATIVE
            copied=kernel_copy_from_user_nofault(mm,packet->data,
                cursor->iov[0].base+cursor->offset,count);
#else
            (void)mm;(void)cursor;
            copied=0;
#endif
        }
        packet->next=NULL;
        packet->payload=NULL;
        packet->length=count;
        packet->consumed=0;
        packet->loopback=0;
        packet->ipv4_present=0;
        packet->control=NULL;
        SOCKET_STATE(state);
        struct kernel_socket *peer=socket->peer;
        int dgram = socket->type == SOCKET_DGRAM;
        int ok = copied==count && peer && !peer->destroying && !peer->read_closed && !socket->write_closed &&
            !socket->passcred && !peer->passcred && !peer->listener &&
            socket->unix_memory+socket->tx_reserved<socket->tx_limit;
        if (ok) {
            if (dgram) ok = !peer->filter && count <= socket->tx_limit - 32U &&
                (!peer->peer || peer->peer == socket) && !unix_queue_full(socket, peer);
            else ok = charge <= socket->tx_limit / 2U;
        }
        if (ok) {
            unix_stream_spare_count--;
            if (dgram) peer->unix_queued++;
            unix_queue_packet(socket,peer,packet,charge);
            if (!buffer) cursor->offset+=count;
            return (int)count;
        }
        if (!__atomic_load_n(slot,__ATOMIC_RELAXED)) {
            __atomic_store_n(slot,packet,__ATOMIC_RELEASE);
            return 0;
        }
        unix_stream_spare_count--;
    }
    kernel_heap_release(socket->heap,packet);
    receive_capacity();
    return 0;
}

/* The route and broadcast permission precede the IP header length and any
 * user payload access. Recheck under protocol ownership before transmission. */
static int raw_hdrincl_check_size(uint64_t length, const struct netif *route)
{
    if (route->mtu && length > route->mtu) return -KERNEL_EMSGSIZE;
    return length < IP_HLEN ? -KERNEL_EINVAL : 0;
}

static __attribute__((noinline)) int raw_ipv4_prepare(
    struct kernel_socket_write_request *request, ip_addr_t *remote)
{
    struct kernel_socket *socket = request->socket;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    if (!request->destination) {
        if (!(socket->raw->flags & RAW_FLAGS_CONNECTED)) {
            kernel_socket_protocol_leave(&scope);
            return -KERNEL_EDESTADDRREQ;
        }
        ip_addr_copy(*remote, socket->raw->remote_ip);
        /* A concurrent reconnect during user copy cannot retarget this send. */
        address_export(socket, remote, 0, &request->inet_destination);
        request->destination = &request->inet_destination;
    }
    const struct kernel_socket_ipv4_pktinfo *pktinfo = request->ipv4_pktinfo;
    ip_addr_t specific_source;
    if (pktinfo) ip_addr_set_ip4_u32_val(specific_source, pktinfo->local);
    struct netif *route;
    const ip_addr_t *source;
    int result = socket_ip_route(socket, remote, &route, &source,
        pktinfo ? &specific_source : NULL, pktinfo ? (uint32_t)pktinfo->ifindex : 0);
    if (!result) {
        if (request->flags & SOCKET_RAW_HDRINCL)
            result=raw_hdrincl_check_size(request->payload_size,route);
        else if (socket_ipv4_oversize(route,remote,socket->raw->boaros_ipv4_mtu_discover,
                                      request->payload_size+IP_HLEN))
            result=-KERNEL_EMSGSIZE;
    }
    kernel_socket_protocol_leave(&scope);
    return result;
}

static int datagram_prepare_payload(struct kernel_socket_write_request *request)
{
    struct kernel_socket *socket=request->socket;
    ip_addr_t remote;
    if(request->destination) {
        int error;
        { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));error=address_import(socket,request->destination,&remote,SOCKET_ADDRESS_SEND); }
        if(error)return error;
        /* Hold the admitted address independently of later socket option
         * changes and of the syscall's temporary name snapshot. */
        request->inet_destination.family=IP_IS_V6(&remote)?KERNEL_SOCKET_AF_INET6:KERNEL_SOCKET_AF_INET;
        if(IP_IS_V6(&remote)) {
            __builtin_memcpy(request->inet_destination.bytes,ip_2_ip6(&remote)->addr,16);
            request->inet_destination.scope=ip6_addr_zone(ip_2_ip6(&remote));
        } else __builtin_memcpy(request->inet_destination.bytes,&ip_2_ip4(&remote)->addr,4);
    }
    pbuf_layer layer = PBUF_TRANSPORT;
    if (socket->raw) {
        layer = PBUF_IP;
        int hdrincl=!!(request->flags & SOCKET_RAW_HDRINCL);
        if (hdrincl || socket_ipv4_strict_pmtu(__atomic_load_n(&socket->ipv4_mtu_discover,__ATOMIC_RELAXED))) {
            int error = raw_ipv4_prepare(request, &remote);
            if (error) return error;
            if (hdrincl) layer = PBUF_LINK;
        }
    }
    request->protocol_payload=pbuf_alloc(layer,(u16_t)request->payload_size,PBUF_RAM);
    return request->protocol_payload?0:-KERNEL_ENOMEM;
}

static int prepare_inet_payload(struct kernel_socket_write_request *request)
{
    int result = boaros_lwip_parallel_enabled()
        ? (network_is_stopping() ? -KERNEL_EIO : datagram_prepare_payload(request))
        : protocol_request(request, SOCKET_PROTOCOL_DATAGRAM_PREPARE);
    if (result == -KERNEL_ENOMEM && kernel_socket_is_udp(request->socket) &&
        udp_has_pending(request->socket))
        (void)protocol_request(request, SOCKET_PROTOCOL_DATAGRAM_CANCEL);
    return result;
}

/* Admission consumes borrowed UNIX names before a payload copy can fault.
 * Only the request, final payload and INET address remain live afterwards. */
int kernel_socket_packet_prepare(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner,uint64_t count,uint32_t flags,
    const struct kernel_socket_address *destination,int kernel_source,
    struct kernel_socket_message *message)
{
    if(!request || !pin_owner || !*pin_owner)__builtin_trap();
    struct kernel_socket *socket=kernel_open_file_socket(*pin_owner);
    if(socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) {
        if(destination) {
            uint32_t groups;__builtin_memcpy(&groups,destination->bytes,4);
            if(destination->family!=KERNEL_SOCKET_AF_NETLINK)return -KERNEL_EINVAL;
            if(destination->scope || groups)return -KERNEL_EPERM;
        }
        if(count>4096)return -KERNEL_EMSGSIZE;
        if(message && (message->control || message->credentials))return -KERNEL_EINVAL;
        int error=netlink_bind(socket,0,1);if(error)return error;
    }
    struct kernel_socket_address packet_destination={0};
    unsigned link_header=0;
    if (socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
        if (count > UINT16_MAX-PACKET_ETH_HEADER) return -KERNEL_EMSGSIZE;
        if (destination) {
            packet_destination=*destination;
            if ((unsigned)packet_destination.link_length+12U>packet_destination.link_size)
                return -KERNEL_EINVAL;
        } else {
            struct kernel_socket_protocol_scope protocol;
            kernel_socket_protocol_enter(&protocol);
            packet_destination.scope=socket->packet_index;
            packet_destination.port=socket->packet_protocol;
            kernel_socket_protocol_leave(&protocol);
        }
        if (socket->type==SOCKET_DGRAM) link_header=PACKET_ETH_HEADER;
        else if (count<PACKET_ETH_HEADER) return -KERNEL_EINVAL;
    }
    struct kernel_socket_control **control=message?&message->control:&request->automatic_control;
    int unix_spare = socket->domain == KERNEL_SOCKET_DOMAIN_UNIX &&
        (socket->type == SOCKET_STREAM || socket->type == SOCKET_DGRAM);
    int result=0,credentials=0;
    int hold_unix_peer=socket->domain==KERNEL_SOCKET_DOMAIN_UNIX &&
        !(destination && socket->type==SOCKET_DGRAM);
    {
        SOCKET_ENDPOINT(preflight,socket);
        int prepared=socket_prepare_send_locked(socket);if(prepared)return prepared;
        if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && socket->passcred && !socket->unix_name) {
            socket_state_release(&preflight);
            int error=unix_autobind_if_needed(socket);if(error)return error;
            socket_state_acquire_lock(&preflight,socket_endpoint_lock(socket));
        }
        if(socket->type==SOCKET_STREAM) {
            if(socket->domain!=KERNEL_SOCKET_DOMAIN_UNIX)__builtin_trap();
            int error=(!socket->peer || socket->write_closed || socket->peer->read_closed)?unix_peer_failure(socket):0;
            if(error)return error;
            if(!count)return 0;
            /* 连同实际packet头限制分配，避免载荷只差数个字节却占双倍buddy块。 */
            uint32_t limit=socket->tx_limit/2U;if(limit>32768U)limit=32768U;
            limit-=(uint32_t)sizeof(struct socket_packet);
            if(count>limit)count=limit;
        } else {
            int missing_destination=socket->domain==KERNEL_SOCKET_DOMAIN_INET && !destination &&
                !socket->connected && !udp_has_pending(socket);
            if(kernel_source && missing_destination && count<=UINT16_MAX)return -KERNEL_EDESTADDRREQ;
            if (count>UDP_MAX_PAYLOAD && count<=UINT16_MAX && !missing_destination &&
                (socket->udp_errors || socket->udp_icmp_error)) {
                socket_state_release(&preflight);
                return socket_udp_send_error(socket,count,destination,message);
            }
            uint32_t send_limit = socket->tx_limit;
            uint32_t maximum = send_limit - 32U;
            if (socket->domain == KERNEL_SOCKET_DOMAIN_INET) {
                maximum = UDP_MAX_PAYLOAD;
                if (socket->type == SOCKET_RAW) {
                    flags &= ~SOCKET_RAW_HDRINCL;
                    maximum = RAW_MAX_PAYLOAD;
                    if (socket->ipv4_hdrincl) {
                        flags |= SOCKET_RAW_HDRINCL;
                        maximum = send_limit = UINT16_MAX;
                    } else if (count <= UINT16_MAX && (flags & KERNEL_SOCKET_MSG_MORE))
                        return -KERNEL_EOPNOTSUPP;
                }
            }
            if (count > maximum || count > send_limit)
                return -KERNEL_EMSGSIZE;
            if(socket->write_closed)return -KERNEL_EPIPE;
            if(missing_destination)return -KERNEL_EDESTADDRREQ;
            if (socket->udp_icmp_error || (socket->udp && socket_ipv4_strict_pmtu(socket->ipv4_mtu_discover))) {
                socket_state_release(&preflight);
                int error=socket_udp_send_error(socket,count,destination,message);
                if (error) return error;
                socket_state_acquire_lock(&preflight,socket_endpoint_lock(socket));
            }
        }
        if(socket->domain==KERNEL_SOCKET_DOMAIN_INET) {
            /* The caller may reuse its import storage for this request. */
            struct kernel_socket_address inet_destination;
            if(destination)inet_destination=*destination;
            socket_write_begin_locked(request,pin_owner,socket);
            if(destination) {
                request->inet_destination=inet_destination;
                request->destination=&request->inet_destination;
            }
            request->payload_size=count;request->flags=flags;
            if (message && (message->ipv4_flags & KERNEL_SOCKET_IPV4_CONTROL_PKTINFO))
                request->ipv4_pktinfo=&message->ipv4;
        } else if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK || socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
            socket_write_begin_locked(request,pin_owner,socket);
            request->payload_size=count;request->flags=flags;
            if (socket->domain==KERNEL_SOCKET_DOMAIN_PACKET)
                request->inet_destination=packet_destination;
        } else if(hold_unix_peer) {
            /* Connected admission, peer borrowing and quota share this state. */
            socket_write_begin_locked(request,pin_owner,socket);
            if(socket->peer) {
                request->unix_destination=socket->peer;
                unix_get_locked(request->unix_destination);
            }
            request->payload_size=count;request->flags=flags;
            result=request->unix_destination?
                unix_reserve_packet(request,&preflight,(uint32_t)count,flags,&credentials,message):unix_peer_failure(socket);
            if (!result && unix_spare && request->reserved <= UNIX_STREAM_SPARE_MAX)
                request->packet = unix_stream_take_spare(socket, request->reserved);
        }
    }
    if(result)goto out;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX && !hold_unix_peer) {
        /* Resolve the borrowed name before request construction overwrites
         * import metadata. The outer OFD pin remains owned by the caller. */
        struct kernel_socket *peer=NULL;
        result=unix_lookup(socket,destination,&peer);if(result)return result;
        SOCKET_STATE(admission);
        socket_write_begin_locked(request,pin_owner,socket);
        request->unix_destination=peer;
        request->payload_size=count;request->flags=flags;
        result=unix_reserve_packet(request,&admission,(uint32_t)count,flags,&credentials,message);
        if(result)goto out;
    }
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        if(message && !*control && message->credentials) {
            result=control_clone(message->credentials,control,0);if(result)goto out;
        }
        if(*control || credentials) {result=control_prepare(socket,credentials,control);if(result)goto out;}
        if(message && *control && (*control)->has_credentials && !message->credentials) {
            result=control_clone(*control,&message->credentials,0);if(result)goto out;
        }
    }
    result=-KERNEL_ENOMEM;
    struct socket_packet *packet = 0;
    if (request->socket->domain == KERNEL_SOCKET_DOMAIN_INET) {
#if ARCH_UACCESS_NATIVE
        if (!kernel_source && count && count <= UDP_INLINE_COPY_LIMIT &&
            kernel_socket_is_udp(socket) && !(flags & KERNEL_SOCKET_MSG_MORE) &&
            !boaros_lwip_parallel_enabled() && !udp_has_pending(socket))
            return 0;
#endif
        result=prepare_inet_payload(request);
        if(result)goto out;
    } else {
        size_t size=sizeof(*packet)+(size_t)count+link_header;
        packet = request->packet;
        if (!packet) {
            KERNEL_NO_RECLAIM_IO;
            enum kernel_heap_status status;
            if (unix_spare) {
                if (size <= UNIX_STREAM_SPARE_MAX)
                    size = unix_stream_spare_index(size) ? UNIX_STREAM_SPARE_MAX : UNIX_STREAM_SPARE_MIN;
                status = kernel_heap_allocate(socket->heap, size, (void **)&packet);
            } else {
                status = kernel_heap_allocate_zeroed(socket->heap, 1, size, (void **)&packet);
            }
            if (status != KERNEL_HEAP_STATUS_OK) {
                if (status != KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
                goto out;
            }
        }
        /* Payload copy fills [0, count); zero only the packet header. */
        if (unix_spare) __builtin_memset(packet, 0, sizeof(*packet));
        request->packet = packet;
        packet->length = (uint32_t)count;
    }
    return 0;
out:
    clear_write_request(request);
    *pin_owner=request->pin;request->pin=NULL;request->socket=NULL;
    return result;
}

/* Filtering and queue admission follow copying. Their lock guards must not
 * remain on the stack while a user page faults into filesystem I/O. */
static __attribute__((noinline)) int socket_finish_packet(
    struct kernel_socket_write_request *request,uint32_t count,
    struct kernel_socket_control **control,struct kernel_socket_message *message)
{
    struct kernel_socket *socket=request->socket;
    struct socket_packet *packet=request->packet;
    if(kernel_socket_preserves_messages(socket)) {
        struct kernel_bpf_program *program=kernel_socket_filter_get(request->unix_destination);
        if (program) {
            struct kernel_bpf_packet view={.object=packet,.length=packet->length,
                .network_offset=0,.link_offset=0,.read=unix_filter_read};
            uint32_t kept=socket_filter_run(program,&view);
            if(!kept) {clear_write_request(request);return (int)count;}
            if(kept<packet->length)packet->length=kept;
        }
        SOCKET_STATE(admission);
        int result=unix_admit_receive(request,&admission,message);
        if(result)return result;
        /* A plain record has no remaining work outside the endpoint lock.
         * Control messages keep their slot while acquiring rights ownership. */
        if(!*control)return unix_commit_packet_locked(request,count,control);
        request->unix_destination->unix_reserved++;
        request->unix_receive_reserved=1;
    }
    return unix_publish_packet(request,count,control,message);
}

#define ROUTE_RESPONSE_MAX 16384U

/* Linux inet_diag wire layout. Reuse the route socket's Netlink framing and
 * its reply queue, with a distinct protocol and port space. */
enum { SOCK_DIAG_BY_FAMILY=20, DIAG_TCP=6, DIAG_UDP=17, DIAG_TCP_INFO=2 };
struct diag_socket_id {
    uint16_t source_port, destination_port;
    uint8_t source[16], destination[16];
    uint32_t interface, cookie[2];
};
struct diag_request {
    uint8_t family, protocol, extensions, pad;
    uint32_t states;
    struct diag_socket_id id;
};
struct diag_message {
    uint8_t family, state, timer, retransmits;
    struct diag_socket_id id;
    uint32_t expires, receive_queue, write_queue, uid, inode;
};
_Static_assert(sizeof(struct diag_request)==56 && sizeof(struct diag_message)==72,"inet_diag ABI");

static uint8_t linux_tcp_state(enum tcp_state state)
{
    static const uint8_t states[]={7,10,2,3,1,4,5,8,9,11,6};
    return (unsigned)state<sizeof(states) ? states[state] : 7;
}
static void tcp_info_snapshot(const struct tcp_pcb *,struct kernel_socket_tcp_info *);

/* The caller owns the registry and, on SMP, the PCB owner. The endpoint
 * guard protects fields updated by user receive and accept paths. */
static int diag_socket_snapshot(struct kernel_socket *s, const struct diag_request *req,
    struct diag_message *msg,struct kernel_socket_tcp_info *tcp_info)
{
    SOCKET_ENDPOINT(state,s);
    const struct tcp_pcb *tcp=s->tcp;
    const struct udp_pcb *udp=s->udp;
    uint32_t inode=__atomic_load_n(&s->diagnostic_inode,__ATOMIC_ACQUIRE);
    if (s->destroying || !inode || (!tcp && !udp) || s->family!=req->family) return 0;
    uint8_t linux_state=tcp ? linux_tcp_state(tcp->state) : s->connected ? 1 : 7;
    if (!(req->states & (1U<<linux_state))) return 0;
    struct kernel_socket_address local,remote={0};
    if (tcp) {
        address_export(s,&tcp->local_ip,tcp->local_port,&local);
        if (!s->listening) address_export(s,&tcp->remote_ip,tcp->remote_port,&remote);
    } else {
        if (!udp->local_port) return 0; /* The UDP diagnostic table contains bound sockets. */
        address_export(s,&udp->local_ip,udp->local_port,&local);
        if (s->connected) address_export(s,&udp->remote_ip,udp->remote_port,&remote);
    }
    uint16_t source_port=lwip_htons(local.port),destination_port=lwip_htons(remote.port);
    if ((req->id.source_port && source_port!=req->id.source_port) ||
        (req->id.destination_port && destination_port!=req->id.destination_port) ||
        (req->id.interface && req->id.interface!=s->bound_device)) return 0;
    *msg=(struct diag_message){.family=s->family,.state=linux_state,
        .id={.source_port=source_port,.destination_port=destination_port,
            .interface=s->bound_device,.cookie={inode,0}},
        .uid=s->diagnostic_uid,.inode=inode};
    memcpy(msg->id.source,local.bytes,sizeof(msg->id.source));
    memcpy(msg->id.destination,remote.bytes,sizeof(msg->id.destination));
    if (tcp && s->listening) {
        msg->receive_queue=s->pending_live;
        msg->write_queue=((const struct tcp_pcb_listen *)tcp)->backlog;
    } else if (tcp) {
        msg->receive_queue=s->rx_bytes;
        msg->write_queue=tcp->snd_lbb-tcp->lastack;
        msg->retransmits=tcp->boaros_rto_retries;
    } else {
        msg->receive_queue=s->record_memory;
        msg->write_queue=s->tx_reserved;
    }
    socket_state_release(&state);
    if (tcp_info) {
        tcp_info_snapshot(tcp,tcp_info);
        if (s->listening) {
            tcp_info->unacked=msg->receive_queue;
            tcp_info->sacked=msg->write_queue;
        }
    }
    return 1;
}

static int diag_request_encode(struct route_output *out,const struct route_header *header,
    const unsigned char *payload,size_t size,uint64_t network_tag,const struct kernel_credentials *reader)
{
    struct diag_request req;
    if (header->type!=SOCK_DIAG_BY_FAMILY)
        return route_error(out,header,payload,size,-KERNEL_EOPNOTSUPP);
    if (size<sizeof(req)) return route_error(out,header,payload,size,-KERNEL_EINVAL);
    memcpy(&req,payload,sizeof(req));
    if (req.family!=KERNEL_SOCKET_AF_INET && req.family!=KERNEL_SOCKET_AF_INET6)
        return route_error(out,header,payload,size,-KERNEL_EAFNOSUPPORT);
    if (req.protocol!=DIAG_TCP && req.protocol!=DIAG_UDP)
        return route_error(out,header,payload,size,-KERNEL_ENOENT);
    if (size!=sizeof(req) || (header->flags&ROUTE_F_DUMP)!=ROUTE_F_DUMP)
        return route_error(out,header,payload,size,-KERNEL_EOPNOTSUPP);

    struct kernel_socket_protocol_scope base;
    kernel_socket_protocol_enter(&base);
    int error=0;
    FOR_EACH_INET(s) {
        if (s->netns_tag!=network_tag || kernel_socket_family(s)!=req.family ||
            s->type!=(req.protocol==DIAG_TCP ? SOCKET_STREAM : SOCKET_DGRAM)) continue;
        struct diag_message info;
        struct kernel_socket_tcp_info tcp_info;
        struct kernel_socket_tcp_info *extra=req.protocol==DIAG_TCP && (req.extensions&(1U<<(DIAG_TCP_INFO-1))) ?
            &tcp_info : NULL;
#if BOAROS_USER_SMP
        struct kernel_socket_protocol_scope remote;
        unsigned cpu=tcp_socket_cpu(s);
        if (cpu) tcp_control_enter(&base,&remote,cpu);
#endif
        int matches=diag_socket_snapshot(s,&req,&info,extra);
#if BOAROS_USER_SMP
        if (cpu) tcp_control_leave(&base,&remote);
#endif
        if (!matches) continue;
        info.uid=kernel_credentials_visible_id(reader,info.uid,0);
        struct route_header *reply=route_message(out,SOCK_DIAG_BY_FAMILY,2,header->sequence,&info,sizeof(info));
        if (!reply || (extra && route_attribute(out,reply,DIAG_TCP_INFO,extra,sizeof(*extra)))) {
            error=-KERNEL_ENOBUFS;
            break;
        }
    }
    kernel_socket_protocol_leave(&base);
    if (error) return error;
    return route_message(out,3,2,header->sequence,(int32_t[]){0},4) ? 0 : -KERNEL_ENOBUFS;
}

static int diag_encode(struct route_output *out,const unsigned char *data,size_t size,uint64_t network_tag,
    const struct kernel_credentials *reader)
{
    while (size>=sizeof(struct route_header)) {
        struct route_header h;
        memcpy(&h,data,sizeof(h));
        if (h.length<sizeof(h) || h.length>size) break;
        if (h.flags&ROUTE_F_REQUEST) {
            int error=diag_request_encode(out,&h,data+sizeof(h),h.length-sizeof(h),network_tag,reader);
            if (error) return error;
        }
        size_t step=route_align(h.length);
        if (step>size) break;
        data+=step;
        size-=step;
    }
    return 0;
}

static int netlink_send(struct kernel_socket_write_request *request)
{
    struct kernel_socket *socket=request->socket;
    struct socket_packet *input=request->packet;
    struct route_workspace *workspace=NULL;
    struct socket_packet *packet=NULL;
    _Alignas(struct route_header) unsigned char ack[128];
    struct route_output out={.data=ack,.capacity=sizeof(ack),.port=socket->netlink_port};
    const size_t size=request->payload_size;
    struct route_header h;
    bool small=false;
    int diagnostic=socket->protocol==KERNEL_SOCKET_NETLINK_SOCK_DIAG;
    if (!diagnostic && size>=sizeof(h) && size<=sizeof(ack)-sizeof(h)-sizeof(int32_t)) {
        memcpy(&h,input->data,sizeof(h));
        small=h.length>=sizeof(h) && h.length<=size && size<=route_align(h.length) &&
            route_is_control(h.type);
    }
    KERNEL_NO_RECLAIM_IO;
    void *scratch=NULL;
    size_t capacity=ROUTE_RESPONSE_MAX, limit=capacity;
    if (diagnostic) {
        SOCKET_ENDPOINT(state,socket);
        if (socket->rx_limit<=packet_charge(0)) return -KERNEL_ENOBUFS;
        limit=socket->rx_limit-packet_charge(0);
        if (capacity>limit) capacity=limit;
    }
    int result;
    for (;;) {
        if (!small) {
            enum kernel_heap_status status=kernel_heap_allocate(socket->heap,
                capacity+(diagnostic ? 0 : sizeof(*workspace)),&scratch);
            if (status) {
                if (status!=KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
                return -KERNEL_ENOMEM;
            }
            out.data=scratch;
            out.capacity=capacity;
            out.used=0;
            if (!diagnostic) workspace=(void *)(out.data+capacity);
        }
        if (!diagnostic) {
            struct kernel_net_namespace *ns=socket->net_namespace?socket->net_namespace:kernel_netns_initial();
            result=route_encode(&out,input->data,size,ns,kernel_task_current(),socket->heap,
                socket->netlink_admin,workspace);
            break;
        }
        result=diag_encode(&out,input->data,size,socket->netns_tag,
            kernel_open_file_credentials(request->pin));
        if (result!=-KERNEL_ENOBUFS || capacity==limit) break;
        kernel_heap_release(socket->heap,scratch);
        capacity=capacity>limit/2U ? limit : capacity*2U;
    }
    if(!result && out.used) {
        /* Queue only exact-sized storage: quota tracks the allocation, not
         * a small payload retained in the maximum-size encoding workspace. */
        enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*packet)+out.used,(void **)&packet);
        if(status!=KERNEL_HEAP_STATUS_OK) {
            if(status!=KERNEL_HEAP_STATUS_EMPTY)__builtin_trap();
            if(scratch)kernel_heap_release(socket->heap,scratch);
            return -KERNEL_ENOMEM;
        }
        __builtin_memcpy(packet->data,out.data,out.used);
        packet->length=(uint32_t)out.used;
        packet->address.family=KERNEL_SOCKET_AF_NETLINK;
        uint32_t charge=packet_charge(packet->length);
        SOCKET_ENDPOINT(state,socket);
        if(charge>socket->rx_limit || socket->record_memory>socket->rx_limit-charge)result=-KERNEL_ENOBUFS;
        else {
            socket->record_memory+=charge;
            packet_publish_locked(socket,packet,packet->length);packet=NULL;
        }
    }
    if(scratch)kernel_heap_release(socket->heap,scratch);
    if(packet)kernel_heap_release(socket->heap,packet);
    return result?result:(int)request->payload_size;
}

static int packet_send_frame(struct kernel_socket_write_request *request)
{
    struct kernel_socket *socket=request->socket;
    struct socket_packet *packet=request->packet;
    struct kernel_socket_address *address=&request->inet_destination;
    struct kernel_socket_protocol_scope protocol;
    kernel_socket_protocol_enter(&protocol);
    struct netif *interface=address->scope && address->scope<=255 ?
        kernel_netns_interface(socket->netns_tag,address->scope) : NULL;
    int result=-KERNEL_ENXIO;
    if (!interface) goto Out;
    if (!netif_is_up(interface)) { result=-KERNEL_ENETDOWN;goto Out; }
    struct netif *loop=kernel_netns_interface(socket->netns_tag,1);
    uint32_t bytes=packet->length;
    if (socket->type==SOCKET_DGRAM) {
        if (interface!=loop) {
            if (!address->link_size) { result=-KERNEL_EINVAL;goto Out; }
            __builtin_memcpy(packet->data,address->link_address,6);
            __builtin_memcpy(packet->data+6,interface->hwaddr,6);
        }
        packet->data[12]=(unsigned char)(address->port>>8);
        packet->data[13]=(unsigned char)address->port;
        bytes+=PACKET_ETH_HEADER;
    }
    if (interface!=loop && bytes>interface->mtu+PACKET_ETH_HEADER) {
        result=-KERNEL_EMSGSIZE;goto Out;
    }
    struct pbuf *payload=NULL;
    unsigned ether_type=(unsigned)packet->data[12]<<8|packet->data[13];
    if (interface==loop && ((ether_type==0x0800 && bytes>=PACKET_ETH_HEADER+20) ||
        (ether_type==0x86dd && bytes>=PACKET_ETH_HEADER+40))) {
        payload=pbuf_alloc(PBUF_RAW,(u16_t)(bytes-PACKET_ETH_HEADER),PBUF_RAM);
        if (!payload) { result=-KERNEL_ENOBUFS;goto Out; }
        __builtin_memcpy(payload->payload,packet->data+PACKET_ETH_HEADER,bytes-PACKET_ETH_HEADER);
        payload->if_idx=netif_get_index(interface);
    }
    result=interface==loop ? 0 : kernel_network_send_frame(interface,packet->data,(uint16_t)bytes);
    if (!result) {
        KERNEL_NO_RECLAIM_IO;
        struct packet_frame view={.bytes=packet->data,.length=bytes};
        packet_tap(interface,&view,packet->data,PACKET_OUTGOING,socket);
        if (interface==loop) packet_tap(interface,&view,packet->data,PACKET_HOST,NULL);
        result=(int)packet->length;
    }
    if (payload && (result<0 || ip_input(payload,interface)!=ERR_OK)) pbuf_free(payload);
Out:
    kernel_socket_protocol_leave(&protocol);
    return result;
}

#if ARCH_UACCESS_NATIVE
static __attribute__((noinline)) int try_datagram_inline(
    struct kernel_socket_write_request *request, struct kernel_mm *mm,
    struct kernel_uaccess_iov_cursor *cursor, size_t *copied, int *result)
{
    size_t count = (size_t)request->payload_size;
    if (!cursor || cursor->count != 1 || cursor->index || cursor->offset ||
        cursor->iov[0].length < count)
        return 0;

    struct kernel_socket_protocol_scope protocol;
    if (!protocol_enter(&protocol, 1, 1))
        return 0;
    int complete = 0;
    if (protocol.outer && !udp_has_pending(request->socket)) {
        *result = network_is_stopping() ? -KERNEL_EIO : datagram_prepare_payload(request);
        complete = 1;
        if (!*result) {
            struct pbuf *payload = request->protocol_payload;
            *copied = kernel_copy_from_user_nofault(mm, payload->payload,
                cursor->iov[0].base, count);
            cursor->offset = *copied;
            complete = *copied == count;
            if (complete) {
                *result = datagram_send_owned(request, 0);
                if (*result >= 0 && !(request->progressed &
                        (SOCKET_WRITE_DEFERRED | SOCKET_WRITE_LOOPBACK_INLINE)))
                    service_inline(&protocol);
            }
        }
    }
    kernel_socket_protocol_leave(&protocol);
    return complete;
}
#endif

int kernel_socket_packet_write(struct kernel_socket_write_request *request,
    struct kernel_mm *mm,struct kernel_uaccess_iov_cursor *cursor,
    const void *kernel_buffer,int *user_fault,struct kernel_socket_message *message)
{
    if(!request || !request->socket || !request->active_previous)__builtin_trap();
    if(user_fault)*user_fault=0;
    struct kernel_socket_control **control=message?&message->control:&request->automatic_control;
    struct socket_packet *packet=request->packet;
    uint64_t count=request->payload_size;
    int inet=request->socket->domain==KERNEL_SOCKET_DOMAIN_INET;
    size_t prefix=0;
    int result=0;
#if ARCH_UACCESS_NATIVE
    if (inet && !request->protocol_payload) {
        if (!kernel_buffer && try_datagram_inline(request,mm,cursor,&prefix,&result))
            goto out;
        /* A hardware copy fault leaves an unpublished prefix in the request.
         * Resolve the fault through ordinary user copy after leaving the protocol. */
        if (!request->protocol_payload) {
            result=prepare_inet_payload(request);
            if (result) goto out;
        }
    }
#endif
    void *data=inet
        ?((struct pbuf *)request->protocol_payload)->payload:packet->data;
    if (request->socket->domain==KERNEL_SOCKET_DOMAIN_PACKET && request->socket->type==SOCKET_DGRAM)
        data=packet->data+PACKET_ETH_HEADER;
    if (kernel_buffer) {
        if (count) __builtin_memcpy(data, kernel_buffer, (size_t)count);
    } else {
        size_t copied = 0;
        enum kernel_uaccess_status access = kernel_copy_from_user_iov(mm, cursor,
            (unsigned char *)data+prefix, (size_t)count-prefix, &copied);
        copied+=prefix;
        if (access == KERNEL_UACCESS_STATUS_FAULT) {
            if (user_fault) *user_fault=1;
            if (request->socket->type != SOCKET_STREAM || !copied) {
                if (kernel_socket_is_udp(request->socket) && udp_has_pending(request->socket))
                    (void)protocol_request(request,SOCKET_PROTOCOL_DATAGRAM_CANCEL);
                result = -KERNEL_EFAULT; goto out;
            }
            count=copied; packet->length=(uint32_t)copied;
        } else if (access != KERNEL_UACCESS_STATUS_OK || copied != count) __builtin_trap();
    }
    if(inet) {
        result=protocol_request(request,SOCKET_PROTOCOL_DATAGRAM_SEND);goto out;
    }
    if(request->socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK) {
        result=netlink_send(request);goto out;
    }
    if (request->socket->domain==KERNEL_SOCKET_DOMAIN_PACKET) {
        result=packet_send_frame(request);goto out;
    }
    result=socket_finish_packet(request,(uint32_t)count,control,message);
    if(result<0)goto out;
    *request->pin_owner=request->pin;request->pin=NULL;request->socket=NULL;
    return result;
out:
    if ((request->progressed & SOCKET_WRITE_RECEIVER_BACKLOG) && !kernel_buffer &&
        !kernel_cpu_current()->preempt_depth && !kernel_io_context_inline()->locks) {
        /* Give a local reader a chance at the high-water transition. A
         * continuously full queue does not cause further scheduling calls.
         * The active write still owns its file reference during the handoff. */
        uintptr_t irq = arch_interrupt_save();
        const struct kernel_task *task = kernel_cpu_current()->current;
        uint32_t priority = (uint32_t)__atomic_load_n(&task->scheduling.execution_priority,
            __ATOMIC_RELAXED);
        if (!priority && kernel_scheduler_yield_current() != KERNEL_SCHEDULER_STATUS_OK)
            __builtin_trap();
        arch_interrupt_restore(irq);
    }
    clear_write_request(request);
    *request->pin_owner=request->pin;request->pin=NULL;request->socket=NULL;
    return result;
}

#if BOAROS_USER_SMP
struct udp4_inline_source {
    struct kernel_mm *mm;
    const void *buffer;
    uint64_t address;
};
#endif
#if BOAROS_USER_SMP && ARCH_UACCESS_NATIVE
enum { DATAGRAM_REQUIRES_WORKER = INT32_MIN };
static int udp4_try_loopback(struct kernel_socket_write_request *, const struct udp4_inline_source *);

/* Small messages use inline storage, but share output ordering, endpoint
 * selection and packet metadata with the ordinary datagram path. */
static __attribute__((noinline)) int udp4_send_loopback_inline(
    struct kernel_socket_write_request *request, struct kernel_socket *socket,
    struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor, const void *kernel_buffer,
    uint32_t count, const struct kernel_socket_address *destination)
{
    if (!socket->udp || network_is_stopping() || udp_has_pending(socket) ||
        (!destination && !__atomic_load_n(&socket->connected, __ATOMIC_RELAXED)))
        return DATAGRAM_REQUIRES_WORKER;
    struct udp4_inline_source source = {
        .mm = mm, .buffer = kernel_buffer,
        .address = kernel_buffer ? 0 : cursor->iov[0].base + cursor->offset,
    };
    request->socket = socket;
    request->destination = destination;
    request->ipv4_pktinfo = NULL;
    request->payload_size = count;
    request->protocol_payload = NULL;
    int result = udp4_try_loopback(request, &source);
    request->socket = NULL;
    if (result >= 0 && !kernel_buffer) cursor->offset += count;
    return result;
}
#endif

static int socket_write_packet_source(struct kernel_open_file_description **pin_owner,
    struct kernel_mm *mm,struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count,uint32_t flags,const struct kernel_socket_address *destination,
    const void *kernel_buffer,int *user_fault,struct kernel_socket_message *message)
{
    struct kernel_socket_write_request request;
    request.socket=NULL;
    if(user_fault)*user_fault=0;
    struct kernel_socket *socket=kernel_open_file_socket(*pin_owner);
    int single_source = kernel_buffer || (ARCH_UACCESS_NATIVE && cursor && cursor->count==1 && !cursor->index &&
        cursor->offset<=cursor->iov[0].length && count<=cursor->iov[0].length-cursor->offset);
    if (!destination && (!message || (!message->control && !message->credentials)) &&
        count && count<=UNIX_STREAM_SPARE_MAX-sizeof(struct socket_packet) && single_source) {
        if (socket->domain==KERNEL_SOCKET_DOMAIN_UNIX &&
            (socket->type==SOCKET_STREAM || socket->type==SOCKET_DGRAM)) {
            unsigned index=unix_stream_spare_index(packet_charge((uint32_t)count));
            if (__atomic_load_n(&socket->unix_stream_spares[index],__ATOMIC_RELAXED)) {
                int sent=unix_stream_send_spare(socket,mm,cursor,kernel_buffer,(uint32_t)count,index);
                if (sent) return sent;
            }
        }
    }
#if BOAROS_USER_SMP && ARCH_UACCESS_NATIVE
    if (udp4_output_socket(socket) &&
        boaros_lwip_parallel_enabled() && !(flags & KERNEL_SOCKET_MSG_MORE) &&
        (!message || (!(message->ipv4_flags & KERNEL_SOCKET_IPV4_CONTROL_PKTINFO) && !message->control)) &&
        count && count <= UDP_LOOPBACK_INLINE_MAX && single_source) {
        int sent = udp4_send_loopback_inline(&request, socket, mm, cursor, kernel_buffer,
            (uint32_t)count, destination);
        if (sent >= 0) return sent;
    }
#endif
    int result=kernel_socket_packet_prepare(&request,pin_owner,count,flags,destination,
        kernel_buffer!=NULL,message);
    if(result || !request.socket)return result;
    return kernel_socket_packet_write(&request,mm,cursor,kernel_buffer,user_fault,message);
}

int kernel_socket_write_datagram(struct kernel_open_file_description **pin_owner,
    struct kernel_mm *mm, const struct kernel_uaccess_iovec *iov,
    size_t iov_count, uint64_t count, uint32_t flags,
    const struct kernel_socket_address *destination, struct kernel_socket_message *message)
{
    struct kernel_uaccess_iov_cursor cursor={iov,iov_count,0,0};
    return socket_write_packet_source(pin_owner, mm, &cursor, count,
                                        flags, destination, 0, 0, message);
}

int kernel_socket_write_packet_buffer(struct kernel_open_file_description **pin_owner,
    const void *buffer, uint64_t count, uint32_t flags)
{
    if (!buffer) return -KERNEL_EINVAL;
    return socket_write_packet_source(pin_owner, 0, 0, count, flags, 0, buffer, 0, NULL);
}

int kernel_socket_write_unix(struct kernel_open_file_description **pin_owner,
    struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count, uint32_t flags, int *user_fault, struct kernel_socket_message *message)
{
    return socket_write_packet_source(pin_owner,mm,cursor,count,flags,0,0,user_fault,message);
}

int kernel_socket_discard_receive(const struct kernel_socket *socket, uint32_t flags)
{
    return socket && socket->domain == KERNEL_SOCKET_DOMAIN_INET &&
           socket->type == SOCKET_STREAM && (flags & KERNEL_SOCKET_MSG_TRUNC);
}

static struct kernel_socket_statistics socket_statistics;
void kernel_socket_get_statistics(struct kernel_socket_statistics *statistics)
{
    statistics->tcp_write_calls=__atomic_load_n(&socket_statistics.tcp_write_calls,__ATOMIC_RELAXED);
    statistics->tcp_written_bytes=__atomic_load_n(&socket_statistics.tcp_written_bytes,__ATOMIC_RELAXED);
}

#if BOAROS_COST_DIAGNOSTICS
void kernel_socket_protocol_snapshot(uint64_t values[KERNEL_SOCKET_PROTOCOL_VALUES])
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    const uint64_t snapshot[KERNEL_SOCKET_PROTOCOL_VALUES] = {
        __atomic_load_n(&socket_statistics.tcp_write_calls,__ATOMIC_RELAXED),
        __atomic_load_n(&socket_statistics.tcp_written_bytes,__ATOMIC_RELAXED),
        STATS_GET(tcp.xmit),STATS_GET(tcp.recv),STATS_GET(tcp.memerr),
        STATS_GET(udp.xmit),STATS_GET(udp.recv),STATS_GET(udp.memerr),
        STATS_GET(mem.used),STATS_GET(mem.max),
        (lwip_stats.memp[MEMP_TCP_PCB] ? MEMP_STATS_GET(used,MEMP_TCP_PCB) : 0),
        (lwip_stats.memp[MEMP_TCP_PCB_LISTEN] ? MEMP_STATS_GET(used,MEMP_TCP_PCB_LISTEN) : 0),
        (lwip_stats.memp[MEMP_TCP_SEG] ? MEMP_STATS_GET(used,MEMP_TCP_SEG) : 0),
        (lwip_stats.memp[MEMP_UDP_PCB] ? MEMP_STATS_GET(used,MEMP_UDP_PCB) : 0),
        (lwip_stats.memp[MEMP_PBUF] ? MEMP_STATS_GET(used,MEMP_PBUF) : 0),sizeof(STAT_COUNTER)*8U,
        (lwip_stats.memp[MEMP_TCP_SEG] ? MEMP_STATS_GET(max,MEMP_TCP_SEG) : 0),
        (lwip_stats.memp[MEMP_PBUF] ? MEMP_STATS_GET(max,MEMP_PBUF) : 0),
        (lwip_stats.memp[MEMP_PBUF_POOL] ? MEMP_STATS_GET(used,MEMP_PBUF_POOL) : 0),
        (lwip_stats.memp[MEMP_PBUF_POOL] ? MEMP_STATS_GET(max,MEMP_PBUF_POOL) : 0),
        (lwip_stats.memp[MEMP_TCP_PCB] ? MEMP_STATS_GET(max,MEMP_TCP_PCB) : 0),
        (lwip_stats.memp[MEMP_TCP_PCB_LISTEN] ? MEMP_STATS_GET(max,MEMP_TCP_PCB_LISTEN) : 0)
    };
    __builtin_memcpy(values,snapshot,sizeof(snapshot));
    kernel_socket_protocol_leave(&irq);
}
#endif

int kernel_socket_is_tcp(const struct kernel_socket *socket)
{ return socket && socket->domain == KERNEL_SOCKET_DOMAIN_INET && socket->type == SOCKET_STREAM; }

int kernel_socket_readable_bytes(struct kernel_socket *socket)
{
    if (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX) {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        if (socket->listening) return -KERNEL_EINVAL;
        if (socket->type == SOCKET_STREAM) return (int)socket->rx_bytes;
        const struct socket_packet *p=socket->packets_head;
        if (socket->type == SOCKET_DGRAM) return p ? (int)packet_available(p) : 0;
        /* Empty records consume queue space but contribute no readable bytes. */
        uint32_t total=0;
        for (;p;p=p->next) total+=packet_available(p);
        return (int)total;
    }
    if (kernel_socket_is_udp(socket)) {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        const struct socket_packet *head=socket->packets_head;
        return head ? (int)packet_available(head) : 0;
    }
    if (!kernel_socket_is_tcp(socket)) return -KERNEL_ENOTTY;
    KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
    if (socket->listening) return -KERNEL_EINVAL;
    return (int)socket->rx_bytes;
}

int kernel_socket_tcp_receive_control(struct kernel_socket *socket, uint32_t flags)
{
    /* The TCP endpoint has neither a queued asynchronous error nor urgent data. */
    if (flags & KERNEL_SOCKET_MSG_ERRQUEUE) return -KERNEL_EAGAIN;
    SOCKET_ENDPOINT(state,socket);
    return socket->listening ? -KERNEL_ENOTCONN : -KERNEL_EINVAL;
}

/* 调用者持raw资格；此处交付状态错误，不能先碰payload改变errno优先级。 */
static int tcp_write_state(struct kernel_socket *socket, uint32_t flags, int observe, struct kernel_task *task)
{
    int result;
    if (socket->pending_error) {
        result = socket->pending_error;
        if (observe) socket->pending_error = 0;
        return result;
    }
    if (network_is_stopping()) result = -KERNEL_EIO;
    else if (socket->write_closed || (!socket->connected && !socket->connecting) || !socket->tcp)
        result = -KERNEL_EPIPE;
    else result = socket->connecting ? -KERNEL_EAGAIN : 0;
    if (result == -KERNEL_EPIPE && observe && !(flags & KERNEL_SOCKET_MSG_NOSIGNAL) && task)
        (void)kernel_signal_send_task(task, 13U, 0);
    return result;
}

static uint32_t tcp_admission_capacity_locked(const struct kernel_socket *socket)
{
    uint32_t budget = socket->tx_budget;
    return budget > socket->tx_reserved ? budget - socket->tx_reserved : 0;
}
static uint32_t tcp_protocol_budget(const struct kernel_socket *socket)
{
    if (!socket->tcp || socket->listening || !socket->connected || socket->write_closed ||
        __atomic_load_n(&socket->write_blocked,__ATOMIC_RELAXED) || tcp_sndqueuelen(socket->tcp) >= TCP_SND_QUEUELEN) return 0;
    uint32_t available = socket->tcp->snd_buf;
    uint32_t outstanding = tcp_sndbuf_limit(socket->tcp) - available;
    uint32_t budget = outstanding < socket->tx_limit ? socket->tx_limit - outstanding : 0;
    return available < budget ? available : budget;
}
static void tcp_publish_capacity_locked(struct kernel_socket *socket)
{
    socket->tx_budget = tcp_protocol_budget(socket);
#if BOAROS_USER_SMP
    if (tcp_socket_cpu(socket))
        __atomic_store_n(&socket->tcp_prepare_mss,socket->tcp && !socket->listening?
            boaros_lwip_tcp_detached_mss(socket->tcp):0,__ATOMIC_RELAXED);
#endif
}
static void socket_tcp_output(struct tcp_pcb *pcb)
{
    struct kernel_socket *socket=pcb->errf==tcp_failed?pcb->callback_arg:NULL;
    unsigned *blocked=&nic_blocked;
#if BOAROS_USER_SMP
    struct socket_tcp_owner *owner=current_tcp_owner();
    if (owner) blocked=&owner->nic_blocked;
    uint64_t capacity = owner || !socket ? __atomic_load_n(&nic_generation,__ATOMIC_RELAXED) : 0;
#else
    uint64_t capacity = !socket ? __atomic_load_n(&nic_generation,__ATOMIC_RELAXED) : 0;
#endif
    *blocked=0;
    if (!socket) pcb->boaros_nic_retry=0;
    unsigned was_corked = pcb->boaros_cork_pending;
    err_t output = tcp_output(pcb);
    if (!socket) {
        if (output==ERR_MEM && *blocked) {
            SOCKET_STATE(state);
            orphan_nic_register_locked(state.owner,pcb,capacity);
        }
        return;
    }
    /* A direct caller may have armed a deadline while the worker was asleep. */
    if (!was_corked && pcb->boaros_cork_pending) socket_schedule(socket, 0);
    if (pcb->state==TIME_WAIT) { retire_timewait(socket); return; }
    if (output == ERR_MEM) {
        if (*blocked) {
            SOCKET_STATE(state);
            work_remove_locked(&nic_wait, socket);
#if BOAROS_USER_SMP
            if (owner) {
                /* A completion can now be published before the failed
                 * submitter acquires the work lock to register its retry. */
                work_add_locked(&nic_wait, socket, capacity);
                if (capacity != nic_generation) socket_work_ready_locked(state.owner);
            } else
#endif
                work_add_locked(&nic_wait, socket, nic_generation);
        } else socket_pool_wait(socket);
    }
}

static void tcp_flush_output(struct kernel_socket *socket)
{
    if (socket->tcp && (socket->tcp->unsent || (socket->tcp->flags&TF_ACK_NOW)))
        socket_tcp_output(socket->tcp);
    else COST_ADD(TCP_EMPTY_OUTPUT_REQUESTS, 1);
}

void kernel_socket_stream_begin(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner)
{
    if (!request || !pin_owner) __builtin_trap();
    struct kernel_socket *socket=kernel_open_file_socket(*pin_owner);
    if (!kernel_socket_is_tcp(socket)) __builtin_trap();
    socket_write_start(request,pin_owner,socket);
    SOCKET_ENDPOINT(state,socket);
    socket_link_active_write(request);
}
static int stream_reserve(struct kernel_socket_write_request *request,
    uint32_t size, uint32_t flags, int first)
{
    unsigned schedule_output=0;
    KERNEL_IRQ_LOCK_SCOPE(irq,socket_endpoint_lock(request->socket));
    if (first) socket_link_active_write(request);
    if (!request->pin || request->reserved) __builtin_trap();
    int error = tcp_write_state(request->socket, flags, !request->progressed, request->task);
    uint32_t available = error ? 0 : tcp_admission_capacity_locked(request->socket);
    if (!error && size) {
        if (size > available) size = available;
        if (!size) {
            int require_output = request->progressed & SOCKET_WRITE_DEFERRED;
            int full = !request->socket->tx_budget;
            uint32_t auto_max = request->socket->tcp_loopback ?
                BOAROS_LWIP_TCP_AUTO_LOOPBACK_SEND_MAX : BOAROS_LWIP_TCP_AUTO_SEND_MAX;
            if (full && !request->socket->tcp_send_fixed &&
                request->socket->tx_limit<auto_max &&
                !__atomic_load_n(&request->socket->write_blocked,__ATOMIC_RELAXED))
                request->socket->tcp_send_stalled=1;
#if !defined(BOAROS_ARCH_LOONGARCH)
            /* A plain loopback write with no accepted prefix can wait for
             * the ACK or retry that already owns its outstanding data. */
            if (request->socket->tcp_loopback && !request->progressed &&
                !request->socket->cork && !(flags & KERNEL_SOCKET_MSG_MORE))
                full = 0;
#endif
            if (full
#if BOAROS_USER_SMP
                && !tcp_socket_cpu(request->socket)
#endif
                ) require_output = 1;
            if (require_output)
                schedule_output=SOCKET_WORK_OUTPUT |
                    (request->progressed ? SOCKET_WORK_PUSH : 0);
            request->progressed &= (uint8_t)~SOCKET_WRITE_DEFERRED;
            error = -KERNEL_EAGAIN; COST_ADD(STREAM_ADMIT_BLOCKED, 1);
        }
        else {
            request->reserved = size;
            request->socket->tx_reserved += size;
#if BOAROS_USER_SMP
            request->tcp_prepare_mss=__atomic_load_n(&request->socket->tcp_prepare_mss,__ATOMIC_RELAXED);
#endif
        }
    }
    kernel_irq_lock_release(&irq);
    if (schedule_output) {
        COST_ADD(TCP_ADMIT_OUTPUT_REQUESTS, 1);
        socket_schedule(request->socket,schedule_output);
    }
    return error ? error : (int)size;
}
int kernel_socket_stream_reserve(struct kernel_socket_write_request *request,
    uint32_t size, uint32_t flags)
{
    return stream_reserve(request,size,flags,0);
}

int kernel_socket_stream_begin_reserve(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner, struct kernel_socket *socket,
    uint32_t size, uint32_t flags)
{
    /* Register before the first faultable user copy. Even a failed first
     * reservation owns the pin until the common retry or finish path. */
    socket_write_start(request,pin_owner,socket);
    return stream_reserve(request,size,flags,1);
}

void kernel_socket_stream_cancel(struct kernel_socket_write_request *request)
{
    if (!request->reserved) return;
    SOCKET_ENDPOINT(irq,request->socket);
    if (request->socket->tx_reserved < request->reserved) __builtin_trap();
    uint32_t previous=tcp_admission_capacity_locked(request->socket);
    request->socket->tx_reserved -= request->reserved; request->reserved = 0;
    if (tcp_admission_capacity_locked(request->socket)>previous)
        socket_state_notify_event(irq.owner,&request->socket->wait,KERNEL_POLLOUT | KERNEL_POLLWRNORM);
    socket_state_release(&irq);
}
void kernel_socket_stream_finish(struct kernel_socket_write_request *request)
{
    int deferred=(request->progressed & SOCKET_WRITE_DEFERRED)!=0;
    kernel_socket_stream_cancel(request);
    if(deferred)(void)protocol_request(request,SOCKET_PROTOCOL_FLUSH);
    socket_write_end(request);
    if (*request->pin_owner || !request->pin) __builtin_trap();
    *request->pin_owner = request->pin;
    request->pin = 0;
    request->socket = 0;
}

static void complete_protocol_request_locked(struct kernel_socket_write_request *request)
{
#if BOAROS_COST_DIAGNOSTICS
    request->completed_ticks=kernel_cost_clock();
#endif
    request->segments=0;
    request->queued=0;
    /* FIFO and synchronous completion share the work queue lock. */
    if(kernel_wait_notify(&request->completion,KERNEL_WAIT_WOKEN)!=KERNEL_SCHEDULER_STATUS_OK)
        __builtin_trap();
}

static int stream_copy_owned(struct kernel_socket_write_request *request,
    uint32_t completed_reservations, int *flush)
{
    const struct kernel_socket_write_segment *segments=request->segments;
    unsigned count=request->segment_count;
    uint32_t flags=request->flags;
    uint32_t prepared=0;
#if BOAROS_USER_SMP
    prepared=request->tcp_prepare_size;
#endif
    if ((!prepared && !count) || !request->reserved) __builtin_trap();
    struct kernel_socket *socket = request->socket;
    uint32_t total = 0, available = 0;
    int result;
    { KERNEL_IRQ_LOCK_SCOPE(endpoint,socket_endpoint_lock(socket));
      result = tcp_write_state(socket, flags, !request->progressed, request->task);
#if BOAROS_USER_SMP
      /* The first sender already holds both the shard and endpoint. Consume
       * the option here before publishing any data that might need a push. */
      if (!result && socket->tcp_before_write) {
          if (socket->nodelay) tcp_nagle_disable(socket->tcp);
          else tcp_nagle_enable(socket->tcp);
          __atomic_store_n(&socket->tcp_before_write,0,__ATOMIC_RELAXED);
      }
#endif
      if (socket->tx_reserved < (uint64_t)completed_reservations + request->reserved) __builtin_trap();
      uint32_t others = socket->tx_reserved - completed_reservations - request->reserved;
      uint32_t budget = result ? 0 : tcp_protocol_budget(socket);
      available = budget > others ? budget - others : 0;
    }
    if (!result) {
        if (!prepared)
            for (unsigned i = 0; i < count; i++) {
                uint32_t size = segments[i].size;
                if (!size || size > request->reserved - prepared) __builtin_trap();
                prepared += size;
            }
        uint32_t length = available < prepared ? available : prepared;
        if (length > 65536U) length = 65536U;
        if (!length) result = -KERNEL_EAGAIN;
        else {
            /* Pins cover the whole vector. lwIP copies directly into final
             * segments and publishes only the prefix it could prepare. */
            u32_t accepted = 0;
            u8_t write_flags = TCP_WRITE_FLAG_COPY;
            if ((flags & (KERNEL_SOCKET_IO_MORE | KERNEL_SOCKET_MSG_MORE)) || length < prepared)
                write_flags |= TCP_WRITE_FLAG_MORE;
            __atomic_fetch_add(&socket_statistics.tcp_write_calls,1,__ATOMIC_RELAXED);
            err_t error;
#if BOAROS_USER_SMP
            if (request->tcp_prepare_size) {
                if (request->tcp_prepare_failed) write_flags|=TCP_WRITE_FLAG_MORE;
                error=request->tcp_prepared?boaros_lwip_tcp_publishv32(socket->tcp,
                    &request->tcp_prepared,length,write_flags,&accepted):ERR_MEM;
                if (error==ERR_OK && request->tcp_prepare_failed) error=ERR_MEM;
            } else
#endif
            {
                if (length <= UINT16_MAX) {
                    u16_t accepted16 = 0;
                    error=boaros_lwip_tcp_writev(socket->tcp,segments,count,
                        (u16_t)length,write_flags,&accepted16);
                    accepted = accepted16;
                } else {
                    error=boaros_lwip_tcp_writev32(socket->tcp,segments,count,
                        length,write_flags,&accepted);
                }
                if (error==ERR_OK && accepted!=length) __builtin_trap();
            }
            if (accepted) {
                __atomic_fetch_add(&socket_statistics.tcp_written_bytes,accepted,__ATOMIC_RELAXED);
                write_retry_disarm(socket);
                total = accepted;
                socket->tcp->boaros_output_more = !!(flags & KERNEL_SOCKET_MSG_MORE);
                if (accepted < prepared) {
                    boaros_lwip_tcp_push(socket->tcp);
                    *flush = 1;
                }
            }
            if (error == ERR_MEM) {
                /* Pool exhaustion still suppresses POLLOUT until release. */
                write_retry_arm(socket);
                socket_pool_wait(socket);
                result = -KERNEL_EAGAIN; *flush = 1;
                if (total || request->progressed) boaros_lwip_tcp_push(socket->tcp);
            } else result = error==ERR_WOULDBLOCK?-KERNEL_EAGAIN:lwip_error(error);
        }
    }
    if (total) result = (int)total;
    if (result == -KERNEL_EAGAIN) {
        if (request->progressed && socket->tcp) boaros_lwip_tcp_push(socket->tcp);
        *flush = 1;
        request->progressed &= (uint8_t)~SOCKET_WRITE_DEFERRED;
        COST_ADD(STREAM_PROTOCOL_BLOCKED, 1);
    }
    return result;
}

static void stream_commit_owned(struct kernel_socket_write_request **requests, unsigned count, int defer_output)
{
    COST_SCOPE(execution, NETWORK_PROTOCOL_EXEC_TICKS);
    struct kernel_socket *socket=requests[0]->socket;
    uint32_t reserved=0;
    int flush=0;
#if BOAROS_USER_SMP
    int reap=0;
    int continue_write=0;
#endif
    /* 预约在输出前仍计入远端可接纳额度；协议 owner 读实际 PCB 额度时，
     * 已处理请求的预约不再重复扣减。 */
    for(unsigned i=0;i<count;i++) {
        struct kernel_socket_write_request *request=requests[i];
#if BOAROS_COST_DIAGNOSTICS
        if(request->queued)request->executing_ticks=kernel_cost_clock();
#endif
        request->result=stream_copy_owned(request,reserved,&flush);
        reserved+=request->reserved;
    }
    {
        SOCKET_ENDPOINT(endpoint,socket);
        uint32_t previous=tcp_admission_capacity_locked(socket);
#if BOAROS_USER_SMP
        reap=!socket->tcp_loopback && socket->receive_credit!=0;
#endif
        tcp_publish_capacity_locked(socket);
        if(socket->tx_reserved<reserved)__builtin_trap();
        socket->tx_reserved-=reserved;
        uint32_t available=tcp_admission_capacity_locked(socket);
        /* An IO_MORE prefix runs alone. Use the credit visible to its next
         * reservation at publication to decide whether it can defer output. */
        for (unsigned i=0;i<count;i++) {
            struct kernel_socket_write_request *request=requests[i];
            request->reserved=0;
            if (request->result<=0) continue;
            request->progressed=SOCKET_WRITE_ACCEPTED;
            if ((request->flags & KERNEL_SOCKET_IO_MORE) && available) {
                request->progressed|=SOCKET_WRITE_DEFERRED;
#if BOAROS_USER_SMP
                continue_write=1;
#endif
            } else flush=1;
        }
        /* COPY 消耗与预约归还共同决定额度变化，只有净增加才唤醒额度等待者。 */
        if(available>previous) {
            socket_state_notify_event(endpoint.owner,&socket->wait,KERNEL_POLLOUT | KERNEL_POLLWRNORM);
            socket_async(socket,KERNEL_ASYNC_POLL_OUT);
        }
    }
#if BOAROS_USER_SMP
    if (!flush && continue_write && !defer_output && !socket->tcp_loopback &&
        tcp_socket_cpu(socket)) {
        struct tcp_pcb *pcb=socket->tcp;
        /* Keep a full segment moving on an idle connection while the writer
         * prepares the rest of this syscall. A short prefix can still merge. */
        flush=pcb && !pcb->unacked && pcb->unsent && pcb->unsent->len>=tcp_mss(pcb);
    }
#endif
    if(requests[0]->queued) {
        KERNEL_IRQ_LOCK_SCOPE(queue_state,&socket_state_lock);
        for(unsigned i=0;i<count;i++) complete_protocol_request_locked(requests[i]);
    }
    if(flush && defer_output)socket_schedule(socket,SOCKET_WORK_OUTPUT);
    /* caller可立即归还请求栈；出包只借用协议scope固定的socket，不再访问requests。
     * 同一次服务仍完成原输出预算，最后close须等这份协议资格归还。 */
    if(flush && !defer_output) {
#if BOAROS_USER_SMP
        if (reap && boaros_lwip_parallel_enabled())
            retire_received(socket);
#endif
        tcp_flush_output(socket);
    }
}

/* Each send already owns a copied PBUF_RAM. Keep the private buffers in
 * order and fill their aggregate lengths once, when the datagram leaves. */
static int udp_pending_append(struct kernel_socket_write_request *request,
                              const ip_addr_t *remote,uint16_t port)
{
    struct kernel_socket *socket=request->socket;
    struct socket_udp_pending *pending=socket->udp_pending;
    struct pbuf *part=request->protocol_payload;
    uint32_t limit;
    { SOCKET_ENDPOINT(state,socket);limit=socket->tx_limit; }
    uint32_t charge=LWIP_MEM_ALIGN_SIZE(sizeof(*part))+LWIP_MEM_ALIGN_SIZE(PBUF_TRANSPORT)+
        LWIP_MEM_ALIGN_SIZE(part->len);
    if (pending && (pending->bytes+part->len>UDP_MAX_PAYLOAD || pending->bytes+part->len>limit))
        return -KERNEL_EMSGSIZE;
    /* Bound the memory held by many tiny sends as well as the wire size. */
    if (pending && part->len && pending->charge+charge>2U*limit) return -KERNEL_ENOBUFS;
    if (!pending) {
        enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*pending),
            (void **)&pending);
        if (status==KERNEL_HEAP_STATUS_EMPTY) return -KERNEL_ENOMEM;
        if (status!=KERNEL_HEAP_STATUS_OK) __builtin_trap();
        pending->remote=*remote;
        pending->port=port;
        if (request->ipv4_pktinfo && IP_IS_V4(remote)) {
            pending->pktinfo=*request->ipv4_pktinfo;
            pending->has_pktinfo=1;
        }
        pending->head=part;
        __atomic_store_n(&socket->udp_pending,pending,__ATOMIC_RELAXED);
    } else if (!part->len) {
        kernel_socket_pbuf_free(part);
        request->protocol_payload=NULL;
        return 0;
    } else pending->tail->next=part;
    request->protocol_payload=NULL;
    pending->tail=part;
    pending->bytes+=part->len;
    pending->charge+=charge;
    return 0;
}

#if !(BOAROS_USER_SMP && ARCH_UACCESS_NATIVE)
enum { DATAGRAM_REQUIRES_WORKER = INT32_MIN };
#endif

static void udp4_remember_path(struct kernel_socket *socket, struct netif *interface,
    const ip_addr_t *src,const ip_addr_t *dst,uint16_t port)
{
    struct udp_pcb *pcb=socket->udp;
    if(ip_get_option(pcb,SOF_DONTROUTE)) return;
    const struct boaros_udp4_path *current=&pcb->boaros_path4;
    if (current->ip.generation==boaros_lwip_ipv4_path_generation() &&
        current->ip.interface==interface && current->remote_port==port &&
        ip4_addr_eq(&current->ip.source,ip_2_ip4(src)) &&
        ip4_addr_eq(&current->ip.destination,ip_2_ip4(dst))) return;
    struct boaros_udp4_path resolved={0};
    boaros_ipv4_path_resolve(&resolved.ip,interface,ip_2_ip4(src),ip_2_ip4(dst),pcb->netif_idx,
                             pcb->boaros_ipv4_mtu_discover,IP_PROTO_UDP);
    if (!resolved.ip.generation) return;
    resolved.local_port=pcb->local_port;
    resolved.remote_port=port;
    resolved.ttl=socket->ipv4_ttl;
    resolved.tos=pcb->tos;
    resolved.no_checksum=!!(pcb->flags & UDP_FLAGS_NOCHKSUM);
    resolved.matches_peer=socket->connected && port==pcb->remote_port &&
        ip_addr_cmp(dst,&pcb->remote_ip);
#if BOAROS_USER_SMP
    KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
#endif
    pcb->boaros_path4=resolved;
}

static enum udp_delivery datagram_loopback_deliver(struct udp_pcb *sender, struct pbuf *payload,
    struct netif *route, const ip_addr_t *source, const ip_addr_t *destination, uint16_t port,
    uint8_t ttl)
{
    if (route!=netif_get_loopif() || route->loop_first || route->mtu || !sender->local_port ||
        !IP_IS_V4(source) || !IP_IS_V4(destination) ||
        !ip4_addr_isloopback(netif_ip4_addr(route)) ||
        !ip4_addr_isloopback(ip_2_ip4(source)) || !ip4_addr_isloopback(ip_2_ip4(destination)) ||
        !IP_ADDR_PCB_VERSION_MATCH(sender,source) || ip_addr_isbroadcast(destination,route) ||
        (sender->flags&UDP_FLAGS_UDPLITE) || packet_taps_active() || !boaros_lwip_raw_input_idle())
        return UDP_NEEDS_HEADERS;
    struct udp_pcb *target=boaros_lwip_udp4_local_target(route,source,destination,sender->local_port,port);
    /* Preserve ordinary IP delivery when a packet needs headers for a
     * filter or tap, or when a missing recipient can generate ICMP. */
    if (!target || target->recv!=udp_received || (target->flags&UDP_FLAGS_UDPLITE) ||
        socket_filter_attached(target->recv_arg)) return UDP_NEEDS_HEADERS;
    uint16_t bytes=payload->tot_len+UDP_HLEN+IP_HLEN;
    payload->if_idx=netif_get_index(route);
    enum udp_delivery delivery = udp_queue_received(target->recv_arg,payload,source,sender->local_port,
        route,ip_2_ip4(destination),ttl);
    if (delivery == UDP_NEEDS_HEADERS) return delivery;
    UDP_STATS_INC(udp.xmit);
    UDP_STATS_INC(udp.recv);
    IP_STATS_INC(ip.xmit);
    IP_STATS_INC(ip.recv);
    LINK_STATS_INC(link.xmit);
    LINK_STATS_INC(link.recv);
    MIB2_STATS_INC(mib2.udpoutdatagrams);
    MIB2_STATS_INC(mib2.udpindatagrams);
    MIB2_STATS_INC(mib2.ipoutrequests);
    MIB2_STATS_INC(mib2.ipinreceives);
    MIB2_STATS_INC(mib2.ipindelivers);
    MIB2_STATS_NETIF_ADD(route,ifinoctets,bytes);
    MIB2_STATS_NETIF_ADD(route,ifoutoctets,bytes);
    MIB2_STATS_NETIF_INC(route,ifinucastpkts);
    MIB2_STATS_NETIF_INC(route,ifoutucastpkts);
    (void)bytes;
    return delivery;
}

static int raw_hdrincl_send_owned(struct kernel_socket *socket, struct pbuf *payload,
    const ip_addr_t *remote, struct netif *route, const ip_addr_t *source)
{
    int result = raw_hdrincl_check_size(payload->tot_len, route);
    if (result) return result;
    if (route == netif_get_loopif()) payload->boaros_loopback_transfer = BOAROS_LOOPBACK_TRANSFER;
    NETIF_SET_HINTS(route, &socket->raw->netif_hints);
    result = lwip_error(boaros_lwip_ip4_raw_header_output(payload, ip_2_ip4(source),
        ip_2_ip4(remote), route, socket->ipv4_multicast_loop));
    NETIF_RESET_HINTS(route);
    return result;
}

static int datagram_send_owned(struct kernel_socket_write_request *request, int caller_only)
{
    struct kernel_socket *socket=request->socket;
    struct socket_udp_pending *pending=socket->udp_pending;
    struct pbuf *payload=request->protocol_payload;
    if (!payload) __builtin_trap();
    if (!caller_only && !pending && !(request->flags & KERNEL_SOCKET_MSG_MORE) &&
        !request->ipv4_pktinfo && udp4_output_socket(socket) && socket->udp &&
        !socket->write_closed && !__atomic_load_n(&socket->udp->boaros_recverr,__ATOMIC_RELAXED) &&
        !boaros_lwip_parallel_enabled()) {
        const struct boaros_udp4_path *stored=&socket->udp->boaros_path4;
        if (stored->ip.generation &&
            stored->ip.generation==boaros_lwip_ipv4_path_generation() &&
            request->payload_size+UDP_HLEN+IP_HLEN<=stored->ip.mtu) {
            int match=0;
            if (request->destination) {
                uint32_t address;
                __builtin_memcpy(&address,request->destination->bytes,sizeof(address));
                match=request->destination->family==KERNEL_SOCKET_AF_INET &&
                    address==stored->ip.destination.addr &&
                    request->destination->port==stored->remote_port;
            } else match=stored->matches_peer;
            if (match) {
                uint8_t *batch=request->udp_batch_interface;
                uint8_t index=0;
                if (batch && stored->ip.interface->boaros_link_flush)
                    index=netif_get_index(stored->ip.interface);
                if (batch && *batch && *batch!=index) {
                    kernel_socket_datagram_flush(*batch);
                    *batch=0;
                }
                int tx_more=index && (request->flags & KERNEL_SOCKET_IO_MORE);
                int error=lwip_error(boaros_udp4_output_resolved(stored,payload,tx_more));
                if (!error && index) *batch=tx_more?index:0;
                request->protocol_payload=NULL;
                kernel_socket_pbuf_free(payload);
                return error ? error : (int)request->payload_size;
            }
        }
        if (request->udp_batch_interface && *request->udp_batch_interface) {
            kernel_socket_datagram_flush(*request->udp_batch_interface);
            *request->udp_batch_interface=0;
        }
    }
    ip_addr_t remote={0};
    uint16_t port=request->destination?request->destination->port:socket->udp?socket->udp->remote_port:0;
    if (pending) {
        remote=pending->remote;
        port=pending->port;
    } else if (request->destination && request->destination->family==KERNEL_SOCKET_AF_INET) {
        IP_SET_TYPE(&remote,IPADDR_TYPE_V4);
        __builtin_memcpy(&ip_2_ip4(&remote)->addr,request->destination->bytes,4);
    } else if (request->destination) {
        if (request->destination->family!=KERNEL_SOCKET_AF_INET6) __builtin_trap();
        IP_SET_TYPE(&remote,IPADDR_TYPE_V6);
        __builtin_memcpy(ip_2_ip6(&remote)->addr,request->destination->bytes,16);
        ip6_addr_set_zone(ip_2_ip6(&remote),(u8_t)request->destination->scope);
    } else ip_addr_copy(remote,socket_ip_pcb(socket)->remote_ip);

    int failure=0;
    if (socket->udp) {
        if (socket->write_closed) failure=-KERNEL_EPIPE;
        else if (!pending && !request->destination && !socket->connected) failure=-KERNEL_EDESTADDRREQ;
        else if (!port) failure=-KERNEL_EINVAL;
    }
    struct netif *route=NULL;
    const ip_addr_t *source=NULL;
    const struct kernel_socket_ipv4_pktinfo *pktinfo=request->ipv4_pktinfo;
    if (pending) pktinfo=pending->has_pktinfo?&pending->pktinfo:NULL;
    if (!IP_IS_V4(&remote)) pktinfo=NULL;
    ip_addr_t specific_source;
    if (pktinfo) ip_addr_set_ip4_u32_val(specific_source,pktinfo->local);
    if (!failure) failure=socket_ip_route(socket,&remote,&route,&source,
        pktinfo?&specific_source:NULL,pktinfo?(uint32_t)pktinfo->ifindex:0);
    if (caller_only && (failure || !IP_IS_V4(&remote) || ip_addr_ismulticast(&remote) ||
        ip_addr_isbroadcast(&remote, route) ||
        (route != netif_get_loopif() && (route->output != etharp_output || !route->boaros_link_submit))))
        return DATAGRAM_REQUIRES_WORKER;
    uint32_t length=request->payload_size+(pending?pending->bytes:0);
    if (!failure && pending && IP_IS_V4(&remote) && length>UDP_MAX_PAYLOAD && socket->udp_errors)
        socket_udp_local_mtu(socket,&remote,route->mtu?route->mtu:UINT16_MAX);
    if (!failure && IP_IS_V6(&remote) && route->mtu &&
        length+48U>nd6_get_destination_mtu(ip_2_ip6(&remote),route)) failure=-KERNEL_EMSGSIZE;

    int more=!!(request->flags&KERNEL_SOCKET_MSG_MORE);
    if (!failure && !more && !pending && socket->udp && protocol_depth==1 && !payload->next) {
        enum udp_delivery delivery = datagram_loopback_deliver(socket->udp,payload,route,source,&remote,
            port,socket->ipv4_ttl);
        if (delivery != UDP_NEEDS_HEADERS) {
            request->protocol_payload=NULL;
            if (!loopback_pending) request->progressed|=SOCKET_WRITE_LOOPBACK_INLINE;
            if (delivery == UDP_RECEIVER_BACKLOG && !request->queued && !boaros_lwip_parallel_enabled())
                request->progressed |= SOCKET_WRITE_RECEIVER_BACKLOG;
            return (int)request->payload_size;
        }
    }
    if (!failure && socket->udp && (pending || more)) {
        uint16_t mtu=more?socket_ipv4_oversize(route,&remote,socket->udp->boaros_ipv4_mtu_discover,
                                             length+UDP_HLEN+IP_HLEN):0;
        if (mtu) {
            if (socket->udp_errors) socket_udp_local_mtu(socket,&remote,mtu);
            failure=-KERNEL_EMSGSIZE;
        }
        if (!failure && !socket->udp->local_port)
            failure=lwip_error(udp_bind(socket->udp,&socket->udp->local_ip,0));
        if (!failure) failure=udp_pending_append(request,&remote,port);
        if (!failure && more) {
            request->progressed=SOCKET_WRITE_DEFERRED;
            return (int)request->payload_size;
        }
        if (!failure) {
            payload=udp_pending_take(socket);
            for (struct pbuf *part=payload;part;part=part->next) {
                part->tot_len=(u16_t)length;
                length-=part->len;
            }
        }
    }
    if (failure) udp_pending_discard(socket);
    else {
        struct ip_pcb *pcb=socket_ip_pcb(socket);
        pcb->ttl=IP_IS_V4(&remote)?socket->ipv4_ttl:64;
        if (socket->udp) {
            udp_set_multicast_ttl(socket->udp,IP_IS_V4(&remote)?socket->multicast_ttl:socket->ipv6_multicast_hops);
            int multicast_loop=IP_IS_V4(&remote)?socket->ipv4_multicast_loop:socket->ipv6_multicast_loop;
            if (!!(socket->udp->flags & UDP_FLAGS_MULTICAST_LOOP) != multicast_loop) {
                BOAROS_LWIP_UDP_INDEX_WRITE(index_guard);
                if (multicast_loop) socket->udp->flags|=UDP_FLAGS_MULTICAST_LOOP;
                else socket->udp->flags&=(uint8_t)~UDP_FLAGS_MULTICAST_LOOP;
            }
            if (route==netif_get_loopif() && !payload->next && !ip_addr_ismulticast(&remote)) {
                /* The outer synchronous send can finish its own input.
                 * Queued requests share the worker's packet budget. */
                payload->boaros_loopback_transfer=protocol_depth==1 && !request->queued?
                    BOAROS_LOOPBACK_TRANSFER_INLINE:BOAROS_LOOPBACK_TRANSFER;
            }
        }
        if (IP_IS_V4(&remote)) {
            payload->boaros_ipv4_tx_mode=pcb->boaros_ipv4_mtu_discover+1;
            if (ip_get_option(pcb,SOF_DONTROUTE)) payload->flags|=PBUF_FLAG_BOAROS_DONTROUTE;
            else payload->flags&=~PBUF_FLAG_BOAROS_DONTROUTE;
        }
        if (socket->raw) {
            failure = request->flags & SOCKET_RAW_HDRINCL ? raw_hdrincl_send_owned(socket,payload,&remote,route,source) :
                lwip_error(raw_sendto_if_src(socket->raw,payload,&remote,route,source));
        } else failure = lwip_error(udp_sendto_if_src(socket->udp,payload,&remote,port,route,source));
        if (failure==-KERNEL_EMSGSIZE && socket->udp_errors && IP_IS_V4(&remote))
            socket_udp_local_mtu(socket,&remote,
                boaros_ipv4_socket_mtu(route,ip_2_ip4(&remote),pcb->boaros_ipv4_mtu_discover,NULL));
        if (!failure && !pktinfo && !more && !pending && udp4_output_socket(socket) &&
            route->boaros_link_submit)
            udp4_remember_path(socket,route,source,&remote,port);
    }
    /* Transfer the sole reference after output has returned and reset the
     * netif hints. The input may free the payload before returning. */
    request->protocol_payload=NULL;
    if (payload->boaros_loopback_transfer==BOAROS_LOOPBACK_INLINE) {
        COST_ADD(NETWORK_LOOP_PACKETS, 1);
        boaros_lwip_udp_loopback_input(route,payload);
        /* An ICMP reply may have put new work on a loopback queue. */
        if (!loopback_pending) request->progressed|=SOCKET_WRITE_LOOPBACK_INLINE;
    } else if (payload->boaros_loopback_transfer!=BOAROS_LOOPBACK_QUEUED)
        kernel_socket_pbuf_free(payload);
    if (route && kernel_veth_is_interface(route))kernel_veth_assist(route);
    return failure?failure:(int)request->payload_size;
}

static int execute_protocol_request(struct kernel_socket_write_request *request)
{
    if(request->operation==SOCKET_PROTOCOL_STREAM) {
        stream_commit_owned(&request,1,0);
        return request->result;
    }
    COST_SCOPE(execution, NETWORK_PROTOCOL_EXEC_TICKS);
    struct kernel_socket *socket=request->socket;
    switch(request->operation) {
    case SOCKET_PROTOCOL_DATAGRAM_PREPARE: return datagram_prepare_payload(request);
    case SOCKET_PROTOCOL_DATAGRAM_SEND: return datagram_send_owned(request,0);
    case SOCKET_PROTOCOL_DATAGRAM_CANCEL: udp_pending_discard(socket);return 0;
    case SOCKET_PROTOCOL_DISPOSE:
        if(!request->protocol_payload)__builtin_trap();
        kernel_socket_pbuf_free(request->protocol_payload);request->protocol_payload=0;return 0;
    case SOCKET_PROTOCOL_FLUSH:
        tcp_flush_output(socket);request->progressed &= (uint8_t)~SOCKET_WRITE_DEFERRED;return 0;
    }
    __builtin_trap();
}

void kernel_socket_datagram_flush(uint8_t interface_index)
{
#if BOAROS_USER_SMP
    BOAROS_LWIP_IP_SCOPE(ip);
    struct netif *interface=netif_get_by_index(interface_index);
    if (interface && interface->boaros_link_flush) interface->boaros_link_flush(interface);
#else
    struct kernel_socket_protocol_scope scope;
    int enter = !caller_owns_protocol();
    if (enter) kernel_socket_protocol_enter(&scope);
    struct netif *interface=netif_get_by_index(interface_index);
    if (interface && interface->boaros_link_flush) interface->boaros_link_flush(interface);
    if (enter) kernel_socket_protocol_leave(&scope);
#endif
}

#if BOAROS_USER_SMP
static int udp4_try_resolved(struct kernel_socket_write_request *request)
{
    if (request->ipv4_pktinfo) return DATAGRAM_REQUIRES_WORKER;
    struct kernel_socket *socket=request->socket;
    if (!__atomic_load_n(&socket->udp->boaros_path4.ip.generation,__ATOMIC_RELAXED))
        return DATAGRAM_REQUIRES_WORKER;
    struct boaros_udp4_path route;
    {
        KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
        const struct boaros_udp4_path *stored=&socket->udp->boaros_path4;
        if (!stored->ip.generation || !network_work_queue || network_stopping ||
            __atomic_load_n(&socket->udp->boaros_recverr,__ATOMIC_RELAXED) ||
            request->payload_size+UDP_HLEN+IP_HLEN>stored->ip.mtu || udp_has_pending(socket) ||
            stored->ip.generation!=boaros_lwip_ipv4_path_generation())
            return DATAGRAM_REQUIRES_WORKER;
        if (request->destination) {
            uint32_t address;
            __builtin_memcpy(&address,request->destination->bytes,sizeof(address));
            if (request->destination->family!=KERNEL_SOCKET_AF_INET ||
                address!=stored->ip.destination.addr || request->destination->port!=stored->remote_port)
                return DATAGRAM_REQUIRES_WORKER;
        } else if (!stored->matches_peer) return DATAGRAM_REQUIRES_WORKER;
        if (!udp4_begin_output_locked(request)) return DATAGRAM_REQUIRES_WORKER;
        route=*stored;
    }
    int result=DATAGRAM_REQUIRES_WORKER;
    if (route.ip.generation==boaros_lwip_ipv4_path_generation()) {
        struct pbuf *payload=request->protocol_payload;
        uint8_t *batch=request->udp_batch_interface;
        uint8_t index=0;
        if (batch && route.ip.interface->boaros_link_flush)
            index=netif_get_index(route.ip.interface);
        if (batch && *batch && *batch!=index) {
            kernel_socket_datagram_flush(*batch);
            *batch=0;
        }
        int more=index && (request->flags & KERNEL_SOCKET_IO_MORE);
        int error=lwip_error(boaros_udp4_output_resolved(&route,payload,more));
        if (!error && index) *batch=more?index:0;
        request->protocol_payload=NULL;
        kernel_socket_pbuf_free(payload);
        result=error ? error : (int)request->payload_size;
    }
    udp4_end_output(request);
    return result;
}

static int udp4_publish_loopback(struct kernel_socket_write_request *request,
                                 struct netif *lo, uint32_t dst_raw, uint16_t dst_port,
                                 const struct udp4_inline_source *inline_data)
{
    struct kernel_socket *socket = request->socket;
    struct pbuf *payload = request->protocol_payload;
    if (!inline_data && (!payload || payload->next)) return DATAGRAM_REQUIRES_WORKER;
    uint32_t charge = request->payload_size ? (uint32_t)request->payload_size : 1U;
    int has_capacity = inline_data || udp_receive_capacity(payload)!=UDP_RX_FULL;

    struct socket_packet *prealloc = NULL;
    for (;;) {
        struct kernel_wait_notification wake;
        struct kernel_wait_cursor async_wake;
        wake.queue = NULL;
        async_wake.queue = NULL;
        int need_alloc = 0;
        int delivered = 0;
        int fallback = 0;
        {
            BOAROS_LWIP_UDP_INDEX_READ(index_guard);
            if ((__atomic_load_n(&fast_loopback_state, __ATOMIC_ACQUIRE) &
                 (LOOPBACK_AVAILABLE | LOOPBACK_LEGACY)) != LOOPBACK_AVAILABLE ||
                packet_taps_active() || !boaros_lwip_raw_input_idle() ||
                network_is_stopping() || udp_has_pending(socket)) {
                fallback = 1;
            }
            struct udp_pcb *sender = socket->udp;
            uint8_t ttl;
            {
                KERNEL_IRQ_LOCK_SCOPE(ep, socket_endpoint_lock(socket));
                fallback |= !sender || socket->write_closed || socket->udp_icmp_error ||
                    (inline_data && (request->payload_size > socket->tx_limit ||
                        socket_ipv4_strict_pmtu(socket->ipv4_mtu_discover))) ||
                    __atomic_load_n(&sender->boaros_recverr, __ATOMIC_RELAXED);
                ttl = socket->ipv4_ttl;
            }
            if (!fallback && !sender->netif_idx && sender->local_port &&
                !(sender->flags & UDP_FLAGS_UDPLITE)) {
                ip_addr_t dst_ip, src_ip;
                uint16_t port = dst_port;
                if (request->destination) {
                    ip_addr_set_ip4_u32_val(dst_ip, dst_raw);
                } else if ((sender->flags & UDP_FLAGS_CONNECTED) &&
                           IP_IS_V4(&sender->remote_ip) && sender->remote_port &&
                           ip4_addr_isloopback(ip_2_ip4(&sender->remote_ip)) &&
                           !ip4_addr_isbroadcast(ip_2_ip4(&sender->remote_ip), lo)) {
                    ip_addr_copy(dst_ip, sender->remote_ip);
                    port = sender->remote_port;
                } else {
                    fallback = 1;
                }
                if (!fallback && ip4_addr_isbroadcast(ip_2_ip4(&dst_ip), lo))
                    fallback = 1;
                if (!fallback) {
                    if (ip4_addr_isany(ip_2_ip4(&sender->local_ip)))
                        ip_addr_set_ip4_u32_val(src_ip, netif_ip4_addr(lo)->addr);
                    else if (IP_IS_V4(&sender->local_ip) &&
                             ip4_addr_isloopback(ip_2_ip4(&sender->local_ip)))
                        ip_addr_copy(src_ip, sender->local_ip);
                    else
                        fallback = 1;
                }
                struct udp_pcb *target_pcb = fallback ? NULL :
                    boaros_lwip_udp4_local_target_ro(lo, &src_ip, &dst_ip, sender->local_port, port);
                struct kernel_socket *target = target_pcb && target_pcb->recv == udp_received &&
                    !(target_pcb->flags & UDP_FLAGS_UDPLITE) ? target_pcb->recv_arg : NULL;
                if (!target) {
                    fallback = 1;
                } else {
                    if (payload) payload->if_idx = netif_get_index(lo);
                    KERNEL_IRQ_LOCK_SCOPE(ep, socket_endpoint_lock(target));
                    if (target->destroying || target->filter) {
                        fallback = 1;
                    } else if (!has_capacity || !udp_receive_fits_locked(target, charge)) {
                        /* A send to a full queue still validates its input. */
                        if (inline_data && !inline_data->buffer) fallback = 1;
                        else {
                            UDP_STATS_INC(udp.memerr);
                            delivered = 2;
                        }
                    } else {
                        struct socket_packet *packet = prealloc;
                        if (packet) {
                            prealloc = NULL;
                        } else if (inline_data && target->udp_inline_spares) {
                            packet = target->udp_inline_spares;
                            target->udp_inline_spares = packet->next;
                            target->udp_inline_spare_count--;
                        } else if (!inline_data && target->udp_spares) {
                            packet = target->udp_spares;
                            target->udp_spares = packet->next;
                            target->udp_spare_count--;
                        } else {
                            need_alloc = 1;
                        }
                        if (packet && inline_data) {
                            /* Copy only after selecting the real peer. Native fixup
                             * cannot sleep. A fault leaves the packet unpublished. */
                            if (inline_data->buffer)
                                __builtin_memcpy(packet->data, inline_data->buffer, request->payload_size);
#if ARCH_UACCESS_NATIVE
                            else if (kernel_copy_from_user_nofault(inline_data->mm, packet->data,
                                        inline_data->address, request->payload_size) != request->payload_size) {
                                prealloc = packet;
                                packet = NULL;
                                fallback = 1;
                            }
#endif
                        }
                        if (packet) {
                            *packet = (struct socket_packet){
                                .payload = payload,
                                .length = inline_data ? (uint32_t)request->payload_size : 0,
                                .loopback = inline_data ? SOCKET_PACKET_LOOPBACK_INLINE : 1,
                            };
                            address_export(target, &src_ip, sender->local_port, &packet->address);
                            packet_set_ipv4(target, packet, lo, ip_2_ip4(&dst_ip), ttl);
                            if (target->rx_bytes > UINT32_MAX - charge) __builtin_trap();
                            target->rx_bytes += charge;
                            if (target->packets_tail) target->packets_tail->next = packet;
                            else target->packets_head = packet;
                            target->packets_tail = packet;
                            (void)kernel_wait_notification_prepare(&target->wait, &wake,
                                KERNEL_POLLIN | KERNEL_POLLRDNORM);
                            if (kernel_wait_queue_registrations(&target->async_events))
                                (void)kernel_wait_cursor_prepare_event(&target->async_events,
                                    &async_wake, KERNEL_ASYNC_POLL_IN, NULL);
                            delivered = 1;
                        }
                    }
                }
            } else {
                fallback = 1;
            }
        }
        if (need_alloc) {
            if (inline_data) {
                KERNEL_NO_RECLAIM_IO;
                enum kernel_heap_status status = kernel_heap_allocate(socket->heap,
                    sizeof(*prealloc) + UDP_LOOPBACK_INLINE_MAX, (void **)&prealloc);
                if (status == KERNEL_HEAP_STATUS_EMPTY) return DATAGRAM_REQUIRES_WORKER;
                if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
            } else prealloc = udp_packet_allocate(socket);
            if (!prealloc) {
                UDP_STATS_INC(udp.memerr);
                request->protocol_payload = NULL;
                if (payload) kernel_socket_pbuf_free(payload);
                return (int)request->payload_size;
            }
            continue;
        }
        if (prealloc) kernel_heap_release(socket->heap, prealloc);
        if (fallback) return DATAGRAM_REQUIRES_WORKER;
        if (delivered == 2) {
            request->protocol_payload = NULL;
            if (payload) kernel_socket_pbuf_free(payload);
            return (int)request->payload_size;
        }
        request->protocol_payload = NULL;
        if (wake.queue || async_wake.queue) {
            uintptr_t irq = arch_interrupt_save();
            if (wake.queue) kernel_wait_notification_wake(&wake);
            if (async_wake.queue) kernel_wait_cursor_wake(&async_wake, 1);
            arch_interrupt_restore(irq);
        }
        return (int)request->payload_size;
    }
}


static int udp4_try_loopback(struct kernel_socket_write_request *request, const struct udp4_inline_source *inline_data)
{
    if (request->socket->netns_tag || request->ipv4_pktinfo || !network_work_queue) return DATAGRAM_REQUIRES_WORKER;
    uint32_t dst_raw = 0;
    uint16_t dst_port = 0;
    if (request->destination) {
        if (request->destination->family != KERNEL_SOCKET_AF_INET)
            return DATAGRAM_REQUIRES_WORKER;
        __builtin_memcpy(&dst_raw, request->destination->bytes, sizeof(dst_raw));
        dst_port = request->destination->port;
        ip4_addr_t dst = {.addr = dst_raw};
        if (!dst_port || !ip4_addr_isloopback(&dst)) return DATAGRAM_REQUIRES_WORKER;
    }
    if ((__atomic_load_n(&fast_loopback_state, __ATOMIC_ACQUIRE) &
         (LOOPBACK_AVAILABLE | LOOPBACK_LEGACY)) != LOOPBACK_AVAILABLE)
        return DATAGRAM_REQUIRES_WORKER;
    struct netif *lo = fast_loopback;
    {
        KERNEL_IRQ_LOCK_SCOPE(state, &socket_state_lock);
        if (!udp4_begin_output_locked(request)) return DATAGRAM_REQUIRES_WORKER;
    }
    int result = udp4_publish_loopback(request, lo, dst_raw, dst_port, inline_data);
    udp4_end_output(request);
    return result;
}

static int datagram_try_caller(struct kernel_socket_write_request *request)
{
    struct kernel_socket *socket = request->socket;
    if (!udp4_output_socket(socket) || (request->flags & KERNEL_SOCKET_MSG_MORE) ||
        !boaros_lwip_parallel_enabled())
        return DATAGRAM_REQUIRES_WORKER;

    int cached=udp4_try_resolved(request);
    if (cached!=DATAGRAM_REQUIRES_WORKER) return cached;
    if (request->udp_batch_interface && *request->udp_batch_interface) {
        /* The next datagram may use a different route or block on the
         * protocol owner. Submit the already admitted prefix first. */
        kernel_socket_datagram_flush(*request->udp_batch_interface);
        *request->udp_batch_interface=0;
    }
    int looped = udp4_try_loopback(request, NULL);
    if (looped != DATAGRAM_REQUIRES_WORKER) return looped;
    if (!kernel_cpu_current()->logical_id ||
        !__atomic_load_n(&protocol_mutex_initialized,__ATOMIC_ACQUIRE))
        return DATAGRAM_REQUIRES_WORKER;

    struct kernel_socket_protocol_scope scope = {0};
    if (!protocol_lock(&scope, 1)) {
        arch_interrupt_restore(scope.interrupts);
        return DATAGRAM_REQUIRES_WORKER;
    }
    int result = DATAGRAM_REQUIRES_WORKER;
    if (scope.outer && boaros_lwip_ip_try_lock(&scope.ip_guard)) {
        int admit;
        {
            KERNEL_IRQ_LOCK_SCOPE(state, &socket_state_lock);
            admit = network_work_queue && !network_stopping && !socket->udp_pending &&
                udp4_begin_output_locked(request);
        }
        /* Only this transaction runs on the caller. Queued input or other
         * work published by output remains the network worker's responsibility. */
        if (admit) {
            COST_SCOPE(execution, NETWORK_PROTOCOL_EXEC_TICKS);
            result = datagram_send_owned(request, 1);
            udp4_end_output(request);
        }
    }
    kernel_socket_protocol_leave(&scope);
    return result;
}
#endif

static int protocol_request(struct kernel_socket_write_request *request,enum socket_protocol_operation operation)
{
    request->operation=operation;
    struct kernel_socket_protocol_scope protocol;
#if BOAROS_COST_DIAGNOSTICS
    int owner_locked = 0;
#endif
#if BOAROS_USER_SMP
    if (operation == SOCKET_PROTOCOL_DATAGRAM_SEND) {
        int result = datagram_try_caller(request);
        if (result != DATAGRAM_REQUIRES_WORKER) return result;
    }
    unsigned cpu=tcp_socket_cpu(request->socket);
    if (cpu) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        /* A loopback sender has to wait for completion either way. Join the
         * existing owner lock queue instead of parking on a second queue
         * and making the worker acquire the same lock on the caller's behalf. */
        int local_stream = operation==SOCKET_PROTOCOL_STREAM && request->socket->tcp_loopback;
        if ((operation==SOCKET_PROTOCOL_STREAM || kernel_cpu_current()->logical_id==cpu) &&
            tcp_owner_lock(&protocol,owner,!local_stream)) {
#if BOAROS_COST_DIAGNOSTICS
            owner_locked = 1;
#endif
            int admit;
            { KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);admit=network_work_queue && !network_stopping &&
                !tcp_owner_stopping(owner) && tcp_socket_cpu(request->socket)==cpu &&
                !request->socket->writes_head &&
                !((request->flags & KERNEL_SOCKET_MSG_MORE) &&
                  (request->socket->work_flags & SOCKET_WORK_OUTPUT)); }
            if (admit) {
                if (operation == SOCKET_PROTOCOL_STREAM) COST_ADD(TCP_STREAM_INLINE, 1);
                /* The owner's lock protects both ends of a local TCP pair.
                 * Publish ordered output in the same turn as the send. */
                struct kernel_socket *socket=request->socket;
                int inline_input=operation==SOCKET_PROTOCOL_STREAM && socket->tcp_loopback &&
                    protocol.outer && socket->tcp && request->reserved<=tcp_mss(socket->tcp) &&
                    !__atomic_load_n(&owner->count,__ATOMIC_RELAXED);
                struct socket_tcp_input_wake pending;
                pending.count = 0;
                struct socket_tcp_input_notifications wakes;
                wakes.count = 0;
                if (inline_input) {
                    owner->defer_local_wake=1;
                    owner->input_wake=&pending;
                }
                int result=execute_protocol_request(request);
                if (inline_input) {
                    if (owner->local_prefix || owner->local_input_queued) tcp_drain_local_input(owner);
                    owner->local_input_queued=0;
                    owner->defer_local_wake=0;
                    owner->input_wake=NULL;
                    tcp_prepare_input_wake(&pending,&wakes);
                }
                request->segments=0;
                kernel_socket_protocol_leave(&protocol);
                tcp_notify_input_waiters(&wakes);
                return result;
            }
            kernel_socket_protocol_leave(&protocol);
        }
        goto queue;
    }
#endif
#if BOAROS_MAX_CPUS > 1
    if (operation==SOCKET_PROTOCOL_STREAM && kernel_cpu_current()->logical_id &&
        __atomic_load_n(&protocol_mutex_initialized,__ATOMIC_ACQUIRE)
#if BOAROS_USER_SMP
        && !__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE)
#endif
        ) {
#if BOAROS_USER_SMP
        protocol=(struct kernel_socket_protocol_scope){0};
#endif
        if (protocol_lock(&protocol,1)) {
            int admit;
            /* 已排队的同流写入不能被越过。COPY 不进入网卡或输入路径；
             * 仅把需要的输出交给原 worker，发送者无须等它返还源码页。 */
            { KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);admit=network_work_queue && !network_stopping &&
                                        !request->socket->writes_head &&
                !((request->flags & KERNEL_SOCKET_MSG_MORE) &&
                  (request->socket->work_flags & SOCKET_WORK_OUTPUT)); }
            if (admit) {
                stream_commit_owned(&request,1,1);
                request->segments=0;
            }
            kernel_socket_protocol_leave(&protocol);
            if (admit) return request->result;
        } else arch_interrupt_restore(protocol.interrupts);
    }
#endif
    if(protocol_enter(&protocol,network_work_queue!=0,1)) {
#if BOAROS_USER_SMP
        if (tcp_socket_cpu(request->socket)) {
            kernel_socket_protocol_leave(&protocol);
            goto queue;
        }
#endif
        int result;
        result=network_is_stopping() && operation<SOCKET_PROTOCOL_DISPOSE?-KERNEL_EIO:0;
        if (!result && operation==SOCKET_PROTOCOL_STREAM &&
            (request->flags & KERNEL_SOCKET_MSG_MORE)) {
            /* A remote COPY can have returned before CPU0 emits it. Complete
             * that older output decision before installing this send's hint. */
            unsigned pending;
            { SOCKET_STATE(state);
              pending=request->socket->work_flags & (SOCKET_WORK_OUTPUT|SOCKET_WORK_PUSH);
              request->socket->work_flags &= ~pending; }
            if ((pending & SOCKET_WORK_PUSH) && request->socket->tcp)
                boaros_lwip_tcp_push(request->socket->tcp);
            if (pending & SOCKET_WORK_OUTPUT) tcp_flush_output(request->socket);
        }
#if BOAROS_USER_SMP
        int udp_output=!result && operation==SOCKET_PROTOCOL_DATAGRAM_SEND &&
            udp4_output_socket(request->socket) && boaros_lwip_parallel_enabled();
        if (udp_output) {
            int claimed;
            {
                KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
                claimed=udp4_begin_output_locked(request);
            }
            if (!claimed) {
                kernel_socket_protocol_leave(&protocol);
                goto queue;
            }
        }
#endif
        if(!result)result=execute_protocol_request(request);
#if BOAROS_USER_SMP
        if (udp_output) udp4_end_output(request);
#endif
        request->segments=0;
        if(result>=0 && operation!=SOCKET_PROTOCOL_DATAGRAM_PREPARE &&
            operation!=SOCKET_PROTOCOL_DATAGRAM_CANCEL && operation!=SOCKET_PROTOCOL_DISPOSE &&
            !(request->progressed & (SOCKET_WRITE_DEFERRED|SOCKET_WRITE_LOOPBACK_INLINE)))
            service_inline(&protocol);
        kernel_socket_protocol_leave(&protocol);return result;
    }
#if BOAROS_USER_SMP
queue:;
#endif
    SOCKET_STATE(state);
    int stopped=network_stopping && operation<SOCKET_PROTOCOL_DISPOSE;
#if BOAROS_USER_SMP
    unsigned queued_cpu=tcp_socket_cpu(request->socket);
    if(queued_cpu && tcp_owner_at(queued_cpu)->stopping) stopped=1;
#endif
    if(!network_work_queue || stopped) {
        if(operation>=SOCKET_PROTOCOL_DISPOSE)__builtin_trap();
        request->segments=0;return -KERNEL_EIO;
    }
    struct kernel_socket *socket=request->socket;
    if(request->queued || request->next || !request->pin)__builtin_trap();
    COST_SCOPE(queued, NETWORK_PROTOCOL_QUEUE_TICKS);
    COST_ADD(NETWORK_PROTOCOL_QUEUED, 1);
#if BOAROS_COST_DIAGNOSTICS
    if (operation == SOCKET_PROTOCOL_STREAM)
        kernel_cost_add(owner_locked ? COST_TCP_STREAM_QUEUED_ORDER : COST_TCP_STREAM_QUEUED_BUSY, 1);
    else if (operation == SOCKET_PROTOCOL_FLUSH) COST_ADD(TCP_FLUSH_QUEUED, 1);
    request->queued_ticks=kernel_cost_clock();
#endif
    request->queued=1;
    if(socket->writes_tail)socket->writes_tail->next=request;else socket->writes_head=request;
    /* 入队只发布待服务请求；STREAM/FLUSH 按实际窗口与 IO_MORE 决定输出。 */
    socket->writes_tail=request;socket_schedule(socket,0);
    while(request->queued) {
        COST_ADD(NETWORK_PROTOCOL_PARKS, 1);
        enum kernel_wait_wake_reason reason;
        if(kernel_wait_prepare(0,0,0,&request->completion)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        uintptr_t interrupts=socket_state_unlock_wait(&state);
        if(kernel_wait_park(&request->completion,&reason)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        if(kernel_wait_finish(&request->completion)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        arch_interrupt_restore(interrupts);socket_state_acquire(&state);
    }
#if BOAROS_COST_DIAGNOSTICS
    COST_ADD(NETWORK_PROTOCOL_DISPATCH_TICKS,request->executing_ticks-request->queued_ticks);
    COST_ADD(NETWORK_PROTOCOL_RESUME_TICKS,kernel_cost_clock()-request->completed_ticks);
#endif
    return request->result;
}
int kernel_socket_stream_commitv(struct kernel_socket_write_request *request,
    const struct kernel_socket_write_segment *segments,unsigned count,uint32_t flags)
{
    if(request->segments || !segments || !count)__builtin_trap();
    request->segments=segments;request->segment_count=count;request->flags=flags;
    return protocol_request(request,SOCKET_PROTOCOL_STREAM);
}

#if BOAROS_USER_SMP
int kernel_socket_stream_preparev(struct kernel_socket_write_request *request,
    const struct kernel_socket_write_segment *segments,unsigned count,uint32_t size)
{
    unsigned mss=request->tcp_prepare_mss;
    /* Keep short writes in the normal path, where they can extend a tail. */
    if (!mss || size<2*mss || size>65536U) return 0;
    if (!segments || !count || size>request->reserved || request->tcp_prepare_size ||
        request->tcp_prepared || request->segments) __builtin_trap();
    request->tcp_prepare_size=size;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag preparing=kernel_cost_capture();
    uint64_t started=preparing.epoch?kernel_cost_clock():0;
#endif
    err_t error=boaros_lwip_tcp_preparev_flags(segments,count,size,(u16_t)mss,
        !request->socket->tcp_loopback,&request->tcp_prepared);
#if BOAROS_COST_DIAGNOSTICS
    if (preparing.epoch)
        kernel_cost_add_tag(preparing,COST_NETWORK_PREPARE_TICKS,kernel_cost_clock()-started);
#endif
    if (error!=ERR_OK && error!=ERR_MEM) __builtin_trap();
    /* Keep the user's page loans when the shared heap could not prepare
     * the first packet. The connection owner can try its loopback buffer. */
    if (error==ERR_MEM && !request->tcp_prepared && request->socket->tcp_loopback) {
        request->tcp_prepare_size=0;
        return 0;
    }
    request->tcp_prepare_failed=error==ERR_MEM;
    return 1;
}

int kernel_socket_stream_publish(struct kernel_socket_write_request *request,uint32_t flags)
{
    if (!request->tcp_prepare_size) __builtin_trap();
    request->flags=flags;
    int result=protocol_request(request,SOCKET_PROTOCOL_STREAM);
    discard_tcp_prepared(request);
    return result;
}
#endif
int kernel_socket_stream_commit(struct kernel_socket_write_request *request,
    const void *buffer, uint32_t size, uint32_t flags)
{
    const struct kernel_socket_write_segment segment = {buffer, size};
    return kernel_socket_stream_commitv(request, &segment, 1, flags);
}

int kernel_socket_shutdown(struct kernel_socket *socket,int how)
{
    if(how<0 || how>2)return -KERNEL_EINVAL;
    if (socket->domain==KERNEL_SOCKET_DOMAIN_NETLINK || socket->domain==KERNEL_SOCKET_DOMAIN_PACKET)
        return -KERNEL_EOPNOTSUPP;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_UNIX) {
        SOCKET_STATE(state);
        if(how!=1)socket->read_closed=1;
        if(how!=0)socket->write_closed=1;
        if(socket->peer && socket_connection_oriented(socket)) {
            if(how!=1)socket->peer->write_closed=1;
            if(how!=0)socket->peer->peer_closed=socket->peer->read_closed=1;
        }
        wake_socket(socket);
        if(socket->peer) {
            wake_socket(socket->peer);
            if (socket_connection_oriented(socket) && how!=0)
                socket_async(socket->peer,how==2?KERNEL_ASYNC_POLL_HUP:KERNEL_ASYNC_POLL_IN);
        }
        return 0;
    }
    struct kernel_socket_protocol_scope protocol;socket_protocol_enter(&protocol,socket);
    SOCKET_ENDPOINT(state,socket);
    int result=socket->connected?0:-KERNEL_ENOTCONN;
    int close_tx=how!=0 && !socket->write_closed;
#if BOAROS_USER_SMP
    int reap=socket->receive_credit || socket->retired_head;
#endif
    if(how!=1)socket->read_closed=1;
    if(close_tx) {
        udp4_forget_path(socket);
        socket->write_closed=1;
        if(socket->peer && socket_connection_oriented(socket))socket->peer->peer_closed=1;
    }
    wake_socket(socket);if(socket->peer)wake_socket(socket->peer);
    socket_state_release(&state);
    if(close_tx && socket->tcp && socket->connected && !socket->listening) {
        boaros_lwip_tcp_push(socket->tcp);
        err_t error=tcp_shutdown(socket->tcp,0,1);
        if(error!=ERR_OK)result=lwip_error(error);
    }
    /* tcp_shutdown attempts FIN output before returning. An established
     * shard already has a timer for delayed ACK and FIN retries. */
#if BOAROS_USER_SMP
    if (!protocol.tcp_owner || reap || (socket->tcp && (socket->tcp->unsent ||
        (socket->tcp->flags&TF_ACK_NOW) || socket->tcp->state==TIME_WAIT)))
#endif
        socket_schedule(socket,SOCKET_WORK_REAP|SOCKET_WORK_OUTPUT);
    service_inline(&protocol);kernel_socket_protocol_leave(&protocol);return result;
}

static __attribute__((noinline)) int socket_set_ipv4_recverr(struct kernel_socket *socket, int value)
{
    if (!kernel_socket_is_udp(socket) || kernel_socket_family(socket)!=KERNEL_SOCKET_AF_INET) return -KERNEL_ENOPROTOOPT;
    struct kernel_socket_protocol_scope protocol;
    kernel_socket_protocol_enter(&protocol);
    struct socket_udp_errors *errors=socket->udp_errors;
    int result=0;
    if (value && !errors) {
        enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*errors),(void **)&errors);
        if (status==KERNEL_HEAP_STATUS_EMPTY) result=-KERNEL_ENOMEM;
        else if (status!=KERNEL_HEAP_STATUS_OK) __builtin_trap();
    }
    if (!result) {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        socket->udp_errors=value?errors:NULL;
        __atomic_store_n(&socket->udp->boaros_recverr,value!=0,__ATOMIC_RELAXED);
    }
    if (!value) socket_udp_error_purge(errors,socket->heap);
    kernel_socket_protocol_leave(&protocol);
    return result;
}

static __attribute__((noinline)) int socket_set_reuseport(struct kernel_socket *socket, int value)
{
    struct kernel_socket_protocol_scope protocol;
    int inet=socket->domain==KERNEL_SOCKET_DOMAIN_INET;
    if (!inet && value) return -KERNEL_EOPNOTSUPP;
    if (inet) socket_protocol_enter(&protocol,socket);
    {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        socket->reuseport=value!=0;
    }
    struct ip_pcb *pcb=socket_ip_pcb(socket);
    if (pcb) {
#if BOAROS_USER_SMP
        struct kernel_raw_guard udp_guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
        if (socket->udp) kernel_raw_rwlock_write_acquire(&boaros_lwip_udp_index_lock, &udp_guard);
#endif
        if (value) ip_set_option(pcb,SOF_REUSEPORT|SOF_SHARED_BIND);
        else ip_reset_option(pcb,SOF_REUSEPORT);
    }
    if (inet) kernel_socket_protocol_leave(&protocol);
    return 0;
}

static __attribute__((noinline)) int socket_set_ipv4_hdrincl(struct kernel_socket *socket,int value)
{
    if (!kernel_socket_is_ipv4_raw(socket)) return -KERNEL_ENOPROTOOPT;
    KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
    socket->ipv4_hdrincl=value!=0;
    return 0;
}

static __attribute__((noinline)) int socket_set_ipv4_mtu_discover(struct kernel_socket *socket,int value)
{
    if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) return -KERNEL_ENOPROTOOPT;
    if ((unsigned)value>BOAROS_IPV4_PMTUDISC_OMIT) return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope protocol;
    socket_protocol_enter(&protocol,socket);
    udp4_forget_path(socket);
    if (socket->tcp && !socket->listening) socket->tcp->boaros_path4.generation=0;
    {
        KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
        __atomic_store_n(&socket->ipv4_mtu_discover,(uint8_t)value,__ATOMIC_RELAXED);
    }
    struct ip_pcb *pcb=socket_ip_pcb(socket);
    if (pcb) pcb->boaros_ipv4_mtu_discover=(uint8_t)value;
    kernel_socket_protocol_leave(&protocol);
    return 0;
}

static __attribute__((noinline)) int socket_set_option_common(struct kernel_socket *socket,
    enum kernel_socket_option option, int value)
{
#if BOAROS_USER_SMP
    /* Before connect or the accepted child's first send there is no
     * queued user data. The endpoint lock serializes the policy handoff. */
    if (option==KERNEL_SOCKET_NODELAY &&
        (__atomic_load_n(&socket->tcp_unstarted,__ATOMIC_RELAXED) ||
         __atomic_load_n(&socket->tcp_before_write,__ATOMIC_RELAXED))) {
        SOCKET_ENDPOINT(state,socket);
        if (__atomic_load_n(&socket->tcp_unstarted,__ATOMIC_RELAXED) || socket->tcp_before_write) {
            socket->nodelay=value!=0;
            return 0;
        }
    }
#endif
    if (option==KERNEL_SOCKET_IPV4_PKTINFO || option==KERNEL_SOCKET_IPV4_RECVTTL) {
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) return -KERNEL_ENOPROTOOPT;
        SOCKET_ENDPOINT(state,socket);
        uint8_t flag=option==KERNEL_SOCKET_IPV4_PKTINFO ?
            KERNEL_SOCKET_IPV4_CONTROL_PKTINFO : KERNEL_SOCKET_IPV4_CONTROL_TTL;
        if (value) socket->ipv4_control|=flag;
        else socket->ipv4_control&=(uint8_t)~flag;
        return 0;
    }
    if (option==KERNEL_SOCKET_KEEPIDLE || option==KERNEL_SOCKET_KEEPINTVL ||
        option==KERNEL_SOCKET_KEEPCNT) {
        if (!kernel_socket_is_tcp(socket)) return -KERNEL_ENOPROTOOPT;
        if (value<1 || value>(option==KERNEL_SOCKET_KEEPCNT?127:32767)) return -KERNEL_EINVAL;
        struct kernel_socket_protocol_scope protocol;socket_protocol_enter(&protocol,socket);
        uint32_t converted=option==KERNEL_SOCKET_KEEPCNT?(uint32_t)value:(uint32_t)value*1000U;
        /* Listen PCBs are smaller than active PCBs. Retain policy on the endpoint
         * and install it on accepted children, never access an active-only field. */
        uint32_t *policy=option==KERNEL_SOCKET_KEEPIDLE?&socket->keep_idle:
            option==KERNEL_SOCKET_KEEPINTVL?&socket->keep_intvl:&socket->keep_cnt;
        { SOCKET_ENDPOINT(state,socket); *policy=converted; }
        if (socket->tcp && !socket->listening) {
            if(option==KERNEL_SOCKET_KEEPIDLE)socket->tcp->keep_idle=converted;
            else if(option==KERNEL_SOCKET_KEEPINTVL)socket->tcp->keep_intvl=converted;
            else socket->tcp->keep_cnt=converted;
        }
        /* lwIP checks elapsed idle time at its existing slow timer; no new
         * per-socket timer/worker, and no restart of the last-activity clock. */
        kernel_socket_protocol_leave(&protocol);return 0;
    }
    if (option == KERNEL_SOCKET_PASSCRED || option == KERNEL_SOCKET_OOBINLINE) {
        SOCKET_ENDPOINT(state,socket);
        if (option == KERNEL_SOCKET_PASSCRED) socket->passcred = value != 0;
        else socket->oobinline = value != 0;
        return 0;
    }
    int force = option==KERNEL_SOCKET_SNDBUFFORCE || option==KERNEL_SOCKET_RCVBUFFORCE;
    int send = option==KERNEL_SOCKET_SNDBUF || option==KERNEL_SOCKET_SNDBUFFORCE;
    if (send || option==KERNEL_SOCKET_RCVBUF || option==KERNEL_SOCKET_RCVBUFFORCE) {
        if (force && !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN))
            return -KERNEL_EPERM;
        struct kernel_socket_protocol_scope protocol;
        int tcp=kernel_socket_is_tcp(socket);
        if (tcp) socket_protocol_enter(&protocol,socket);
        uint32_t limit = force && value<0 ? 0U : (uint32_t)value;
        uint32_t minimum = send ? 4608U : 2304U;
        uint32_t maximum=INT32_MAX/2U;
        if (!force) {
            uint32_t ceiling=kernel_socket_buffer_max(send);
            if (socket->domain==KERNEL_SOCKET_DOMAIN_INET)
                maximum=tcp ? 256U*1024U : (!send && kernel_socket_is_udp(socket) ?
                    UDP_RECEIVE_LIMIT/2U : 32768U);
            if (maximum>ceiling) maximum=ceiling;
        }
        if(limit>maximum)limit=maximum;
        limit *= 2;
        if (limit < minimum) limit = minimum;
        SOCKET_ENDPOINT(state,socket);
#if BOAROS_USER_SMP
        uint32_t previous_receive_limit=socket->rx_limit;
#endif
        if (send) {
            socket->tx_limit = limit;
            if (tcp) {
                socket->tcp_send_fixed=1;
                socket->tcp_send_stalled=0;
                socket->tcp_send_pressure=0;
                if (socket->tcp) boaros_lwip_tcp_set_send_limit(socket->tcp,limit);
                tcp_publish_capacity_locked(socket);
            }
        }
        else {
            socket->rx_limit = limit;
            if (kernel_socket_is_udp(socket)) socket->udp_recv_fixed = 1;
            if (tcp) {
                socket->tcp_recv_fixed=1;
                socket->tcp_recv_consumed=0;
            }
            /* UNIX接收缓存值可查询，但不能替发送者归还在途内存。 */
        }
        wake_socket(socket);
        socket_state_release(&state);
        if (!send && tcp && socket->tcp) {
            tcp_set_receive_limit(socket->tcp,limit);
#if BOAROS_USER_SMP
            /* Readers use the previous watermark to decide whether work
             * has been queued. Drain that credit before releasing the PCB. */
            if (limit<previous_receive_limit && tcp_socket_cpu(socket) && !socket->tcp_loopback)
                retire_received(socket);
#endif
        }
        if (tcp) kernel_socket_protocol_leave(&protocol);
        return 0;
    }
    struct kernel_socket_protocol_scope saved;
    if(socket->domain==KERNEL_SOCKET_DOMAIN_INET)socket_protocol_enter(&saved,socket);
    int result = 0;
    struct ip_pcb *pcb = socket_ip_pcb(socket);
    switch (option) {
    case KERNEL_SOCKET_REUSEADDR:
    case KERNEL_SOCKET_KEEPALIVE: {
        uint8_t flag = option == KERNEL_SOCKET_REUSEADDR ? SOF_REUSEADDR : SOF_KEEPALIVE;
        { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));
          if (option == KERNEL_SOCKET_REUSEADDR) socket->reuseaddr = value != 0;
          else socket->keepalive = value != 0; }
        if (pcb != 0) {
#if BOAROS_USER_SMP
            struct kernel_raw_guard udp_guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
            if (socket->udp) kernel_raw_rwlock_write_acquire(&boaros_lwip_udp_index_lock, &udp_guard);
#endif
            if (value) ip_set_option(pcb, flag | (flag == SOF_REUSEADDR ? SOF_SHARED_BIND : 0));
            else ip_reset_option(pcb, flag);
        }
        break;
    }
    case KERNEL_SOCKET_DONTROUTE:
        { SOCKET_ENDPOINT(state,socket); socket->dont_route=value!=0; }
        if (pcb) {
            {
#if BOAROS_USER_SMP
                struct kernel_raw_guard udp_guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
                if (socket->udp) kernel_raw_rwlock_write_acquire(&boaros_lwip_udp_index_lock,&udp_guard);
#endif
                if (value) ip_set_option(pcb,SOF_DONTROUTE);
                else ip_reset_option(pcb,SOF_DONTROUTE);
            }
            if (socket->tcp && !socket->listening) socket->tcp->boaros_path4.generation=0;
            udp4_forget_path(socket);
        }
        break;
    case KERNEL_SOCKET_BROADCAST:
        {SOCKET_ENDPOINT(state,socket);socket->broadcast=value!=0;}
        if(pcb) {
#if BOAROS_USER_SMP
            struct kernel_raw_guard udp_guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
            if (socket->udp) kernel_raw_rwlock_write_acquire(&boaros_lwip_udp_index_lock, &udp_guard);
#endif
            if(value)ip_set_option(pcb,SOF_BROADCAST);else ip_reset_option(pcb,SOF_BROADCAST);
        }
        break;
    case KERNEL_SOCKET_IPV4_TTL:
        if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET) {result=-KERNEL_ENOPROTOOPT;break;}
        if(value==-1)value=64;
        if(value<1 || value>255) {result=-KERNEL_EINVAL;break;}
        udp4_forget_path(socket);
        {SOCKET_ENDPOINT(state,socket);socket->ipv4_ttl=(uint8_t)value;}
        if(pcb && IP_IS_V4(&pcb->local_ip))pcb->ttl=(u8_t)value;
        break;
    case KERNEL_SOCKET_IPV6_MULTICAST_HOPS:
    case KERNEL_SOCKET_IPV6_MULTICAST_LOOP:
    case KERNEL_SOCKET_IPV6_MULTICAST_ALL:
        if(socket->family!=KERNEL_SOCKET_AF_INET6) {result=-KERNEL_ENOPROTOOPT;break;}
        if(option==KERNEL_SOCKET_IPV6_MULTICAST_HOPS && socket->type==SOCKET_STREAM) {result=-KERNEL_ENOPROTOOPT;break;}
        if(option==KERNEL_SOCKET_IPV6_MULTICAST_HOPS && (value< -1 || value>255)) {result=-KERNEL_EINVAL;break;}
        if(option==KERNEL_SOCKET_IPV6_MULTICAST_LOOP && value!=0 && value!=1) {result=-KERNEL_EINVAL;break;}
        {SOCKET_ENDPOINT(state,socket);
          if(option==KERNEL_SOCKET_IPV6_MULTICAST_HOPS)socket->ipv6_multicast_hops=value<0?1:(uint8_t)value;
          else if(option==KERNEL_SOCKET_IPV6_MULTICAST_LOOP)socket->ipv6_multicast_loop=!!value;
          else socket->ipv6_multicast_all=!!value;}
        break;
    case KERNEL_SOCKET_MULTICAST_TTL:
        if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET) {result=-KERNEL_ENOPROTOOPT;break;}
        if(socket->type==SOCKET_STREAM) {result=-KERNEL_EINVAL;break;}
        if(value==-1)value=1;
        if(value<0 || value>255) {result=-KERNEL_EINVAL;break;}
        {SOCKET_ENDPOINT(state,socket);socket->multicast_ttl=(uint8_t)value;}
        if(socket->raw)raw_set_multicast_ttl(socket->raw,(u8_t)value);
        if(socket->udp)udp_set_multicast_ttl(socket->udp,(u8_t)value);
        break;
    case KERNEL_SOCKET_IPV4_MULTICAST_LOOP:
    case KERNEL_SOCKET_IPV4_MULTICAST_ALL:
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) {result=-KERNEL_ENOPROTOOPT;break;}
        if (option==KERNEL_SOCKET_IPV4_MULTICAST_ALL && value!=0 && value!=1) {
            result=-KERNEL_EINVAL; break;
        }
        { SOCKET_ENDPOINT(state,socket);
          if(option==KERNEL_SOCKET_IPV4_MULTICAST_LOOP)socket->ipv4_multicast_loop=!!value;
          else socket->ipv4_multicast_all=!!value; }
        break;
    case KERNEL_SOCKET_CORK: {
        int push;
        if (!kernel_socket_is_tcp(socket)) { result = -KERNEL_ENOPROTOOPT; break; }
        { SOCKET_ENDPOINT(state,socket);socket->cork = value != 0;push=socket->nodelay; }
        if (socket->tcp && !socket->listening) {
            socket->tcp->boaros_cork = value != 0;
            if (!value) {
                socket->tcp->boaros_output_more = 0;
                boaros_lwip_tcp_cork_cancel(socket->tcp);
                /* Uncork alone restores normal Minshall. NODELAY additionally
                 * requests a push, including bytes blocked by the old window. */
                if (push) boaros_lwip_tcp_push(socket->tcp);
                tcp_flush_output(socket);
            }
        }
        break;
    }
    case KERNEL_SOCKET_NODELAY:
        if (socket->domain != KERNEL_SOCKET_DOMAIN_INET || socket->type != SOCKET_STREAM) { result = -KERNEL_ENOPROTOOPT; break; }
        { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->nodelay = value != 0; }
        if (socket->tcp != 0 && !socket->listening) {
            if (value) {
                tcp_nagle_disable(socket->tcp);
                boaros_lwip_tcp_push(socket->tcp);
                tcp_flush_output(socket);
            } else tcp_nagle_enable(socket->tcp);
        }
        break;
    case KERNEL_SOCKET_BIND_ADDRESS_NO_PORT:
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) {result=-KERNEL_ENOPROTOOPT;break;}
        { SOCKET_ENDPOINT(state,socket);socket->bind_address_no_port=value!=0; }
        break;
    case KERNEL_SOCKET_IPV6_ADDRFORM:
        if (socket->family!=KERNEL_SOCKET_AF_INET6) {result=-KERNEL_ENOPROTOOPT;break;}
        if (value!=KERNEL_SOCKET_AF_INET) {result=-KERNEL_EINVAL;break;}
        if (socket->udp_pending && IP_IS_V6(&socket->udp_pending->remote)) {result=-KERNEL_EBUSY;break;}
        if (!socket->connected || !pcb || (socket->tcp && socket->tcp->state!=ESTABLISHED)) {
            result=-KERNEL_ENOTCONN;break;
        }
        if (socket->v6only || !IP_IS_V4(&pcb->remote_ip)) {result=-KERNEL_EADDRNOTAVAIL;break;}
        if (socket->udp) socket_ipv6_members_release(socket);
        {
#if BOAROS_USER_SMP
            struct kernel_raw_guard udp_guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
            if (socket->udp) kernel_raw_rwlock_write_acquire(&boaros_lwip_udp_index_lock,&udp_guard);
#endif
            SOCKET_ENDPOINT(state,socket);
            pcb->boaros_reuseport_v6=0;
            socket->ipv6_multicast_index=0;
            if (socket->explicit_bind && ip_addr_isany(&socket->udp_bind_ip))
                ip_addr_set_zero_ip4(&socket->udp_bind_ip);
            __atomic_store_n(&socket->family,KERNEL_SOCKET_AF_INET,__ATOMIC_RELEASE);
            address_export(socket,&pcb->remote_ip,socket->udp?socket->udp->remote_port:socket->tcp->remote_port,&socket->saved_peer);
            address_export(socket,&pcb->local_ip,local_port(socket),&socket->saved_local);
        }
        break;
    case KERNEL_SOCKET_V6ONLY:
        if (socket->family != KERNEL_SOCKET_AF_INET6) { result = -KERNEL_ENOPROTOOPT; break; }
        if ((socket->udp != 0 && socket->udp->local_port != 0) ||
            (socket->tcp != 0 && socket->tcp->local_port != 0)) { result = -KERNEL_EINVAL; break; }
        { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->v6only=value!=0; }
        if (pcb != 0) {
            ip_addr_set_zero_ip6(&pcb->local_ip);
            if (!value) IP_SET_TYPE(&pcb->local_ip, IPADDR_TYPE_ANY);
        }
        break;
    default: result = -KERNEL_ENOPROTOOPT;
    }
    if(socket->domain==KERNEL_SOCKET_DOMAIN_INET)kernel_socket_protocol_leave(&saved);
    return result;
}

int kernel_socket_set_option(struct kernel_socket *socket,
    enum kernel_socket_option option, int value)
{
    if (option==KERNEL_SOCKET_DOMAIN || option==KERNEL_SOCKET_PROTOCOL)
        return -KERNEL_ENOPROTOOPT;
    if (option==KERNEL_SOCKET_IPV4_RECVERR) return socket_set_ipv4_recverr(socket,value);
    if (option==KERNEL_SOCKET_REUSEPORT) return socket_set_reuseport(socket,value);
    if (option==KERNEL_SOCKET_IPV4_HDRINCL) return socket_set_ipv4_hdrincl(socket,value);
    if (option==KERNEL_SOCKET_IPV4_MTU_DISCOVER) return socket_set_ipv4_mtu_discover(socket,value);
    return socket_set_option_common(socket,option,value);
}

/* Called only while the PCB's protocol owner is held. Queue-derived statistics
 * are sampled on query/retirement, never by walking queues on normal packets. */
static void tcp_info_snapshot(const struct tcp_pcb *pcb, struct kernel_socket_tcp_info *info)
{
    *info=(struct kernel_socket_tcp_info){.pacing_rate=UINT64_MAX,.max_pacing_rate=UINT64_MAX};
    info->state=linux_tcp_state(pcb->state);
    if(pcb->state==LISTEN)return;
    info->ca_state=(pcb->flags&TF_RTO)?4:(pcb->flags&TF_INFR)?3:pcb->dupacks?1:0;
    info->retransmits=pcb->boaros_rto_retries;
    info->backoff=pcb->persist_backoff?(uint8_t)(pcb->persist_backoff-1):pcb->boaros_rto_backoff;
    info->probes=pcb->persist_backoff?pcb->persist_probe:pcb->keep_cnt_sent;
#if LWIP_TCP_TIMESTAMPS
    if(pcb->flags&TF_TIMESTAMP)info->options|=1;
#endif
#if LWIP_TCP_SACK_OUT
    if(pcb->flags&TF_SACK)info->options|=2;
#endif
#if LWIP_WND_SCALE
    if(pcb->flags&TF_WND_SCALE) {
        info->options|=4;info->scales=(uint8_t)(pcb->snd_scale|(pcb->rcv_scale<<4));
    }
#endif
    info->rto_us=(uint32_t)pcb->rto*TCP_SLOW_INTERVAL*1000U;
    info->ato_us=TCP_FAST_INTERVAL*1000U;
    info->snd_mss=tcp_mss(pcb);info->rcv_mss=pcb->boaros_rcv_mss;
    for(const struct tcp_seg *seg=pcb->unacked;seg;seg=seg->next) {
        info->unacked++;if(seg->flags&TF_SEG_RETRANSMITTED)info->retrans++;
        if(seg->flags&TF_SEG_LOST)info->lost++;
    }
    for(const struct tcp_seg *seg=pcb->unsent;seg;seg=seg->next) {
        info->notsent_bytes+=seg->len-seg->boaros_sent_bytes;
        if(seg->flags&TF_SEG_SENT) {
            info->unacked++;if(seg->flags&TF_SEG_LOST)info->lost++;
        }
    }
    info->last_data_sent=(tcp_ticks-pcb->boaros_last_sent)*TCP_SLOW_INTERVAL;
    info->last_data_recv=(tcp_ticks-pcb->boaros_last_recv)*TCP_SLOW_INTERVAL;
    info->last_ack_recv=(tcp_ticks-pcb->boaros_last_ack)*TCP_SLOW_INTERVAL;
    info->pmtu=pcb->boaros_pmtu;
    if(IP_IS_V6(&pcb->remote_ip)) {
        unsigned overhead=60;
#if LWIP_TCP_TIMESTAMPS
        if(pcb->flags&TF_TIMESTAMP)overhead+=12;
#endif
        if(info->pmtu>overhead && info->snd_mss>info->pmtu-overhead)
            info->snd_mss=info->pmtu-overhead;
    }
    info->rcv_ssthresh=info->rcv_space=pcb->boaros_rcv_capacity;
    info->rtt_us=(uint32_t)pcb->sa*TCP_SLOW_INTERVAL*1000U/8U;
    info->rttvar_us=(uint32_t)pcb->sv*TCP_SLOW_INTERVAL*1000U/4U;
    if(info->snd_mss) {
        info->snd_ssthresh=pcb->ssthresh/info->snd_mss;
        info->snd_cwnd=pcb->cwnd/info->snd_mss;
    }
    info->advmss=pcb->boaros_advmss;info->reordering=3;
    info->total_retrans=pcb->boaros_total_retrans;
    info->bytes_acked=pcb->boaros_bytes_acked;info->bytes_received=pcb->boaros_bytes_received;
    info->segs_in=pcb->boaros_segs_in;info->segs_out=pcb->boaros_segs_out;
    info->data_segs_in=pcb->boaros_data_in;info->data_segs_out=pcb->boaros_data_out;
    info->bytes_sent=pcb->boaros_bytes_sent;info->bytes_retrans=pcb->boaros_bytes_retrans;
    info->min_rtt_us=pcb->boaros_min_rtt;info->delivered=pcb->boaros_delivered;
    info->rcv_ooopack=pcb->boaros_ooopack;info->snd_wnd=pcb->snd_wnd;
    /* No rate/chronograph sampling, ECN/DSACK processing, or sender reorder
     * detection is enabled; their fields remain zero, not measured results. */
    /* No SACK scoreboard, FACK, or receive-side RTT estimator in this stack.
     * last_ack_sent is also unrecorded (Linux keeps this ABI field zero). */
}
static void socket_tcp_info_retire(struct tcp_pcb *pcb)
{
    if(pcb->errf!=tcp_failed || !pcb->callback_arg)return;
    struct kernel_socket *socket=pcb->callback_arg;
    tcp_info_snapshot(pcb,&socket->retired_info);
    socket->retired_info.state=7;
    socket->retired_info_ms=sys_now();
}
int kernel_socket_tcp_info(struct kernel_socket *socket, struct kernel_socket_tcp_info *info)
{
    if(!kernel_socket_is_tcp(socket))return -KERNEL_ENOPROTOOPT;
    _Static_assert(sizeof(*info)==232,"Linux TCP_INFO through snd_wnd");
    _Static_assert(offsetof(struct kernel_socket_tcp_info,total_retrans)==100,"Linux total_retrans offset");
    _Static_assert(offsetof(struct kernel_socket_tcp_info,snd_wnd)==228,"Linux snd_wnd offset");
    struct kernel_socket_protocol_scope protocol;socket_protocol_enter(&protocol,socket);
    if(socket->tcp) {
        tcp_info_snapshot(socket->tcp,info);
        if(socket->listening) {
            info->unacked=socket->pending_live;
            info->sacked=((struct tcp_pcb_listen *)socket->tcp)->backlog;
        }
    } else {
        *info=socket->retired_info;info->state=7;
        uint32_t elapsed=sys_now()-socket->retired_info_ms;
        info->last_data_sent+=elapsed;info->last_data_recv+=elapsed;info->last_ack_recv+=elapsed;
    }
    kernel_socket_protocol_leave(&protocol);return 0;
}

int kernel_socket_get_option(struct kernel_socket *socket,
                             enum kernel_socket_option option, int *value)
{
    if (option==KERNEL_SOCKET_IPV4_MTU) return socket_ipv4_mtu(socket,value);
    if (option==KERNEL_SOCKET_KEEPIDLE || option==KERNEL_SOCKET_KEEPINTVL ||
        option==KERNEL_SOCKET_KEEPCNT) {
        if (!kernel_socket_is_tcp(socket)) return -KERNEL_ENOPROTOOPT;
        SOCKET_ENDPOINT(state,socket);
        uint32_t policy=option==KERNEL_SOCKET_KEEPIDLE?socket->keep_idle:
            option==KERNEL_SOCKET_KEEPINTVL?socket->keep_intvl:socket->keep_cnt;
        *value=(int)(option==KERNEL_SOCKET_KEEPCNT?policy:policy/1000U);
        return 0;
    }
    /* Identity survives a transport control block's retirement. */
    if (option==KERNEL_SOCKET_TYPE) { *value=socket->type;return 0; }
    if (option==KERNEL_SOCKET_DOMAIN) { *value=kernel_socket_family(socket);return 0; }
    if (option==KERNEL_SOCKET_IPV6_ADDRFORM) {
        if (kernel_socket_family(socket)!=KERNEL_SOCKET_AF_INET6) return -KERNEL_ENOPROTOOPT;
        struct kernel_socket_protocol_scope protocol;
        socket_protocol_enter(&protocol,socket);
        int result=0;
        if (socket->family!=KERNEL_SOCKET_AF_INET6) result=-KERNEL_ENOPROTOOPT;
        else if (!socket->connected || (!socket->udp && (!socket->tcp || socket->tcp->state!=ESTABLISHED)))
            result=-KERNEL_ENOTCONN;
        else *value=socket->family;
        kernel_socket_protocol_leave(&protocol);
        return result;
    }
    if (option==KERNEL_SOCKET_PROTOCOL) { *value=socket->protocol;return 0; }
    if (option==KERNEL_SOCKET_MAXSEG) {
        if(!kernel_socket_is_tcp(socket))return -KERNEL_ENOPROTOOPT;
        struct kernel_socket_protocol_scope protocol;socket_protocol_enter(&protocol,socket);
        int result=socket->tcp?0:-KERNEL_ENOPROTOOPT;
        if(!result)*value=socket->listening?TCP_MSS:tcp_mss(socket->tcp);
        kernel_socket_protocol_leave(&protocol);return result;
    }
    SOCKET_ENDPOINT(state,socket);
    int result=0;
    switch (option) {
    case KERNEL_SOCKET_REUSEADDR: *value = socket->reuseaddr; break;
    case KERNEL_SOCKET_REUSEPORT: *value = socket->reuseport; break;
    case KERNEL_SOCKET_KEEPALIVE: *value = socket->keepalive; break;
    case KERNEL_SOCKET_DONTROUTE: *value=socket->dont_route;break;
    case KERNEL_SOCKET_BROADCAST: *value=socket->broadcast;break;
    case KERNEL_SOCKET_IPV4_MTU_DISCOVER:
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) result=-KERNEL_ENOPROTOOPT;
        else *value=socket->ipv4_mtu_discover;
        break;
    case KERNEL_SOCKET_IPV4_TTL:
        if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)result=-KERNEL_ENOPROTOOPT;
        else *value=socket->ipv4_ttl;
        break;
    case KERNEL_SOCKET_IPV4_HDRINCL:
        if (socket->domain != KERNEL_SOCKET_DOMAIN_INET) result=-KERNEL_ENOPROTOOPT;
        else *value=socket->ipv4_hdrincl;
        break;
    case KERNEL_SOCKET_IPV4_PKTINFO:
    case KERNEL_SOCKET_IPV4_RECVTTL:
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) result=-KERNEL_ENOPROTOOPT;
        else *value=!!(socket->ipv4_control & (option==KERNEL_SOCKET_IPV4_PKTINFO ?
            KERNEL_SOCKET_IPV4_CONTROL_PKTINFO : KERNEL_SOCKET_IPV4_CONTROL_TTL));
        break;
    case KERNEL_SOCKET_IPV4_RECVERR:
        if (!kernel_socket_is_udp(socket) || socket->family!=KERNEL_SOCKET_AF_INET) result=-KERNEL_ENOPROTOOPT;
        else *value=socket->udp_errors!=NULL;
        break;
    case KERNEL_SOCKET_IPV6_MULTICAST_HOPS:
    case KERNEL_SOCKET_IPV6_MULTICAST_LOOP:
    case KERNEL_SOCKET_IPV6_MULTICAST_ALL:
        if(socket->family!=KERNEL_SOCKET_AF_INET6)result=-KERNEL_ENOPROTOOPT;
        else *value=option==KERNEL_SOCKET_IPV6_MULTICAST_HOPS?socket->ipv6_multicast_hops:
            option==KERNEL_SOCKET_IPV6_MULTICAST_LOOP?socket->ipv6_multicast_loop:socket->ipv6_multicast_all;
        break;
    case KERNEL_SOCKET_MULTICAST_TTL:
        if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)result=-KERNEL_ENOPROTOOPT;
        else *value=socket->multicast_ttl;
        break;
    case KERNEL_SOCKET_IPV4_MULTICAST_LOOP:
    case KERNEL_SOCKET_IPV4_MULTICAST_ALL:
        if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)result=-KERNEL_ENOPROTOOPT;
        else *value=option==KERNEL_SOCKET_IPV4_MULTICAST_LOOP?
            socket->ipv4_multicast_loop:socket->ipv4_multicast_all;
        break;
    case KERNEL_SOCKET_SNDBUF: *value = (int)socket->tx_limit; break;
    case KERNEL_SOCKET_RCVBUF: *value = (int)socket->rx_limit; break;
    case KERNEL_SOCKET_PASSCRED: *value = socket->passcred; break;
    case KERNEL_SOCKET_OOBINLINE: *value = socket->oobinline; break;
    case KERNEL_SOCKET_ACCEPTCONN: *value = socket->listening; break;
    case KERNEL_SOCKET_ERROR: {
        if (socket->pending_error) {
            *value=-socket->pending_error;
            socket->pending_error=0;
        } else {
            *value=socket->udp_icmp_error;
            socket->udp_icmp_error=0;
        }
        break;
    }
    case KERNEL_SOCKET_CORK:
        if (!kernel_socket_is_tcp(socket)) result = -KERNEL_ENOPROTOOPT;
        else *value = socket->cork;
        break;
    case KERNEL_SOCKET_NODELAY:
        if (socket->domain != KERNEL_SOCKET_DOMAIN_INET || socket->type != SOCKET_STREAM) result = -KERNEL_ENOPROTOOPT;
        else *value = socket->nodelay;
        break;
    case KERNEL_SOCKET_BIND_ADDRESS_NO_PORT:
        if (socket->domain!=KERNEL_SOCKET_DOMAIN_INET) result=-KERNEL_ENOPROTOOPT;
        else *value=socket->bind_address_no_port;
        break;
    case KERNEL_SOCKET_V6ONLY:
        if (socket->family != KERNEL_SOCKET_AF_INET6) result = -KERNEL_ENOPROTOOPT;
        else *value = socket->v6only;
        break;
    default: result = -KERNEL_ENOPROTOOPT;
    }
    return result;
}

static const char *network_interface_name(const struct netif *interface)
{ return kernel_netns_interface_name(interface); }

int kernel_socket_set_bound_device(struct kernel_socket *socket,const char *name)
{
    struct kernel_socket_protocol_scope base;kernel_socket_protocol_enter(&base);
    struct netif *chosen=NULL;
    if(name[0]) {
        for(struct netif *n=netif_list;n;n=n->next) {
            if (n->boaros_netns==socket->netns_tag && !strcmp(name, network_interface_name(n))) {chosen=n;break;}
        }
        if(!chosen) {kernel_socket_protocol_leave(&base);return -KERNEL_ENODEV;}
    }
#if BOAROS_USER_SMP
    struct kernel_socket_protocol_scope remote;
    unsigned cpu=tcp_socket_cpu(socket);
    if(cpu)tcp_control_enter(&base,&remote,cpu);
#endif
    int result=0;
    { SOCKET_ENDPOINT(state,socket);
      if(socket->bound_device &&
         !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_RAW))result=-KERNEL_EPERM;
      else {
          udp4_forget_path(socket);
          socket->bound_device=chosen?netif_get_index(chosen):0;
      } }
    if(!result) {
        struct ip_pcb *pcb=socket_ip_pcb(socket);
#if BOAROS_USER_SMP
        if (socket->udp) {
            BOAROS_LWIP_UDP_INDEX_WRITE(udp_guard);
            if(pcb)pcb->netif_idx=socket->bound_device;
        } else {
            /* The ingress route index reads netif_idx under this same short lock;
             * the PCB itself remains protected by its actual protocol owner. */
            KERNEL_RAW_SCOPE(route_guard,&tcp_route_lock);
            if(pcb)pcb->netif_idx=socket->bound_device;
        }
#else
        if(pcb)pcb->netif_idx=socket->bound_device;
#endif
    }
#if BOAROS_USER_SMP
    if(cpu)tcp_control_leave(&base,&remote);
#endif
    kernel_socket_protocol_leave(&base);return result;
}

int kernel_socket_get_bound_device(struct kernel_socket *socket,char name[16],uint32_t *length)
{
    unsigned index;
    {SOCKET_ENDPOINT(state,socket);index=socket->bound_device;}
    if(!index) {*length=0;return 0;}
    if(*length<16)return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *interface=netif_get_by_index((u8_t)index);
    int result=-KERNEL_ENODEV;
    if(interface && interface->boaros_netns==socket->netns_tag) {
        const char *device = network_interface_name(interface);
        *length = strlen(device) + 1;
        memcpy(name, device, *length);
        result = 0;
    }
    kernel_socket_protocol_leave(&scope);return result;
}

static int ipv4_all_hosts(const ip4_addr_t *group)
{ return group->addr==PP_HTONL(0xe0000001U); }

static void ipv4_member_drop(struct kernel_socket *socket, struct socket_ipv4_member *member)
{
    struct netif *n=netif_get_by_index(member->index);
    if(n && !ipv4_all_hosts(&member->group)) (void)igmp_leavegroup_netif(n,&member->group);
    if (member->filter) kernel_heap_release(socket->heap,member->filter);
    kernel_heap_release(socket->heap,member);
}

static void socket_ipv4_members_release(struct kernel_socket *socket)
{
    while(socket->ipv4_members) {
        struct socket_ipv4_member *member=socket->ipv4_members;
        socket->ipv4_members=member->next;
        ipv4_member_drop(socket,member);
    }
}

int kernel_socket_ipv4_router_alert(struct kernel_socket *socket,int enable)
{
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int result=0;
    if (!socket->raw || socket->raw->protocol!=2) result=-KERNEL_ENOPROTOOPT;
    else if (enable) raw_set_flags(socket->raw,RAW_FLAGS_ROUTER_ALERT);
    else raw_clear_flags(socket->raw,RAW_FLAGS_ROUTER_ALERT);
    kernel_socket_protocol_leave(&scope);
    return result;
}

int kernel_socket_ipv4_source_filter(struct kernel_socket *socket,uint32_t group_address,uint32_t selector,
    bool indexed,
    uint32_t mode,uint32_t count,struct kernel_mm *mm,uint64_t user)
{
    ip4_addr_t group={group_address};
    if (!socket->udp) return -KERNEL_ENOPROTOOPT;
    if (mode>1 || !ip4_addr_ismulticast(&group)) return -KERNEL_EINVAL;
    if (count>BOAROS_LWIP_IGMP_GROUP_LIMIT) return -KERNEL_ENOBUFS;
    if (mode && !count) return kernel_socket_ipv4_membership(socket,group_address,indexed ? 0 : selector,indexed ? selector : 0,1);
    struct socket_ipv4_source_filter *filter;
    size_t bytes=(size_t)count*sizeof(uint32_t);
    if (kernel_heap_allocate(socket->heap,sizeof(*filter)+bytes,(void **)&filter)!=KERNEL_HEAP_STATUS_OK)
        return -KERNEL_ENOBUFS;
    size_t copied=0;
    if (indexed) {
        for (unsigned i=0;i<count;i++) {
            struct kernel_ipv4_filter_address source;
            if (kernel_copy_from_user(mm,&source,user+i*sizeof(source),sizeof(source),&copied)!=KERNEL_UACCESS_STATUS_OK ||
                copied!=sizeof(source)) {
                kernel_heap_release(socket->heap,filter);
                return -KERNEL_EFAULT;
            }
            if (source.family!=KERNEL_SOCKET_AF_INET) {
                kernel_heap_release(socket->heap,filter);
                return -KERNEL_EADDRNOTAVAIL;
            }
            filter->addresses[i]=source.address;
        }
    } else if (bytes && (kernel_copy_from_user(mm,filter->addresses,user,bytes,&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=bytes)) {
        kernel_heap_release(socket->heap,filter);
        return -KERNEL_EFAULT;
    }
    filter->count=count;
    filter->include=mode;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    int result=-KERNEL_EADDRNOTAVAIL;
    if (count>kernel_netns_igmp_limit(socket->net_namespace,KERNEL_IGMP_SOURCE_LIMIT)) result=-KERNEL_ENOBUFS;
    else {
        struct netif *interface=NULL;
        if (!selector) interface=ipv4_multicast_route(socket->netns_tag,&group);
        else if (indexed) interface=kernel_netns_interface(socket->netns_tag,selector);
        else for (struct netif *n=netif_list;n;n=n->next)
            if (n->boaros_netns==socket->netns_tag && boaros_ip4_owns(n,selector)) {
                interface=n;break;
            }
        if (!interface) result=-KERNEL_ENODEV;
        else for (struct socket_ipv4_member *m=socket->ipv4_members;m;m=m->next)
            if (m->index==netif_get_index(interface) && ip4_addr_eq(&m->group,&group)) {
                struct socket_ipv4_source_filter *previous=m->filter;
                m->filter=filter;
                filter=previous;
                result=0;
                break;
            }
    }
    kernel_socket_protocol_leave(&scope);
    if (filter) kernel_heap_release(socket->heap,filter);
    return result;
}

int kernel_socket_ipv4_membership(struct kernel_socket *socket,uint32_t group_address,
    uint32_t address,uint32_t index,int remove)
{
    if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)return -KERNEL_ENOPROTOOPT;
    ip4_addr_t group={group_address};
    if(!remove && !ip4_addr_ismulticast(&group))return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *n=NULL;
    if(index) {
        if(index<=UINT8_MAX)n=kernel_netns_interface(socket->netns_tag,index);
    } else if(address) {
        ip4_addr_t local={address};
        for(struct netif *candidate=netif_list;candidate;candidate=candidate->next)
            if(candidate->boaros_netns==socket->netns_tag &&
                (boaros_ip4_owns(candidate,address) ||
                 (ip4_addr_isloopback(&local) && ip4_addr_isloopback(netif_ip4_addr(candidate))))) {
                n=candidate;break;
            }
    } else n=ipv4_multicast_route(socket->netns_tag,&group);
    if(n)index=netif_get_index(n);
    int result=0;
    if((!remove || (!index && !address)) && (!n || !(n->flags&NETIF_FLAG_IGMP))) {
        result=-KERNEL_ENODEV;goto out;
    }
    struct socket_ipv4_member **link=&socket->ipv4_members;
    unsigned count=0;
    for(;*link;link=&(*link)->next) {
        struct socket_ipv4_member *m=*link;
        count++;
        if(!ip4_addr_eq(&m->group,&group) || (index?index!=m->index:address!=m->address))continue;
        if(!remove) {result=-KERNEL_EADDRINUSE;goto out;}
        *link=m->next;
        ipv4_member_drop(socket,m);
        goto out;
    }
    if(remove) {result=-KERNEL_EADDRNOTAVAIL;goto out;}
    if(count>=kernel_netns_igmp_limit(socket->net_namespace,KERNEL_IGMP_MEMBERSHIPS)) {
        result=-KERNEL_ENOBUFS;goto out;
    }
    struct socket_ipv4_member *m=NULL;
    if(kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*m),(void **)&m)!=KERNEL_HEAP_STATUS_OK) {
        result=-KERNEL_ENOBUFS;goto out;
    }
    err_t error=ipv4_all_hosts(&group)?ERR_OK:igmp_joingroup_netif(n,&group);
    if(error!=ERR_OK) {
        kernel_heap_release(socket->heap,m);
        result=error==ERR_MEM?-KERNEL_ENOBUFS:lwip_error(error);
        goto out;
    }
    m->group=group;m->address=address;m->index=(uint8_t)index;
    m->next=socket->ipv4_members;socket->ipv4_members=m;
out:
    kernel_socket_protocol_leave(&scope);return result;
}

static void socket_ipv6_members_release(struct kernel_socket *socket)
{
    while(socket->ipv6_members) {
        struct socket_ipv6_member *m=socket->ipv6_members;socket->ipv6_members=m->next;
        struct netif *n=netif_get_by_index(m->index);
        if(n && m->active)mld6_leavegroup_netif_force(n,&m->group);
        kernel_heap_release(socket->heap,m);
    }
}
static void socket_netif_removed(struct netif *n)
{
    kernel_netns_free_aliases(n);
    /* lwIP owns teardown of the device groups. Remove socket subscriptions
     * before reuse of the numeric interface index. */
    FOR_EACH_INET(s) {
        struct socket_ipv4_member **ipv4=&s->ipv4_members;
        while(*ipv4) {
            struct socket_ipv4_member *m=*ipv4;
            if(m->index!=netif_get_index(n)){ipv4=&m->next;continue;}
            *ipv4=m->next;
            if (m->filter) kernel_heap_release(s->heap,m->filter);
            kernel_heap_release(s->heap,m);
        }
        struct socket_ipv6_member **link=&s->ipv6_members;
        while(*link) {
            struct socket_ipv6_member *m=*link;
            if(m->index!=netif_get_index(n)){link=&m->next;continue;}
            *link=m->next;kernel_heap_release(s->heap,m);
        }
    }
}
int kernel_socket_ipv6_membership(struct kernel_socket *socket,const uint8_t bytes[16],uint32_t index,int remove)
{
    if(kernel_socket_family(socket)!=KERNEL_SOCKET_AF_INET6)return -KERNEL_ENOPROTOOPT;
    if(socket->type!=SOCKET_DGRAM)return -KERNEL_EPROTO;
    ip6_addr_t group;__builtin_memcpy(group.addr,bytes,16);ip6_addr_clear_zone(&group);
    if(!ip6_addr_ismulticast(&group))return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct socket_ipv6_member **link=&socket->ipv6_members;unsigned count=0;int result=0;
    if(socket->family!=KERNEL_SOCKET_AF_INET6) {result=-KERNEL_ENOPROTOOPT;goto out;}
    for(;*link;link=&(*link)->next) {
        struct socket_ipv6_member *m=*link;count++;
        if((!index || index==m->index) && ip6_addr_zoneless_eq(&group,&m->group)) {
            if(!remove){result=-KERNEL_EADDRINUSE;goto out;}
            struct netif *n=netif_get_by_index(m->index);
            err_t error=n && m->active?mld6_leavegroup_netif(n,&m->group):ERR_OK;
            if(error!=ERR_OK){result=lwip_error(error);goto out;}
            *link=m->next;kernel_heap_release(socket->heap,m);goto out;
        }
    }
    if(remove){result=-KERNEL_EADDRNOTAVAIL;goto out;}
    if(index>UINT8_MAX){result=-KERNEL_ENODEV;goto out;}
    struct netif *n=index?kernel_netns_interface(socket->netns_tag,index):socket->netns_tag?NULL:ip6_route(IP6_ADDR_ANY6,&group);
    if(!n){result=-KERNEL_ENODEV;goto out;}
    if(n->hwaddr_len && n->mtu<1280){result=-KERNEL_ENODEV;goto out;}
    if(count>=32){result=-KERNEL_ENOBUFS;goto out;}
    ip6_addr_assign_zone(&group,IP6_MULTICAST,n);
    if(!mld6_lookfor_group(n,&group)) {
        unsigned groups=0;
        for(struct netif *p=netif_list;p;p=p->next)
            for(struct mld_group *g=netif_mld6_data(p);g;g=g->next)groups++;
        /* Leave room for solicited-node address groups, including concurrent
         * DAD. This is admission control, never an eviction of another owner. */
        if(groups>=48){result=-KERNEL_ENOBUFS;goto out;}
    }
    struct socket_ipv6_member *m=NULL;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(socket->heap,1,sizeof(*m),(void **)&m);
    if(status!=KERNEL_HEAP_STATUS_OK){result=-KERNEL_ENOBUFS;goto out;}
    err_t error=mld6_joingroup_netif(n,&group);
    if(error!=ERR_OK){kernel_heap_release(socket->heap,m);result=lwip_error(error);goto out;}
    m->group=group;m->index=netif_get_index(n);m->active=1;m->next=socket->ipv6_members;socket->ipv6_members=m;
out:
    kernel_socket_protocol_leave(&scope);return result;
}
int kernel_socket_set_ipv6_multicast_interface(struct kernel_socket *socket,uint32_t index)
{
    if(kernel_socket_family(socket)!=KERNEL_SOCKET_AF_INET6 || socket->type==SOCKET_STREAM)return -KERNEL_ENOPROTOOPT;
    if(index>UINT8_MAX)return -KERNEL_ENODEV;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    int result=0;
    if(socket->family!=KERNEL_SOCKET_AF_INET6)result=-KERNEL_ENOPROTOOPT;
    else if(index && !kernel_netns_interface(socket->netns_tag,index))result=-KERNEL_ENODEV;
    else {SOCKET_ENDPOINT(state,socket);
      if(index && socket->bound_device && index!=socket->bound_device)result=-KERNEL_EINVAL;
      else socket->ipv6_multicast_index=(uint8_t)index;}
    kernel_socket_protocol_leave(&scope);return result;
}
int kernel_socket_get_ipv6_multicast_interface(struct kernel_socket *socket,uint32_t *index)
{
    SOCKET_ENDPOINT(state,socket);
    if(socket->family!=KERNEL_SOCKET_AF_INET6)return -KERNEL_ENOPROTOOPT;
    *index=socket->ipv6_multicast_index;return 0;
}

int kernel_socket_set_multicast_interface(struct kernel_socket *socket,uint32_t index,uint32_t address)
{
    if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)return -KERNEL_ENOPROTOOPT;
    if(socket->type==SOCKET_STREAM)return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *interface=NULL;
    if(index && index<=255U)interface=kernel_netns_interface(socket->netns_tag,index);
    else if(!index && address)for(struct netif *n=netif_list;n;n=n->next)
        if(n->boaros_netns==socket->netns_tag && (boaros_ip4_owns(n,address) ||
           ((lwip_ntohl(address)>>24)==127 && n->name[0]=='l' && n->name[1]=='o'))) {interface=n;break;}
    int result=0;
    if((index || address) && !interface)result=-KERNEL_EADDRNOTAVAIL;
    if(!result && interface && socket->bound_device && socket->bound_device!=netif_get_index(interface))result=-KERNEL_EINVAL;
    if(!result) {
        uint8_t selected=interface?netif_get_index(interface):0;
        {SOCKET_ENDPOINT(state,socket);socket->multicast_index=selected;
          ip_addr_set_zero_ip4(&socket->multicast_source);ip_2_ip4(&socket->multicast_source)->addr=address;}
        if(socket->raw)raw_set_multicast_netif_index(socket->raw,selected);
        if(socket->udp) {
            ip4_addr_t source={address};udp_set_multicast_netif_index(socket->udp,selected);
            udp_set_multicast_netif_addr(socket->udp,&source);
        }
    }
    kernel_socket_protocol_leave(&scope);return result;
}

int kernel_socket_get_multicast_interface(struct kernel_socket *socket,uint32_t *address)
{
    if(socket->domain!=KERNEL_SOCKET_DOMAIN_INET)return -KERNEL_ENOPROTOOPT;
    SOCKET_ENDPOINT(state,socket);*address=ip_2_ip4(&socket->multicast_source)->addr;return 0;
}
void kernel_socket_save_error(struct kernel_socket *socket, int error)
{
    SOCKET_ENDPOINT(scope,socket);
    socket->pending_error=error;
    socket_state_release(&scope);
}

/* Each operation takes one deadline setting from its pinned socket.
 * No queue or other endpoint state is published with either setting. */
void kernel_socket_set_send_timeout(struct kernel_socket *socket, uint64_t nanoseconds)
{
    __atomic_store_n(&socket->send_timeout_ns,nanoseconds,__ATOMIC_RELAXED);
}
uint64_t kernel_socket_send_timeout(struct kernel_socket *socket)
{
    return __atomic_load_n(&socket->send_timeout_ns,__ATOMIC_RELAXED);
}

void kernel_socket_set_receive_timeout(struct kernel_socket *socket,
                                       uint64_t nanoseconds)
{
    __atomic_store_n(&socket->receive_timeout_ns,nanoseconds,__ATOMIC_RELAXED);
}

uint64_t kernel_socket_receive_timeout(struct kernel_socket *socket)
{
    return __atomic_load_n(&socket->receive_timeout_ns,__ATOMIC_RELAXED);
}

/* All UNIX endpoints share socket_state_lock. Read-only queries use only
 * local state. Only a datagram write query may arm a peer-space wakeup. */
static inline __attribute__((always_inline)) uint32_t unix_poll_locked(
    struct kernel_socket *socket, uint32_t mask)
{
    const uint32_t writes = KERNEL_POLLOUT | KERNEL_POLLWRNORM;
    const uint32_t stream_writes = writes | KERNEL_POLLWRBAND;
    bool oriented = socket_connection_oriented(socket);
    uint32_t events = socket->pending_error ? KERNEL_POLLERR : 0;
    COST_ADD(NETWORK_POLL_CALLS, 1);
    if ((socket->packets_head || socket->read_closed || (oriented && socket->pending_live)) &&
        !socket->read_request)
        events |= KERNEL_POLLIN | KERNEL_POLLRDNORM;
    if (socket->read_closed) events |= KERNEL_POLLRDHUP;
    if ((socket->read_closed && socket->write_closed) ||
        (oriented && !socket->connected && !socket->listening))
        events |= KERNEL_POLLHUP;
    if (mask & stream_writes) {
        if (oriented) {
            if (!socket->listening && unix_writable(socket)) events |= stream_writes;
        } else if (mask & writes) {
            struct kernel_socket *peer = socket->peer;
            if (!peer || peer->read_closed) events |= writes;
            else if (unix_queue_full(socket, peer)) socket->unix_space_wait = 1;
            else if (unix_writable(socket)) events |= writes;
        }
    }
    return events & mask;
}

static uint32_t socket_poll_locked(struct kernel_socket *socket, uint32_t mask)
{
    if (socket->domain == KERNEL_SOCKET_DOMAIN_UNIX)
        return unix_poll_locked(socket, mask);
    const uint32_t read_events = KERNEL_POLLIN | KERNEL_POLLRDNORM;
    const uint32_t write_events = KERNEL_POLLOUT | KERNEL_POLLWRNORM;
    uint32_t events = 0;
    COST_ADD(NETWORK_POLL_CALLS, 1);
#if BOAROS_COST_DIAGNOSTICS
    unsigned *polling=socket_poll_depth();
    (*polling)++;
#endif
    if (kernel_socket_preserves_messages(socket)) {
        if ((socket->packets_head != 0 || socket->read_closed) && socket->read_request == 0)
            events |= KERNEL_POLLIN | KERNEL_POLLRDNORM;
        if ((mask & read_events) && socket->packet_options && socket->packet_options->ring &&
            packet_ring_poll(socket->packet_options->ring))
            events |= read_events;
        events |= write_events;
    } else if (socket->listening) {
        if (socket->pending_live != 0) events |= KERNEL_POLLIN | KERNEL_POLLRDNORM;
    } else if (socket->connected) {
        if (socket->peer_closed || socket->read_closed) events |= KERNEL_POLLRDHUP;
        if ((socket->peer_closed || socket->read_closed) && socket->write_closed) events |= KERNEL_POLLHUP;
        if ((socket->packets_head != 0 || socket->peer_closed || socket->read_closed) &&
            socket->read_request == 0)
            events |= KERNEL_POLLIN | KERNEL_POLLRDNORM;
        if ((mask & write_events) && (socket->write_closed || tcp_admission_capacity_locked(socket)))
            events |= write_events;
    } else if (socket->peer_closed) {
        events |= KERNEL_POLLHUP | KERNEL_POLLOUT | KERNEL_POLLRDHUP | KERNEL_POLLIN;
    } else if (socket_receive_empty(socket, 0) == -KERNEL_ENOTCONN) {
        events |= KERNEL_POLLHUP | KERNEL_POLLOUT | KERNEL_POLLWRNORM;
    }
    if (socket->pending_error || socket->udp_icmp_error ||
        (socket->udp_errors && socket->udp_errors->head) || network_is_stopping())
        events |= KERNEL_POLLERR;
#if BOAROS_COST_DIAGNOSTICS
    (*polling)--;
#endif
    return events & mask;
}

uint32_t kernel_socket_unix_poll_snapshot(struct kernel_socket *socket, uint32_t mask,
    struct kernel_raw_guard *state)
{
    if (BOAROS_LOCK_DEBUG && !kernel_socket_is_unix(socket)) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
    if (!state->lock) kernel_raw_lock_acquire(&socket_state_lock, state);
#else
    (void)state;
    if (BOAROS_LOCK_DEBUG && arch_interrupt_is_enabled()) __builtin_trap();
#endif
    return unix_poll_locked(socket, mask);
}

uint32_t kernel_socket_poll_mask(struct kernel_socket *socket, uint32_t mask,
    struct kernel_wait_queue **queue)
{
    SOCKET_ENDPOINT(state,socket);
    if (queue) *queue = &socket->wait;
    return socket_poll_locked(socket, mask);
}

uint32_t kernel_socket_poll(struct kernel_socket *socket, struct kernel_wait_queue **queue)
{ return kernel_socket_poll_mask(socket, UINT32_MAX, queue); }

void kernel_socket_poll_batch(struct kernel_socket_poll_entry *batch, unsigned count)
{
    /* UNIX peers share the same lock. Other domains can share a lock only
     * through aliases of the same endpoint. Never nest endpoint locks. */
    unsigned i = 0;
    while (i < count) {
        struct kernel_raw_lock *lock = socket_endpoint_lock(batch[i].socket);
        unsigned end = i + 1;
        while (end < count && end - i < KERNEL_SOCKET_POLL_BATCH &&
               socket_endpoint_lock(batch[end].socket) == lock) ++end;
#if BOAROS_COST_DIAGNOSTICS
        SOCKET_ENDPOINT(state, batch[i].socket);
#else
        KERNEL_IRQ_LOCK_SCOPE(state, lock);
#endif
        /* Lock selection already established the entire run's domain. */
        if (lock == &socket_state_lock) {
            do {
                batch[i].ready = unix_poll_locked(batch[i].socket, batch[i].mask);
            } while (++i < end);
        } else {
            do {
                batch[i].ready = socket_poll_locked(batch[i].socket, batch[i].mask);
            } while (++i < end);
        }
    }
}

#if BOAROS_MAX_CPUS == 1
int kernel_socket_stream_ready_snapshot(struct kernel_socket *socket, uint32_t mask, uint32_t *ready)
{
    if (socket->type != SOCKET_STREAM ||
        (socket->domain != KERNEL_SOCKET_DOMAIN_UNIX && socket->domain != KERNEL_SOCKET_DOMAIN_INET))
        return 0;
    if (BOAROS_LOCK_DEBUG && arch_interrupt_is_enabled()) __builtin_trap();
    *ready = socket_poll_locked(socket, mask);
    return 1;
}
#endif

int kernel_socket_poll_prepare(struct kernel_socket *socket, uint32_t mask,
    uint64_t deadline, struct kernel_wait_token *token)
{
#if BOAROS_COST_DIAGNOSTICS
    SOCKET_ENDPOINT(state,socket);
#else
    /* Sampling and registration never stage endpoint notifications. */
    KERNEL_IRQ_LOCK_SCOPE(state, socket_endpoint_lock(socket));
#endif
    uint32_t ready = socket_poll_locked(socket, mask);
    if (ready) return (int)ready;

    enum kernel_scheduler_status status = kernel_wait_prepare_poll(&socket->wait,
        deadline, mask, token);
    return status == KERNEL_SCHEDULER_STATUS_OK ? 0 : -KERNEL_EIO;
}

struct kernel_wait_queue *kernel_socket_wait_queue(struct kernel_socket *socket)
{
    return &socket->wait;
}
struct kernel_wait_queue *kernel_socket_async_source(struct kernel_socket *socket)
{ return &socket->async_events; }

static int is_loopback_name(const char name[16])
{
    return name[0] == 'l' && name[1] == 'o' && name[2] == 0;
}

static struct netif *loopback_netif(void)
{ return netif_get_loopif(); }

#if BOAROS_USER_SMP
static void fast_loopback_revoke(struct netif *netif)
{
    if (netif!=fast_loopback) return;
    {
        /* Existing UDP readers finish publishing before the configuration changes. */
        BOAROS_LWIP_UDP_INDEX_WRITE(index_guard);
        uint64_t state=__atomic_load_n(&fast_loopback_state,__ATOMIC_RELAXED);
        if (state>UINT64_MAX-LOOPBACK_GENERATION) __builtin_trap();
        __atomic_store_n(&fast_loopback_state,(state+LOOPBACK_GENERATION)&~UINT64_C(1),__ATOMIC_RELEASE);
    }
    /* TCP publishers use their destination owner's ingress lock. */
    unsigned count=__atomic_load_n(&tcp_owner_count,__ATOMIC_ACQUIRE);
    for (unsigned cpu=1;cpu<=count;cpu++) {
        KERNEL_RAW_SCOPE(ingress,&tcp_owner_at(cpu)->ingress);
    }
}

static void fast_loopback_refresh(struct netif *netif)
{
    if (!netif || netif!=fast_loopback) return;
    unsigned available=netif_is_up(netif) && netif_is_link_up(netif) && !netif->mtu &&
        netif_ip4_addr(netif)->addr==lwip_htonl(UINT32_C(0x7f000001)) &&
        netif_ip4_netmask(netif)->addr==lwip_htonl(UINT32_C(0xff000000)) &&
        ip6_addr_isloopback(netif_ip6_addr(netif,0)) && ip6_addr_isvalid(netif_ip6_addr_state(netif,0));
    uint64_t state=__atomic_load_n(&fast_loopback_state,__ATOMIC_RELAXED);
    __atomic_store_n(&fast_loopback_state,(state&~UINT64_C(1))|available,__ATOMIC_RELEASE);
}
#endif

static void ipv6_withdraw(struct netif *);
void kernel_socket_set_netif_up(struct netif *netif,int up)
{
    if (!!netif_is_up(netif)==!!up) return;
#if BOAROS_USER_SMP
    fast_loopback_revoke(netif);
#endif
    if (netif->hwaddr_len) {
        if(!up) {
            ipv6_withdraw(netif);
            __builtin_memset(netif->ip6_configured,0,sizeof(netif->ip6_configured));
            ip6_addr_set_zero(&netif->ip6_gateway);
        }
        if (!up) {
            nd6_cleanup_netif(netif);
            netif_ip6_addr_set_state(netif,0,IP6_ADDR_INVALID);
        } else if (netif->mtu>=1280 && ip6_addr_isinvalid(netif_ip6_addr_state(netif,0))) {
            netif_create_ip6_linklocal_address(netif,1);
        }
    }
    if (up) netif_set_up(netif); else netif_set_down(netif);
#if BOAROS_USER_SMP
    fast_loopback_refresh(netif);
#endif
}

int kernel_socket_loopback_flags(const char name[16], uint16_t *flags)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    struct netif *loopback;
    if (flags == 0 || !is_loopback_name(name)) { kernel_socket_protocol_leave(&scope); return -KERNEL_ENODEV; }
    loopback = loopback_netif();
    if (loopback == 0) { kernel_socket_protocol_leave(&scope); return -KERNEL_ENODEV; }
    *flags = UINT16_C(0x8); /* IFF_LOOPBACK */
    if (netif_is_up(loopback)) *flags |= UINT16_C(0x1);
    if (netif_is_link_up(loopback)) *flags |= UINT16_C(0x40);
    kernel_socket_protocol_leave(&scope);
    return 0;
}

int kernel_socket_set_loopback_flags(const char name[16], uint16_t flags)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    struct netif *loopback;
    if (!is_loopback_name(name)) { kernel_socket_protocol_leave(&scope); return -KERNEL_ENODEV; }
    loopback = loopback_netif();
    if (loopback == 0) { kernel_socket_protocol_leave(&scope); return -KERNEL_ENODEV; }
    kernel_socket_set_netif_up(loopback,flags & UINT16_C(0x1));
    kernel_socket_protocol_leave(&scope);
    return 0;
}

void kernel_socket_network_initialize(void)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    if (!socket_initialized) {
        const struct boaros_lwip_hooks hooks = {
            .tcp_output = socket_tcp_output, .work = protocol_work_ready, .capacity = protocol_capacity,
            .tcp_body_limit = tcp_body_limit,
            .tcp_storage_allocate = tcp_storage_allocate, .tcp_storage_release = tcp_storage_release,
            .timewait_free = protocol_timewait_free, .tcp_info_retire = socket_tcp_info_retire,
            .udp_ingress_filter = socket_udp_ingress_filter, .tcp_ingress_filter = socket_tcp_ingress_filter,
            .udp_multicast_receive=socket_udp_multicast_receive,.netif_removed=socket_netif_removed,
            .udp4_sent=socket_udp4_sent,.udp4_error_match=socket_udp4_error_match,.icmp4_error=socket_icmp4_error,
#if BOAROS_USER_SMP
            .tcp_context = tcp_context, .tcp_dispatch = tcp_dispatch, .tcp_reopen = tcp_reopen,
            .pcb_forget = tcp_pcb_forget, .pcb_timewait = tcp_pcb_timewait,
            .take_remote_timewait = tcp_reclaim_remote_timewait,
            .tcp_conflict = tcp_route_conflict,
            .tcp_local_output = tcp_local_output, .loopback_publish = tcp_mark_legacy_loopback,
#endif
        };
        boaros_lwip_set_hooks(&hooks);
        lwip_init();
#if BOAROS_USER_SMP
        if (boaros_lwip_parallel_enabled()) {
            fast_loopback=loopback_netif();
            fast_loopback_refresh(fast_loopback);
        }
#endif
        __atomic_store_n(&socket_initialized,1,__ATOMIC_RELEASE);
    }
    kernel_socket_protocol_leave(&scope);
}
static int udp_wire_reads_pending(void)
{
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++)
        if (__atomic_load_n(&udp_wire_copies[i].state,__ATOMIC_ACQUIRE) & ~UDP_WIRE_DRAINING)
            return 1;
    return 0;
}

static void udp_wire_drain(struct kernel_socket_protocol_scope *protocol)
{
    /* The stop path has closed admission and acquired each endpoint lock.
     * Mark the borrow counters themselves so the final return and wait
     * registration cannot miss one another. */
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++)
        __atomic_fetch_or(&udp_wire_copies[i].state,UDP_WIRE_DRAINING,__ATOMIC_ACQ_REL);
    while (udp_wire_reads_pending()) {
        struct kernel_wait_token token;
        uintptr_t interrupts = arch_interrupt_save();
        if (kernel_wait_prepare(network_work_queue,0,0,&token)) __builtin_trap();
        protocol->interrupts = 0;
        kernel_socket_protocol_leave(protocol);
        enum kernel_wait_wake_reason reason;
        if (udp_wire_reads_pending() && kernel_wait_park(&token,&reason)) __builtin_trap();
        if (kernel_wait_finish(&token)) __builtin_trap();
        arch_interrupt_restore(interrupts);
        kernel_socket_protocol_enter(protocol);
    }
}
void kernel_socket_network_hooks(struct kernel_wait_queue *work_queue,
    int (*udp_capacity)(void *),unsigned (*receive_inline)(void *),void *context)
{
    struct kernel_socket_protocol_scope protocol;kernel_socket_protocol_enter(&protocol);
    if (work_queue) for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++)
        __atomic_fetch_and(&udp_wire_copies[i].state,~UDP_WIRE_DRAINING,__ATOMIC_RELAXED);
    {SOCKET_STATE(state);__atomic_store_n(&network_stopping,work_queue==0,__ATOMIC_RELAXED);}
    if (!work_queue) FOR_EACH_INET(socket) {
        SOCKET_ENDPOINT(state,socket);
        /* Empty readers and control waiters have no active payload request to drain. */
        if (!socket->pending_error) socket->pending_error=-KERNEL_EIO;
        wake_socket(socket);
        socket_async(socket,KERNEL_ASYNC_POLL_ERR);
    }
    if(!work_queue)for(;;) {
        struct kernel_open_file_description *pin=0;
        struct kernel_wait_token token={0};uintptr_t interrupts=0;
        FOR_EACH_INET(socket) {
#if BOAROS_USER_SMP
            struct kernel_socket_protocol_scope remote;
            unsigned cpu=tcp_socket_cpu(socket);
            if (cpu) tcp_control_enter(&protocol,&remote,cpu);
#endif
            retire_received(socket);
#if BOAROS_USER_SMP
            if (cpu) tcp_control_leave(&protocol,&remote);
#endif
            SOCKET_ENDPOINT(state,socket);
            if(socket->active_writes)pin=socket->active_writes->pin;
            else if(socket->read_request)pin=socket->read_request->pin;
            if(!pin)continue;
            if(!protocol.outer || kernel_open_file_acquire(pin)!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
            if(kernel_wait_prepare(&socket->wait,0,0,&token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
            interrupts=socket_state_unlock_wait(&state);break;
        }
        if(!pin)break;
        /* Keep the existing worker alive while accepted callers return their real borrows. */
        protocol.interrupts=0;kernel_socket_protocol_leave(&protocol);
        enum kernel_wait_wake_reason reason;
        if(kernel_wait_park(&token,&reason)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        if(kernel_wait_finish(&token)!=KERNEL_SCHEDULER_STATUS_OK)__builtin_trap();
        arch_interrupt_restore(interrupts);
        if(kernel_open_file_release(&pin)!=KERNEL_OPEN_FILE_STATUS_OK)__builtin_trap();
        kernel_socket_protocol_enter(&protocol);
    }
    if (!work_queue) udp_wire_drain(&protocol);
    struct kernel_wait_queue *old_queue;
    {SOCKET_STATE(state);
     old_queue=network_work_queue;
     network_work_queue=work_queue;
     network_udp_capacity=udp_capacity;network_receive_inline=receive_inline;network_context=context;}
    kernel_socket_protocol_leave(&protocol);
    if (!work_queue && old_queue) for (;;) {
        int borrowed;
        {KERNEL_IRQ_LOCK_SCOPE(guard,&old_queue->lock);borrowed=old_queue->borrows!=0;}
        if(!borrowed)break;
        /* Hooks no longer admit cursors; their real queue borrows cover lock-free delivery. */
        kernel_wait_backend_quiesce();
    }
}
#if BOAROS_USER_SMP
/* A NIC completion can release retries for every shard. Keep the fanout
 * local to this path instead of growing the two-endpoint socket guard. */
static __attribute__((noinline)) void orphan_nic_wake_shards(
    struct socket_state_guard *state,unsigned mask)
{
    struct kernel_wait_notification wake[BOAROS_MAX_CPUS-1];
    unsigned count=0;
    for (unsigned cpu=1;mask>>cpu;cpu++) {
        if (!(mask & (1U<<cpu))) continue;
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        if (!tcp_owner_stopping(owner) && tcp_owner_take_waiting(owner) &&
            kernel_wait_notification_prepare(&owner->work,&wake[count],0)) count++;
    }
    uintptr_t irq=socket_state_unlock_wait(state);
    for (unsigned i=0;i<count;i++) kernel_wait_notification_wake(&wake[i]);
    arch_interrupt_restore(irq);
}
#endif

void kernel_socket_network_capacity(void)
{
    SOCKET_STATE(state);
    __atomic_store_n(&nic_generation,nic_generation+1,__ATOMIC_RELAXED);
    orphan_nic_ready |= orphan_nic_wait;
    if ((orphan_nic_ready & 1U) || nic_wait.head) socket_work_ready_locked(state.owner);
#if BOAROS_USER_SMP
    if (orphan_nic_ready & ~1U) orphan_nic_wake_shards(&state,orphan_nic_ready);
#endif
}
void kernel_socket_network_blocked(void)
{
#if BOAROS_USER_SMP
    struct socket_tcp_owner *owner=current_tcp_owner();
    if (owner) { owner->nic_blocked=1; return; }
    /* A resolved UDP send reports a full queue to its own caller. */
    if (protocol_current_owner()!=kernel_io_context_current()) return;
#endif
    nic_blocked=1;
}
static int capacity_ready(const struct socket_work_queue *queue, uint64_t generation)
{ return queue->head && queue->head->work_links[queue->slot].epoch != generation; }

int kernel_socket_work_pending(void)
{
    if (protocol_current_owner() != kernel_io_context_current() || !protocol_depth) __builtin_trap();
    if (!socket_initialized) return 0;
    int timer_ready=sys_timeouts_sleeptime()==0 || boaros_lwip_tcp_cork_ready() ||
        (packet_timer_head && (int32_t)(sys_now()-packet_timer_head->packet_options->deadline)>=0);
    SOCKET_STATE(state);
    int runnable = rights_dirty || (rights_retry_pending && (int32_t)(sys_now()-rights_retry_ms)>=0) || ready_work.head || loopback_pending || kernel_veth_pending() || (orphan_nic_ready & 1U) ||
        capacity_ready(&pool_wait,__atomic_load_n(&pool_generation,__ATOMIC_RELAXED)) || capacity_ready(&nic_wait, nic_generation) ||
        capacity_ready(&receive_wait, receive_generation) || timer_ready ||
        (write_retry_head && (int32_t)(sys_now() - write_retry_head->write_retry_ms) >= 0);
    return runnable;
}

static unsigned service_orphan_nic(unsigned cpu)
{
    unsigned mask = 1U << cpu;
    {
        SOCKET_STATE(state);
        if (!(orphan_nic_ready & mask)) return 0;
        orphan_nic_ready &= ~mask;
        orphan_nic_wait &= ~mask;
    }
    /* The caller holds this context's protocol lock. The PCB pool bounds
     * this pass. No PCB is borrowed by a different context or a work queue. */
    for (struct tcp_pcb *pcb=tcp_active_pcbs;pcb;pcb=pcb->next)
        if (pcb->boaros_nic_retry) socket_tcp_output(pcb);
    return 1;
}

static unsigned service_ready_socket(unsigned budget,struct socket_work_queue *queue,
                                     struct kernel_socket_protocol_scope *scope)
{
    struct kernel_socket_write_request *requests[SOCKET_WRITE_BATCH];
    unsigned count=0;
    KERNEL_IRQ_LOCK_SCOPE(irq,&socket_state_lock);
    if (!queue->head) { kernel_irq_lock_release(&irq); return 0; }
    struct kernel_socket *socket = queue->head;
#if BOAROS_USER_SMP
    if (socket->udp_output_active) {
        work_remove_locked(queue,socket);
        kernel_irq_lock_release(&irq);
        return 1;
    }
    if (queue==&ready_work && (socket->work_flags&SOCKET_WORK_PROMOTE)) {
        socket->work_flags &= ~SOCKET_WORK_PROMOTE;
        kernel_irq_lock_release(&irq);
        /* Wake acceptors after handoff, otherwise they queue on the default
         * mutex while its current holder is still publishing their route. */
        struct kernel_socket *listener=socket->listener;
        int moved=tcp_promote(socket,scope);
        if (listener) {
            SOCKET_ENDPOINT(state,listener);
            /* The default owner still protects disposal, and handoff keeps
             * the FIFO head private until its final owner is known. */
            if (socket->pending_handoff) {
                socket->pending_handoff=0;
                listener->pending_live++;
                socket_async(listener,KERNEL_ASYNC_POLL_IN);
                wake_socket(listener);
            }
        }
        if (moved) {
            /* Publication and the listener wake need no IP state. Resume
             * the default worker's IP scope only for subsequent work. */
            boaros_lwip_ip_lock(&scope->ip_guard);
            return 1;
        }
        kernel_irq_lock_acquire(&socket_state_lock,&irq);
        socket->work_flags |= SOCKET_WORK_OUTPUT | SOCKET_WORK_REAP;
    }
#else
    (void)scope;
#endif
    unsigned flags = socket->work_flags; socket->work_flags = 0;
    work_remove_locked(queue, socket);
    int reap = flags & SOCKET_WORK_REAP;
    /* On one CPU the queue protection already covers the receive state.
     * A reader that returns credit later will publish its own work. */
    if (reap && !boaros_lwip_parallel_enabled() && socket->tcp_loopback)
        reap = socket->retired_head || socket->receive_credit;
    int stopping=network_stopping;
    while(count<budget && count<SOCKET_WRITE_BATCH && socket->writes_head) {
        struct kernel_socket_write_request *request=socket->writes_head;
        if(count && (stopping || request->operation!=SOCKET_PROTOCOL_STREAM ||
                     (request->flags & (KERNEL_SOCKET_IO_MORE|KERNEL_SOCKET_MSG_MORE))))break;
        socket->writes_head=request->next;
        request->next=0;
        requests[count++]=request;
        /* IO_MORE 的前缀不随其他请求的正常末批提前输出。 */
        if(request->operation!=SOCKET_PROTOCOL_STREAM || (request->flags & (KERNEL_SOCKET_IO_MORE|KERNEL_SOCKET_MSG_MORE)))break;
    }
    /* 就绪链在同一保护内摘除并重新入队，已有的工作通知仍覆盖余项。 */
#if BOAROS_USER_SMP
    int udp_output=count && requests[0]->operation==SOCKET_PROTOCOL_DATAGRAM_SEND &&
        udp4_output_socket(socket) && boaros_lwip_parallel_enabled();
    if (udp_output) {
        socket->udp_output_active=1;
        requests[0]->udp_output_owned=1;
    }
    if (socket->writes_head && !udp_output) work_add_locked(queue,socket,0);
#else
    if (socket->writes_head) work_add_locked(queue,socket,0);
#endif
    if (!socket->writes_head) socket->writes_tail=0;
    kernel_irq_lock_release(&irq);
#if BOAROS_USER_SMP
    if ((flags&SOCKET_WORK_DEVICE_FAILED) && socket->tcp) {
        { KERNEL_IRQ_LOCK_SCOPE(state,socket_endpoint_lock(socket));socket->pending_error=-KERNEL_EIO; }
        tcp_abort(socket->tcp);
    }
#endif
    if (reap) retire_received(socket);
    if ((flags & SOCKET_WORK_LISTENER) && socket->listening) purge_dead_pending(socket);
    if ((flags & SOCKET_WORK_RECEIVE) && socket->receive_retry && socket->tcp && socket->tcp->refused_data)
        (void)tcp_process_refused_data(socket->tcp);
    if (flags) retire_timewait(socket);
    /* 已捕获的OUTPUT属于此前输入/重试；先完成它，再接纳新COPY，
     * 避免旧标记把新请求仍可合批的IO_MORE前缀提前送入协议。 */
    if ((flags & SOCKET_WORK_PUSH) && socket->tcp && !socket->listening)
        boaros_lwip_tcp_push(socket->tcp);
    if ((flags & SOCKET_WORK_OUTPUT) && !socket->listening)tcp_flush_output(socket);
    if(count && requests[0]->operation==SOCKET_PROTOCOL_STREAM && !stopping) {
        stream_commit_owned(requests,count,0);
        return count;
    }
    struct kernel_socket_write_request *request=count?requests[0]:NULL;
    if(request) {
#if BOAROS_COST_DIAGNOSTICS
        request->executing_ticks=kernel_cost_clock();
#endif
        request->result=stopping && request->operation<SOCKET_PROTOCOL_DISPOSE?
            -KERNEL_EIO:execute_protocol_request(request);
    }
    if((flags || request) && kernel_socket_is_tcp(socket)) {
        SOCKET_ENDPOINT(state,socket);
        uint32_t previous=tcp_admission_capacity_locked(socket);
        tcp_publish_capacity_locked(socket);
        if(tcp_admission_capacity_locked(socket)>previous) {
            socket_state_notify_event(state.owner,&socket->wait,KERNEL_POLLOUT | KERNEL_POLLWRNORM);
            socket_async(socket,KERNEL_ASYNC_POLL_OUT);
        }
    }
    if (request) {
        SOCKET_STATE(queue_state);
#if BOAROS_USER_SMP
        if (udp_output) udp4_end_output_locked(request,queue_state.owner);
#endif
        complete_protocol_request_locked(request);
    }
    return 1;
}
#if BOAROS_USER_SMP
static unsigned tcp_owner_take_input(struct socket_tcp_owner *owner,
                                     struct socket_tcp_input *input,unsigned limit)
{
    KERNEL_RAW_SCOPE(ingress,&owner->ingress);
    unsigned count=owner->count<limit?owner->count:limit;
    if (!count) return 0;
    /* Copy the claimed entries before returning their slots to producers. */
    for (unsigned i=0;i<count;i++) {
        const struct socket_tcp_input *packet=&owner->ring[(owner->head+i)%TCP_RX_RING];
        if (count>TCP_RX_LOOPBACK_BATCH && packet->interface==fast_loopback) {
            /* Bound loopback work sharing a shard with its own sender. */
            if (i>=TCP_RX_LOOPBACK_BATCH) {
                count=i;
                break;
            }
            count=TCP_RX_LOOPBACK_BATCH;
        }
        input[i]=*packet;
    }
    owner->head=(owner->head+count)%TCP_RX_RING;
    __atomic_store_n(&owner->count,owner->count-count,__ATOMIC_RELAXED);
    return count;
}

static unsigned tcp_owner_receive_batch(struct socket_tcp_owner *owner,unsigned limit,int stopping
#if BOAROS_COST_DIAGNOSTICS
                                        ,uint64_t locking,uint64_t locked
#endif
                                       )
{
    struct socket_tcp_input *input=owner->input_batch;
    unsigned count=tcp_owner_take_input(owner,input,limit);
    struct netif *ack_interface=NULL;
    /* The connection owner already holds this prefix. Do not wait for
     * subsequent input or retain the interface beyond this protocol turn. */
    if (count>1 && !stopping) owner->context.input_ack_batch=&ack_interface;
    struct pbuf **packets=owner->input_train;
    unsigned train_end=0;
    for (unsigned i=0;i<count;) {
#if BOAROS_COST_DIAGNOSTICS
        uint64_t dispatch=kernel_cost_clock();
#endif
        unsigned train=0;
        if (i==train_end) {
            train_end=i+1;
            if (!stopping && train_end<count && IP_IS_V4(&input[i].src) &&
                ((input[i].interface->hwaddr_len && input[i].network_length==IP_HLEN) ||
                 (!input[i].interface->hwaddr_len && input[i].interface==fast_loopback &&
                  !input[i].network_length))) {
                packets[i]=input[i].packet;
                /* Keep the staged suffix when protocol validation accepts
                 * only part of this run or falls back to a single packet. */
                while (train_end<count && input[train_end].interface==input[i].interface &&
                    input[train_end].route_bucket==input[i].route_bucket &&
                    input[train_end].network_length==input[i].network_length &&
                    ip_addr_eq(&input[i].src,&input[train_end].src) &&
                    ip_addr_eq(&input[i].dst,&input[train_end].dst)) {
                    packets[train_end]=input[train_end].packet;
                    train_end++;
                }
            }
        }
        if (train_end-i>1) {
            COST_SCOPE(input_cost,TCP_INPUT_PROCESS_TICKS);
            train=boaros_lwip_tcp_receive_train(packets+i,train_end-i,input[i].interface,
                &input[i].src,&input[i].dst,&owner->input_buckets[input[i].route_bucket]);
        }
        if (train) {
#if BOAROS_COST_DIAGNOSTICS
            for (unsigned j=0;j<train;j++)
                kernel_cost_tcp_input_dequeue(input[i+j].queued_ticks,locking,locked,dispatch);
#endif
            i+=train;
            continue;
        }
#if BOAROS_COST_DIAGNOSTICS
        kernel_cost_tcp_input_dequeue(input[i].queued_ticks,locking,locked,dispatch);
#endif
        if (!stopping) tcp_owner_receive(owner,&input[i]);
        else pbuf_free(input[i].packet);
        i++;
    }
    owner->context.input_ack_batch=NULL;
    if (ack_interface) ack_interface->boaros_link_flush(ack_interface);
    return count;
}

static void tcp_owner_receive_before_wait(struct socket_tcp_owner *owner)
{
    if (caller_owns_protocol()) return;
    unsigned count=tcp_try_receive_prefix(owner);
    if (count) COST_ADD(TCP_INPUT_WAIT_ASSIST,count);
}

static __attribute__((noinline)) void tcp_drain_local_input(struct socket_tcp_owner *owner)
{
#if BOAROS_COST_DIAGNOSTICS
    uint64_t owned=kernel_cost_clock();
#endif
    /* Input may append a reply behind the current packet. Do not recycle
     * the batch until every claimed entry has been processed or released. */
    _Static_assert(TCP_RX_INLINE_BUDGET<=TCP_RX_BATCH,"local prefix fits input batch");
    for (unsigned i=0;i<owner->local_prefix;i++) {
        struct socket_tcp_input *input=&owner->input_batch[i];
#if BOAROS_COST_DIAGNOSTICS
        uint64_t now=kernel_cost_clock();
        kernel_cost_tcp_input_dequeue(input->queued_ticks,now,now,now);
#endif
        if (tcp_owner_stopping(owner) || network_is_stopping()) pbuf_free(input->packet);
        else tcp_owner_receive(owner,input);
    }
    unsigned remaining=TCP_RX_INLINE_BUDGET-owner->local_prefix;
    owner->local_prefix=0;
    if (!__atomic_load_n(&owner->count,__ATOMIC_RELAXED)) return;
    /* Ring consumption reuses input_batch, so further replies use the ring. */
    if (owner->defer_local_wake) owner->local_input_queued=1;
    while (remaining) {
        if (tcp_owner_stopping(owner) || network_is_stopping()) break;
        unsigned limit=remaining<TCP_RX_BATCH?remaining:TCP_RX_BATCH;
        unsigned count=tcp_owner_receive_batch(owner,limit,0
#if BOAROS_COST_DIAGNOSTICS
                                               ,owned,owned
#endif
                                              );
        if (!count) break;
        remaining-=count;
        if (!__atomic_load_n(&owner->count,__ATOMIC_RELAXED)) break;
    }
    /* The wait registration and the empty-to-nonempty transition share
     * ingress protection. External producers continue to notify normally. */
    if (!__atomic_load_n(&owner->count,__ATOMIC_RELAXED)) return;
    struct kernel_wait_cursor wake={0};
    {
        KERNEL_RAW_SCOPE(ingress,&owner->ingress);
        if (owner->count && tcp_owner_take_waiting(owner))
            (void)kernel_wait_cursor_prepare(&owner->work,&wake);
    }
    if (wake.queue) kernel_wait_cursor_wake(&wake,1);
}

static uint64_t tcp_owner_deadline(void)
{
    uint32_t now_ms=sys_now();
    uint32_t delay=boaros_lwip_tcp_timers_delay(now_ms);
    uint32_t cork_delay=boaros_lwip_tcp_cork_delay(now_ms);
    if(cork_delay<delay)delay=cork_delay;
    uint64_t deadline=0;
    if (delay==UINT32_MAX) return 0;
    if (!delay) delay=1;
    uint64_t now=kernel_time_monotonic_ns(), ns=(uint64_t)delay*1000000;
    if (kernel_time_deadline_from_monotonic(now>UINT64_MAX-ns?UINT64_MAX:now+ns,&deadline)
        !=KERNEL_TIME_STATUS_OK) return arch_time_read()+1;
    return deadline;
}

static void tcp_owner_worker(void *arg)
{
    struct socket_tcp_owner *owner=arg;
    if (kernel_cpu_current()->logical_id!=owner->index) __builtin_trap();
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_current()->wait_flags |= KERNEL_COST_TCP_WORKER;
#endif
    for (;;) {
        struct kernel_socket_protocol_scope scope;
#if BOAROS_COST_DIAGNOSTICS
        uint64_t locking = kernel_cost_clock();
#endif
        (void)tcp_owner_lock(&scope,owner,0);
#if BOAROS_COST_DIAGNOSTICS
        uint64_t locked = kernel_cost_clock();
#endif
        int stopping;
        __atomic_store_n(&owner->waiting,0,__ATOMIC_RELAXED);
        stopping=tcp_owner_stopping(owner);
        struct socket_tcp_input_wake pending;
        pending.count = 0;
        owner->input_wake = &pending;
        for (unsigned remaining=64;remaining;) {
            unsigned limit=remaining<TCP_RX_BATCH?remaining:TCP_RX_BATCH;
            unsigned count=tcp_owner_receive_batch(owner,limit,stopping
#if BOAROS_COST_DIAGNOSTICS
                                                   ,locking,locked
#endif
                                                  );
            if (!count) break;
            remaining-=count;
        }
        owner->input_wake = NULL;
        struct socket_tcp_input_notifications input_wake;
        /* Include consumers that registered after earlier events in the batch. */
        tcp_prepare_input_wake(&pending, &input_wake);
        if (!stopping) service_orphan_nic(owner->index);
        for (unsigned i=0;i<8 && service_ready_socket(4,&owner->ready,&scope);i++) {}
        if (!stopping) {
            owner->timer_running=1;
            (void)boaros_lwip_tcp_cork_due(8);
            (void)boaros_lwip_tcp_timers_due(sys_now());
            owner->timer_running=0;
        }
        struct kernel_wait_token token={0};
        uint64_t deadline=tcp_owner_deadline();
        int done=0;
        {
            SOCKET_STATE(state);
            KERNEL_RAW_SCOPE(ingress,&owner->ingress);
            if (!owner->count && !owner->ready.head && !(orphan_nic_ready & (1U<<owner->index))) {
                done=tcp_owner_stopping(owner);
                if (!done) {
                    if (kernel_wait_prepare(&owner->work,deadline,0,&token)) __builtin_trap();
                    __atomic_store_n(&owner->waiting,1,__ATOMIC_RELAXED);
                }
            }
        }
        kernel_socket_protocol_leave(&scope);
        tcp_notify_input_waiters(&input_wake);
        if (done) return;
        if (token.task) {
            enum kernel_wait_wake_reason reason;
            if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
        } else {
            uintptr_t irq=arch_interrupt_save();
            if (kernel_scheduler_yield_current()) __builtin_trap();
            arch_interrupt_restore(irq);
        }
    }
}

static void tcp_owner_close_admission(struct socket_tcp_owner *owner)
{
    /* Queue stop and ready-list admission must still be ordered together. */
    SOCKET_STATE(state);
    KERNEL_RAW_SCOPE(ingress,&owner->ingress);
    __atomic_store_n(&owner->stopping,1,__ATOMIC_RELAXED);
    orphan_nic_wait &= ~(1U<<owner->index);
    orphan_nic_ready &= ~(1U<<owner->index);
}

static void tcp_owner_stop(struct socket_tcp_owner *owner)
{
    if (kernel_wait_queue_close(&owner->work)) __builtin_trap();
    kernel_thread_join(&owner->worker);
    for (;;) {
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(&owner->work);
        if (status==KERNEL_SCHEDULER_STATUS_OK) break;
        if (status!=KERNEL_SCHEDULER_STATUS_BUSY) __builtin_trap();
        kernel_wait_backend_quiesce();
    }
}

int kernel_socket_start_tcp_owners(void)
{
    unsigned cpus=kernel_cpu_get_boot_count();
    if (cpus<2) return 0;
    if (tcp_owner_count) return -KERNEL_EBUSY;
    for (unsigned cpu=1;cpu<cpus;cpu++) {
        struct socket_tcp_owner *owner=tcp_owner_at(cpu);
        owner->index=cpu;
        kernel_raw_lock_init(&owner->ingress,KERNEL_RAW_RANK_OBJECT+1);
        kernel_wait_queue_init(&owner->work);
        kernel_mutex_init(&owner->mutex,26,(uintptr_t)&owner->mutex);
        boaros_lwip_tcp_context_init(&owner->context);
        if (kernel_thread_create_joinable_worker(tcp_owner_worker,owner,&owner->worker,cpu)) {
            if (kernel_wait_queue_close(&owner->work) || kernel_wait_queue_destroy(&owner->work)) __builtin_trap();
            for (unsigned i=1;i<cpu;i++) {
                struct socket_tcp_owner *started=tcp_owner_at(i);
                tcp_owner_close_admission(started);
                tcp_owner_stop(started);
            }
            return -KERNEL_ENOMEM;
        }
    }
    __atomic_store_n(&tcp_owner_count,cpus-1,__ATOMIC_RELEASE);
    return 0;
}

void kernel_socket_stop_tcp_owners(void)
{
    unsigned count=__atomic_exchange_n(&tcp_owner_count,0,__ATOMIC_ACQ_REL);
    for (unsigned i=1;i<=count;i++) tcp_owner_close_admission(tcp_owner_at(i));
    for (unsigned i=1;i<=count;i++) {
        struct socket_tcp_owner *owner=tcp_owner_at(i);
        tcp_owner_stop(owner);
        struct kernel_socket_protocol_scope scope;
        (void)tcp_owner_lock(&scope,owner,0);
        struct tcp_pcb *lists[]={tcp_active_pcbs,tcp_bound_pcbs,tcp_tw_pcbs};
        for (unsigned n=0;n<sizeof(lists)/sizeof(*lists);n++)
            for (struct tcp_pcb *pcb=lists[n],*next;pcb;pcb=next) {
                next=pcb->next;
                if (!pcb->callback_arg && !pcb->errf) tcp_abandon(pcb,0);
            }
        kernel_socket_protocol_leave(&scope);
    }
}
#endif
static int service_capacity(int pool_only)
{
    SOCKET_STATE(state);
    if (!pool_only && (orphan_nic_ready & 1U)) {
        socket_state_release(&state);
        return service_orphan_nic(0);
    }
    struct socket_work_queue *queues[] = {&pool_wait, &nic_wait, &receive_wait};
    uint64_t generations[] = {__atomic_load_n(&pool_generation,__ATOMIC_RELAXED),nic_generation,receive_generation};
    unsigned limit = pool_only ? 1U : 3U;
    for (unsigned i = 0; i < limit; i++) {
        unsigned index = pool_only ? 0 : capacity_cursor;
        if (!pool_only) capacity_cursor = (capacity_cursor + 1) % 3;
        struct socket_work_queue *queue = queues[index];
        if (!capacity_ready(queue, generations[index])) continue;
        struct kernel_socket *socket = queue->head;
        work_remove_locked(queue, socket);
        if (queue == &nic_wait) COST_ADD(TCP_NIC_RETRY, 1);
        int serial_pool = queue == &pool_wait && !boaros_lwip_parallel_enabled();
        int writer_blocked = serial_pool && socket->write_blocked;
        if (queue == &pool_wait) write_retry_disarm(socket);
        unsigned work = SOCKET_WORK_REAP |
            (queue == &receive_wait ? SOCKET_WORK_RECEIVE : SOCKET_WORK_OUTPUT);
        if (serial_pool && socket->tcp_loopback && socket->tcp &&
            socket->tcp->state == ESTABLISHED) {
            if (!socket->retired_head && !socket->receive_credit) work &= ~SOCKET_WORK_REAP;
            if (!boaros_lwip_tcp_pool_output_pending(socket->tcp)) work &= ~SOCKET_WORK_OUTPUT;
        }
        if (work) socket_schedule_locked(socket,work,state.owner);
#if BOAROS_MAX_CPUS != 1 || BOAROS_LOCK_DEBUG || BOAROS_COST_DIAGNOSTICS
        socket_state_release(&state);
#endif
        if (serial_pool) {
            /* An output retry needs to run even when it cannot return send
             * credit. Only the writer's own retry can make it writable here. */
            if (writer_blocked) {
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
                /* UP socket state and endpoints already share IRQ exclusion. */
                struct socket_state_guard *notifications=state.owner;
#else
                SOCKET_ENDPOINT(endpoint,socket);
                struct socket_state_guard *notifications=endpoint.owner;
#endif
                uint32_t previous=tcp_admission_capacity_locked(socket);
                tcp_publish_capacity_locked(socket);
                if (tcp_admission_capacity_locked(socket)>previous) {
                    socket_state_notify_event(notifications,&socket->wait,KERNEL_POLLOUT | KERNEL_POLLWRNORM);
                    socket_async(socket,KERNEL_ASYNC_POLL_OUT);
                }
            }
        } else if (queue == &pool_wait) {
            SOCKET_ENDPOINT(endpoint,socket);
            wake_socket(socket);
            socket_async(socket,KERNEL_ASYNC_POLL_OUT);
        }
        return 1;
    }
    return 0;
}
static int service_retry_deadline(void)
{
    SOCKET_STATE(state);
    if (!write_retry_head || (int32_t)(sys_now() - write_retry_head->write_retry_ms) < 0) return 0;
    struct kernel_socket *socket = write_retry_head;
    write_retry_disarm(socket); work_remove_locked(&pool_wait, socket);
    socket_schedule(socket, SOCKET_WORK_OUTPUT | SOCKET_WORK_RECEIVE | SOCKET_WORK_REAP);
    socket_state_release(&state);
    SOCKET_ENDPOINT(endpoint,socket);
    wake_socket(socket);
    socket_async(socket,KERNEL_ASYNC_POLL_OUT);
    return 1;
}

static void service_loopback(struct kernel_socket_service_result *result, unsigned budget)
{
    for (struct netif *netif = netif_list; netif; netif = netif->next) {
        if (result->packets < budget)
            result->packets += netif_poll_budget(netif, budget - result->packets);
    }
    /* 输入可产生又被本批消费的ACK；发布实际剩余队列，避免空转一轮。 */
    loopback_pending = 0;
    for (struct netif *netif = netif_list; netif; netif = netif->next)
        if (netif->loop_first) loopback_pending = 1;
#if BOAROS_USER_SMP
    /* All legacy entries have been delivered to their owners before clearing. */
    uint64_t state=__atomic_load_n(&fast_loopback_state,__ATOMIC_RELAXED);
    if ((state&LOOPBACK_LEGACY) && !fast_loopback->loop_first)
        __atomic_store_n(&fast_loopback_state,state&~UINT64_C(2),__ATOMIC_RELEASE);
#endif
}

static unsigned service_packet_ring_timers(unsigned budget)
{
    if (!budget || !packet_timer_head) return 0;
    uint32_t now=sys_now();
    unsigned retired=0;
    while (retired<budget && packet_timer_head) {
        struct kernel_socket *socket=packet_timer_head;
        struct socket_packet_options *options=socket->packet_options;
        if ((int32_t)(now-options->deadline)<0) break;
        packet_timer_disarm(options);
        if (!packet_ring_retire(options->ring,now)) __builtin_trap();
        SOCKET_ENDPOINT(state,socket);
        wake_socket(socket);
        socket_async(socket,KERNEL_ASYNC_POLL_IN);
        retired++;
    }
    return retired;
}

static struct kernel_socket_service_result socket_service_owned(
    struct kernel_socket_protocol_scope *scope, struct kernel_socket_service_budget budget,
    int report_pending)
{
    struct kernel_socket_service_result result = {0};
#if BOAROS_COST_DIAGNOSTICS
    unsigned visits=0;
    if (*socket_poll_depth()) COST_ADD(NETWORK_POLL_SERVICES, 1);
#endif
    if (!scope->outer || protocol_current_owner() != kernel_io_context_current() || protocol_depth != 1) __builtin_trap();
    if (!socket_initialized) return result;
    COST_ADD(NETWORK_SERVICE_CALLS, 1);
    if (loopback_pending) service_loopback(&result, budget.packets);
    if (kernel_veth_pending()) result.packets+=kernel_veth_poll(budget.packets-result.packets);
    unsigned socket_budget = budget.sockets;
    if (socket_budget) {
        /* The service queues share one state owner. Avoid acquiring it
         * separately for an empty ready list, capacity list and retry list. */
        KERNEL_IRQ_LOCK_SCOPE(state,&socket_state_lock);
        if (!ready_work.head && !pool_wait.head && !nic_wait.head &&
            !receive_wait.head && !(orphan_nic_ready & 1U) && !write_retry_head)
            socket_budget = 0;
    }
    /* 容量、到期重试和实际socket工作共用额度，沿原游标轮转。 */
    while (result.sockets < socket_budget) {
        unsigned advanced = 0;
        for (unsigned i = 0; i < 3; i++) {
            unsigned which = service_cursor;
            service_cursor = (service_cursor + 1) % 3;
            if (which == 0) advanced=service_ready_socket(budget.sockets-result.sockets,&ready_work,
                                                        scope);
            else advanced=which == 1 ? service_capacity(0) : service_retry_deadline();
            if (advanced) break;
        }
        if (!advanced) break;
        result.sockets+=advanced;
#if BOAROS_COST_DIAGNOSTICS
        visits++;
#endif
    }
    /* 先批量接收旧ACK归还额度；本批COPY/窗口更新产生了新包时，
     * 使用尚未用完的原包预算交付，避免无谓地再等worker一次调度。 */
    if (loopback_pending && result.packets < budget.packets)
        service_loopback(&result, budget.packets);
    socket_timer_running = 1;
    result.timers = service_packet_ring_timers(budget.timers);
    result.timers += boaros_lwip_tcp_cork_due(budget.timers-result.timers);
    result.timers += sys_check_timeouts_budget(budget.timers-result.timers);
    socket_timer_running = 0;
    /* An inline caller returns to its syscall. Only the worker needs
     * a deadline and runnable snapshot before it decides how to wait. */
    if (report_pending) {
        result.runnable = kernel_socket_work_pending();
        result.next_deadline = socket_next_timer_deadline();
    }
    COST_ADD(NETWORK_SOCKET_VISITS, visits);
    COST_ADD(NETWORK_LOOP_PACKETS, result.packets);
    COST_ADD(NETWORK_TIMER_CALLBACKS, result.timers);
    return result;
}

struct kernel_socket_service_result kernel_socket_service_owned(
    struct kernel_socket_protocol_scope *scope, struct kernel_socket_service_budget budget)
{
    return socket_service_owned(scope, budget, 1);
}

struct kernel_socket_service_result kernel_socket_service_pending(struct kernel_socket_service_budget budget)
{
    if (protocol_current_owner() == kernel_io_context_current()) return (struct kernel_socket_service_result){0};
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    struct kernel_socket_service_result result = kernel_socket_service_owned(&scope, budget);
    kernel_socket_protocol_leave(&scope);
    return result;
}

void kernel_socket_network_purge_orphans(void)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    kernel_veth_purge();
    { SOCKET_STATE(state); orphan_nic_wait &= ~1U; orphan_nic_ready &= ~1U; }
    struct tcp_pcb *lists[] = {tcp_active_pcbs, tcp_bound_pcbs, tcp_tw_pcbs};
    for (unsigned i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        for (struct tcp_pcb *pcb = lists[i], *next; pcb; pcb = next) {
            next = pcb->next;
            /* 最后一个 socket 已摘除回调；停服后不会再由协议定时器归还。 */
            if (!pcb->callback_arg && !pcb->errf) tcp_abandon(pcb, 0);
        }
    }
    /* A last FIN/ACK can have queued loopback traffic before the workers
     * stopped. Release it before detaching the interface. */
    while (loopback_pending) {
        struct kernel_socket_service_result drained={0};
        service_loopback(&drained,16);
    }
    kernel_socket_protocol_leave(&scope);
}

void kernel_socket_network_failed(uint32_t address)
{
    struct kernel_socket_protocol_scope saved; kernel_socket_protocol_enter(&saved);
    struct netif *failed=NULL;
    for (struct netif *n=netif_list;n;n=n->next)
        if (!n->boaros_netns && !kernel_veth_is_interface(n) && n->hwaddr_len && netif_ip4_addr(n)->addr==address) {failed=n;break;}
    socket_device_failed = 1;
    COST_ADD(NETWORK_GLOBAL_SCANS, 1);
    FOR_EACH_INET(s) {
        if(s->netns_tag)continue;
#if BOAROS_USER_SMP
        if (tcp_socket_cpu(s)) {
            uint32_t local_address;
            static const uint8_t mapped[12]={0,0,0,0,0,0,0,0,0,0,0xff,0xff};
            unsigned offset=s->saved_local.family==KERNEL_SOCKET_AF_INET?0:12;
            if (!offset || !__builtin_memcmp(s->saved_local.bytes,mapped,sizeof(mapped))) {
                __builtin_memcpy(&local_address,s->saved_local.bytes+offset,sizeof(local_address));
                if (local_address==address) socket_schedule(s,SOCKET_WORK_DEVICE_FAILED);
            } else if (failed && s->saved_local.family==KERNEL_SOCKET_AF_INET6) {
                for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
                    if((i==0 || failed->ip6_configured[i] || !ip6_addr_isinvalid(netif_ip6_addr_state(failed,i))) && !ip6_addr_isany(netif_ip6_addr(failed,i)) &&
                       !__builtin_memcmp(s->saved_local.bytes,netif_ip6_addr(failed,i)->addr,16) &&
                       (!s->saved_local.scope || s->saved_local.scope==netif_get_index(failed))) {
                        socket_schedule(s,SOCKET_WORK_DEVICE_FAILED);break;
                    }
            }
            continue;
        }
#endif
        const ip_addr_t *local = local_ip(s);
        int affected = local && IP_IS_V4(local) && ip4_addr_get_u32(ip_2_ip4(local)) == address;
        if (!affected && local && IP_IS_V6(local) && !ip_addr_isany(local) && failed)
            for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
                if((i==0 || failed->ip6_configured[i] || !ip6_addr_isinvalid(netif_ip6_addr_state(failed,i))) && ip6_addr_eq(ip_2_ip6(local),netif_ip6_addr(failed,i))){affected=1;break;}
        if (!affected && s->udp && s->connected) {
            /* Connected UDP may still bind ANY; classify before carrier removal. */
            struct netif *route = ip_route(&s->udp->local_ip,&s->udp->remote_ip);
            affected = route && (route==failed ||
                (IP_IS_V4(&s->udp->remote_ip) && netif_ip4_addr(route)->addr==address));
        }
        if (!affected) continue;
        /* endpoint仍归OFD；设备故障与协议超时分开，排队数据先按原规则交付。 */
        if (s->tcp && !s->listening) {
            /* tcp_failed publishes this device error exactly once. */
            tcp_abort(s->tcp);
        } else {
            SOCKET_ENDPOINT(endpoint,s);
            s->error = s->pending_error = -KERNEL_EIO;
            wake_socket(s);
            socket_async(s,KERNEL_ASYNC_POLL_ERR);
            socket_state_release(&endpoint);
        }
    }
    socket_device_failed = 0;
    kernel_socket_protocol_leave(&saved);
}
int kernel_socket_family(const struct kernel_socket *s)
{return __atomic_load_n(&s->family,__ATOMIC_RELAXED);}
const struct kernel_net_namespace *kernel_socket_net_namespace(const struct kernel_socket *s)
{ return s->net_namespace; }
static void ipv6_withdraw(struct netif *n)
{
    for(unsigned i=1;i<LWIP_IPV6_NUM_ADDRESSES;i++)
        if(!ip6_addr_isinvalid(netif_ip6_addr_state(n,i)))netif_ip6_addr_set_state_preserve_pcbs(n,i,IP6_ADDR_INVALID);
}
int kernel_socket_ipv6_address(const struct kernel_net_namespace *ns, uint32_t index,const uint8_t bytes[16],uint32_t prefix,int remove)
{
    if(kernel_netns_tag(ns))return -KERNEL_EOPNOTSUPP;
    if(prefix>128)return -KERNEL_EINVAL;
    if(!index || index>UINT8_MAX)return -KERNEL_ENODEV;
    ip6_addr_t address;__builtin_memcpy(address.addr,bytes,16);ip6_addr_clear_zone(&address);
    /* Link-local provisioning remains owned by DAD startup; multicast, mapped
     * and loopback configuration need different semantics, never fake success. */
    if(ip6_addr_isany(&address) || ip6_addr_ismulticast(&address) ||
       ip6_addr_islinklocal(&address) || ip6_addr_isloopback(&address) ||
       ip6_addr_isipv4mappedipv6(&address))return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *n=netif_get_by_index(index);int result=-KERNEL_ENODEV;
    if(n) {
        if(!n->hwaddr_len)result=-KERNEL_EOPNOTSUPP;
        else if(n->mtu<1280 && !remove)result=-KERNEL_EINVAL;
        else {
            int found=-1,free_slot=-1;
            for(unsigned i=1;i<LWIP_IPV6_NUM_ADDRESSES;i++) {
                if(!ip6_addr_isinvalid(netif_ip6_addr_state(n,i)) && ip6_addr_zoneless_eq(&address,netif_ip6_addr(n,i)))found=(int)i;
                if(i<=BOAROS_LWIP_STATIC_IP6_SLOTS && !n->ip6_configured[i] && free_slot<0)free_slot=(int)i;
            }
            if(remove) {
                result=-KERNEL_EADDRNOTAVAIL;
                if(found>=0 && n->ip6_prefix[found]==prefix) {
                    nd6_invalidate_netif_routes(n);n->ip6_configured[found]=0;
                    netif_ip6_addr_set_state_preserve_pcbs(n,found,IP6_ADDR_INVALID);
                    ip6_addr_t zero={0};netif_ip6_addr_set(n,found,&zero);
                    result=0;
                }
            } else if(found>=0)result=-KERNEL_EEXIST;
            else if(free_slot<0)result=-KERNEL_ENOBUFS;
            else {
                nd6_invalidate_netif_routes(n);
                n->ip6_prefix[free_slot]=(uint8_t)prefix;n->ip6_configured[free_slot]=1;
                netif_ip6_addr_set(n,free_slot,&address);
                netif_ip6_addr_set_valid_life(n,free_slot,IP6_ADDR_LIFE_STATIC);
                netif_ip6_addr_set_pref_life(n,free_slot,IP6_ADDR_LIFE_STATIC);
                netif_ip6_addr_set_state(n,free_slot,IP6_ADDR_TENTATIVE);
                result=0;
            }
        }
    }
    kernel_socket_protocol_leave(&scope);return result;
}
int kernel_socket_ipv6_gateway(const struct kernel_net_namespace *ns, uint32_t index,const uint8_t bytes[16],int remove)
{
    if(kernel_netns_tag(ns))return -KERNEL_EOPNOTSUPP;
    if(index>UINT8_MAX)return -KERNEL_ENODEV;
    ip6_addr_t gateway;__builtin_memcpy(gateway.addr,bytes,16);ip6_addr_clear_zone(&gateway);
    if(!remove && !index && ip6_addr_islinklocal(&gateway))return -KERNEL_EINVAL;
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    struct netif *n=index?kernel_netns_interface(0,index):NULL;int result=remove?-KERNEL_ESRCH:-KERNEL_ENETUNREACH;
    if(index && !n)result=-KERNEL_ENODEV;
    else {
        if(!n)for(struct netif *p=netif_list;p;p=p->next) {
            if(p->boaros_netns)continue;
            if(remove && !ip6_addr_isany(&p->ip6_gateway)){n=p;break;}
            if(!remove && !ip6_addr_islinklocal(&gateway) && boaros_lwip_ip6_onlink(p,&gateway)>=0){n=p;break;}
        }
        if(n) {
            ip6_addr_assign_zone(&gateway,IP6_UNICAST,n);
            if(remove) {
                if(ip6_addr_isany(&n->ip6_gateway) || (remove==2 && !ip6_addr_eq(&gateway,&n->ip6_gateway)))result=-KERNEL_ESRCH;
                else {nd6_invalidate_netif_routes(n);ip6_addr_set_zero(&n->ip6_gateway);result=0;}
            } else if(!netif_is_up(n))result=-KERNEL_ENETDOWN;
            else if(!n->hwaddr_len || n->mtu<1280 || ip6_addr_isany(&gateway) ||
                ip6_addr_ismulticast(&gateway) || ip6_addr_isloopback(&gateway) ||
                ip6_addr_isipv4mappedipv6(&gateway) || boaros_lwip_ip6_onlink(n,&gateway)<0)result=-KERNEL_ENETUNREACH;
            else {
                result=0;
                for(struct netif *p=netif_list;p;p=p->next)
                    if(!ip6_addr_isany(&p->ip6_gateway))result=-KERNEL_EEXIST;
                for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
                    if(ip6_addr_zoneless_eq(&gateway,netif_ip6_addr(n,i)))result=-KERNEL_EINVAL;
                if(!result){nd6_invalidate_netif_routes(n);ip6_addr_copy(n->ip6_gateway,gateway);}
            }
        }
    }
    kernel_socket_protocol_leave(&scope);return result;
}
static void interface_snapshot(struct netif *n, struct kernel_socket_interface *s)
{
    *s = (struct kernel_socket_interface){0};
    int loop = n->name[0] == 'l' && n->name[1] == 'o';
    const char *name = network_interface_name(n);
    memcpy(s->name, name, strlen(name) + 1);
    s->index=kernel_netns_interface_index(n);s->address=netif_ip4_addr(n)->addr;
    s->peer_index=kernel_netns_interface_peer(n);
    s->macvlan_mode=kernel_netns_macvlan_mode(n);
    s->ipv4_scope=kernel_netns_interface_ipv4_scope(n);
    s->ipv4_broadcast=kernel_netns_interface_ipv4_broadcast(n);
    /* loopif的0表示不受L2 MTU限制；Linux逻辑MTU容纳完整IPv4长度范围。 */
    s->netmask = netif_ip4_netmask(n)->addr; s->mtu = loop && n->mtu == 0 ? 65536U : n->mtu;
    s->gateway = netif_ip4_gw(n)->addr;
    s->default_route = n == netif_default && s->gateway != 0;
    unsigned state=netif_ip6_addr_state(n,0);
    s->ipv6_present=!ip6_addr_isinvalid(state);
    if (s->ipv6_present) {
        __builtin_memcpy(s->ipv6_address,netif_ip6_addr(n,0)->addr,16);
        s->ipv6_flags=128 | ((ip6_addr_istentative(state) || ip6_addr_isduplicated(state))?64:0) |
            (ip6_addr_isduplicated(state)?8:0) | (ip6_addr_isdeprecated(state)?32:0);
    }
    _Static_assert(LWIP_IPV6_NUM_ADDRESSES==5,"snapshot address capacity");
    _Static_assert(LWIP_ND6_NUM_PREFIXES==5 && LWIP_ND6_NUM_ROUTERS==3,"snapshot route capacity");
    for(unsigned i=1;i<LWIP_IPV6_NUM_ADDRESSES;i++) {
        unsigned st=netif_ip6_addr_state(n,i);
        if(ip6_addr_isinvalid(st) && !n->ip6_configured[i])continue;
        struct kernel_socket_ipv6_address *a=&s->ipv6_addresses[i-1];
        a->present=1;
        __builtin_memcpy(a->address,netif_ip6_addr(n,i)->addr,16);
        a->prefix=n->ip6_prefix[i];
        a->flags=(netif_ip6_addr_isstatic(n,i)?128:0) | (!ip6_addr_isvalid(st)?64:0) |
            (ip6_addr_isduplicated(st)?8:0) | (ip6_addr_isdeprecated(st)?32:0);
        a->valid=netif_ip6_addr_isstatic(n,i)?UINT32_MAX:netif_ip6_addr_valid_life(n,i);
        a->preferred=netif_ip6_addr_isstatic(n,i)?UINT32_MAX:netif_ip6_addr_pref_life(n,i);
        a->created=n->ip6_created[i];a->updated=n->ip6_updated[i];
    }
    for(unsigned i=0;i<LWIP_ND6_NUM_PREFIXES;i++) {
        const struct nd6_prefix_list_entry *p=&prefix_list[i];
        if(p->netif!=n || !p->invalidation_timer)continue;
        s->ipv6_prefixes[i].present=1;s->ipv6_prefixes[i].prefix=p->prefix_length;
        s->ipv6_prefixes[i].lifetime=p->invalidation_timer;
        __builtin_memcpy(s->ipv6_prefixes[i].address,p->prefix.addr,16);
    }
    for(unsigned i=0;i<LWIP_ND6_NUM_ROUTERS;i++) {
        const struct nd6_router_list_entry *r=&default_router_list[i];
        if(!r->neighbor_entry || r->neighbor_entry->netif!=n || !r->invalidation_timer)continue;
        s->ipv6_routers[i].present=1;s->ipv6_routers[i].lifetime=r->invalidation_timer;
        unsigned pref=(r->flags>>3)&3;
        s->ipv6_routers[i].preference=pref==2?0:pref;
        __builtin_memcpy(s->ipv6_routers[i].address,r->neighbor_entry->next_hop_address.addr,16);
    }
    __builtin_memcpy(s->ipv6_gateway,n->ip6_gateway.addr,16);
    s->hardware_type = loop ? 772 : 1;
    s->link_up = !!netif_is_link_up(n);
    if (netif_is_up(n)) s->flags |= 1;
    if (netif_is_up(n) && netif_is_link_up(n)) s->flags |= 0x40;
    s->flags |= loop ? 8 : 0x1002;
    if (!loop) __builtin_memcpy(s->mac, n->hwaddr, 6);
}
static int route_snapshot(struct kernel_net_namespace *ns,struct route_workspace *ws,int include_ipv4_routes)
{
    KERNEL_SERVICE_SCOPE(service);
    uint64_t tag=kernel_netns_tag(ns);
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    if (!socket_initialized) kernel_socket_network_initialize();
    int error=0;
    ws->alias_count=0;ws->count=0;ws->route_count=0;ws->redirect_count=0;
    for(struct netif *n=netif_list;n;n=n->next) {
        if(n->boaros_netns!=tag)continue;
        if(ws->count==ROUTE_SNAPSHOT_MAX) {error=-KERNEL_ENOBUFS;break;}
        struct kernel_socket_interface *s=&ws->interfaces[ws->count++];
        interface_snapshot(n,s);
        const struct boaros_ip4_aliases *a=n->boaros_aliases;
        for (unsigned i=0;a && i<a->count;i++) {
            const struct boaros_ip4_alias *e=&a->entries[i];
            ws->aliases[ws->alias_count++]=(struct route_alias){
                s->index,ip_2_ip4(&e->ip)->addr,e->mask,e->broadcast,e->scope,e->secondary};
        }
    }
    if (!error && include_ipv4_routes) {
        ws->route_count=kernel_netns_routes_locked(ns,ws->routes);
        ws->redirect_count=kernel_netns_redirects_locked(ns,ws->redirects);
    }
    kernel_socket_protocol_leave(&scope);return error;
}

int kernel_socket_interface_index(const struct kernel_net_namespace *ns, uint32_t index, struct kernel_socket_interface *s)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    struct netif *n=kernel_netns_interface(kernel_netns_tag(ns),index);
    if(n) {
        interface_snapshot(n, s); kernel_socket_protocol_leave(&irq); return 0;
    }
    kernel_socket_protocol_leave(&irq); return -KERNEL_ENODEV;
}
int kernel_socket_interface_get(const struct kernel_net_namespace *ns, const char name[16], struct kernel_socket_interface *s)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    uint64_t tag=kernel_netns_tag(ns);
    for (struct netif *n = netif_list; n; n = n->next) {
        if(n->boaros_netns!=tag)continue;
        if (!strcmp(name, network_interface_name(n))) {
            interface_snapshot(n, s); kernel_socket_protocol_leave(&irq); return 0;
        }
    }
    kernel_socket_protocol_leave(&irq); return -KERNEL_ENODEV;
}
static int interface_nth(const struct kernel_net_namespace *ns, uint32_t ordinal, struct kernel_socket_interface *s,int addresses)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq); unsigned previous = 0;
    uint64_t tag=kernel_netns_tag(ns);
    for (;;) {
        struct netif *selected = 0;
        for (struct netif *n = netif_list; n; n = n->next)
            if(n->boaros_netns==tag && kernel_netns_interface_index(n)>previous &&
               (!selected || kernel_netns_interface_index(n)<kernel_netns_interface_index(selected)))selected=n;
        if (!selected) { kernel_socket_protocol_leave(&irq); return -KERNEL_ENODEV; }
        previous=kernel_netns_interface_index(selected);
        const struct boaros_ip4_aliases *a=addresses ? selected->boaros_aliases : NULL;
        unsigned count=1+(a?a->count:0);
        if(ordinal>=count){ordinal-=count;continue;}
        interface_snapshot(selected,s);
        if(ordinal) {
            const struct boaros_ip4_alias *e=&a->entries[ordinal-1];
            s->address=ip_2_ip4(&e->ip)->addr;
            s->netmask=e->mask;
            s->ipv4_scope=e->scope;
            s->ipv4_broadcast=e->broadcast;
        }
        kernel_socket_protocol_leave(&irq);
        return 0;
    }
}
int kernel_socket_interface_nth(const struct kernel_net_namespace *ns, uint32_t ordinal, struct kernel_socket_interface *s)
{ return interface_nth(ns,ordinal,s,0); }

int kernel_socket_ifconf_nth(const struct kernel_net_namespace *ns, uint32_t ordinal, struct kernel_socket_interface *s)
{ return interface_nth(ns,ordinal,s,1); }

int kernel_socket_interface_set_flags(const struct kernel_net_namespace *ns, const char name[16], uint16_t flags)
{
    struct kernel_socket_protocol_scope irq; kernel_socket_protocol_enter(&irq);
    uint64_t tag=kernel_netns_tag(ns);
    for (struct netif *n = netif_list; n; n = n->next) {
        if(n->boaros_netns!=tag)continue;
        if (!strcmp(name, network_interface_name(n))) {
            if(kernel_veth_is_interface(n)) {
                if(flags&1)netif_set_up(n);else netif_set_down(n);
                kernel_veth_carrier_changed(n);
            } else kernel_socket_set_netif_up(n,flags&1);
            kernel_socket_protocol_leave(&irq); return 0;
        }
    }
    kernel_socket_protocol_leave(&irq); return -KERNEL_ENODEV;
}
int kernel_socket_interface_set_ipv4(const struct kernel_net_namespace *ns, const char name[16], uint32_t command, uint32_t value)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    int result = -KERNEL_ENODEV;
    uint64_t tag=kernel_netns_tag(ns);
    for (struct netif *n = netif_list; n; n = n->next) {
        if(n->boaros_netns!=tag)continue;
        if (strcmp(name, network_interface_name(n))) continue;
        ip4_addr_t address = {value};
        uint32_t host = lwip_ntohl(value);
        result = 0;
        if (command == 0x891a) {
            if (!netif_ip4_addr(n)->addr) {result=-KERNEL_EADDRNOTAVAIL;break;}
            n->boaros_has_broadcast=1;
            n->boaros_broadcast=value;
            boaros_lwip_ipv4_path_changed();
        } else if (command == 0x8916) {
            if ((host >> 28) == 14) { result = -KERNEL_EINVAL; break; }
            if (value != netif_ip4_addr(n)->addr) {
                uint32_t mask = (host >> 24) == 0 || host == UINT32_MAX ? 0 :
                    (host >> 31) == 0 ? 0xff000000U :
                    (host >> 30) == 2 ? 0xffff0000U :
                    (host >> 29) == 6 ? 0xffffff00U : UINT32_MAX;
                ip4_addr_t netmask = {lwip_htonl(mask)};
#if BOAROS_USER_SMP
                fast_loopback_revoke(n);
#endif
                n->boaros_has_broadcast=0;
                netif_set_netmask(n, &netmask);
                netif_set_ipaddr_preserve_pcbs(n, &address);
#if BOAROS_USER_SMP
                fast_loopback_refresh(n);
#endif
            }
        } else {
            uint32_t inverted = ~host;
            if (netif_ip4_addr(n)->addr == 0) { result = -KERNEL_EADDRNOTAVAIL; break; }
            if ((inverted & (inverted + 1U)) != 0) { result = -KERNEL_EINVAL; break; }
            if (netif_ip4_netmask(n)->addr!=value) {
#if BOAROS_USER_SMP
                fast_loopback_revoke(n);
#endif
                netif_set_netmask(n, &address);
#if BOAROS_USER_SMP
                fast_loopback_refresh(n);
#endif
            }
        }
        if (netif_default == n && netif_ip4_gw(n)->addr &&
            (!netif_ip4_addr(n)->addr ||
             !ip4_addr_net_eq(netif_ip4_gw(n), netif_ip4_addr(n), netif_ip4_netmask(n)))) {
            ip4_addr_t empty = {0};
            netif_set_gw(n, &empty);
            netif_set_default(0);
        }
        break;
    }
    kernel_socket_protocol_leave(&scope); return result;
}
int kernel_socket_interface_set_mtu(const struct kernel_net_namespace *ns, const char name[16], int32_t mtu)
{
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    int result = -KERNEL_ENODEV;
    uint64_t tag=kernel_netns_tag(ns);
    for (struct netif *n = netif_list; n; n = n->next) {
        if(n->boaros_netns!=tag)continue;
        int loop = n->name[0] == 'l' && n->name[1] == 'o';
        if (strcmp(name, network_interface_name(n))) continue;
        if (mtu < 68 || mtu > (loop ? 65536 : 1500)) result = -KERNEL_EINVAL;
        else {
            uint16_t next=mtu==65536?0:(uint16_t)mtu;
            if (n->mtu!=next) {
                boaros_ipv4_pmtu_clear(n);
#if BOAROS_USER_SMP
                fast_loopback_revoke(n);
                boaros_lwip_ipv4_path_changed();
#endif
                n->mtu=next;
                if (!loop && !kernel_veth_is_interface(n)) {
                    /* Configuration changes invalidate both queued ND packets
                     * and destination PMTU, including a later MTU increase. */
                    if(next<1280)nd6_cleanup_netif(n);else nd6_invalidate_netif_routes(n);
#if LWIP_ND6_ALLOW_RA_UPDATES
                    n->mtu6=next;
#endif
                    if (next<1280) {
                        ipv6_withdraw(n);
                        __builtin_memset(n->ip6_configured,0,sizeof(n->ip6_configured));
                        ip6_addr_set_zero(&n->ip6_gateway);
                        netif_ip6_addr_set_state(n,0,IP6_ADDR_INVALID);
                        /* IPv6 device teardown, unlike ordinary link DOWN:
                         * retain socket records, but retire their aggregate
                         * references. A later old LEAVE must not consume a new
                         * socket's membership after IPv6 is recreated. */
                        FOR_EACH_INET(s)
                            for(struct socket_ipv6_member *m=s->ipv6_members;m;m=m->next)
                                if(m->index==netif_get_index(n))m->active=0;
                        mld6_stop(n);
                        __builtin_memset(n->ip6_mld_joined,0,sizeof(n->ip6_mld_joined));
                    }
                    if (next>=1280 && ip6_addr_isinvalid(netif_ip6_addr_state(n,0))) {
                        netif_create_ip6_linklocal_address(n,1);
                        nd6_restart_netif(n);
                    }
                }
#if BOAROS_USER_SMP
                fast_loopback_refresh(n);
#endif
            }
            result=0;
        }
        break;
    }
    kernel_socket_protocol_leave(&scope); return result;
}
int kernel_socket_default_route(const struct kernel_net_namespace *ns, const char *name, uint32_t gateway, int remove)
{
    if(kernel_netns_tag(ns))return -KERNEL_EOPNOTSUPP;
    struct kernel_socket_protocol_scope scope; kernel_socket_protocol_enter(&scope);
    struct netif *chosen = 0;
    ip4_addr_t address = {gateway};
    int result = -KERNEL_ENETUNREACH;
    if (remove && !name && !gateway) chosen = netif_default;
    for (struct netif *n = netif_list; n; n = n->next) {
        if(n->boaros_netns)continue;
        if (chosen) break;
        if (name && strcmp(name, network_interface_name(n))) continue;
        if (!name && gateway && !ip4_addr_net_eq(&address, netif_ip4_addr(n), netif_ip4_netmask(n)))
            continue;
        chosen = n;
        break;
    }
    if (!chosen) result = name ? -KERNEL_ENODEV : -KERNEL_ENETUNREACH;
    else if (!remove && (!netif_is_up(chosen) || netif_ip4_addr(chosen)->addr == 0 ||
             !ip4_addr_net_eq(&address, netif_ip4_addr(chosen), netif_ip4_netmask(chosen))))
        result = -KERNEL_ENETUNREACH;
    else if (remove) {
        if (netif_default != chosen || !netif_ip4_gw(chosen)->addr ||
            (gateway && netif_ip4_gw(chosen)->addr != gateway))
            result = -KERNEL_ESRCH;
        else {
            ip4_addr_t empty = {0}; netif_set_gw(chosen, &empty);
            netif_set_default(0); result = 0;
        }
    } else if (netif_default && netif_ip4_gw(netif_default)->addr != 0)
        result = -KERNEL_EEXIST;
    else {
        netif_set_gw(chosen, &address); netif_set_default(chosen); result = 0;
    }
    kernel_socket_protocol_leave(&scope); return result;
}
