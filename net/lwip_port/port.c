#include <kernel/random.h>
#include <kernel/time.h>

#include "lwip/sys.h"
#include "lwip/tcp.h"
#include "lwip/nd6.h"
#include "boaros_lwip.h"

#include <stdint.h>
#include <string.h>
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
#include <kernel/heap.h>
#else
/* Host lwIP tests stand in for the kernel heap using the host allocator. */
extern void *malloc(size_t);
extern void free(void *);
#endif
#include <kernel/cost.h>
#if BOAROS_COST_DIAGNOSTICS
#include <kernel/cpu.h>
#endif
#if BOAROS_USER_SMP
#include <kernel/sync.h>
#endif
#if defined(BOAROS_LWIP_SHARED_MEMORY) && (defined(__riscv) || defined(__loongarch__) || defined(__aarch64__))
#include <arch/context.h>
#endif

#ifdef BOAROS_LWIP_SHARED_MEMORY
unsigned boaros_lwip_parallel;
static unsigned memory_busy;
#define BOAROS_LWIP_POOL_LOCK_SLOTS 32U
static struct {
    unsigned busy;
} __attribute__((aligned(64))) pool_locks[BOAROS_LWIP_POOL_LOCK_SLOTS];
#if BOAROS_COST_DIAGNOSTICS
static struct lwip_memory_cost {
    struct kernel_cost_tag tag;
    uint64_t wait, acquired;
} memory_cost[BOAROS_MAX_CPUS];
_Static_assert(sizeof(struct lwip_memory_cost)==KERNEL_COST_CPU_LWIP_BYTES,
    "lwIP cost CPU budget");
#endif
static inline uintptr_t lock_spin_word(unsigned *word)
{
    uintptr_t irq=0;
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    irq=arch_interrupt_save();
#endif
#if BOAROS_COST_DIAGNOSTICS
    struct lwip_memory_cost *cost=&memory_cost[kernel_cpu_current()->logical_id];
    cost->tag=kernel_cost_capture();
    uint64_t started=cost->tag.epoch?kernel_cost_clock():0;
#endif
    if (boaros_lwip_parallel_enabled()) {
        while(__atomic_exchange_n(word,1,__ATOMIC_ACQUIRE))
            while(__atomic_load_n(word,__ATOMIC_RELAXED)) {}
    }
#if BOAROS_COST_DIAGNOSTICS
    if (cost->tag.epoch) {
        cost->acquired=kernel_cost_clock();
        cost->wait=cost->acquired-started;
    }
#endif
    return irq;
}

static inline void unlock_spin_word(unsigned *word, uintptr_t irq)
{
#if BOAROS_COST_DIAGNOSTICS
    struct lwip_memory_cost *cost=&memory_cost[kernel_cpu_current()->logical_id];
    struct kernel_cost_tag tag=cost->tag;
    uint64_t wait=cost->wait;
    uint64_t held=tag.epoch?kernel_cost_clock()-cost->acquired:0;
    cost->tag.epoch=0;
#endif
    if (boaros_lwip_parallel_enabled())
        __atomic_store_n(word,0,__ATOMIC_RELEASE);
#if BOAROS_COST_DIAGNOSTICS
    /* IRQ exclusion fixes the CPU until restore; the real storage lock is
     * already free before publishing to the COST aggregate. */
    if (tag.epoch) {
        kernel_cost_add_tag(tag,COST_NETWORK_POOL_WAIT_TICKS,wait);
        kernel_cost_add_tag(tag,COST_NETWORK_POOL_HOLD_TICKS,held);
    }
#endif
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    arch_interrupt_restore(irq);
#else
    (void)irq;
#endif
}

sys_prot_t sys_arch_protect(void)
{
    return lock_spin_word(&memory_busy);
}

void sys_arch_unprotect(sys_prot_t irq)
{
    unlock_spin_word(&memory_busy, irq);
}

uintptr_t boaros_lwip_pool_lock(unsigned pool)
{
    return lock_spin_word(&pool_locks[pool % BOAROS_LWIP_POOL_LOCK_SLOTS].busy);
}

void boaros_lwip_pool_unlock(unsigned pool, uintptr_t irq)
{
    unlock_spin_word(&pool_locks[pool % BOAROS_LWIP_POOL_LOCK_SLOTS].busy, irq);
}
#endif

#if BOAROS_USER_SMP
struct kernel_raw_rwlock boaros_lwip_udp_index_lock = {
    .writer = { .rank = KERNEL_RAW_RANK_CACHE_INDEX, .initialized = KERNEL_RAW_INITIALIZED }
};
static struct kernel_mutex ip_mutex;
#endif
void boaros_lwip_ip_init(unsigned cpu_count)
{
#ifdef BOAROS_LWIP_SHARED_MEMORY
    __atomic_store_n(&boaros_lwip_parallel, cpu_count>1, __ATOMIC_RELAXED);
#endif
#if BOAROS_USER_SMP
    if (cpu_count>1) kernel_mutex_init(&ip_mutex,27,(uintptr_t)&ip_mutex);
#else
    (void)cpu_count;
#endif
}
/* Configuration and neighbor writers publish under the IP mutex. Cached
 * TCP/UDP paths contain copies, so an already admitted frame needs no pin on ARP. */
static uint64_t ipv4_path_generation = 1;

uint64_t boaros_lwip_ipv4_path_generation(void)
{
    return __atomic_load_n(&ipv4_path_generation,__ATOMIC_ACQUIRE);
}

void boaros_lwip_ipv4_path_changed(void)
{
    __atomic_add_fetch(&ipv4_path_generation,1,__ATOMIC_RELEASE);
}

#if BOAROS_USER_SMP
void boaros_lwip_ip_lock_shared(struct kernel_lock_guard *guard)
{
    if(!kernel_lock_held(&ip_mutex.lock,1)) {
        COST_SCOPE(acquire, NETWORK_IP_LOCK_TICKS);
        kernel_mutex_lock(&ip_mutex,guard);
    }
}

int boaros_lwip_ip_try_lock(struct kernel_lock_guard *guard)
{
    return kernel_mutex_try_lock(&ip_mutex, guard);
}

struct kernel_lock_guard *boaros_lwip_ip_drop_current(void)
{
    struct kernel_lock_guard *guard = kernel_io_context_current()->locks;
    if (!guard || guard->lock != &ip_mutex.lock) return NULL;
    kernel_lock_release(guard);
    return guard;
}
#endif
void boaros_lwip_ip_unlock(struct kernel_lock_guard *guard)
{
#if BOAROS_USER_SMP
    if(guard->lock)kernel_lock_release(guard);
#else
    (void)guard;
#endif
}

uint32_t boaros_lwip_centiseconds(void)
{
    return (uint32_t)(kernel_time_monotonic_ns() / UINT64_C(10000000));
}

uint64_t boaros_lwip_monotonic_ms(void)
{
    return kernel_time_monotonic_ns() / UINT64_C(1000000);
}

u32_t sys_now(void) { return (u32_t)boaros_lwip_monotonic_ms(); }

typedef uint16_t checksum_halfword __attribute__((__may_alias__));
typedef uint32_t checksum_word __attribute__((__may_alias__));
typedef uint64_t checksum_dword __attribute__((__may_alias__));

static inline uint16_t fold_sum64(uint64_t sum, uint64_t carry, unsigned odd)
{
    sum += carry;
    if (sum < carry) sum++;
    sum = (sum >> 32) + (uint32_t)sum;
    sum = (sum >> 32) + (uint32_t)sum;
    sum = (sum >> 16) + (uint16_t)sum;
    sum = (sum >> 16) + (uint16_t)sum;
    uint16_t folded = (uint16_t)sum;
    return odd ? __builtin_bswap16(folded) : folded;
}

uint16_t boaros_lwip_internet_sum(const void *data, int length)
{
    const uint8_t *bytes = data;
    unsigned odd = (uintptr_t)bytes & 1U;
    uint64_t sum = 0, carry = 0;
    if (odd && length > 0) {
        sum = (uint32_t)*bytes++ << 8;
        length--;
    }
    if (((uintptr_t)bytes & 2U) && length >= 2) {
        sum += *(const checksum_halfword *)(const void *)bytes;
        bytes += 2;
        length -= 2;
    }
    if (((uintptr_t)bytes & 4U) && length >= 4) {
        sum += *(const checksum_word *)(const void *)bytes;
        bytes += 4;
        length -= 4;
    }
    /* Both targets use little-endian packet words; align to 8 bytes to avoid
     * unaligned traps on RV64 and halve memory load pressure. */
    while (length >= 64) {
        const checksum_dword *dwords = (const void *)bytes;
        uint64_t w0 = dwords[0], w1 = dwords[1], w2 = dwords[2], w3 = dwords[3];
        uint64_t w4 = dwords[4], w5 = dwords[5], w6 = dwords[6], w7 = dwords[7];
        uint64_t s0 = w0 + w1; carry += (s0 < w0);
        uint64_t s1 = w2 + w3; carry += (s1 < w2);
        uint64_t s2 = w4 + w5; carry += (s2 < w4);
        uint64_t s3 = w6 + w7; carry += (s3 < w6);
        uint64_t t0 = s0 + s1; carry += (t0 < s0);
        uint64_t t1 = s2 + s3; carry += (t1 < s2);
        uint64_t t2 = t0 + t1; carry += (t2 < t0);
        sum += t2; carry += (sum < t2);
        bytes += 64;
        length -= 64;
    }
    while (length >= 8) {
        uint64_t w = *(const checksum_dword *)(const void *)bytes;
        sum += w; carry += (sum < w);
        bytes += 8;
        length -= 8;
    }
    if (length >= 4) {
        uint64_t w = *(const checksum_word *)(const void *)bytes;
        sum += w; carry += (sum < w);
        bytes += 4;
        length -= 4;
    }
    if (length >= 2) {
        uint64_t w = *(const checksum_halfword *)(const void *)bytes;
        sum += w; carry += (sum < w);
        bytes += 2;
        length -= 2;
    }
    if (length > 0) {
        uint64_t w = *bytes;
        sum += w; carry += (sum < w);
    }
    return fold_sum64(sum, carry, odd);
}

uint16_t boaros_lwip_internet_copy_sum(void *dst, const void *src, uint16_t length)
{
    uint8_t *out = dst;
    const uint8_t *in = src;
    uintptr_t diff = ((uintptr_t)out ^ (uintptr_t)in) & 7U;
    if (diff != 0U && diff != 4U) {
        memcpy(out, in, length);
        return boaros_lwip_internet_sum(out, length);
    }
    unsigned odd = (uintptr_t)out & 1U;
    uint64_t sum = 0, carry = 0;
    if (odd && length > 0) {
        uint8_t b = *in++;
        *out++ = b;
        sum = (uint32_t)b << 8;
        length--;
    }
    if (((uintptr_t)out & 2U) && length >= 2) {
        uint16_t h = *(const checksum_halfword *)(const void *)in;
        *(checksum_halfword *)(void *)out = h;
        sum += h;
        in += 2; out += 2; length -= 2;
    }
    if (((uintptr_t)out & 4U) && length >= 4) {
        uint32_t w = *(const checksum_word *)(const void *)in;
        *(checksum_word *)(void *)out = w;
        sum += w;
        in += 4; out += 4; length -= 4;
    }
    if (diff == 0U) {
        while (length >= 64) {
            const checksum_dword *s = (const void *)in;
            checksum_dword *d = (void *)out;
            uint64_t w0 = s[0], w1 = s[1], w2 = s[2], w3 = s[3];
            d[0] = w0; d[1] = w1; d[2] = w2; d[3] = w3;
            uint64_t w4 = s[4], w5 = s[5], w6 = s[6], w7 = s[7];
            d[4] = w4; d[5] = w5; d[6] = w6; d[7] = w7;
            uint64_t s0 = w0 + w1; carry += (s0 < w0);
            uint64_t s1 = w2 + w3; carry += (s1 < w2);
            uint64_t s2 = w4 + w5; carry += (s2 < w4);
            uint64_t s3 = w6 + w7; carry += (s3 < w6);
            uint64_t t0 = s0 + s1; carry += (t0 < s0);
            uint64_t t1 = s2 + s3; carry += (t1 < s2);
            uint64_t t2 = t0 + t1; carry += (t2 < t0);
            sum += t2; carry += (sum < t2);
            in += 64; out += 64; length -= 64;
        }
        while (length >= 8) {
            uint64_t w = *(const checksum_dword *)(const void *)in;
            *(checksum_dword *)(void *)out = w;
            sum += w; carry += (sum < w);
            in += 8; out += 8; length -= 8;
        }
    } else if (length >= 12) {
        /* out is 8-byte aligned and in is 4-byte aligned (common for odd
         * 1460-byte TCP segments): use aligned 64-bit loads and stores. */
        uint32_t low = *(const checksum_word *)(const void *)in;
        in += 4; length -= 4;
        while (length >= 32) {
            const checksum_dword *s = (const void *)in;
            checksum_dword *d = (void *)out;
            uint64_t r0 = s[0], r1 = s[1], r2 = s[2], r3 = s[3];
            uint64_t w0 = (uint64_t)low | (r0 << 32);
            uint64_t w1 = (r0 >> 32) | (r1 << 32);
            uint64_t w2 = (r1 >> 32) | (r2 << 32);
            uint64_t w3 = (r2 >> 32) | (r3 << 32);
            low = (uint32_t)(r3 >> 32);
            d[0] = w0; d[1] = w1; d[2] = w2; d[3] = w3;
            uint64_t s0 = w0 + w1; carry += (s0 < w0);
            uint64_t s1 = w2 + w3; carry += (s1 < w2);
            uint64_t t0 = s0 + s1; carry += (t0 < s0);
            sum += t0; carry += (sum < t0);
            in += 32; out += 32; length -= 32;
        }
        while (length >= 8) {
            uint64_t r = *(const checksum_dword *)(const void *)in;
            uint64_t w = (uint64_t)low | (r << 32);
            low = (uint32_t)(r >> 32);
            *(checksum_dword *)(void *)out = w;
            sum += w; carry += (sum < w);
            in += 8; out += 8; length -= 8;
        }
        *(checksum_word *)(void *)out = low;
        out += 4;
        sum += low; carry += (sum < low);
    }
    while (length >= 4) {
        uint32_t w = *(const checksum_word *)(const void *)in;
        *(checksum_word *)(void *)out = w;
        sum += w; carry += (sum < w);
        in += 4; out += 4; length -= 4;
    }
    if (length >= 2) {
        uint16_t h = *(const checksum_halfword *)(const void *)in;
        *(checksum_halfword *)(void *)out = h;
        sum += h; carry += (sum < h);
        in += 2; out += 2; length -= 2;
    }
    if (length > 0) {
        uint8_t b = *in;
        *out = b;
        sum += b; carry += (sum < b);
    }
    return fold_sum64(sum, carry, odd);
}

unsigned int boaros_lwip_random(void)
{
    uint32_t value;
    static uint32_t fallback = UINT32_C(0x9e3779b9);

    if (kernel_random_available() &&
        kernel_random_fill(&value, sizeof(value)) == KERNEL_RANDOM_STATUS_OK) {
        return value;
    }
    /* Early boot and host fixtures can lack a supplied entropy seed. */
#ifdef BOAROS_LWIP_SHARED_MEMORY
    uint32_t salt=(uint32_t)kernel_time_monotonic_ns();
    uint32_t old=__atomic_load_n(&fallback,__ATOMIC_RELAXED);
    do {
        value=old^salt;
        value^=value<<13;
        value^=value>>17;
        value^=value<<5;
    } while(!__atomic_compare_exchange_n(&fallback,&old,value,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
    return value;
#else
    fallback ^= (uint32_t)kernel_time_monotonic_ns();
    fallback ^= fallback << 13;
    fallback ^= fallback >> 17;
    fallback ^= fallback << 5;
    return fallback;
#endif
}

int atoi(const char *text)
{
    unsigned int value = 0U;

    if (text == 0) {
        return 0;
    }
    while (*text >= '0' && *text <= '9') {
        unsigned int digit = (unsigned int)(*text - '0');
        if (value > (unsigned int)(__INT_MAX__ - (int)digit) / 10U) {
            return __INT_MAX__;
        }
        value = value * 10U + digit;
        text++;
    }
    return (int)value;
}

static struct boaros_lwip_hooks protocol_hooks;
void boaros_lwip_set_hooks(const struct boaros_lwip_hooks *hooks)
{ protocol_hooks = hooks ? *hooks : (struct boaros_lwip_hooks){0}; }
void boaros_lwip_tcp_output(struct tcp_pcb *pcb)
{
    /* A local established flow with no pending data, ACK or retry has
     * no work for the output hook after input or a timer callback. */
    if (pcb->boaros_loopback && pcb->state == ESTABLISHED && !pcb->unsent &&
        !(pcb->flags & (TF_ACK_NOW | TF_NAGLEMEMERR)) && !pcb->boaros_cork_pending &&
        !pcb->boaros_nic_retry) return;
    if (protocol_hooks.tcp_output) protocol_hooks.tcp_output(pcb);
    else (void)tcp_output(pcb);
}
void boaros_lwip_work_ready(void)
{ if (protocol_hooks.work) protocol_hooks.work(); }
void boaros_lwip_loopback_publish(struct netif *netif)
{ if (protocol_hooks.loopback_publish) protocol_hooks.loopback_publish(netif); }
void boaros_lwip_capacity_available(int pool)
{ if (protocol_hooks.capacity) protocol_hooks.capacity(pool); }

#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
/* File tables and the network share the root heap. It outlives detached
 * protocol objects and the owners draining them during network shutdown. */
static struct kernel_heap *protocol_object_heap;
#endif

void boaros_lwip_object_bind_heap(struct kernel_heap *heap)
{
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    struct kernel_heap *bound = __atomic_load_n(&protocol_object_heap, __ATOMIC_ACQUIRE);
    if (!bound && __atomic_compare_exchange_n(&protocol_object_heap, &bound, heap, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    if (bound != heap) __builtin_trap();
#else
    (void)heap;
#endif
}

void *boaros_lwip_object_allocate(size_t size)
{
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    struct kernel_heap *heap = __atomic_load_n(&protocol_object_heap, __ATOMIC_ACQUIRE);
    void *allocation;
    if (!heap) return NULL;
    enum kernel_heap_status status = kernel_heap_allocate_nosleep(heap, size, &allocation);
    if (status == KERNEL_HEAP_STATUS_EMPTY) return NULL;
    if (status != KERNEL_HEAP_STATUS_OK) __builtin_trap();
    return allocation;
#else
    return malloc(size);
#endif
}

void boaros_lwip_object_release(void *allocation)
{
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    kernel_heap_release(__atomic_load_n(&protocol_object_heap, __ATOMIC_ACQUIRE), allocation);
#else
    free(allocation);
#endif
}

unsigned boaros_lwip_tcp_body_limit(struct tcp_pcb *pcb, uint32_t bytes)
{
    return protocol_hooks.tcp_body_limit ? protocol_hooks.tcp_body_limit(pcb, bytes) : 0;
}
void *boaros_lwip_tcp_storage_allocate(struct tcp_pcb *pcb, uint32_t bytes, void **context)
{
    return protocol_hooks.tcp_storage_allocate ?
        protocol_hooks.tcp_storage_allocate(pcb, bytes, context) : NULL;
}
void boaros_lwip_tcp_storage_release(void *context, void *allocation)
{
    protocol_hooks.tcp_storage_release(context, allocation);
}
void boaros_lwip_tcp_info_retire(struct tcp_pcb *pcb)
{ if(protocol_hooks.tcp_info_retire)protocol_hooks.tcp_info_retire(pcb); }
void boaros_lwip_tcp_timewait_free(struct tcp_pcb *pcb)
{ if (protocol_hooks.timewait_free) protocol_hooks.timewait_free(pcb); }
struct boaros_lwip_tcp_context *boaros_lwip_tcp_context_lookup(void)
{ return protocol_hooks.tcp_context ? protocol_hooks.tcp_context() : 0; }
int boaros_lwip_tcp_reopen(unsigned owner, struct tcp_input_state *rx, int listening, uint32_t *iss)
{ return protocol_hooks.tcp_reopen(owner,rx,listening,iss); }
int boaros_lwip_tcp_dispatch(struct pbuf *p, struct netif *inp, const struct ip_addr *src, const struct ip_addr *dst)
{ return protocol_hooks.tcp_dispatch ? protocol_hooks.tcp_dispatch(p,inp,src,dst) : 0; }
int boaros_lwip_tcp_local_output(const struct tcp_pcb *pcb, struct pbuf *p, struct netif *netif,
    const struct ip_addr *src, const struct ip_addr *dst, int *result)
{
    return protocol_hooks.tcp_local_output ?
        protocol_hooks.tcp_local_output(pcb,p,netif,src,dst,result) : 0;
}
void boaros_lwip_tcp_pcb_forget(struct tcp_pcb *pcb)
{ if(protocol_hooks.pcb_forget)protocol_hooks.pcb_forget(pcb); }
void boaros_lwip_tcp_pcb_timewait(struct tcp_pcb *pcb)
{ if(protocol_hooks.pcb_timewait)protocol_hooks.pcb_timewait(pcb); }
struct tcp_pcb *boaros_lwip_tcp_take_remote_timewait(void)
{
    return protocol_hooks.take_remote_timewait ? protocol_hooks.take_remote_timewait() : NULL;
}
int boaros_lwip_tcp_conflict(const struct tcp_pcb *pcb, const struct ip_addr *local, uint16_t local_port,
    const struct ip_addr *remote, uint16_t remote_port)
{ return protocol_hooks.tcp_conflict ? protocol_hooks.tcp_conflict(pcb,local,local_port,remote,remote_port) : 0; }

void boaros_lwip_netif_removed(struct netif *n)
{if(protocol_hooks.netif_removed)protocol_hooks.netif_removed(n);}
void boaros_lwip_udp4_sent(struct udp_pcb *pcb,const struct boaros_lwip_udp4_wire *wire)
{ if (protocol_hooks.udp4_sent) protocol_hooks.udp4_sent(pcb,wire); }
int boaros_lwip_udp4_error_match(struct udp_pcb *pcb,const struct boaros_lwip_udp4_wire *wire)
{ return protocol_hooks.udp4_error_match && protocol_hooks.udp4_error_match(pcb,wire); }
void boaros_lwip_icmp4_error(struct pbuf *p,struct netif *input,uint8_t type)
{ if (protocol_hooks.icmp4_error) protocol_hooks.icmp4_error(p,input,type); }
int boaros_lwip_udp_multicast_receive(struct udp_pcb *pcb,struct pbuf *p,struct netif *n,const void *header,uint16_t length,uint16_t port)
{return protocol_hooks.udp_multicast_receive?protocol_hooks.udp_multicast_receive(pcb,p,n,header,length,port):0;}
int boaros_lwip_udp_ingress_filter(struct udp_pcb *pcb,struct pbuf *p,struct netif *input,
    int ipv6,const void *network,uint16_t network_length,uint16_t header)
{
    return !protocol_hooks.udp_ingress_filter ||
        protocol_hooks.udp_ingress_filter(pcb,p,input,ipv6,network,network_length,header);
}
int boaros_lwip_tcp_ingress_filter(struct tcp_pcb *pcb,struct pbuf *p,struct netif *input,
    int ipv6,const void *network,uint16_t network_length,uint16_t header)
{
    return !protocol_hooks.tcp_ingress_filter ||
        protocol_hooks.tcp_ingress_filter(pcb,p,input,ipv6,network,network_length,header);
}

/* Fixed-size interface configuration, under the existing shared IP ownership.
 * No separate FIB allocation or per-packet configuration snapshot is needed. */
int boaros_lwip_ip6_prefix_bits(const ip6_addr_t *a,const ip6_addr_t *b)
{
    const unsigned char *x=(const void *)a->addr,*y=(const void *)b->addr;
    unsigned bits=0;
    for(unsigned i=0;i<16;i++) {
        unsigned v=x[i]^y[i];
        if(!v){bits+=8;continue;}
        for(unsigned mask=128;!(v&mask);mask>>=1)bits++;
        break;
    }
    return (int)bits;
}
int boaros_lwip_ip6_onlink(struct netif *n,const ip6_addr_t *destination)
{
    int best=nd6_onlink_prefix_length(n,destination);
    if(ip6_addr_islinklocal(destination))return 64;
    for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++) {
        if(!ip6_addr_isvalid(netif_ip6_addr_state(n,i)))continue;
        const ip6_addr_t *a=netif_ip6_addr(n,i);
        unsigned prefix=n->ip6_configured[i]?n->ip6_prefix[i]:128;
        if(ip6_addr_islinklocal(a))continue;
        int bits=boaros_lwip_ip6_prefix_bits(a,destination);
        if(bits==128)return 128;
        if(bits>=(int)prefix && (int)prefix>best)best=(int)prefix;
    }
    return best;
}
struct netif *boaros_lwip_ip6_route(const ip6_addr_t *source,const ip6_addr_t *destination)
{
    if(ip6_addr_ismulticast(destination)) {
        struct netif *chosen=NULL;
        for(struct netif *n=netif_list;n;n=n->next) {
            if(n->boaros_netns)continue;
            if(!netif_is_up(n) || !netif_is_link_up(n) || (n->hwaddr_len && n->mtu<1280) ||
               (ip6_addr_has_zone(destination) && !ip6_addr_test_zone(destination,n)))continue;
            if(ip6_addr_ismulticast_iflocal(destination) && n->hwaddr_len)continue;
            int valid=0;
            for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++)
                if(ip6_addr_isvalid(netif_ip6_addr_state(n,i)) &&
                   (ip6_addr_isany(source) || ip6_addr_zoneless_eq(source,netif_ip6_addr(n,i))))valid=1;
            if(!valid)continue;
            if(n==netif_default)return n;
            if(!chosen || (!chosen->hwaddr_len && n->hwaddr_len))chosen=n;
        }
        return chosen;
    }
    struct netif *best=NULL,*fallback=NULL,*advertised=NULL;int length=-1;
    for(struct netif *n=netif_list;n;n=n->next) {
            if(n->boaros_netns)continue;
        if(!netif_is_up(n) || !netif_is_link_up(n) || (n->hwaddr_len && n->mtu<1280))continue;
        int source_ok=ip6_addr_isany(source),global=0;
        for(unsigned i=0;i<LWIP_IPV6_NUM_ADDRESSES;i++) {
            if(!ip6_addr_isvalid(netif_ip6_addr_state(n,i)))continue;
            const ip6_addr_t *a=netif_ip6_addr(n,i);
            if(ip6_addr_zoneless_eq(a,source))source_ok=1;
            if(!ip6_addr_islinklocal(a) && !ip6_addr_isloopback(a))global=1;
        }
        if(!source_ok)continue;
        int prefix=boaros_lwip_ip6_onlink(n,destination);
        if(prefix>length){best=n;length=prefix;}
        if(global && !ip6_addr_isany(&n->ip6_gateway))fallback=n;
        else if(global && nd6_default_gateway(n))advertised=n;
    }
    return best?best:fallback?fallback:advertised;
}
