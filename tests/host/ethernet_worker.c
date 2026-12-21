/* Worker boundary model: a failed NIC must not stop unrelated protocol timers. */
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <kernel/errno.h>
#include "../../net/ethernet.c"

static jmp_buf stopped;
static uint64_t blocked_deadline;
static unsigned expired, errors, worker_mode, service_calls, protocol_attempts, sent, held, yields;
static unsigned local_tx_attempts;
static struct pbuf *completed_tx;
static unsigned rx_refill;
static struct kernel_cpu worker_cpu = {.initialized=KERNEL_CPU_INITIALIZED};
void *allocator_host_cpu_get(void) { return &worker_cpu; }

/* This fixture supplies a VirtIO device. Reaching an Intel device operation
 * means the worker selected the wrong driver. */
int kernel_igb_rx_link_up(const struct kernel_igb_rx *) { abort(); }
struct kernel_wait_queue *kernel_igb_progress(struct kernel_igb_rx *) { abort(); }
int kernel_igb_irq_available(const struct kernel_igb_rx *) { abort(); }
int kernel_igb_pending(struct kernel_igb_rx *, int) { abort(); }
int kernel_igb_zc_pending(struct kernel_igb_rx *) { abort(); }
unsigned kernel_igb_zc_space(struct kernel_igb_rx *) { abort(); }
unsigned kernel_igb_rx_post(struct kernel_igb_rx *, const struct kernel_igb_rx_buffer *, unsigned) { abort(); }
unsigned kernel_igb_zc_post(struct kernel_igb_rx *, const struct kernel_igb_rx_buffer *, unsigned) { abort(); }
unsigned kernel_igb_rx_reap(struct kernel_igb_rx *, struct kernel_igb_rx_packet *, unsigned) { abort(); }
unsigned kernel_igb_zc_reap(struct kernel_igb_rx *, struct kernel_igb_rx_packet *, unsigned) { abort(); }
int kernel_igb_rx_stop(struct kernel_igb_rx *) { abort(); }
int kernel_igb_tx_copy(struct kernel_igb_rx *, unsigned,
    int (*)(const void *, void *, uint32_t), const void *, int) { abort(); }
enum physical_page_status physical_page_release_order(struct physical_page_allocator *,
    uint64_t, uint32_t) { abort(); }
void pbuf_cat(struct pbuf *, struct pbuf *) { abort(); }
err_t pbuf_take_at(struct pbuf *, const void *, u16_t, u16_t) { abort(); }
u16_t pbuf_copy_partial(const struct pbuf *p, void *data, u16_t len, u16_t offset)
{
    if (p->next || (unsigned)offset + len > p->len) abort();
    memcpy(data, (const char *)p->payload + offset, len);
    return len;
}

uint64_t riscv_time_read(void) { return 1000; }
uint64_t virtio_net_watchdog_deadline(struct virtio_net_device *d)
{ return riscv_time_read() + 5 * d->frequency; }
struct virtio_net_progress virtio_net_get_progress(struct virtio_net_device *d)
{
    return (struct virtio_net_progress){
        .tx_capacity_generation=d->tx_capacity_generation, .tx_done_count=d->tx_done_count,
        .ready_count=d->ready_count, .loaned=d->loaned, .configured=d->configured,
        .link_up=d->link_up, .stopping=d->stopping, .failed=d->failed, .rx_refill_pending=rx_refill,
        .polling=d->polling
    };
}
void virtio_net_begin_stop(struct virtio_net_device *d) { d->stopping=1; }
int virtio_net_service(struct virtio_net_device *d)
{
    if (!worker_mode) { d->failed = 1; return -KERNEL_EIO; }
    if (++service_calls > 8) abort();
    if (worker_mode==7) d->polling=0;
    d->link_up = 1;
    if (worker_mode == 2 && service_calls == 2) d->tx_done_count = 64;
    if (worker_mode == 4 && service_calls == 2) { held = 0; d->tx_capacity_generation += 64; }
    return 0;
}
static unsigned batch_inputs;
int virtio_net_poll_service(struct virtio_net_device *d)
{
    if (worker_mode!=7) return virtio_net_service(d);
    if (++service_calls>NETWORK_POLL_TURNS+1) abort();
    d->link_up=d->polling=1;
    if (service_calls<=NETWORK_POLL_TURNS) {
        batch_inputs=0;
        d->ready_count=NETWORK_PARALLEL_POLL_MIN;
    }
    return 0;
}
static struct virtio_net_frame *rx_frames;
unsigned virtio_net_receive_batch(struct virtio_net_device *d,
    struct virtio_net_frame *frames, unsigned capacity)
{
    if (!rx_frames || !d->ready_count) return 0;
    if (capacity < d->ready_count) abort();
    unsigned count = d->ready_count;
    memcpy(frames, rx_frames, count * sizeof(*frames));
    d->ready_count = 0;
    return count;
}
unsigned virtio_net_receive_batch_lend(struct virtio_net_device *d,
    struct virtio_net_frame *frames, unsigned capacity)
{ return virtio_net_receive_batch(d, frames, capacity); }
unsigned virtio_net_loan_count(const struct virtio_net_device *d) { return d->loaned; }
static unsigned protocol_held, ack_batch_active, ack_begins, ack_flushes, outside_frames;
void kernel_socket_tcp_input_batch(struct netif *n,struct pbuf **p,unsigned count)
{
    (void)n;
    if (protocol_held) abort();
    for (unsigned i=0;i<count;i++) {
        if (!p[i]) abort();
        outside_frames++;
    }
}
void kernel_socket_stop_tcp_owners(void)
{ if (protocol_held || !arch_interrupt_is_enabled()) abort(); }
void boaros_lwip_tcp_ack_batch_begin(void)
{ if (!protocol_held || ack_batch_active) abort(); ack_batch_active = 1; ack_begins++; }
void boaros_lwip_tcp_ack_batch_flush(void)
{ if (!ack_batch_active) abort(); ack_flushes++; }
void boaros_lwip_tcp_ack_batch_end(void)
{ boaros_lwip_tcp_ack_batch_flush(); ack_batch_active = 0; }
void netif_set_link_down(struct netif *n) { n->flags &= (u8_t)~NETIF_FLAG_LINK_UP; }
void netif_set_link_up(struct netif *n) { n->flags |= NETIF_FLAG_LINK_UP; }
void kernel_socket_network_failed(uint32_t address) { (void)address; errors++; }
void kernel_socket_packet_ethernet(struct netif *n,const struct pbuf *p,
    const void *data,uint16_t size,int outgoing)
{ (void)n;(void)p;(void)data;(void)size;(void)outgoing; }
void kernel_socket_packet_detach(struct netif *n) { (void)n; }
struct kernel_socket_service_result kernel_socket_service_pending(struct kernel_socket_service_budget budget)
{
    (void)budget;
    if (!arch_interrupt_is_enabled()) abort();
    expired = riscv_time_read() >= 950;
    if (worker_mode) {
        protocol_attempts++;
        if (!sent && worker_mode != 3 && held < 64) { sent++; held++; }
    }
    return (struct kernel_socket_service_result){.runnable = worker_mode >= 5 && protocol_attempts == 1, .next_deadline = 1200};
}
_Thread_local uintptr_t network_host_irq = RISCV_SSTATUS_SIE;
static unsigned wait_active, wait_inject, wait_parks, wait_finishes;
static unsigned outer_acquisitions, owned_services;
static int actual_work=-1;
static struct virtio_net_device *wait_device;
void kernel_socket_protocol_enter(struct kernel_socket_protocol_scope *scope)
{ if (wait_active && !protocol_held) abort(); scope->outer=!protocol_held;
  if(scope->outer) {scope->interrupts=arch_interrupt_save();outer_acquisitions++;arch_interrupt_restore(RISCV_SSTATUS_SIE);}
  protocol_held++; }
void kernel_socket_protocol_leave(struct kernel_socket_protocol_scope *scope)
{ if (!protocol_held) abort();protocol_held--;
  if(scope->outer) {if(protocol_held)abort();(void)arch_interrupt_save();arch_interrupt_restore(scope->interrupts);}
  if(scope->outer && wait_active && wait_inject==2) wait_device->tx_capacity_generation++; }
struct kernel_socket_service_result kernel_socket_service_owned(struct kernel_socket_protocol_scope *scope,
    struct kernel_socket_service_budget budget)
{ if(!scope->outer || protocol_held!=1) abort();owned_services++;return kernel_socket_service_pending(budget); }
static void wait_once(struct kernel_network *n,struct kernel_socket_service_result service,uint64_t generation)
{
    uintptr_t irq=arch_interrupt_save();
    struct kernel_socket_protocol_scope scope;kernel_socket_protocol_enter(&scope);
    wait_progress(n,&scope,service,generation);arch_interrupt_restore(irq);
}
int kernel_socket_work_pending(void) { if(!protocol_held) abort(); return actual_work>=0?actual_work:(worker_mode >= 5 && protocol_attempts == 1); }
void kernel_socket_network_capacity(void) {}
void kernel_socket_network_blocked(void) {}
uint64_t kernel_socket_next_timer_deadline(void) { return 1200; }
enum kernel_scheduler_status kernel_scheduler_block_current(struct kernel_wait_queue *q,
    uint64_t deadline, int interruptible, enum kernel_wait_wake_reason *reason)
{ (void)q; (void)interruptible; (void)reason; blocked_deadline = deadline; longjmp(stopped, 1); }
enum kernel_scheduler_status kernel_scheduler_yield_current(void)
{
    if (worker_mode==7) {
        if (protocol_held || arch_interrupt_is_enabled()) abort();
        if (service_calls!=(worker_cpu.need_resched ? 1 : NETWORK_POLL_TURNS)) abort();
        worker_cpu.need_resched=0;
    }
    if (++yields > 4) abort();
    return KERNEL_SCHEDULER_STATUS_OK;
}

/* RX boundary model: actual input decision, public pbuf refs and DMA loan API. */
struct stats_ lwip_stats;
unsigned boaros_lwip_parallel;
static struct stats_mem pool_stats;
static struct pbuf *received;
static unsigned released, copied, allocation_fail;
static unsigned burst_oom, burst_allocations;
void *boaros_lwip_object_allocate(size_t size)
{
    if (burst_oom) return NULL;
    burst_allocations++;
    return malloc(size);
}
void boaros_lwip_object_release(void *allocation)
{
    burst_allocations--;
    free(allocation);
}
static unsigned abandon_calls, drain_calls;
static unsigned char lent[VIRTIO_NET_RX_BUFFERS];
static err_t input_result;
struct pbuf *pbuf_alloced_custom(pbuf_layer layer, u16_t length, pbuf_type type,
    struct pbuf_custom *p, void *payload, u16_t capacity)
{
    if (layer != PBUF_RAW || type != PBUF_REF || length > capacity) abort();
    memset(&p->pbuf, 0, sizeof(p->pbuf));
    p->pbuf.payload = payload; p->pbuf.len = p->pbuf.tot_len = length;
    p->pbuf.ref = 1; p->pbuf.flags = PBUF_FLAG_IS_CUSTOM;
    return &p->pbuf;
}
struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type)
{
    if ((layer != PBUF_RAW && layer != PBUF_TRANSPORT) || type != PBUF_POOL) abort();
    if (allocation_fail) return NULL;
    struct pbuf *p = calloc(1, sizeof(*p) + length);
    if (!p) abort();
    p->payload = p + 1; p->len = p->tot_len = length; p->ref = 1;
    pool_stats.used++; return p;
}
err_t pbuf_take(struct pbuf *p, const void *bytes, u16_t length)
{ memcpy(p->payload, bytes, length); copied += length; return ERR_OK; }
struct pbuf *pbuf_clone(pbuf_layer layer, pbuf_type type, struct pbuf *source)
{
    struct pbuf *p=pbuf_alloc(layer,source->tot_len,type);
    if (p && pbuf_take(p,source->payload,source->tot_len)!=ERR_OK) abort();
    return p;
}
u8_t pbuf_free(struct pbuf *p)
{
    if (!--p->ref) {
        if (p->flags & PBUF_FLAG_IS_CUSTOM)
            ((struct pbuf_custom *)p)->custom_free_function(p);
        else { pool_stats.used--; free(p); }
        return 1;
    }
    return 0;
}
void kernel_socket_pbuf_free_batch(void *const *payloads, unsigned count)
{
    for (unsigned i = 0; i < count; i++) pbuf_free(payloads[i]);
}
void pbuf_ref(struct pbuf *p) { p->ref++; }
unsigned virtio_net_tx_release(struct virtio_net_device *d,
    void (*release)(void *const *, unsigned), int abandon)
{
    (void)release;
    if (!arch_interrupt_is_enabled() || protocol_held) abort();
    unsigned released = d->tx_done_count;
    if (abandon) abandon_calls++;
    else {
        drain_calls++;
        if (worker_mode) { held -= d->tx_done_count; d->tx_capacity_generation += d->tx_done_count; d->tx_done_count = 0; }
    }
    return released;
}
int virtio_net_tx_reclaim(struct virtio_net_device *d,
    void (*release)(void *const *, unsigned))
{
    if (!d->tx_done_count) return 0;
    void *owner = completed_tx;
    d->tx_done_count--;
    release(&owner, 1);
    return 1;
}
int virtio_net_send_copy(struct virtio_net_device *d, uint32_t size,
    int (*copy)(const void *, void *, uint32_t), const void *context, int more)
{
    (void)copy; (void)context; (void)more;
    local_tx_attempts++;
    return d->tx_done_count ? -KERNEL_EAGAIN : (int)size;
}
int virtio_net_send_segments(struct virtio_net_device *d,
    const struct virtio_net_tx_segment *s, unsigned count, void *owner, int more)
{ (void)d; (void)s; (void)count; (void)owner; (void)more; return -KERNEL_ENOTSUP; }
int arch_dma_image_address(uint64_t v, uint64_t size,
    uint64_t *p)
{ (void)v; (void)size; (void)p; return 0; }
int virtio_net_lend(struct virtio_net_device *d, unsigned b)
{ if (d->loaned == VIRTIO_NET_LOAN_LIMIT) return -KERNEL_EAGAIN; lent[b] = 1; d->loaned++; return 0; }
void virtio_net_release(struct virtio_net_device *d, unsigned b)
{ released++; if (lent[b]) { lent[b] = 0; d->loaned--; } }
static err_t receive_input(struct pbuf *p, struct netif *n)
{ (void)n; received = p; return input_result; }
static unsigned flush_at_input[4], queued_inputs;
static err_t batch_input(struct pbuf *p, struct netif *n)
{
    (void)n;
    if (batch_inputs == 4) abort();
    if (p->flags & PBUF_FLAG_BOAROS_RX_BACKLOG)
        queued_inputs |= 1U << batch_inputs;
    flush_at_input[batch_inputs++] = ack_flushes;
    pbuf_free(p);
    return ERR_OK;
}
int boaros_lwip_raw_input_idle(void) { return 1; }

static int receive_batch_contract(void)
{
    struct virtio_net_device device = {0};
    struct kernel_network owner = {.device = &device};
    unsigned char udp[64] = {[0]=1, [12]=8, [14]=0x45, [23]=17};
    unsigned char ack[64] = {[0]=1, [12]=8, [14]=0x45, [23]=6, [46]=0x50, [47]=0x10};
    struct virtio_net_frame frames[3] = {
        {.data=udp, .size=sizeof(udp), .buffer=0, .more_ready=1},
        {.data=udp, .size=sizeof(udp), .buffer=1, .more_ready=1},
        {.data=udp, .size=sizeof(udp), .buffer=2},
    };
    owner.interface.input = batch_input;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    rx_frames = frames;
    ack_begins = ack_flushes = batch_inputs = 0;
    device.ready_count = 3;
    if (receive_inline(&owner) != 3 || batch_inputs != 3 ||
        ack_begins || ack_flushes || device.loaned) return 1;
    frames[1].data = ack;
    batch_inputs = 0;
    device.ready_count = 3;
    if (receive_inline(&owner) != 3 || batch_inputs != 3 || ack_begins != 1 ||
        flush_at_input[0] || flush_at_input[1] || flush_at_input[2] != 1 ||
        ack_batch_active || device.loaned) return 1;
    rx_frames = NULL;
    kernel_socket_protocol_leave(&scope);
    puts("PASS RX batch: UDP-only input omits TCP state, mixed input flushes before UDP");
    return 0;
}

static int parallel_receive_batch_contract(void)
{
    struct virtio_net_device device = {0};
    struct kernel_network owner = {.device=&device};
    unsigned char ack[64] = {[0]=1, [12]=8, [14]=0x45, [23]=6, [46]=0x50, [47]=0x10};
    struct virtio_net_frame frames[4];
    owner.interface.input = batch_input;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    boaros_lwip_parallel = 1;
    rx_frames = frames;
    for (unsigned count = 3; count <= 4; count++) {
        for (unsigned i = 0; i < count; i++)
            frames[i] = (struct virtio_net_frame){.data=ack, .size=sizeof(ack),
                .buffer=(uint16_t)i, .more_ready=i+1<count};
        device.ready_count = count;
        batch_inputs = queued_inputs = 0;
        if (receive_inline(&owner) != count || batch_inputs != count ||
            queued_inputs != (count == 4 ? 7U : 0) || device.loaned) return 1;
    }
    /* A caller assisting under the protocol mutex cannot overtake the
     * worker. The worker keeps the first non-TCP frame and its suffix. */
    owner.receiving=1;
    device.ready_count=4;
    if (receive_inline(&owner) || device.ready_count!=4) return 1;
    kernel_socket_protocol_leave(&scope);
    ack[0]=0;
    unsigned char udp[64] = {[12]=8,[14]=0x45,[23]=17};
    frames[2].data=udp;
    unsigned prefix=0;
    if (receive_parallel(&owner,&prefix)!=4 || prefix!=2 || outside_frames!=2 ||
        device.loaned!=2 || owner.receive_frames[2].data!=udp) return 1;
    for (unsigned i=0;i<prefix;i++) pbuf_free(owner.wire[i]);
    if (device.loaned) return 1;
    owner.receiving=0;
    rx_frames = NULL;
    boaros_lwip_parallel = 0;
    puts("PASS parallel RX: short batches may run inline; sustained input leaves the ordered prefix to its owners");
    return 0;
}

static void busy_poll_contract(unsigned reschedule)
{
    static struct virtio_net_device d;
    static struct kernel_network n;
    unsigned char ack[64] = {[12]=8,[14]=0x45,[23]=6,[46]=0x50,[47]=0x10};
    struct virtio_net_frame frames[NETWORK_PARALLEL_POLL_MIN];
    for (unsigned i=0;i<NETWORK_PARALLEL_POLL_MIN;i++)
        frames[i]=(struct virtio_net_frame){.data=ack,.size=sizeof(ack),.buffer=i};
    d=(struct virtio_net_device){.frequency=100};
    n.device=&d;
    n.interface.input=batch_input;
    rx_frames=frames;
    worker_cpu.need_resched=reschedule;
    boaros_lwip_parallel=1;
    worker_mode=7;
    service_calls=protocol_attempts=yields=0;
    if (!setjmp(stopped)) { network_host_irq=RISCV_SSTATUS_SIE; worker(&n); }
    if (d.polling || d.loaned || protocol_held || worker_cpu.need_resched ||
        yields!=1 || protocol_attempts!=NETWORK_POLL_TURNS+1 ||
        service_calls!=protocol_attempts+1) abort();
    if (released!=NETWORK_PARALLEL_POLL_MIN*NETWORK_POLL_TURNS ||
        outside_frames!=released) abort();
    released=outside_frames=0;
    rx_frames=NULL;
    boaros_lwip_parallel=worker_mode=0;
    network_host_irq=RISCV_SSTATUS_SIE;
    puts("PASS busy RX: one service per turn, bounded yield, rearm before sleep");
}

static int receive_contract(void)
{
    struct virtio_net_device device = {0};
    struct kernel_network owner = {.device = &device};
    unsigned char bytes[1514]; memset(bytes, 0x5a, sizeof(bytes));
    bytes[0] = 1; bytes[12] = 8; bytes[13] = 0; bytes[23] = 17;
    struct virtio_net_frame frame = {.data = bytes, .size = sizeof(bytes), .buffer = 0};
    owner.interface.input = receive_input;
    lwip_stats.memp[MEMP_PBUF_POOL] = &pool_stats;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    input_frame_owned(&owner, &frame, 0);
    if (received->payload != bytes || copied || released || owner.device->loaned != 1) return 1;
    received->ref++; if (pbuf_free(received) || released) return 1;
    if (!pbuf_free(received) || released != 1 || owner.device->loaned) return 1;
    owner.device->loaned = VIRTIO_NET_LOAN_LIMIT; released = 0;
    input_frame_owned(&owner, &frame, 0);
    if (received->payload == bytes || copied != sizeof(bytes) || released != 1 ||
        memcmp(received->payload, bytes, sizeof(bytes)) || owner.device->loaned != VIRTIO_NET_LOAN_LIMIT) return 1;
    if (!pbuf_free(received) || pool_stats.used) return 1;
    allocation_fail = 1; input_frame_owned(&owner, &frame, 0);
    if (released != 2 || owner.device->statistics.drops != 1) return 1;
    allocation_fail = 0; pool_stats.used = PBUF_POOL_SIZE - 16;
    input_frame_owned(&owner, &frame, 0);
    if (released != 3 || owner.device->statistics.drops != 2 || copied != sizeof(bytes)) return 1;
    pool_stats.used = 0; owner.device->loaned = 0; input_result = ERR_IF;
    input_frame_owned(&owner, &frame, 0);
    if (released != 4 || owner.device->loaned) return 1;
    input_result=ERR_OK;
    owner.device->loaned=VIRTIO_NET_LOAN_LIMIT;
    memcpy(bytes,device.mac,sizeof(device.mac));
    bytes[14]=0x45;bytes[20]=bytes[21]=0;
    ip4_addr_t destination={PP_HTONL(0x0a4d0002)};
    memcpy(bytes+30,&destination.addr,sizeof(destination.addr));
    ip_addr_copy_from_ip4(owner.interface.ip_addr,destination);
    input_frame_owned(&owner,&frame,0);
    if (received->payload!=bytes || !received->boaros_udp_rx_borrowed ||
        released!=4 || copied!=sizeof(bytes)) return 1;
    pool_stats.used=PBUF_POOL_SIZE-16;
    if (boaros_lwip_udp_copy_borrowed(received) || released!=4 || copied!=sizeof(bytes))
        return 1;
    received->tot_len=0;
    if (boaros_lwip_udp_copy_borrowed(received)) return 1;
    received->tot_len=sizeof(bytes);
    /* A receive-only frame fits in the one buffer above the reserve. */
    pool_stats.used=PBUF_POOL_SIZE-17;
    struct pbuf *owned=boaros_lwip_udp_copy_borrowed(received);
    if (!owned || owned->payload==bytes || owned->boaros_udp_rx_borrowed ||
        memcmp(owned->payload,bytes,sizeof(bytes))) return 1;
    if (!pbuf_free(received) || released!=5 || owner.device->loaned!=VIRTIO_NET_LOAN_LIMIT) return 1;
    if (!pbuf_free(owned) || pool_stats.used!=PBUF_POOL_SIZE-17) return 1;
    pool_stats.used=0;
    /* Both the device and normal copy pool are exhausted. The copied
     * TCP payload must outlive the immediately reusable DMA buffer. */
    bytes[23]=6;
    allocation_fail=1;
    input_frame_owned(&owner,&frame,0);
    if (released!=6 || !burst_allocations || tcp_rx_burst_used!=1 ||
        !received || received->payload==bytes || memcmp(received->payload,bytes,sizeof(bytes))) return 1;
    pbuf_ref(received);
    if (pbuf_free(received) || !burst_allocations || tcp_rx_burst_used!=1) return 1;
    if (!pbuf_free(received) || burst_allocations || tcp_rx_burst_used) return 1;
    unsigned drops=device.statistics.drops;
    burst_oom=1;
    input_frame_owned(&owner,&frame,0);
    if (released!=7 || tcp_rx_burst_used || device.statistics.drops!=drops+1) return 1;
    burst_oom=0;
    tcp_rx_burst_used=TCP_RX_BURST_LIMIT;
    input_frame_owned(&owner,&frame,0);
    if (released!=8 || burst_allocations || tcp_rx_burst_used!=TCP_RX_BURST_LIMIT ||
        device.statistics.drops!=drops+2) return 1;
    tcp_rx_burst_used=0;
    allocation_fail=0;
    kernel_socket_protocol_leave(&scope);
    printf("PASS same RX input: loan copies=0 fallback copies=%u; final reference, OOM, reserve and input error balanced\n", copied);
    return 0;
}

static void wait_contract(void)
{
    struct virtio_net_device d={.frequency=100};
    struct kernel_network n={.device=&d,.frequency=100};
    worker_mode=0;wait_device=&d;network_host_irq=RISCV_SSTATUS_SIE;
    for(wait_inject=1;wait_inject<=6;wait_inject++) {
        unsigned parks=wait_parks,finishes=wait_finishes;
        rx_refill=d.failed=d.link_up=d.polling=0;
        wait_once(&n,(struct kernel_socket_service_result){.next_deadline=1200},d.tx_capacity_generation);
        if(wait_active || protocol_held || !arch_interrupt_is_enabled() ||
            wait_finishes!=finishes+1 || wait_parks!=parks+(wait_inject==2)) abort();
    }
    wait_inject=0;wait_device=NULL;
    puts("PASS worker wait: recheck sees capacity, RX refill, device failure, link change and polling; early wake is retained");
}

static void caller_tx_reclaims_completed_slot(void)
{
    struct virtio_net_device d = {.tx_done_count = 1};
    struct kernel_network n = {.device = &d};
    n.interface.state = &n;
    struct pbuf payload = {.tot_len = 64};
    completed_tx = calloc(1, sizeof(struct network_rx));
    if (!completed_tx) abort();
    completed_tx->ref = 2;
    struct kernel_socket_protocol_scope scope;
    kernel_socket_protocol_enter(&scope);
    err_t status = submit_link_frame(&n.interface, &payload, 0);
    kernel_socket_protocol_leave(&scope);
    if (status != ERR_OK || d.tx_done_count || completed_tx->ref != 1 ||
        local_tx_attempts != 2) abort();
    free(completed_tx);
    puts("PASS serial submit reclaims completed TX ownership and retries once");
}
static void current_work_contract(void)
{
    struct kernel_network n={.frequency=100};
    network_host_irq=RISCV_SSTATUS_SIE;actual_work=0;
    volatile unsigned before_yields=yields,before_parks=wait_parks;
    if(!setjmp(stopped)) wait_once(&n,(struct kernel_socket_service_result){.runnable=1,.next_deadline=1200},0);
    if(yields!=before_yields || wait_parks!=before_parks+1) { fprintf(stderr,"FAIL stale runnable yields=%u parks=%u\n",yields-before_yields,wait_parks-before_parks); abort(); }
    network_host_irq=RISCV_SSTATUS_SIE;actual_work=1;
    before_yields=yields;before_parks=wait_parks;
    wait_once(&n,(struct kernel_socket_service_result){.runnable=0,.next_deadline=1200},0);
    if(yields!=before_yields+1 || wait_parks!=before_parks) abort();
    actual_work=-1;
    puts("PASS worker current work: another owner drained stale runnable or published fresh work before recheck");
}
static unsigned quiesce_error,joined,removed,freed,hook_removed;
void kernel_assert_can_block(void) {}
void kernel_console_putc(char c) {(void)c;}
void kernel_thread_join(struct kernel_thread_join *join)
{ if(protocol_held || !arch_interrupt_is_enabled()) abort();joined++;join->task=NULL; }
int virtio_net_quiesce(struct virtio_net_device *d)
{ if(protocol_held || !arch_interrupt_is_enabled() || !d->stopping || !joined) abort();return quiesce_error?-KERNEL_EIO:0; }
void ip4_reass_cleanup_netif(struct netif *n) {(void)n;if(!protocol_held || !arch_interrupt_is_enabled()) abort();}
void etharp_cleanup_netif(struct netif *n) {(void)n;if(!protocol_held) abort();}
void netif_set_down(struct netif *n) {(void)n;if(!protocol_held) abort();}
void netif_remove(struct netif *n) {(void)n;if(!protocol_held) abort();removed++;}
void kernel_socket_network_purge_orphans(void) {if(protocol_held) abort();}
int kernel_socket_rights_drain(void) {return 0;}
void kernel_socket_rights_service(void) {}
void kernel_socket_network_hooks(struct kernel_wait_queue *work,int (*capacity)(void *),unsigned (*receive)(void *),void *context)
{ if(work || capacity || receive || context || protocol_held || !arch_interrupt_is_enabled()) abort();hook_removed++; }
enum kernel_scheduler_status kernel_wait_queue_wake_all(struct kernel_wait_queue *q)
{(void)q;if(arch_interrupt_is_enabled()) abort();return KERNEL_SCHEDULER_STATUS_OK;}
void kernel_heap_get_statistics(const struct kernel_heap *heap,struct kernel_heap_statistics *out)
{(void)heap;*out=(struct kernel_heap_statistics){0};}
void kernel_heap_release(struct kernel_heap *heap,void *allocation)
{(void)heap;if(protocol_held || !arch_interrupt_is_enabled()) abort();free(allocation);freed++;}
static void stop_contract(void)
{
    struct virtio_net_device d={.loaned=1};
    struct kernel_network *n=calloc(1,sizeof(*n));if(!n) abort();
    n->device=&d;n->attached=1;n->worker.task=(void *)1;
    network_host_irq=RISCV_SSTATUS_SIE;worker_mode=0;
    unsigned old_abandon=abandon_calls;
    quiesce_error=1;
    if(kernel_network_stop(&n)!=-KERNEL_EIO || !n || removed || abandon_calls!=old_abandon || freed || hook_removed!=1) abort();
    quiesce_error=0;
    if(kernel_network_stop(&n)!=-KERNEL_EBUSY || !n || removed!=1 || abandon_calls!=old_abandon+1 || freed || hook_removed!=1) abort();
    d.loaned=0;
    if(kernel_network_stop(&n) || n || freed!=1 || joined!=1 || hook_removed!=1 || removed!=1) abort();
    puts("PASS stop: join/reset outside protocol and IRQ, reset failure retains owner, RX loan EBUSY retains object until final return");
}

int main(void)
{
    struct virtio_net_device device = {0};
    struct kernel_network owner = {.device = &device};
    owner.device->frequency = owner.frequency = 100;
    owner.interface.flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
    if (!setjmp(stopped)) { network_host_irq=RISCV_SSTATUS_SIE; worker(&owner); }
    if (outer_acquisitions != owned_services) abort();
    if (!expired || errors != 1 || blocked_deadline != 1200) {
        printf("FAIL failed-NIC protocol-expired=%u errors=%u deadline=%llu\n",
               expired, errors, (unsigned long long)blocked_deadline);
        return 1;
    }
    /* 失败只能归还已完成owner；在途DMA在stop()复位确认前不得abandon。 */
    if (abandon_calls != 0 || drain_calls == 0) {
        printf("FAIL failed-NIC tx-release abandon=%u drain=%u\n",
               abandon_calls, drain_calls);
        return 1;
    }
    printf("PASS failed-NIC preserves unrelated protocol timer progress, tx drain=%u abandon=%u\n",
           drain_calls, abandon_calls);
    for (worker_mode = 1; worker_mode <= 5; worker_mode++) {
        memset(&owner, 0, sizeof(owner)); memset(&device, 0, sizeof(device)); owner.device = &device; owner.device->frequency = owner.frequency = 100;
        owner.device->tx_done_count = worker_mode == 2 || worker_mode == 4 ? 0 : 64;
        held = 64; sent = service_calls = protocol_attempts = yields = 0;
        if (!setjmp(stopped)) { network_host_irq=RISCV_SSTATUS_SIE; worker(&owner); }
        if (outer_acquisitions != owned_services) abort();
        if ((worker_mode != 3 && sent != 1) || (worker_mode == 3 && (sent || protocol_attempts != 1 || yields))) {
            printf("FAIL TX completion mode=%u attempts=%u sent=%u held=%u yields=%u\n",
                worker_mode, protocol_attempts, sent, held, yields);
            return 1;
        }
        printf("PASS TX completion mode=%u attempts=%u sent=%u held=%u yields=%u\n",
            worker_mode, protocol_attempts, sent, held, yields);
    }
    worker_mode = 6; protocol_attempts = yields = sent = held = 0;
    memset(&owner, 0, sizeof(owner)); memset(&device, 0, sizeof(device)); owner.device = &device; owner.device->frequency = owner.frequency = 100;
    if (!setjmp(stopped)) { network_host_irq=RISCV_SSTATUS_SIE; timer_worker(&owner); }
    if (protocol_attempts != 2 || yields != 1 || blocked_deadline != 1200) return 1;
    if (outer_acquisitions != owned_services) abort();
    puts("PASS timer-only worker drains runnable software with one outer owner through wait registration");
    worker_mode = 0;
    busy_poll_contract(0);
    busy_poll_contract(1);
    wait_contract(); current_work_contract(); stop_contract();
    caller_tx_reclaims_completed_slot();
    return receive_contract() || receive_batch_contract() || parallel_receive_batch_contract();
}

static struct kernel_wait_queue *wait_queue;
static uint64_t wait_deadline;
static int wait_interruptible;
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *q,uint64_t d,int i,struct kernel_wait_token *t)
{
    if(!protocol_held || arch_interrupt_is_enabled() || wait_active) abort();
    wait_active=1;wait_queue=q;wait_deadline=d;wait_interruptible=i;
    *t=(struct kernel_wait_token){(void *)q,1};
    if(wait_inject==1) wait_device->tx_capacity_generation++;
    if(wait_inject==3) rx_refill=1;
    if(wait_inject==4) wait_device->failed=1;
    if(wait_inject==5) wait_device->link_up=1;
    if(wait_inject==6) wait_device->polling=1;
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *t,enum kernel_wait_wake_reason *r)
{
    (void)t;if(protocol_held || arch_interrupt_is_enabled() || !wait_active) abort();
    wait_parks++;
    if(wait_inject==2) {*r=KERNEL_WAIT_WOKEN;return KERNEL_SCHEDULER_STATUS_OK;}
    /* The legacy worker cases escape their parked task entirely. */
    wait_active=0;
    return kernel_scheduler_block_current(wait_queue,wait_deadline,wait_interruptible,r);
}
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *t)
{
    if(protocol_held || arch_interrupt_is_enabled() || !wait_active) abort();
    wait_active=0;wait_finishes++;*t=(struct kernel_wait_token){0};return KERNEL_SCHEDULER_STATUS_OK;
}
