#include <kernel/random.h>

#include "lwip/init.h"
#include "lwip/ip_addr.h"
#include "lwip/mem.h"
#include "lwip/memp.h"
#include "lwip/netif.h"
#include "lwip/nd6.h"
#include "lwip/pbuf.h"
#include "lwip/priv/tcp_priv.h"
#include "lwip/stats.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include "lwip/udp.h"
#include "lwip_initial_namespace.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include "lwip_shared_payload.h"
#include "lwip_receive_policy.h"

static unsigned int received;
static unsigned char byte_received;
static unsigned int tcp_connected;
static struct tcp_pcb *tcp_accepted;
static unsigned int bulk_received;
static uint64_t simulated_ns = UINT64_C(1000000000);

int boaros_lwip_tcp_socket_unfiltered(struct tcp_pcb *pcb)
{
    (void)pcb;
    return 1;
}

struct pbuf *boaros_lwip_udp_copy_borrowed(struct pbuf *packet)
{
    (void)packet;
    __builtin_trap();
}

static void counted_timeout(void *context)
{
    unsigned *count = context;
    if (++*count < 3) sys_timeout(0, counted_timeout, context);
}

static err_t connected(void *context, struct tcp_pcb *pcb, err_t error)
{
    (void)context;
    (void)pcb;
    if (error == ERR_OK) {
        tcp_connected++;
    }
    return ERR_OK;
}

static err_t accepted(void *context, struct tcp_pcb *pcb, err_t error)
{
    (void)context;
    if (error == ERR_OK) {
        tcp_accepted = pcb;
    }
    return ERR_OK;
}

static err_t receive_bulk(void *context, struct tcp_pcb *pcb, struct pbuf *packet, err_t error)
{
    (void)context;
    if (!packet) return ERR_OK;
    if (error != ERR_OK) __builtin_trap();
    for (u16_t i = 0; i < packet->tot_len; i++, bulk_received++)
        if (pbuf_get_at(packet, i) != (unsigned char)bulk_received) __builtin_trap();
    tcp_recved(pcb, packet->tot_len);
    pbuf_free(packet);
    return ERR_OK;
}

uint64_t kernel_time_monotonic_ns(void)
{
    return simulated_ns;
}

int kernel_random_available(void)
{
    return 1;
}

enum kernel_random_status kernel_random_fill(void *buffer, size_t size)
{
    if (size != sizeof(uint32_t)) {
        return KERNEL_RANDOM_STATUS_INVALID_ARGUMENT;
    }
    *(uint32_t *)buffer = UINT32_C(0x33445566);
    return KERNEL_RANDOM_STATUS_OK;
}

static void receive(void *context, struct udp_pcb *pcb, struct pbuf *packet,
                    const ip_addr_t *peer, u16_t port)
{
    (void)context;
    (void)pcb;
    (void)peer;
    (void)port;
    if (packet->tot_len == 1U &&
        pbuf_copy_partial(packet, &byte_received, 1U, 0U) == 1U) {
        received++;
    }
    pbuf_free(packet);
}

static int tcp_vector_prefix(struct tcp_pcb *sender, struct tcp_pcb *receiver, struct netif *loop)
{
    const u16_t original_mss=sender->mss;
    const tcpwnd_size_t original_room=sender->snd_buf;
    const u32_t original_sequence=sender->snd_lbb;
    unsigned char seed[3]={0,1,2}, first[173], middle[227], last[800];
    static unsigned char scalar[1200];
    const struct kernel_socket_write_segment vector[]={
        {first,sizeof(first)}, {middle,sizeof(middle)}, {last,sizeof(last)}
    };
    unsigned char *const pieces[]={first,middle,last};
    unsigned offset=sizeof(seed);
    for(unsigned i=0;i<3;i++) for(unsigned j=0;j<vector[i].size;j++)
        pieces[i][j]=(unsigned char)offset++;

    sender->mss=512;
    if(tcp_write(sender,seed,sizeof(seed),TCP_WRITE_FLAG_COPY|TCP_WRITE_FLAG_MORE)!=ERR_OK ||
       !sender->unsent || sender->unsent->next || sender->unsent->len!=sizeof(seed)) return 47;
    struct tcp_seg *tail=sender->unsent;
    const u16_t tail_length=tail->p->tot_len;
    mem_size_t seed_charge=STATS_GET(mem.used);
    struct pbuf *sample=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,512,NULL,0,0);
    if(!sample) return 48;
    mem_size_t segment_charge=STATS_GET(mem.used)-seed_charge;
    pbuf_free(sample);
    void *probe=mem_malloc(32);
    if (!probe) return 48;
    mem_size_t heap_header=STATS_GET(mem.used)-seed_charge-32;
    mem_free(probe);
    void *held=mem_malloc(MEM_SIZE-BOAROS_TCP_PROGRESS_RESERVE-seed_charge-segment_charge-heap_header);
    if (!held) return 48;

    /* One segment is available: scalar must roll back old tail and new queue. */
    if(tcp_write(sender,scalar,sizeof(scalar),TCP_WRITE_FLAG_COPY)!=ERR_MEM ||
       sender->unsent!=tail || tail->next || tail->len!=sizeof(seed) ||
       tail->p->tot_len!=tail_length || sender->snd_queuelen!=1 ||
       sender->snd_lbb!=original_sequence+sizeof(seed) ||
       sender->snd_buf!=original_room-sizeof(seed)) return 49;

    /* The vector keeps the filled old tail and one complete new segment.
     * The accepted prefix crosses all three discontiguous source buffers. */
    u16_t written=0;
    if(boaros_lwip_tcp_writev(sender,vector,3,sizeof(scalar),0,&written)!=ERR_MEM ||
       written!=1021 || sender->unsent!=tail || tail->len!=512 ||
       !tail->next || tail->next->len!=512 || tail->next->next ||
       sender->snd_queuelen!=2 || sender->snd_lbb!=original_sequence+1024 ||
       sender->snd_buf!=original_room-1024 || (TCPH_FLAGS(tail->next->tcphdr)&TCP_PSH)) return 50;
    const struct kernel_socket_write_segment remainder={last+621,179};
    if(boaros_lwip_tcp_writev(sender,&remainder,1,179,0,&written)!=ERR_MEM || written ||
       sender->snd_queuelen!=2 || sender->snd_lbb!=original_sequence+1024 ||
       sender->snd_buf!=original_room-1024) return 51;
    mem_free(held);
    if(boaros_lwip_tcp_writev(sender,&remainder,1,179,0,&written)!=ERR_OK || written!=179 ||
       !tail->next->next || !(TCPH_FLAGS(tail->next->next->tcphdr)&TCP_PSH)) return 52;

#if TCP_CHECKSUM_ON_COPY && LWIP_CHECKSUM_CTRL_PER_NETIF
    u16_t checksum_flags=loop->chksum_flags;
    loop->chksum_flags|=NETIF_CHECKSUM_GEN_TCP|NETIF_CHECKSUM_CHECK_TCP;
#else
    (void)loop;
#endif
    tcp_recv(receiver,receive_bulk);
    if(tcp_output(sender)!=ERR_OK) return 53;
    netif_poll_all();
    tcp_ack_now(receiver);
    if(tcp_output(receiver)!=ERR_OK) return 54;
    netif_poll_all();
    if(bulk_received!=1203 || sender->unsent || sender->unacked ||
       sender->snd_queuelen || sender->snd_buf!=original_room) return 55;
    bulk_received=0;
    sender->mss=original_mss;
#if TCP_CHECKSUM_ON_COPY && LWIP_CHECKSUM_CTRL_PER_NETIF
    loop->chksum_flags=checksum_flags;
#endif
    return 0;
}

static unsigned progress_allocations, allow_bulk_storage, fail_next_storage;

static unsigned test_body_limit(struct tcp_pcb *pcb, uint32_t bytes)
{
    (void)pcb;
    (void)bytes;
    return allow_bulk_storage ? BOAROS_LWIP_LOOPBACK_BODY_SLOTS : 0;
}

static void *allocate_progress(struct tcp_pcb *pcb, uint32_t bytes, void **context)
{
    (void)pcb;
    (void)context;
    if (fail_next_storage) { fail_next_storage=0; return NULL; }
    void *result = malloc(bytes);
    if (result) progress_allocations++;
    return result;
}

static void free_progress(void *context, void *allocation)
{
    (void)context;
    progress_allocations--;
    free(allocation);
}

static err_t hold_received(void *, struct tcp_pcb *, struct pbuf *, err_t);

static err_t hold_pair_received(void *context, struct tcp_pcb *pcb, struct pbuf *p, err_t error)
{
    (void)pcb;
    struct pbuf **frames = context;
    if (error != ERR_OK || !p) return ERR_VAL;
    if (!frames[0]) frames[0] = p;
    else if (!frames[1]) frames[1] = p;
    else return ERR_MEM;
    return ERR_OK;
}

static int tcp_body_cache_reuse(void)
{
    const mem_size_t baseline = STATS_GET(mem.used);
    const mem_size_t length = BOAROS_LWIP_LOOPBACK_MSS + 144;
    void *left = mem_malloc(length);
    void *guard = mem_malloc(64);
    void *body = boaros_lwip_mem_malloc_tcp_data(length);
    if (!left || !guard || !body) return 146;
    mem_free(left);
    mem_free(body);
    if (boaros_lwip_mem_malloc_tcp_data(length) != body) return 147;
    mem_free(body);
    /* A normal allocation that needs this extent can coalesce it again. */
    void *wide = mem_malloc(MEM_SIZE - 2 * length - baseline);
    if (!wide || wide != body) return 149;
    mem_free(wide);
    mem_free(guard);
    return STATS_GET(mem.used) != baseline ? 150 : 0;
}

#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
static int tcp_dedicated_body_lifetime(struct tcp_pcb *sender)
{
    static unsigned char bytes[BOAROS_LWIP_LOOPBACK_MSS];
    const mem_size_t baseline = STATS_GET(mem.used);
    for (unsigned i = 0; i < sizeof(bytes); ++i) bytes[i] = (unsigned char)(i * 7U + 3U);
    struct pbuf *body = boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT, sizeof(bytes), sender, 0, sizeof(bytes));
    if (!body || STATS_GET(mem.used) != baseline) return 151;
    if (pbuf_take(body, bytes, sizeof(bytes)) != ERR_OK) return 152;
    struct pbuf *view = pbuf_clone_shared(PBUF_RAW, body, 0);
    if (!view || !view->next || view->next->payload != body->payload) return 153;
    pbuf_free(body);
    for (u16_t i = 0; i < sizeof(bytes); ++i)
        if (pbuf_get_at(view, i) != bytes[i]) return 154;
    pbuf_free(view);
    return STATS_GET(mem.used) != baseline || lwip_stats.memp[MEMP_TCP_LOOPBACK_BODY]->used ? 155 : 0;
}
#endif

static int tcp_data_heap_recovery(int trim)
{
    void *left=mem_malloc(4200), *join=mem_malloc(trim ? 1000 : 64);
    void *right=mem_malloc(trim ? 7500 : 4200);
    void *guards[3], *holes[2];
    for (unsigned i=0; i<2; i++) {
        guards[i]=mem_malloc(2048);
        holes[i]=mem_malloc(6144);
    }
    guards[2]=mem_malloc(2048);
    void *filler=mem_malloc(MEM_SIZE-STATS_GET(mem.used)-6144U);
    if (!left || !join || !right || !filler || !guards[0] || !guards[1] ||
        !guards[2] || !holes[0] || !holes[1]) return 141;
    mem_free(left);
    mem_free(right);
    mem_free(holes[0]);
    mem_free(holes[1]);
    if (boaros_lwip_mem_malloc_tcp_data(8192) || boaros_lwip_mem_malloc_tcp_data(8192)) return 142;
    if (trim) {
        if (mem_trim(join,64)!=join) return 143;
    } else {
        mem_free(join);
    }
    void *data=boaros_lwip_mem_malloc_tcp_data(8192);
    if (!data) return 144;
    mem_free(data);
    if (trim) mem_free(join);
    for (unsigned i=0; i<3; i++) mem_free(guards[i]);
    mem_free(filler);
    return 0;
}

static unsigned window_updates;
static void record_window_update(struct tcp_pcb *pcb)
{
    if (!(pcb->flags & TF_ACK_NOW)) __builtin_trap();
    ++window_updates;
}
static int loopback_window_update(const struct tcp_pcb *connected)
{
    const struct boaros_lwip_hooks hooks = {.tcp_output = record_window_update};
    boaros_lwip_set_hooks(&hooks);
    const u32_t old_window[] = {32768, 16384, 0, 32768, 8192, 16383};
    const unsigned first_update = BOAROS_LWIP_LOOPBACK_MSS == 16384U ? 1 : 2;
    for (unsigned i = 0; i < LWIP_ARRAYSIZE(old_window); ++i) {
        struct tcp_pcb pcb = *connected;
        pcb.rcv_nxt = UINT32_MAX - 8192U;
        pcb.rcv_wnd = pcb.rcv_ann_wnd = old_window[i];
        pcb.rcv_ann_right_edge = pcb.rcv_nxt + old_window[i];
        pcb.flags = i == 3 ? TF_ACK_DELAY : 0;
        window_updates = 0;
        tcp_recved(&pcb, 16384);
        if (pcb.rcv_ann_wnd != old_window[i] + 16384 || window_updates != (i >= first_update))
            return 161;
    }
    boaros_lwip_set_hooks(NULL);
    return 0;
}

static int tcp_copy_heap_reserve(struct tcp_pcb *sender, struct tcp_pcb *receiver)
{
#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
    void *held_pool[BOAROS_LWIP_LOOPBACK_BODY_SLOTS];
    for (unsigned i = 0; i < BOAROS_LWIP_LOOPBACK_BODY_SLOTS; ++i) {
        held_pool[i] = memp_malloc(MEMP_TCP_LOOPBACK_BODY);
        if (!held_pool[i]) return 156;
    }
#endif
    static unsigned char bytes[BOAROS_LWIP_LOOPBACK_MSS];
    const mem_size_t baseline=STATS_GET(mem.used),reserve=BOAROS_TCP_PROGRESS_RESERVE;
    const u32_t sequence=sender->snd_lbb;
    const tcpwnd_size_t room=sender->snd_buf;
    /* Measure the real allocator charges rather than assuming header layout. */
    struct pbuf *measure=pbuf_alloc(PBUF_TRANSPORT,sizeof(bytes),PBUF_RAM);
    if (!measure) return 62;
    mem_size_t charge=STATS_GET(mem.used)-baseline;
    pbuf_free(measure);
    void *probe=mem_malloc(32);
    if (!probe) return 62;
    mem_size_t header=STATS_GET(mem.used)-baseline-32U;
    mem_free(probe);
    if (baseline || charge<=reserve || !header) return 62;
    /* A near-fit hole would consume 8 bytes beyond the reserved budget.
     * The remaining tail is smaller than one full COPY pbuf. */
    void *hole=mem_malloc(charge+MEM_ALIGNMENT-header);
    void *fence=mem_malloc(32);
    if (!hole || !fence) return 62;
    void *filler=mem_malloc(MEM_SIZE-reserve+MEM_ALIGNMENT-STATS_GET(mem.used)-header);
    if (!filler) return 62;
    mem_free(hole);
    if (MEM_SIZE-STATS_GET(mem.used)!=reserve+charge) return 62;
    for (unsigned i=0;i<sizeof(bytes);i++) bytes[i]=(unsigned char)i;
    if (tcp_write(sender,bytes,sizeof(bytes),TCP_WRITE_FLAG_COPY)!=ERR_MEM ||
        sender->unsent || sender->unacked || sender->snd_queuelen ||
        sender->snd_lbb!=sequence || sender->snd_buf!=room) return 63;
    /* ACK/control metadata must still make progress from the same heap. */
    struct pbuf *ack=pbuf_alloc(PBUF_IP,TCP_HLEN,PBUF_RAM);
    if (!ack) return 64;
    pbuf_free(ack);

    const struct boaros_lwip_hooks hooks = {
        .tcp_body_limit = test_body_limit,
        .tcp_storage_allocate = allocate_progress, .tcp_storage_release = free_progress,
    };
    struct pbuf *held = NULL;
    boaros_lwip_set_hooks(&hooks);
#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
    /* Exhaust the ordinary source and occupy the per-flow progress slot.
     * Retain a receive view past its sender's last storage reference. */
    struct pbuf *bodies[BOAROS_LWIP_LOOPBACK_BODY_SLOTS];
    struct pbuf *one=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,sizeof(bytes),sender,0,sizeof(bytes));
    if (!one || sender->boaros_progress_buffer!=one) return 165;
    allow_bulk_storage=1;
    u32_t lastack=sender->lastack, buffered=sender->snd_lbb;
    tcpwnd_size_t window=sender->snd_wnd, congestion=sender->cwnd;
    sender->lastack=sender->snd_lbb=UINT32_MAX-1024;
    sender->snd_wnd=sender->cwnd=sizeof(bytes);
    if (boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,sizeof(bytes),sender,0,2*sizeof(bytes))) return 171;
    fail_next_storage=1;
    if (boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,sizeof(bytes),sender,0,sizeof(bytes)) ||
        fail_next_storage) return 172;
    for (unsigned i=0; i<LWIP_ARRAYSIZE(bodies); ++i) {
        bodies[i]=boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,sizeof(bytes),sender,0,sizeof(bytes));
        if (!bodies[i] || sender->boaros_progress_buffer!=one) return 164;
    }
    if (boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT,sizeof(bytes),sender,0,sizeof(bytes))) return 166;
    pbuf_free(one);
    struct pbuf *bulk_view=pbuf_clone_shared(PBUF_RAW,bodies[0],0);
    if (!bulk_view || bulk_view->boaros_tcp_progress || !bulk_view->next ||
        bulk_view->next->payload!=bodies[0]->payload) return 167;
    pbuf_free(bodies[0]);
    if (progress_allocations!=LWIP_ARRAYSIZE(bodies)) return 168;
    pbuf_free(bulk_view);
    for (unsigned i=1; i<LWIP_ARRAYSIZE(bodies); ++i) pbuf_free(bodies[i]);
    sender->lastack=lastack; sender->snd_lbb=buffered;
    sender->snd_wnd=window; sender->cwnd=congestion;
    allow_bulk_storage=0;
    if (progress_allocations || sender->boaros_progress_buffer) return 169;
#endif
    tcp_arg(receiver, &held);
    tcp_recv(receiver, hold_received);
    if (tcp_write(sender, bytes, sizeof(bytes), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_output(sender) != ERR_OK) return 67;
    netif_poll_all();
    if (!held || held->tot_len != sizeof(bytes) || progress_allocations != 1 ||
        !sender->boaros_progress_buffer || sender->unacked || sender->snd_buf != room ||
        tcp_write(sender, bytes, sizeof(bytes), TCP_WRITE_FLAG_COPY) != ERR_MEM) return 69;
    for (u16_t i = 0; i < sizeof(bytes); i++)
        if (pbuf_get_at(held, i) != bytes[i]) return 70;
    tcp_recved(receiver, held->tot_len);
    pbuf_free(held);
    netif_poll_all();
    if (progress_allocations || sender->boaros_progress_buffer) return 71;

    const struct kernel_socket_write_segment pair[] = {{bytes,sizeof(bytes)}, {bytes,sizeof(bytes)}};
    struct pbuf *frames[2] = {NULL,NULL};
    tcp_arg(receiver, frames);
    tcp_recv(receiver, hold_pair_received);
    u16_t written = 0;
    if (boaros_lwip_tcp_writev(sender, pair, 2, 2 * sizeof(bytes), 0, &written) != ERR_OK ||
        written != 2 * sizeof(bytes) || progress_allocations != 2 ||
        !sender->boaros_progress_buffer || !sender->boaros_progress_pair) return 100;
    if (boaros_lwip_tcp_writev(sender, pair, 2, 2 * sizeof(bytes), 0, &written) != ERR_MEM || written)
        return 101;
    if (sender->cwnd < 2 * sizeof(bytes)) sender->cwnd = 2 * sizeof(bytes);
    if (tcp_output(sender) != ERR_OK) return 102;
    netif_poll_all();
    if (!frames[0] || !frames[1] || sender->unacked || progress_allocations != 2) return 103;
    for (unsigned i=0; i<2; ++i) {
        for (u16_t j=0; j<sizeof(bytes); ++j)
            if (pbuf_get_at(frames[i], j) != bytes[j]) return 104;
        tcp_recved(receiver, frames[i]->tot_len);
        pbuf_free(frames[i]);
        if (progress_allocations != 1U-i || sender->boaros_progress_buffer ||
            (!!sender->boaros_progress_pair != !i)) return 105;
    }
    netif_poll_all();

    struct tcp_pcb *closing = tcp_new();
    if (!closing) return 72;
    closing->boaros_loopback = 1;
    struct pbuf *packet = boaros_lwip_pbuf_alloc_tcp_data(PBUF_TRANSPORT, sizeof(bytes), closing, 0, sizeof(bytes));
    if (!packet || !closing->boaros_progress_buffer ||
        pbuf_take(packet, bytes, sizeof(bytes)) != ERR_OK) return 73;
    struct pbuf *view = pbuf_clone_shared(PBUF_RAW, packet, 0);
    if (!view) return 74;
    pbuf_free(packet);
    tcp_abort(closing);
    if (progress_allocations != 1 || pbuf_get_at(view, 7) != bytes[7]) return 75;
    pbuf_free(view);
    if (progress_allocations) return 76;
    boaros_lwip_set_hooks(NULL);
    tcp_arg(receiver, NULL);

    mem_free(filler);
    mem_free(fence);
    tcp_recv(receiver,receive_bulk);
    if (STATS_GET(mem.used)!=baseline || bulk_received ||
        tcp_write(sender,bytes,sizeof(bytes),TCP_WRITE_FLAG_COPY)!=ERR_OK ||
        tcp_output(sender)!=ERR_OK) return 65;
    netif_poll_all();
    tcp_ack_now(receiver);
    if (tcp_output(receiver)!=ERR_OK) return 65;
    netif_poll_all();
    if (bulk_received!=sizeof(bytes) || STATS_GET(mem.used)!=baseline ||
        sender->unacked || sender->unsent || sender->snd_buf!=room) return 66;
    bulk_received=0;
#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
    for (unsigned i = 0; i < BOAROS_LWIP_LOOPBACK_BODY_SLOTS; ++i)
        memp_free(MEMP_TCP_LOOPBACK_BODY, held_pool[i]);
#endif
    return 0;
}

static err_t hold_received(void *context, struct tcp_pcb *pcb, struct pbuf *packet, err_t error)
{
    (void)pcb;
    struct pbuf **held = context;
    if (error != ERR_OK || !packet || *held) __builtin_trap();
    *held = packet;
    return ERR_OK;
}

static int tcp_shared_retransmit(struct tcp_pcb *sender, struct tcp_pcb *receiver, struct netif *loop)
{
    static unsigned char bytes[8192];
    struct pbuf *held = NULL;
    for (unsigned i = 0; i < sizeof(bytes); i++) bytes[i] = (unsigned char)(3U * i + 1U);
    tcp_arg(receiver, &held);
    tcp_recv(receiver, hold_received);
    if (tcp_write(sender, bytes, sizeof(bytes), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_output(sender) != ERR_OK || netif_poll_budget(loop, 1) != 1 ||
        !held || held->tot_len != sizeof(bytes) || !sender->unacked) return 56;
    for (unsigned i = 0; i < sizeof(bytes); i++) bytes[i] = 0;
    /* RX owns the original delivery, but its view must not make TX busy. */
    struct pbuf *old_tail = loop->loop_last;
    if (tcp_rexmit_rto_prepare(sender) != ERR_OK) return 57;
    tcp_rexmit_rto_commit(sender);
    if (!sender->unacked || loop->loop_last == old_tail) return 58;
    netif_poll_all();
    tcp_ack_now(receiver);
    if (tcp_output(receiver) != ERR_OK) return 59;
    netif_poll_all();
    if (sender->unacked || sender->unsent ||
        tcp_sndbuf(sender) != BOAROS_LWIP_LOOPBACK_WINDOW) return 60;
    /* The ACK removed the original TX descriptor before RX consumes it. */
    for (u16_t i = 0; i < sizeof(bytes); i++)
        if (pbuf_get_at(held, i) != (unsigned char)(3U * i + 1U)) return 61;
    tcp_recved(receiver, held->tot_len);
    pbuf_free(held);
    tcp_arg(receiver, NULL);
    tcp_recv(receiver, NULL);
    netif_poll_all();
    return 0;
}

static int tcp_loopback_control_lifetime(struct tcp_pcb *sender, struct netif *loop)
{
    if (loop->loop_first) return 90;
    mem_size_t baseline = STATS_GET(mem.used);
#if BOAROS_LWIP_LOOPBACK_ACK_SLOTS
    if (tcp_send_empty_ack(sender) != ERR_OK || !loop->loop_first ||
        STATS_GET(mem.used) != baseline || MEMP_STATS_GET(used, MEMP_TCP_LOOPBACK_ACK) != 1)
        return 91;
    netif_poll_all();
    if (MEMP_STATS_GET(used, MEMP_TCP_LOOPBACK_ACK) || STATS_GET(mem.used) != baseline) return 93;

    void *ack_slots[BOAROS_LWIP_LOOPBACK_ACK_SLOTS];
    for (unsigned i = 0; i < LWIP_ARRAYSIZE(ack_slots); i++) {
        ack_slots[i] = memp_malloc(MEMP_TCP_LOOPBACK_ACK);
        if (!ack_slots[i]) return 91;
    }
#endif
    mem_size_t historical_peak = STATS_GET(mem.max);
    lwip_stats.mem.max = baseline;
    if (tcp_send_empty_ack(sender) != ERR_OK || !loop->loop_first) return 91;
    if (STATS_GET(mem.used) <= baseline || STATS_GET(mem.max) != STATS_GET(mem.used)) return 92;
    netif_poll_all();
#if BOAROS_LWIP_LOOPBACK_ACK_SLOTS
    for (unsigned i = 0; i < LWIP_ARRAYSIZE(ack_slots); i++)
        memp_free(MEMP_TCP_LOOPBACK_ACK, ack_slots[i]);
#endif
    if (STATS_GET(mem.max) < historical_peak) lwip_stats.mem.max = historical_peak;
    return STATS_GET(mem.used) != baseline ? 93 : 0;
}

struct fin_window_case {
    struct tcp_pcb *receiver;
    unsigned bytes, eof;
};

static err_t fin_window_receive(void *context, struct tcp_pcb *pcb, struct pbuf *packet, err_t error)
{
    struct fin_window_case *test = context;
    (void)pcb;
    if (error != ERR_OK) __builtin_trap();
    if (packet) {
        test->bytes += packet->tot_len;
        pbuf_free(packet);
    } else test->eof++;
    return ERR_OK;
}

static err_t fin_window_accept(void *context, struct tcp_pcb *pcb, err_t error)
{
    struct fin_window_case *test = context;
    if (error != ERR_OK) __builtin_trap();
    test->receiver = pcb;
    tcp_arg(pcb, test);
    tcp_recv(pcb, fin_window_receive);
    return ERR_OK;
}

static int tcp_fin_window_case(const ip_addr_t *address)
{
    static unsigned char data[8192];
    struct fin_window_case test = {0};
    struct tcp_pcb *listener = tcp_new(), *sender = tcp_new();
    if (!listener || !sender || tcp_bind(listener, address, 0) != ERR_OK) return 77;
    u16_t port = listener->local_port;
    tcp_set_receive_limit(listener, sizeof(data));
    listener = tcp_listen(listener);
    if (!listener) return 77;
    tcp_arg(listener, &test);
    tcp_accept(listener, fin_window_accept);
    if (tcp_connect(sender, address, port, NULL) != ERR_OK) return 77;
    netif_poll_all();
    if (!test.receiver || sender->snd_wnd != sizeof(data)) return 78;
    u32_t start = sender->snd_nxt;
    if (tcp_write(sender, data, sizeof(data), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_shutdown(sender, 0, 1) != ERR_OK) return 79;
    netif_poll_all();
    if (test.bytes != sizeof(data) || test.eof || sender->snd_nxt != start + sizeof(data) ||
        !sender->unsent || sender->unsent->len ||
        !(TCPH_FLAGS(sender->unsent->tcphdr) & TCP_FIN)) return 80;
    tcp_recved(test.receiver, sizeof(data));
    netif_poll_all();
    if (test.bytes != sizeof(data) || test.eof != 1 ||
        test.receiver->rcv_nxt != start + sizeof(data) + 1 ||
        sender->state != FIN_WAIT_2) return 81;

#if defined(BOAROS_LWIP_LOOPBACK_MSS) && !BOAROS_USER_SMP
    if (*tcp_input_cache_slot(tcp_serial_input_cache, sender->local_port, sender->remote_port) != sender)
        return 163;
#endif
    /* A write-only shutdown leaves the application able to receive.
     * Closing its descriptor later starts a fresh FIN-WAIT-2 interval. */
    for (unsigned tick = 0; tick <= 2 * TCP_MSL / TCP_SLOW_INTERVAL; tick++)
        tcp_slowtmr();
    if (tcp_close(sender) != ERR_OK) return 83;
    tcp_slowtmr();
    struct tcp_pcb *active = tcp_active_pcbs;
    while (active && active != sender) active = active->next;
    if (!active || active->state != FIN_WAIT_2) return 83;
    if (tcp_close(test.receiver) != ERR_OK) return 84;
    /* Leave the peer's FIN and its reply in flight across a timer tick. */
    tcp_slowtmr();
    active = tcp_active_pcbs;
    while (active && active != test.receiver) active = active->next;
    if (!active || active->state != LAST_ACK) return 85;
    netif_poll_all();
    if (tcp_tw_pcbs != sender || sender->tmr != tcp_ticks) return 84;
#if defined(BOAROS_LWIP_LOOPBACK_MSS) && !BOAROS_USER_SMP
    /* A TIME_WAIT tuple is no longer an established-input candidate,
     * even while its closed endpoint and local port still exist. */
    for (unsigned i=0; i<LWIP_ARRAYSIZE(tcp_serial_input_cache); i++)
        if (tcp_serial_input_cache[i] == sender) return 162;
#endif
    tcp_abort(sender);
    return tcp_close(listener) == ERR_OK ? 0 : 82;
}

static unsigned output_calls;
static void count_tcp_output(struct tcp_pcb *pcb)
{
    (void)pcb;
    ++output_calls;
}

static int loopback_output_events(void)
{
    struct tcp_pcb pcb = {.state=ESTABLISHED, .boaros_loopback=1};
    struct boaros_lwip_hooks hooks = {.tcp_output=count_tcp_output};
    boaros_lwip_set_hooks(&hooks);
    boaros_lwip_tcp_output(&pcb);
    if (output_calls) return 173;
    pcb.flags=TF_ACK_NOW;
    boaros_lwip_tcp_output(&pcb);
    pcb.flags=TF_NAGLEMEMERR;
    boaros_lwip_tcp_output(&pcb);
    pcb.flags=0;
    pcb.boaros_cork_pending=1;
    boaros_lwip_tcp_output(&pcb);
    pcb.boaros_cork_pending=0;
    pcb.boaros_nic_retry=1;
    boaros_lwip_tcp_output(&pcb);
    pcb.boaros_nic_retry=0;
    pcb.state=TIME_WAIT;
    boaros_lwip_tcp_output(&pcb);
    boaros_lwip_set_hooks(NULL);
    return output_calls==5 ? 0 : 174;
}

int main(void)
{
    ip6_addr_t addr6;
    char text6[48];
    if (!ip6addr_aton("1:2:3:4:5:6:7:0", &addr6) ||
        !ip6addr_ntoa_r(&addr6, text6, sizeof(text6)) || strcmp(text6, "1:2:3:4:5:6:7:0") ||
        !ip6addr_aton("1:2:3:4:5:6::", &addr6) ||
        !ip6addr_ntoa_r(&addr6, text6, sizeof(text6)) || strcmp(text6, "1:2:3:4:5:6::"))
        return 170;
    ip_addr_t loopback;
    struct udp_pcb *listener;
    struct udp_pcb *sender;
    struct pbuf *payload;
    static struct udp_pcb *at_limit[BOAROS_LWIP_UDP_PCB_LIMIT];
    u16_t udp_before;
    u16_t pbuf_before;
    struct tcp_pcb *tcp_listener;
    struct tcp_pcb *tcp_client;
    err_t tcp_error;
    u16_t tcp_before;
    u16_t listen_before;
    u16_t segment_before;
    void *held_segments[MEMP_NUM_TCP_SEG];
    unsigned int held_count = 0;

    lwip_init();
    struct netif *local = netif_get_loopif();
    struct netif external = {0};
    if (local->rs_count) return 90;
    nd6_restart_netif(local);
    nd6_restart_netif(&external);
    if (local->rs_count || external.rs_count != LWIP_ND6_MAX_MULTICAST_SOLICIT) return 91;
    int events = loopback_output_events();
    if (events) return events;
    int body_reuse = tcp_body_cache_reuse();
    if (body_reuse) return body_reuse;
    shared_payload_cases();
    udp_before = lwip_stats.memp[MEMP_UDP_PCB]->used;
    pbuf_before = lwip_stats.memp[MEMP_PBUF]->used;
    listener = udp_new();
    sender = udp_new();
    if (listener == 0 || sender == 0) {
        return 1;
    }
    IP_ADDR4(&loopback, 127, 0, 0, 1);
    if (udp_bind(listener, &loopback, 0U) != ERR_OK ||
        listener->local_port == 0U) {
        return 2;
    }
    udp_recv(listener, receive, 0);
    payload = pbuf_alloc(PBUF_TRANSPORT, 1U, PBUF_RAM);
    if (payload == 0 || pbuf_take(payload, "x", 1U) != ERR_OK) {
        return 3;
    }
    if (udp_sendto(sender, payload, &loopback, listener->local_port) !=
        ERR_OK) {
        return 4;
    }
    pbuf_free(payload);
    netif_poll_all();
    if (received != 1U || byte_received != 'x') {
        return 5;
    }
    struct netif *loop = netif_list;
    while (loop && !(loop->name[0] == 'l' && loop->name[1] == 'o')) loop = loop->next;
    if (!loop) return 40;
    for (unsigned i = 0; i < 3; i++) {
        payload = pbuf_alloc(PBUF_TRANSPORT, 1U, PBUF_RAM);
        if (!payload || pbuf_take(payload, "x", 1) != ERR_OK ||
            udp_sendto(sender, payload, &loopback, listener->local_port) != ERR_OK) return 41;
        pbuf_free(payload);
    }
    if (netif_poll_budget(loop, 0) != 0 || received != 1 ||
        netif_poll_budget(loop, 1) != 1 || received != 2 ||
        netif_poll_budget(loop, 2) != 2 || received != 4 || loop->loop_first) return 42;
    unsigned expired = 0;
    sys_timeout(0, counted_timeout, &expired);
    if (sys_check_timeouts_budget(0) != 0 || expired ||
        sys_check_timeouts_budget(1) != 1 || expired != 1 ||
        sys_check_timeouts_budget(2) != 2 || expired != 3) return 43;
    udp_remove(sender);
    udp_remove(listener);
    for (unsigned int i = 0; i < BOAROS_LWIP_UDP_PCB_LIMIT; i++) {
        at_limit[i] = udp_new();
        if (at_limit[i] == 0) {
            return 6;
        }
    }
    if (udp_new() != 0 ||
        lwip_stats.memp[MEMP_UDP_PCB]->used !=
            (uint32_t)udp_before + BOAROS_LWIP_UDP_PCB_LIMIT) {
        return 7;
    }
    for (unsigned int i = 0; i < BOAROS_LWIP_UDP_PCB_LIMIT; i++) {
        udp_remove(at_limit[i]);
    }
    sender = udp_new();
    if (sender == 0) {
        return 8;
    }
    udp_remove(sender);
    if (lwip_stats.memp[MEMP_UDP_PCB]->used != udp_before ||
        lwip_stats.memp[MEMP_PBUF]->used != pbuf_before ||
        lwip_stats.mem.used != 0U) {
        return 9;
    }
    receive_policy_cases();
    int fin_result = tcp_fin_window_case(&loopback);
    if (fin_result) return fin_result;
    tcp_before = lwip_stats.memp[MEMP_TCP_PCB]->used;
    listen_before = lwip_stats.memp[MEMP_TCP_PCB_LISTEN]->used;
    /* Exhaust listener storage while a bound socket still owns a full
     * control block. A failed conversion must be retryable on that socket. */
    static void *listeners[BOAROS_LWIP_LISTEN_LIMIT];
    unsigned slots = MEMP_STATS_GET(avail,MEMP_TCP_PCB_LISTEN) - listen_before;
    if (slots < 32 || slots > BOAROS_LWIP_LISTEN_LIMIT) return 175;
    for (unsigned i=0; i<slots; ++i) {
        listeners[i]=memp_malloc(MEMP_TCP_PCB_LISTEN);
        if (!listeners[i]) return 176;
    }
    struct tcp_pcb *bound=tcp_new();
    if (!bound || tcp_bind(bound,&loopback,0)!=ERR_OK) return 177;
    u16_t bound_port=bound->local_port;
    if (tcp_listen_with_backlog_and_err(bound,1,&tcp_error) || tcp_error!=ERR_MEM ||
        bound->local_port!=bound_port || tcp_get_state(bound)!=CLOSED) return 178;
    memp_free(MEMP_TCP_PCB_LISTEN,listeners[--slots]);
    struct tcp_pcb *retry=tcp_listen_with_backlog_and_err(bound,1,&tcp_error);
    if (!retry || tcp_error || retry->local_port!=bound_port || tcp_close(retry)) return 179;
    while (slots) memp_free(MEMP_TCP_PCB_LISTEN,listeners[--slots]);
    if (MEMP_STATS_GET(used,MEMP_TCP_PCB_LISTEN)!=listen_before ||
        MEMP_STATS_GET(used,MEMP_TCP_PCB)!=tcp_before) return 180;
    segment_before = lwip_stats.memp[MEMP_TCP_SEG]->used;
    tcp_listener = tcp_new();
    tcp_client = tcp_new();
    if (tcp_listener == 0 || tcp_client == 0 ||
        tcp_bind(tcp_listener, &loopback, 0U) != ERR_OK) {
        return 10;
    }
    u16_t listen_port = tcp_listener->local_port;
    tcp_listener = tcp_listen_with_backlog_and_err(tcp_listener, 1U,
                                                   &tcp_error);
    if (tcp_listener == 0 || tcp_error != ERR_OK) {
        return 11;
    }
    tcp_accept(tcp_listener, accepted);
    if (tcp_connect(tcp_client, &loopback, listen_port, connected) !=
        ERR_OK) {
        return 12;
    }
    netif_poll_all();
    if (tcp_connected != 1U || tcp_accepted == 0) {
        return 13;
    }
    if (tcp_mss(tcp_client) != BOAROS_LWIP_LOOPBACK_MSS ||
        tcp_mss(tcp_accepted) != BOAROS_LWIP_LOOPBACK_MSS ||
        tcp_sndbuf(tcp_client) != BOAROS_LWIP_LOOPBACK_WINDOW ||
        tcp_sndbuf(tcp_accepted) != BOAROS_LWIP_LOOPBACK_WINDOW ||
        tcp_client->snd_wnd != BOAROS_LWIP_LOOPBACK_WINDOW ||
        tcp_accepted->snd_wnd != BOAROS_LWIP_LOOPBACK_WINDOW) {
        return 44;
    }
    /* Send one negotiated full-size segment and verify payload and credit. */
    static unsigned char full_segment[BOAROS_LWIP_LOOPBACK_MSS];
    for (unsigned i=0; i<sizeof(full_segment); ++i) full_segment[i]=(unsigned char)i;
    if (tcp_write(tcp_client, full_segment, sizeof(full_segment), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        !tcp_client->unsent || tcp_client->unsent->next ||
        tcp_client->unsent->len != sizeof(full_segment)) return 175;
    tcp_recv(tcp_accepted, receive_bulk);
    if (tcp_output(tcp_client) != ERR_OK) return 176;
    netif_poll_all();
    tcp_ack_now(tcp_accepted);
    if (tcp_output(tcp_accepted) != ERR_OK) return 176;
    netif_poll_all();
    if (bulk_received != sizeof(full_segment) || tcp_client->unacked ||
        tcp_sndbuf(tcp_client) != BOAROS_LWIP_LOOPBACK_WINDOW) return 177;
    bulk_received=0;
    int window_result=loopback_window_update(tcp_client);
    if (window_result) return window_result;
    int vector_result=tcp_vector_prefix(tcp_client,tcp_accepted,loop);
    if(vector_result) return vector_result;
#if BOAROS_LWIP_LOOPBACK_BODY_SLOTS
    int dedicated=tcp_dedicated_body_lifetime(tcp_client);
    if(dedicated) return dedicated;
#endif
    int recovery=tcp_data_heap_recovery(0);
    if(recovery) return recovery;
    recovery=tcp_data_heap_recovery(1);
    if(recovery) return recovery;
    int reserve_result=tcp_copy_heap_reserve(tcp_client,tcp_accepted);
    if(reserve_result) return reserve_result;
    int control_result=tcp_loopback_control_lifetime(tcp_client,loop);
    if(control_result) return control_result;
    int retransmit_result=tcp_shared_retransmit(tcp_client,tcp_accepted,loop);
    if(retransmit_result) return retransmit_result;
    static unsigned char bulk[20000];
    for (unsigned int i = 0; i < sizeof(bulk); i++) bulk[i] = (unsigned char)i;
    tcp_recv(tcp_accepted, receive_bulk);
    if (tcp_write(tcp_client, bulk, sizeof(bulk), TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_output(tcp_client) != ERR_OK) return 45;
    netif_poll_all();
    if (bulk_received != sizeof(bulk)) return 46;
    tcp_recv(tcp_accepted, NULL);
    /* A different connection can exhaust the global segment pool while this
     * connected writer still has sndbuf. This is the ERR_MEM path that must
     * not appear as POLLOUT until a retry can make progress. */
    while (held_count < MEMP_NUM_TCP_SEG &&
           (held_segments[held_count] = memp_malloc(MEMP_TCP_SEG)) != 0) {
        held_count++;
    }
    if (held_count == 0U || tcp_sndbuf(tcp_client) == 0U ||
        tcp_write(tcp_client, "x", 1U, 0) != ERR_MEM) {
        return 16;
    }
    for (unsigned int i = 0; i < held_count; i++) {
        memp_free(MEMP_TCP_SEG, held_segments[i]);
    }
    if (tcp_write(tcp_client, "x", 1U, TCP_WRITE_FLAG_COPY) != ERR_OK ||
        tcp_output(tcp_client) != ERR_OK) {
        return 17;
    }
    if (tcp_close(tcp_accepted) != ERR_OK ||
        tcp_close(tcp_client) != ERR_OK ||
        tcp_close(tcp_listener) != ERR_OK) {
        return 14;
    }
    /* FIN and TIME_WAIT may legitimately retain static PCBs. Their callbacks
     * have no heap owner, and the periodic protocol clock eventually frees them. */
    for (unsigned int tick = 0; tick < 800U; tick++) {
        simulated_ns += UINT64_C(250000000);
        netif_poll_all();
        sys_check_timeouts();
    }
    if (lwip_stats.memp[MEMP_TCP_PCB]->used != tcp_before ||
        lwip_stats.memp[MEMP_TCP_PCB_LISTEN]->used != listen_before ||
        lwip_stats.memp[MEMP_TCP_SEG]->used != segment_before) {
        return 15;
    }
    return 0;
}
