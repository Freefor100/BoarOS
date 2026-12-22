#ifndef BOAROS_LWIP_HOOKS_H
#define BOAROS_LWIP_HOOKS_H
#include <stddef.h>
#include <stdint.h>
uint32_t boaros_lwip_centiseconds(void);
int boaros_lwip_ip6_mld_valid_header(void);
struct boaros_lwip_tcp_context;
struct ip_addr;
struct ip4_addr;
struct ip6_addr;
struct netif;
int boaros_lwip_ip6_prefix_bits(const struct ip6_addr *,const struct ip6_addr *);
int boaros_lwip_ip6_onlink(struct netif *,const struct ip6_addr *);
struct netif *boaros_lwip_ip6_route(const struct ip6_addr *,const struct ip6_addr *);
struct kernel_lock_guard;
struct pbuf;
struct tcp_pcb;
struct tcp_input_state;
struct udp_pcb;
struct boaros_lwip_udp4_wire {
    uint32_t source, destination;
    uint16_t source_port, destination_port, id, length, checksum;
    uint8_t output_ifindex;
};
int boaros_lwip_ip4_udp_output(struct pbuf *, const struct ip4_addr *, const struct ip4_addr *,
    uint8_t, uint8_t, struct netif *, uint16_t *);
int boaros_lwip_ip4_raw_header_output(struct pbuf *, const struct ip4_addr *,
    const struct ip4_addr *, struct netif *, int);
void boaros_lwip_udp4_sent(struct udp_pcb *, const struct boaros_lwip_udp4_wire *);
int boaros_lwip_udp4_error_match(struct udp_pcb *, const struct boaros_lwip_udp4_wire *);
struct udp_pcb *boaros_lwip_udp4_error_target(struct netif *, const struct boaros_lwip_udp4_wire *,
                                            int, int, uint8_t *);
void boaros_lwip_icmp4_error(struct pbuf *, struct netif *, uint8_t);
/* Socket sends offer a private pbuf. Loopback output either adopts it into
 * its queue or leaves it for the same protocol owner to deliver after send. */
enum {
    BOAROS_LOOPBACK_TRANSFER = 1,
    BOAROS_LOOPBACK_QUEUED,
    BOAROS_LOOPBACK_TRANSFER_INLINE,
    BOAROS_LOOPBACK_INLINE,
    BOAROS_LOOPBACK_ACK_BATCHED,
    BOAROS_LOOPBACK_SHARD_TRANSFER,
};
void boaros_lwip_udp_loopback_input(struct netif *, struct pbuf *);
struct udp_pcb *boaros_lwip_udp4_local_target(struct netif *, const struct ip_addr *,
                                             const struct ip_addr *, uint16_t, uint16_t);
struct udp_pcb *boaros_lwip_udp4_local_target_ro(struct netif *, const struct ip_addr *,
                                                const struct ip_addr *, uint16_t, uint16_t);
int boaros_lwip_raw_input_idle(void);
struct pbuf *boaros_lwip_udp_copy_borrowed(struct pbuf *);
struct boaros_lwip_hooks {
    void (*netif_removed)(struct netif *);
    void (*udp4_sent)(struct udp_pcb *, const struct boaros_lwip_udp4_wire *);
    int (*udp4_error_match)(struct udp_pcb *, const struct boaros_lwip_udp4_wire *);
    void (*icmp4_error)(struct pbuf *, struct netif *, uint8_t);
    int (*udp_multicast_receive)(struct udp_pcb *,struct pbuf *,struct netif *,const void *,uint16_t,uint16_t);
    int (*udp_ingress_filter)(struct udp_pcb *,struct pbuf *,struct netif *,int,const void *,uint16_t,uint16_t);
    int (*tcp_ingress_filter)(struct tcp_pcb *,struct pbuf *,struct netif *,int,const void *,uint16_t,uint16_t);
    void (*tcp_output)(struct tcp_pcb *);
    void (*work)(void);
    void (*loopback_publish)(struct netif *);
    void (*capacity)(int);
    unsigned (*tcp_body_limit)(struct tcp_pcb *, uint32_t bytes);
    void *(*tcp_storage_allocate)(struct tcp_pcb *, uint32_t bytes, void **context);
    void (*tcp_storage_release)(void *context, void *allocation);
    void (*timewait_free)(struct tcp_pcb *);
    void (*tcp_info_retire)(struct tcp_pcb *);
    struct boaros_lwip_tcp_context *(*tcp_context)(void);
    int (*tcp_reopen)(unsigned, struct tcp_input_state *, int, uint32_t *);
    int (*tcp_dispatch)(struct pbuf *, struct netif *, const struct ip_addr *, const struct ip_addr *);
    /* Before adding the IP header, with the TCP owner held. The hook must
     * validate its own interface/queue state and never take the original pbuf. */
    int (*tcp_local_output)(const struct tcp_pcb *, struct pbuf *, struct netif *,
                           const struct ip_addr *, const struct ip_addr *, int *);
    void (*pcb_forget)(struct tcp_pcb *);
    void (*pcb_timewait)(struct tcp_pcb *);
    struct tcp_pcb *(*take_remote_timewait)(void);
    int (*tcp_conflict)(const struct tcp_pcb *, const struct ip_addr *, uint16_t, const struct ip_addr *, uint16_t);
};
void boaros_lwip_netif_removed(struct netif *);
int boaros_lwip_udp_multicast_receive(struct udp_pcb *,struct pbuf *,struct netif *,const void *,uint16_t,uint16_t);
int boaros_lwip_udp_ingress_filter(struct udp_pcb *,struct pbuf *,struct netif *,int,const void *,uint16_t,uint16_t);
int boaros_lwip_tcp_ingress_filter(struct tcp_pcb *,struct pbuf *,struct netif *,int,const void *,uint16_t,uint16_t);
void boaros_lwip_set_hooks(const struct boaros_lwip_hooks *hooks);
int boaros_lwip_tcp_socket_unfiltered(struct tcp_pcb *pcb);
void boaros_lwip_tcp_output(struct tcp_pcb *pcb);
/* A serialized Ethernet receive pass may coalesce adjacent plain ACKs.
 * Flush before handing other traffic to a protocol or returning the scope. */
void boaros_lwip_tcp_ack_batch_begin(void);
void boaros_lwip_tcp_loopback_batch_begin(void);
void boaros_lwip_tcp_ack_batch_flush(void);
void boaros_lwip_tcp_ack_batch_end(void);
void boaros_lwip_work_ready(void);
void boaros_lwip_loopback_publish(struct netif *);
void boaros_lwip_capacity_available(int pool);
struct kernel_heap;
void boaros_lwip_object_bind_heap(struct kernel_heap *);
void *boaros_lwip_object_allocate(size_t);
void boaros_lwip_object_release(void *);
unsigned boaros_lwip_tcp_body_limit(struct tcp_pcb *, uint32_t bytes);
void *boaros_lwip_tcp_storage_allocate(struct tcp_pcb *, uint32_t bytes, void **context);
void boaros_lwip_tcp_storage_release(void *context, void *allocation);
void boaros_lwip_tcp_timewait_free(struct tcp_pcb *pcb);
void boaros_lwip_tcp_info_retire(struct tcp_pcb *pcb);
struct boaros_lwip_tcp_context *boaros_lwip_tcp_context_lookup(void);
/* Dispatch returns zero for local input, one for consumed packets, or the
 * negated owner number for a SYN matching a sharded TIME_WAIT tuple. */
int boaros_lwip_tcp_reopen(unsigned, struct tcp_input_state *, int, uint32_t *);
int boaros_lwip_tcp_dispatch(struct pbuf *, struct netif *, const struct ip_addr *, const struct ip_addr *);
int boaros_lwip_tcp_local_output(const struct tcp_pcb *, struct pbuf *, struct netif *,
                                const struct ip_addr *, const struct ip_addr *, int *);
void boaros_lwip_tcp_pcb_forget(struct tcp_pcb *);
void boaros_lwip_tcp_pcb_timewait(struct tcp_pcb *);
struct tcp_pcb *boaros_lwip_tcp_take_remote_timewait(void);
int boaros_lwip_tcp_conflict(const struct tcp_pcb *, const struct ip_addr *, uint16_t, const struct ip_addr *, uint16_t);
/* Boot topology is known before lwIP can start any secondary owner. */
void boaros_lwip_ip_init(unsigned cpu_count);
uint64_t boaros_lwip_monotonic_ms(void);
void boaros_lwip_ip_unlock(struct kernel_lock_guard *);
#if BOAROS_MAX_CPUS != 1
uintptr_t boaros_lwip_pool_lock(unsigned pool);
void boaros_lwip_pool_unlock(unsigned pool, uintptr_t irq);
extern unsigned boaros_lwip_parallel;
static inline int boaros_lwip_parallel_enabled(void)
{ return __atomic_load_n(&boaros_lwip_parallel, __ATOMIC_RELAXED) != 0; }
#else
static inline int boaros_lwip_parallel_enabled(void) { return 0; }
#endif
uint64_t boaros_lwip_ipv4_path_generation(void);
void boaros_lwip_ipv4_path_changed(void);
#if BOAROS_USER_SMP
#include <kernel/raw_lock.h>
extern struct kernel_raw_rwlock boaros_lwip_udp_index_lock;
#define BOAROS_LWIP_UDP_INDEX_WRITE(name) KERNEL_RAW_WRITE_SCOPE(name, &boaros_lwip_udp_index_lock)
#define BOAROS_LWIP_UDP_INDEX_READ(name) KERNEL_RAW_READ_SCOPE(name, &boaros_lwip_udp_index_lock)
void boaros_lwip_ip_lock_shared(struct kernel_lock_guard *);
int boaros_lwip_ip_try_lock(struct kernel_lock_guard *);
struct kernel_lock_guard *boaros_lwip_ip_drop_current(void);
static inline void boaros_lwip_ip_lock(struct kernel_lock_guard *guard)
{
    if (boaros_lwip_parallel_enabled()) boaros_lwip_ip_lock_shared(guard);
}
static inline void boaros_lwip_ip_restore(struct kernel_lock_guard **guard)
{
    if (*guard) boaros_lwip_ip_lock(*guard);
}
#define BOAROS_LWIP_IP_SCOPE(name) \
    struct kernel_lock_guard name __attribute__((cleanup(kernel_lock_scope_release))) = {0}; \
    boaros_lwip_ip_lock(&name)
#else
#define BOAROS_LWIP_UDP_INDEX_WRITE(name) (void)0
#define BOAROS_LWIP_UDP_INDEX_READ(name) (void)0
static inline void boaros_lwip_ip_lock(struct kernel_lock_guard *guard) { (void)guard; }
#define BOAROS_LWIP_IP_SCOPE(name) (void)0
#endif
#define LWIP_HOOK_TCP_TIMEWAIT_FREE(pcb) boaros_lwip_tcp_timewait_free(pcb)
#endif
