#ifndef BOAROS_KERNEL_SOCKET_H
#define BOAROS_KERNEL_SOCKET_H

#include <common/tcp_write_segment.h>
#include <kernel/sync.h>

#include <stdint.h>
#include <stddef.h>

struct kernel_socket_message;
struct kernel_socket_control;
struct kernel_socket_ipv4_pktinfo;
struct kernel_uaccess_iovec;
struct kernel_uaccess_iov_cursor;
struct kernel_socket_address;
struct kernel_socket_name;
struct kernel_heap;
struct kernel_mm;
struct kernel_socket;
struct kernel_net_namespace;
const struct kernel_net_namespace *kernel_socket_net_namespace(const struct kernel_socket *);
struct kernel_wait_queue *kernel_socket_async_source(struct kernel_socket *);
struct kernel_bpf_program;
struct kernel_wait_node;
struct kernel_bpf_program *kernel_socket_filter_get(struct kernel_socket *);
int kernel_socket_filter_locked(struct kernel_socket *);
int kernel_socket_filter_lock(struct kernel_socket *,int);
/* Success transfers program ownership, failure leaves it with the caller. */
int kernel_socket_filter_set(struct kernel_socket *,struct kernel_bpf_program *);
struct kernel_wait_queue;
struct kernel_task;
struct kernel_open_file_description;
struct kernel_netlink_cookie;

/* mq_notify imports the 32-byte userspace cookie before preparing. Preparation
 * may wait for receiver memory; successful ownership survives the socket FD.
 * Send/cancel consume the owner outside the message-queue state lock. */
int kernel_socket_mqueue_cookie_prepare(struct kernel_task *, int64_t fd,
    const unsigned char cookie[32], struct kernel_netlink_cookie **owner);
void kernel_socket_mqueue_cookie_send(struct kernel_netlink_cookie **owner, unsigned reason);
void kernel_socket_mqueue_cookie_cancel(struct kernel_netlink_cookie **owner);

/* Stack-live syscall reservation, registered on its task for forced-exit
 * cleanup before the task's OFD pin is released. */
struct kernel_socket_read_request {
    struct kernel_socket *socket;
    struct kernel_task *task;
    void *packet;
    uint32_t bytes, completed_bytes;
    /* Per-syscall WAITALL continuation; no reservation survives a wait. */
    uint64_t peek_sequence;
    uint32_t peek_offset;
    uint8_t waitall, progressed;
    uint8_t unix_waitall, unix_check_credentials, unix_control_boundary;
    /* Original logical CPU plus one for a detached VirtIO payload borrow. */
    uint8_t udp_wire_cpu;
    int datagram;
    struct kernel_socket_message *message;
    void *peek_control;
    unsigned rights;
    struct kernel_open_file_description *pin;
    struct kernel_open_file_description **pin_owner;
};

/* 地址字节为网络序，端口为宿主序；Linux 布局只在 syscall 边界出现。 */
struct kernel_socket_address {
    uint16_t family;
    union { uint16_t port, unix_length; };
    uint32_t scope;
    union {
        uint8_t bytes[16];
        struct {
            uint16_t link_type;
            uint8_t link_packet_type, link_length;
            uint8_t link_address[8];
            uint8_t link_size;
        };
        struct {
            const unsigned char *unix_path;
            struct kernel_socket_name *unix_owner;
        };
    };
};
_Static_assert(sizeof(struct kernel_socket_address) == 24, "socket address view");

struct kernel_socket_write_request {
    struct kernel_socket_write_request *next;
    const struct kernel_socket_write_segment *segments;
    unsigned segment_count;
    uint32_t flags;
    int result;
    uint32_t reserved;
    uint8_t progressed, unix_receive_reserved;
#if BOAROS_USER_SMP
    uint8_t tcp_prepare_failed;
    uint16_t tcp_prepare_mss;
    uint32_t tcp_prepare_size;
    struct tcp_seg *tcp_prepared;
#endif
    void *protocol_payload;
    /* Automatic PASSCRED follows the registered request across user faults. */
    struct kernel_socket_control *automatic_control;
    struct kernel_socket *socket;
    struct kernel_task *task;
    void *packet;
    struct kernel_open_file_description *pin;
    struct kernel_open_file_description **pin_owner;
    struct kernel_socket_write_request *active_next, **active_previous;
    const struct kernel_socket_address *destination;
    const struct kernel_socket_ipv4_pktinfo *ipv4_pktinfo;
    struct kernel_socket_address inet_destination;
    uint64_t payload_size;
    uint8_t operation, queued;
#if BOAROS_USER_SMP
    uint8_t udp_output_owned;
#endif
    uint8_t *udp_batch_interface;
    struct kernel_socket *unix_destination;
    struct kernel_wait_token completion;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t queued_ticks, executing_ticks, completed_ticks;
#endif
};
/* Message boundaries and stream signal policy are independent of connection state. */
int kernel_socket_preserves_messages(const struct kernel_socket *socket);
int kernel_socket_is_stream(const struct kernel_socket *socket);
int kernel_socket_is_seqpacket(const struct kernel_socket *socket);
int kernel_socket_is_udp(const struct kernel_socket *socket);
int kernel_socket_is_ipv4_raw(const struct kernel_socket *socket);
/* Linux SEQPACKET checks pending error/connection before SCM interpretation. */
int kernel_socket_prepare_send(struct kernel_socket *socket);
void kernel_socket_datagram_flush(uint8_t interface_index);
int kernel_socket_prepare_receive(struct kernel_socket *socket);
int kernel_socket_is_unix(const struct kernel_socket *socket);
int kernel_socket_is_unix_stream(const struct kernel_socket *socket);
int kernel_socket_is_netlink(const struct kernel_socket *socket);
int kernel_socket_discard_receive(const struct kernel_socket *socket, uint32_t flags);
/* Import storage may overlap the not-yet-constructed request. Starting that
 * request consumes *pin_owner until write/abort. Failure leaves
 * or restores the pin; an empty UNIX STREAM write starts no request.
 * Admission owns a compact INET address or resolves the UNIX name to a peer,
 * so neither domain borrows destination bytes after preparation. */
int kernel_socket_packet_prepare(struct kernel_socket_write_request *,
    struct kernel_open_file_description **pin_owner,uint64_t count,uint32_t flags,
    const struct kernel_socket_address *destination,int kernel_source,
    struct kernel_socket_message *message);
int kernel_socket_packet_write(struct kernel_socket_write_request *,
    struct kernel_mm *,struct kernel_uaccess_iov_cursor *,const void *kernel_buffer,
    int *user_fault,struct kernel_socket_message *message);
int kernel_socket_write_datagram(struct kernel_open_file_description **pin_owner,
    struct kernel_mm *mm, const struct kernel_uaccess_iovec *iov,
    size_t iov_count, uint64_t count, uint32_t flags,
    const struct kernel_socket_address *destination, struct kernel_socket_message *message);
int kernel_socket_write_unix(struct kernel_open_file_description **pin_owner,
    struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count, uint32_t flags, int *user_fault, struct kernel_socket_message *message);
void kernel_socket_abort_write(struct kernel_socket_write_request *request);
int kernel_socket_is_tcp(const struct kernel_socket *socket);
int kernel_socket_readable_bytes(struct kernel_socket *socket);
int kernel_socket_tcp_receive_control(struct kernel_socket *, uint32_t flags);
void kernel_socket_stream_begin(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner);
int kernel_socket_stream_begin_reserve(struct kernel_socket_write_request *request,
    struct kernel_open_file_description **pin_owner, struct kernel_socket *socket,
    uint32_t size, uint32_t flags);
int kernel_socket_stream_reserve(struct kernel_socket_write_request *request,
    uint32_t size, uint32_t flags);
int kernel_socket_stream_commitv(struct kernel_socket_write_request *request,
    const struct kernel_socket_write_segment *segments, unsigned count, uint32_t flags);
#if BOAROS_USER_SMP
/* A successful preparation no longer needs the source pages. */
int kernel_socket_stream_preparev(struct kernel_socket_write_request *request,
    const struct kernel_socket_write_segment *segments, unsigned count, uint32_t size);
int kernel_socket_stream_publish(struct kernel_socket_write_request *request, uint32_t flags);
#endif
int kernel_socket_stream_commit(struct kernel_socket_write_request *request,
    const void *buffer, uint32_t size, uint32_t flags);
void kernel_socket_stream_cancel(struct kernel_socket_write_request *request);
void kernel_socket_stream_finish(struct kernel_socket_write_request *request);

struct kernel_socket_statistics {
    uint64_t tcp_write_calls;
    uint64_t tcp_written_bytes;
};
void kernel_socket_get_statistics(struct kernel_socket_statistics *statistics);
#if BOAROS_COST_DIAGNOSTICS
#define KERNEL_SOCKET_PROTOCOL_VALUES 22U
void kernel_socket_protocol_snapshot(uint64_t values[KERNEL_SOCKET_PROTOCOL_VALUES]);
#endif

#define KERNEL_SOCKET_DOMAIN_INET 0U
#define KERNEL_SOCKET_DOMAIN_UNIX 1U
#define KERNEL_SOCKET_DOMAIN_NETLINK 2U
#define KERNEL_SOCKET_DOMAIN_PACKET 3U

#define KERNEL_SOCKET_AF_UNIX 1U
#define KERNEL_SOCKET_AF_INET 2U
#define KERNEL_SOCKET_AF_INET6 10U
#define KERNEL_SOCKET_AF_NETLINK 16U
#define KERNEL_SOCKET_NETLINK_ROUTE 0U
#define KERNEL_SOCKET_NETLINK_SOCK_DIAG 4U
#define KERNEL_SOCKET_AF_PACKET 17U
struct netif;
struct pbuf;
void kernel_socket_packet_ethernet(struct netif *, const struct pbuf *,
    const void *frame, uint16_t size, int outgoing);
void kernel_socket_packet_detach(struct netif *);

#define KERNEL_PACKET_RX_RING 5U
#define KERNEL_PACKET_STATISTICS 6U
#define KERNEL_PACKET_VERSION 10U
#define KERNEL_PACKET_HDRLEN 11U
#define KERNEL_PACKET_RESERVE 12U
struct kernel_socket_packet_ring_request {
    uint32_t block_size, block_count, frame_size, frame_count;
    uint32_t timeout_ms, private_bytes, features;
};
int kernel_socket_packet_option_set(struct kernel_socket *, unsigned option, int value);
int kernel_socket_packet_option_get(struct kernel_socket *, unsigned option, uint32_t selection,
    uint32_t values[3], unsigned *count);
int kernel_socket_packet_ring_configure(struct kernel_socket *,
    const struct kernel_socket_packet_ring_request *);
/* Success retains the configuration guard until mapping publication completes.
 * A published mapping holds the socket file and charges mapped bytes. */
int kernel_socket_packet_ring_mmap_begin(struct kernel_socket *, uint64_t offset,
    uint64_t aligned_length, struct kernel_lock_guard *, uint64_t **mapped_bytes);
int kernel_socket_packet_ring_mmap_page(struct kernel_socket *, uint64_t offset,
    uint64_t *physical);

/* Imported names borrow syscall storage. Exported names own unix_owner until
 * address_release; queued UNIX messages retain their sending endpoint. */
void kernel_socket_address_release(struct kernel_socket_address *address);
struct kernel_socket_peercred { int32_t pid; uint32_t uid, gid; };
int kernel_socket_peercred(struct kernel_socket *, struct kernel_socket_peercred *);
int kernel_socket_create(struct kernel_heap *heap, int family, int type, int protocol,
                         struct kernel_socket **owner);
int kernel_socket_pair(struct kernel_heap *heap, int type,
                       struct kernel_socket **owner_a,
                       struct kernel_socket **owner_b);
void kernel_socket_destroy(struct kernel_socket *socket);
int kernel_socket_bind(struct kernel_socket *socket,
                       const struct kernel_socket_address *address);
int kernel_socket_getname(struct kernel_socket *socket,
                          struct kernel_socket_address *address);
int kernel_socket_getpeer(struct kernel_socket *socket,
                          struct kernel_socket_address *address);
int kernel_socket_listen(struct kernel_socket *socket, int backlog);
int kernel_socket_connect(struct kernel_socket *socket,
                          const struct kernel_socket_address *address, int nonblocking);
int kernel_socket_connect_tracked(struct kernel_socket *socket,
    const struct kernel_socket_address *address, int nonblocking, uint64_t *generation);
int kernel_socket_wait_connected(struct kernel_socket *, uint64_t target_ns, uint64_t generation);
int kernel_socket_connection_result(struct kernel_socket *socket);
int kernel_socket_accept(struct kernel_socket *socket,
                         struct kernel_socket **owner, struct kernel_open_file_description *file);
int kernel_socket_accept_check(struct kernel_socket *socket);
int kernel_socket_write_packet_buffer(struct kernel_open_file_description **pin_owner,
    const void *buffer, uint64_t count, uint32_t flags);
int kernel_socket_receive_ready(struct kernel_socket *socket);
int kernel_socket_reserve_read(struct kernel_socket *socket,
                              struct kernel_task *task,
                              struct kernel_socket_read_request *request,
                              struct kernel_open_file_description **pin_owner,
                              uint32_t capacity, int nonblocking, struct kernel_socket_message *message);
void kernel_socket_read_info(const struct kernel_socket_read_request *request,
                             struct kernel_socket_address *address, uint32_t *length);
void kernel_socket_copy_read(const struct kernel_socket_read_request *request,
                             uint32_t offset, void *buffer, uint32_t length);
int kernel_socket_read_user(struct kernel_socket_read_request *request,
    struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor);
uint32_t kernel_socket_finish_read(struct kernel_socket_read_request *request,
                               int user_fault);
int kernel_socket_try_recv_dgram(struct kernel_socket *socket,
    struct kernel_mm *mm, uint64_t user_buffer, uint32_t capacity,
    uint32_t flags, struct kernel_socket_address *peer,
    uint32_t *message_size, uint64_t *deadline, int *timeout_captured, int64_t *result);
int kernel_socket_try_recv_udp_wire(struct kernel_socket *,
    struct kernel_open_file_description **, struct kernel_mm *, uint64_t, uint32_t,
    uint32_t, int (*)(void *, const struct kernel_socket_address *), void *, int64_t *);
void kernel_socket_abort_read(struct kernel_socket_read_request *request);
int kernel_socket_wait_read(struct kernel_socket *socket,
    struct kernel_socket_read_request *request, uint64_t target_ns, uint32_t flags);
int kernel_socket_wait_ready(struct kernel_socket *socket, uint32_t events,
    uint64_t target_ns, uint32_t flags);
#define KERNEL_SOCKET_MSG_PEEK 0x2U
#define KERNEL_SOCKET_MSG_DONTWAIT 0x40U
#define KERNEL_SOCKET_MSG_NOSIGNAL 0x4000U
#define KERNEL_SOCKET_MSG_TRUNC 0x20U
#define KERNEL_SOCKET_MSG_EOR 0x80U
#define KERNEL_SOCKET_MSG_MORE 0x8000U
#define KERNEL_SOCKET_MSG_WAITALL 0x100U
#define KERNEL_SOCKET_MSG_OOB 0x1U
#define KERNEL_SOCKET_MSG_ERRQUEUE 0x2000U
#define KERNEL_SOCKET_IO_MESSAGE 0x80000000U
#define KERNEL_SOCKET_IO_MORE 0x40000000U
int kernel_socket_shutdown(struct kernel_socket *socket, int how);

enum kernel_socket_option {
    KERNEL_SOCKET_REUSEADDR, KERNEL_SOCKET_REUSEPORT, KERNEL_SOCKET_KEEPALIVE,
    KERNEL_SOCKET_SNDBUF, KERNEL_SOCKET_RCVBUF,
    KERNEL_SOCKET_TYPE, KERNEL_SOCKET_ERROR, KERNEL_SOCKET_ACCEPTCONN,
    KERNEL_SOCKET_PASSCRED, KERNEL_SOCKET_OOBINLINE,
    KERNEL_SOCKET_NODELAY, KERNEL_SOCKET_CORK, KERNEL_SOCKET_MAXSEG, KERNEL_SOCKET_V6ONLY,
    KERNEL_SOCKET_IPV6_ADDRFORM, KERNEL_SOCKET_BIND_ADDRESS_NO_PORT,
    KERNEL_SOCKET_KEEPIDLE, KERNEL_SOCKET_KEEPINTVL, KERNEL_SOCKET_KEEPCNT,
    KERNEL_SOCKET_DONTROUTE, KERNEL_SOCKET_BROADCAST, KERNEL_SOCKET_IPV4_TTL, KERNEL_SOCKET_MULTICAST_TTL,
    KERNEL_SOCKET_IPV6_MULTICAST_HOPS, KERNEL_SOCKET_IPV6_MULTICAST_LOOP, KERNEL_SOCKET_IPV6_MULTICAST_ALL,
    KERNEL_SOCKET_SNDBUFFORCE, KERNEL_SOCKET_RCVBUFFORCE,
    KERNEL_SOCKET_IPV4_HDRINCL, KERNEL_SOCKET_IPV4_MTU_DISCOVER, KERNEL_SOCKET_IPV4_MTU,
    KERNEL_SOCKET_IPV4_MULTICAST_LOOP, KERNEL_SOCKET_IPV4_MULTICAST_ALL,
    KERNEL_SOCKET_IPV4_PKTINFO, KERNEL_SOCKET_IPV4_RECVTTL, KERNEL_SOCKET_IPV4_RECVERR,
    KERNEL_SOCKET_DOMAIN, KERNEL_SOCKET_PROTOCOL,
};
/* Linux TCP_INFO ABI through snd_wnd (232 bytes). */
struct kernel_socket_tcp_info {
    uint8_t state, ca_state, retransmits, probes, backoff, options, scales, flags;
    uint32_t rto_us, ato_us, snd_mss, rcv_mss;
    uint32_t unacked, sacked, lost, retrans, fackets;
    uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    uint32_t pmtu, rcv_ssthresh, rtt_us, rttvar_us, snd_ssthresh, snd_cwnd;
    uint32_t advmss, reordering, rcv_rtt_us, rcv_space, total_retrans;
    uint64_t pacing_rate, max_pacing_rate, bytes_acked, bytes_received;
    uint32_t segs_out, segs_in, notsent_bytes, min_rtt_us, data_segs_in, data_segs_out;
    uint64_t delivery_rate, busy_time, rwnd_limited, sndbuf_limited;
    uint32_t delivered, delivered_ce;
    uint64_t bytes_sent, bytes_retrans;
    uint32_t dsack_dups, reord_seen, rcv_ooopack, snd_wnd;
};
int kernel_socket_tcp_info(struct kernel_socket *, struct kernel_socket_tcp_info *);
int kernel_socket_set_option(struct kernel_socket *socket,
                             enum kernel_socket_option option, int value);
/* Names are kernel strings bounded by IFNAMSIZ. Interface identities are
 * numeric; these calls do not lend netif storage to the syscall layer. */
int kernel_socket_set_bound_device(struct kernel_socket *, const char *name);
/* length supplies user capacity and receives the actual name length. */
int kernel_socket_get_bound_device(struct kernel_socket *, char name[16], uint32_t *length);
/* address is network order; index zero selects by address or clears selection. */
int kernel_socket_ipv4_router_alert(struct kernel_socket *, int enable);
struct kernel_ipv4_filter_address {
    uint16_t family, port;
    uint32_t address;
    uint8_t padding[120];
};
int kernel_socket_ipv4_source_filter(struct kernel_socket *, uint32_t group, uint32_t interface,
    bool indexed,
    uint32_t mode, uint32_t count, struct kernel_mm *, uint64_t user);
int kernel_socket_ipv4_membership(struct kernel_socket *, uint32_t group, uint32_t address,
    uint32_t index, int remove);
int kernel_socket_ipv6_membership(struct kernel_socket *, const uint8_t[16], uint32_t, int);
int kernel_socket_set_ipv6_multicast_interface(struct kernel_socket *, uint32_t);
int kernel_socket_get_ipv6_multicast_interface(struct kernel_socket *, uint32_t *);
int kernel_socket_set_multicast_interface(struct kernel_socket *, uint32_t index, uint32_t address);
int kernel_socket_get_multicast_interface(struct kernel_socket *, uint32_t *address);
/* A write that already waited consumes an AF_UNIX asynchronous peer reset. */
int kernel_socket_unix_wait_error(struct kernel_socket *socket);
int kernel_socket_get_option(struct kernel_socket *socket,
                             enum kernel_socket_option option, int *value);
/* Preserve a later recvmmsg error after returning its completed prefix. */
void kernel_socket_save_error(struct kernel_socket *socket, int error);
void kernel_socket_set_send_timeout(struct kernel_socket *socket, uint64_t nanoseconds);
uint64_t kernel_socket_send_timeout(struct kernel_socket *socket);
void kernel_socket_set_receive_timeout(struct kernel_socket *socket,
                                       uint64_t nanoseconds);
uint64_t kernel_socket_receive_timeout(struct kernel_socket *socket);
uint32_t kernel_socket_poll(struct kernel_socket *socket,
                            struct kernel_wait_queue **queue);
uint32_t kernel_socket_poll_mask(struct kernel_socket *, uint32_t mask,
                                struct kernel_wait_queue **queue);
/* The caller pins each socket for the whole snapshot. */
enum { KERNEL_SOCKET_POLL_BATCH = 8 };
struct kernel_socket_poll_entry {
    struct kernel_socket *socket;
    uint32_t mask, ready;
};
void kernel_socket_poll_batch(struct kernel_socket_poll_entry *, unsigned count);
/* The caller protects the lifetime of each UNIX endpoint. On SMP this
 * lazily takes the common state lock for at most KERNEL_SOCKET_POLL_BATCH
 * consecutive queries. On UP the caller already has interrupts disabled. */
uint32_t kernel_socket_unix_poll_snapshot(struct kernel_socket *, uint32_t mask,
    struct kernel_raw_guard *);
#if BOAROS_MAX_CPUS == 1
/* Interrupts disabled and the caller protects the socket lifetime.
 * Stream readiness is a bounded snapshot of endpoint state. */
int kernel_socket_stream_ready_snapshot(struct kernel_socket *, uint32_t mask, uint32_t *ready);
#endif
/* Return masked readiness, or register the task's default node while holding
 * the same endpoint lock. The caller finishes any token created. */
int kernel_socket_poll_prepare(struct kernel_socket *, uint32_t mask,
    uint64_t deadline, struct kernel_wait_token *);
struct kernel_wait_queue *kernel_socket_wait_queue(struct kernel_socket *socket);
int kernel_socket_loopback_flags(const char name[16], uint16_t *flags);
int kernel_socket_set_loopback_flags(const char name[16], uint16_t flags);
struct kernel_socket_ipv6_address {
    uint8_t address[16], prefix, flags, present;
    uint32_t valid, preferred, created, updated;
};
struct kernel_socket_interface {
    char name[16];
    uint32_t index, address, netmask, mtu;
    uint32_t peer_index, ipv4_broadcast, macvlan_mode;
    uint16_t flags, hardware_type;
    uint8_t mac[6], ipv4_scope;
    uint32_t gateway;
    int default_route, ipv6_present, link_up;
    uint8_t ipv6_address[16], ipv6_flags;
    union {
        struct kernel_socket_ipv6_address ipv6_addresses[4];
        /* Compatibility name for the two reserved manual address slots. */
        struct kernel_socket_ipv6_address ipv6_static[4];
    };
    struct { uint8_t address[16], prefix, present; uint32_t lifetime; } ipv6_prefixes[5];
    struct { uint8_t address[16], preference, present; uint32_t lifetime; } ipv6_routers[3];
    uint8_t ipv6_gateway[16];
};
int kernel_socket_interface_get(const struct kernel_net_namespace *ns, const char name[16], struct kernel_socket_interface *snapshot);
int kernel_socket_interface_index(const struct kernel_net_namespace *ns, uint32_t index, struct kernel_socket_interface *snapshot);
int kernel_socket_ifconf_nth(const struct kernel_net_namespace *ns, uint32_t ordinal, struct kernel_socket_interface *snapshot);
int kernel_socket_interface_nth(const struct kernel_net_namespace *ns, uint32_t ordinal, struct kernel_socket_interface *snapshot);
int kernel_socket_interface_set_flags(const struct kernel_net_namespace *ns, const char name[16], uint16_t flags);
int kernel_socket_interface_set_ipv4(const struct kernel_net_namespace *ns, const char name[16], uint32_t command, uint32_t value);
int kernel_socket_interface_set_mtu(const struct kernel_net_namespace *ns, const char name[16], int32_t mtu);
int kernel_socket_family(const struct kernel_socket *);
int kernel_socket_ipv6_address(const struct kernel_net_namespace *ns, uint32_t,const uint8_t[16],uint32_t,int);
int kernel_socket_ipv6_gateway(const struct kernel_net_namespace *ns, uint32_t,const uint8_t[16],int);
int kernel_socket_default_route(const struct kernel_net_namespace *ns, const char *name, uint32_t gateway, int remove);
void kernel_socket_network_initialize(void);
void kernel_socket_network_purge_orphans(void);
struct kernel_socket_service_budget { unsigned sockets, packets, timers; };
struct kernel_socket_service_result {
    unsigned sockets, packets, timers, runnable;
    uint64_t next_deadline;
};
/* 最外层scope持CPU0服务资格及mutex；抢占/等待保留它，同任务回调只借用。 */
struct kernel_socket_protocol_scope {
#if BOAROS_USER_SMP
    struct kernel_service_scope service;
    struct socket_tcp_owner *tcp_owner;
    struct kernel_lock_guard ip_guard;
#endif
    uintptr_t interrupts;
    struct kernel_lock_guard guard;
    unsigned outer;
};
void kernel_socket_protocol_enter(struct kernel_socket_protocol_scope *scope);
void kernel_socket_protocol_leave(struct kernel_socket_protocol_scope *scope);
/* Release a packet reference without modifying protocol or interface state. */
void kernel_socket_pbuf_free(struct pbuf *payload);
void kernel_socket_pbuf_free_batch(void *const *payloads, unsigned count);
#if BOAROS_USER_SMP
/* One contiguous Ethernet frame per entry, fixed IPv4 header and a complete
 * TCP base header. Transferred entries become NULL; retain others for IP input. */
void kernel_socket_tcp_input_batch(struct netif *, struct pbuf **, unsigned);
int kernel_socket_start_tcp_owners(void);
void kernel_socket_stop_tcp_owners(void);
#endif
/* 外层scope的raw调用已返回；供worker将服务与等待登记置于同一owner内。 */
struct kernel_socket_service_result kernel_socket_service_owned(struct kernel_socket_protocol_scope *scope,
    struct kernel_socket_service_budget budget);
struct kernel_socket_service_result kernel_socket_service_pending(struct kernel_socket_service_budget budget);
int kernel_socket_work_pending(void);
void kernel_socket_network_capacity(void);
void kernel_socket_network_blocked(void);
void kernel_socket_network_failed(uint32_t address);
void kernel_socket_network_hooks(struct kernel_wait_queue *work_queue,
    int (*udp_capacity)(void *), unsigned (*receive_inline)(void *), void *context);

#endif
