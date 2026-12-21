#include <arch/context.h>
#include <arch/bus.h>
#include <kernel/irq.h>
#include <arch/timer.h>
#include <kernel/virtio_net.h>
#include <kernel/page.h>
#include <kernel/errno.h>
#include <kernel/console.h>
#include <stddef.h>
#include <string.h>

enum { RX_FREE, RX_POSTED, RX_READY, RX_CPU, RX_LOAN };
enum { TX_FREE, TX_PENDING, TX_POSTED, TX_DONE, TX_FILLING };
enum { TX_NOTIFY_BATCH = 16 };
_Static_assert(VIRTIO_NET_TX_TABLE_OFFSET % 16U == 0U &&
               VIRTIO_NET_TX_TABLE_OFFSET +
                   (VIRTIO_NET_TX_SEGMENTS + 1U) * 16U <=
                   VIRTIO_NET_BUFFER_SIZE,
               "TX indirect table must fit 16-byte aligned in a slot");
static uint32_t rd(struct virtio_net_device *d, enum virtio_register reg)
{ return d->transport.ops.read(d->transport.context, reg); }
static unsigned stride(const struct virtio_net_device *d)
{ return d->version == 1 ? 2 * BOAROS_PAGE_SIZE : 4096; }
static unsigned used_offset(const struct virtio_net_device *d, unsigned size)
{ return d->version == 1 ? BOAROS_PAGE_SIZE : (18U * size + 9U) & ~3U; }
static uint64_t tx_descriptor_mask(const struct virtio_net_device *d)
{ return d->split[1].size == VIRTIO_NET_TX_QUEUE_SIZE ? UINT64_MAX : UINT32_MAX; }
static unsigned header(const struct virtio_net_device *d) { return d->version == 1 ? 10 : 12; }
/* Untagged Ethernet (14), IPv4 without options (20) and UDP (8)
 * put the payload at byte 64. The IP header is also word-aligned. */
enum { RX_FRAME_OFFSET = 64 - (14 + 20 + 8) };
static unsigned rx_padding(const struct virtio_net_device *d) { return RX_FRAME_OFFSET - header(d); }
static unsigned tx_padding(const struct virtio_net_device *d) { return 16 - header(d); }
static unsigned rx_capacity(const struct virtio_net_device *d)
{ return VIRTIO_NET_BUFFER_SIZE - rx_padding(d); }
static void *queue(struct virtio_net_device *d, unsigned q) { return (char *)d->queues + q * stride(d); }
static void *rx_data(struct virtio_net_device *d, unsigned b)
{ return (char *)d->rx_memory + b * VIRTIO_NET_BUFFER_SIZE + rx_padding(d); }
static void *tx_data(struct virtio_net_device *d, unsigned b)
{ return (char *)d->tx_memory + b * VIRTIO_NET_BUFFER_SIZE + tx_padding(d); }
static void wake(struct virtio_net_device *d)
{
    /* Wait traversal stays on this CPU; the device state lock has already been returned. */
    uintptr_t irq = arch_interrupt_save();
    if (kernel_wait_queue_wake_all(&d->progress) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    arch_interrupt_restore(irq);
}
static unsigned first_tx_slot(uint64_t available)
{
#if defined(__riscv) && !defined(__riscv_zbb)
    /* Base RV64 lowers ctz to a runtime call in a freestanding build. */
    unsigned bit = 0;
    if (!(available & UINT32_MAX)) { available >>= 32; bit += 32; }
    if (!(available & UINT16_MAX)) { available >>= 16; bit += 16; }
    if (!(available & UINT8_MAX)) { available >>= 8; bit += 8; }
    if (!(available & 0xfU)) { available >>= 4; bit += 4; }
    if (!(available & 0x3U)) { available >>= 2; bit += 2; }
    return bit + !(available & 1U);
#else
    return (unsigned)__builtin_ctzll(available);
#endif
}
static unsigned rx_free_head(const struct virtio_split_queue *ring)
{
    /* Each RX buffer owns one descriptor. Use the split queue's claim map. */
    uint64_t low_mask = ring->size >= 64U ? UINT64_MAX : ((UINT64_C(1) << ring->size) - 1U);
    uint64_t free0 = low_mask & ~ring->claimed;
    if (free0) return first_tx_slot(free0);
    if (ring->size <= 64U) __builtin_trap();
    uint64_t high_mask = ring->size >= 128U ? UINT64_MAX : ((UINT64_C(1) << (ring->size - 64U)) - 1U);
    uint64_t free1 = high_mask & ~ring->claimed_high;
    if (!free1) __builtin_trap();
    return 64U + first_tx_slot(free1);
}
static void stage(struct virtio_net_device *d, unsigned q, unsigned id, unsigned b)
{
    enum virtio_status status = q
        ? virtio_split_stage(&d->split[1], &d->transport, id, &d->tx_state[b], 0, VIRTIO_NET_BUFFER_SIZE)
        : virtio_split_stage_single(&d->split[0], &d->transport, id, &d->rx_state[b], header(d), rx_capacity(d));
    if (status != VIRTIO_OK) __builtin_trap();
}
static int rx_refill_pending(const struct virtio_net_device *d)
{ return !d->failed && !d->stopping && d->configured && d->rx_count && d->split[0].inflight < d->split[0].size; }
static void refill_rx(struct virtio_net_device *d)
{
    if (!rx_refill_pending(d)) return;
    struct virtio_split_queue *ring = &d->split[0];
    unsigned count = ring->size - ring->inflight;
    if (count > d->rx_count) count = d->rx_count;
    for (unsigned i = 0; i < count; i++) {
        unsigned id = rx_free_head(ring);
        unsigned b = d->rx_free[d->rx_head++ % VIRTIO_NET_RX_BUFFERS];
        d->rx_count--;
        if (d->rx_state[b] != RX_FREE) __builtin_trap();
        d->rx_state[b] = RX_POSTED; d->rx_map[id] = (uint16_t)b;
        struct virtio_descriptor *desc = queue(d, 0);
        desc[id] = (struct virtio_descriptor){d->rx_phys + b * VIRTIO_NET_BUFFER_SIZE +
            rx_padding(d), rx_capacity(d), 2, 0};
        stage(d, 0, id, b);
    }
    if (virtio_split_notify(ring, &d->transport, 0) != VIRTIO_OK) __builtin_trap();
}
#if BOAROS_COST_DIAGNOSTICS
static void latency_sample(struct virtio_net_device *d, uint64_t elapsed,
    uint64_t *count, uint64_t *total, uint64_t *maximum)
{
    if (*count == UINT64_MAX || UINT64_MAX - *total < elapsed) {
        d->statistics.tx_latency_overflow = 1;
        return;
    }
    (*count)++; *total += elapsed;
    if (elapsed > *maximum) *maximum = elapsed;
}
static void note_tx_free(struct virtio_net_device *d, unsigned b, uint64_t now)
{
    uint64_t bit = UINT64_C(1) << b;
    if (d->tx_done_valid & bit) {
        latency_sample(d, now - d->tx_done_time[b],
            &d->statistics.tx_done_free_count, &d->statistics.tx_done_free_ticks,
            &d->statistics.tx_done_free_max);
        d->tx_done_valid &= ~bit;
    }
    d->tx_free_time[b] = now; d->tx_free_valid |= bit;
}
#endif
static unsigned tx_take_slot(struct virtio_net_device *d)
{
    unsigned b = first_tx_slot(d->tx_available);
    d->tx_available &= ~(UINT64_C(1) << b);
    return b;
}
static void tx_queue_slot(struct virtio_net_device *d, unsigned b)
{
    d->tx_state[b] = TX_PENDING;
    d->tx_pending[(d->tx_head + d->tx_count++) % VIRTIO_NET_BUFFERS] = (uint16_t)b;
}
static void tx_fill_segments(struct virtio_net_device *d, unsigned b,
    const struct virtio_net_tx_segment *segments, unsigned count, void *owner)
{
    unsigned h = header(d);
    memset(tx_data(d, b), 0, h);
    struct virtio_descriptor *table = (void *)((char *)d->tx_memory +
        b * VIRTIO_NET_BUFFER_SIZE + VIRTIO_NET_TX_TABLE_OFFSET);
    table[0] = (struct virtio_descriptor){d->tx_phys + b * VIRTIO_NET_BUFFER_SIZE +
        tx_padding(d), h, 1U, 1U};
    for (unsigned i = 0; i < count; i++)
        table[1 + i] = (struct virtio_descriptor){segments[i].physical_address,
            segments[i].length, i + 1U < count ? 1U : 0U, (uint16_t)(i + 2U)};
    d->tx_table[b] = (uint16_t)((count + 1U) * 16U);
    d->tx_owner[b] = owner;
}
static void tx_fill_deferred(struct virtio_net_device *d)
{
    while (d->tx_deferred_count && d->tx_available) {
        struct virtio_net_deferred_tx *next =
            &d->tx_deferred[d->tx_deferred_head++ % VIRTIO_NET_TX_DEFERRED_SIZE];
        d->tx_deferred_count--;
        unsigned b = tx_take_slot(d);
        tx_fill_segments(d, b, next->segments, next->count, next->owner);
        next->owner = NULL;
        tx_queue_slot(d, b);
    }
}
/* Descriptor IDs are reused and the device may complete them out of order.
 * Keep submission order separately so timeout checks need only its head. */
#define TX_NO_DESCRIPTOR VIRTIO_NET_TX_QUEUE_SIZE
static void tx_watchdog_post(struct virtio_net_device *d, unsigned id)
{
    unsigned tail = d->tx_newest;
    d->tx_older[id] = (uint8_t)tail;
    d->tx_newer[id] = TX_NO_DESCRIPTOR;
    if (tail != TX_NO_DESCRIPTOR) d->tx_newer[tail] = (uint8_t)id;
    else d->tx_oldest = (uint8_t)id;
    d->tx_newest = (uint8_t)id;
}

static void tx_watchdog_complete(struct virtio_net_device *d, unsigned id)
{
    unsigned before = d->tx_older[id], after = d->tx_newer[id];
    if (before != TX_NO_DESCRIPTOR) d->tx_newer[before] = (uint8_t)after;
    else d->tx_oldest = (uint8_t)after;
    if (after != TX_NO_DESCRIPTOR) d->tx_older[after] = (uint8_t)before;
    else d->tx_newest = (uint8_t)before;
}

static void flush_tx(struct virtio_net_device *d)
{
    if (d->failed || d->stopping || !d->configured) return;
    if (__atomic_load_n(&d->poll_tail, __ATOMIC_RELAXED))
        __atomic_store_n(&d->poll_tail, 0, __ATOMIC_RELAXED);
    if (d->tx_deferred_count) tx_fill_deferred(d);
    unsigned submitted = 0;
    uint64_t mask = tx_descriptor_mask(d);
    while (d->tx_count && d->tx_posted != mask) {
        unsigned id = first_tx_slot(mask & ~d->tx_posted);
        unsigned b = d->tx_pending[d->tx_head++ % 64];
        d->tx_count--;
        if (d->tx_state[b] != TX_PENDING) __builtin_trap();
        d->tx_state[b] = TX_POSTED; d->tx_map[id] = (uint16_t)b;
        struct virtio_descriptor *desc = queue(d, 1);
        if (d->tx_owner[b]) {
            /* 零拷贝：主描述符指向槽内 indirect 表（头+各段），不复制 payload。 */
            desc[id] = (struct virtio_descriptor){ d->tx_phys + b * 2048 +
                    VIRTIO_NET_TX_TABLE_OFFSET, d->tx_table[b], 4U, 0 };
        } else {
            /* TX长度保存在独立buffer记录，不能从上次同head的描述符继承。 */
            uint16_t length; memcpy(&length, (char *)d->tx_memory + b * 2048, sizeof(length));
            desc[id] = (struct virtio_descriptor){ d->tx_phys + b * 2048 + tx_padding(d), length, 0, 0 };
        }
        d->tx_time[b] = arch_time_read();
#if BOAROS_COST_DIAGNOSTICS
        if (d->tx_free_valid & (UINT64_C(1) << b)) {
            latency_sample(d, d->tx_time[b] - d->tx_free_time[b],
                &d->statistics.tx_free_post_count, &d->statistics.tx_free_post_ticks,
                &d->statistics.tx_free_post_max);
            d->tx_free_valid &= ~(UINT64_C(1) << b);
        }
#endif
        d->tx_posted |= UINT64_C(1) << id;
        tx_watchdog_post(d, id);
        stage(d, 1, id, b); submitted++;
    }
    if (submitted && virtio_split_notify(&d->split[1], &d->transport, 1) != VIRTIO_OK) __builtin_trap();
}
static void diagnostic_text(const char *p) { while (*p) kernel_console_putc(*p++); }
static void diagnostic_hex(uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    diagnostic_text("0x");
    for (int shift = 60; shift >= 0; shift -= 4) kernel_console_putc(digits[(v >> shift) & 15]);
}
static void fail(struct virtio_net_device *d, const char *reason, unsigned q, uint32_t id, uint32_t length)
{
    if (d->failed) return;
    d->statistics.errors++;
    d->failure_reason = reason; d->failure_queue = q;
    d->failure_id = id; d->failure_length = length;
    d->failed = 1;
}
/* The CPU0 worker prints the failure. A remote submitter only latches it
 * and wakes the worker; neither the raw lock nor its IRQ handler prints. */
static void report_failure(struct virtio_net_device *d)
{
    const char *reason;
    struct {
        uintptr_t context;
        uint32_t q, id, length, transport, version, status, irq;
        uint64_t posted;
        uint16_t available, consumed, loaned, ready, pending, done, used, avail_rx, avail_tx;
        uint8_t configured, link;
    } report;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        reason = d->failure_reason;
        if (!reason) return;
        d->failure_reason = 0;
        unsigned q = d->failure_queue;
        report.context = (uintptr_t)d->transport.context;
        report.q = q; report.id = d->failure_id; report.length = d->failure_length;
        report.transport = d->transport.kind; report.version = d->version;
        report.status = rd(d, VIRTIO_REG_STATUS); report.irq = d->irq_source;
        report.posted = q ? d->tx_posted : d->split[0].claimed;
        report.available = d->split[q].next_available; report.consumed = d->split[q].last_used;
        report.loaned = d->loaned; report.ready = d->ready_count;
        report.pending = d->tx_count + d->tx_deferred_count;
        report.done = d->tx_retired_count + d->tx_done_count; report.used = d->split[q].used->index;
        report.avail_rx = d->split[0].next_available; report.avail_tx = d->split[1].next_available;
        report.configured = d->configured; report.link = d->link_up;
    }
    diagnostic_text("BoarOS: VirtIO-net failed reason="); diagnostic_text(reason);
    diagnostic_text(" transport="); diagnostic_hex(report.transport);
    diagnostic_text(" context="); diagnostic_hex(report.context);
    diagnostic_text(" queue="); diagnostic_hex(report.q);
    diagnostic_text(" id="); diagnostic_hex(report.id);
    diagnostic_text(" length="); diagnostic_hex(report.length);
    diagnostic_text(" available="); diagnostic_hex(report.available);
    diagnostic_text(" consumed="); diagnostic_hex(report.consumed);
    diagnostic_text(" posted="); diagnostic_hex(report.posted);
    diagnostic_text("\n");
    diagnostic_text("BoarOS: VirtIO-net slots version="); diagnostic_hex(report.version);
    diagnostic_text(" status="); diagnostic_hex(report.status);
    diagnostic_text(" irq="); diagnostic_hex(report.irq);
    diagnostic_text(" configured="); diagnostic_hex(report.configured);
    diagnostic_text(" link="); diagnostic_hex(report.link);
    diagnostic_text(" loaned="); diagnostic_hex(report.loaned);
    diagnostic_text(" ready="); diagnostic_hex(report.ready);
    diagnostic_text(" pending="); diagnostic_hex(report.pending);
    diagnostic_text(" done="); diagnostic_hex(report.done);
    diagnostic_text(" used="); diagnostic_hex(report.used);
    diagnostic_text(" avail-rx="); diagnostic_hex(report.avail_rx);
    diagnostic_text(" avail-tx="); diagnostic_hex(report.avail_tx);
    diagnostic_text("\n");
    uint64_t now = arch_time_read();
    for (unsigned b = 0; b < VIRTIO_NET_RX_BUFFERS; b++) {
        unsigned rx, length;
        {
            KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
            rx = d->rx_state[b]; length = d->rx_length[b];
        }
        if (rx != RX_FREE) {
            diagnostic_text("BoarOS: VirtIO-net rx buffer="); diagnostic_hex(b);
            diagnostic_text(" state="); diagnostic_hex(rx);
            diagnostic_text(" length="); diagnostic_hex(length);
            diagnostic_text("\n");
        }
    }
    for (unsigned b = 0; b < VIRTIO_NET_BUFFERS; b++) {
        unsigned tx;
        uintptr_t owner;
        uint64_t time;
        {
            KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
            tx = d->tx_state[b]; owner = (uintptr_t)d->tx_owner[b]; time = d->tx_time[b];
        }
        if (tx != TX_FREE) {
            diagnostic_text("BoarOS: VirtIO-net tx buffer="); diagnostic_hex(b);
            diagnostic_text(" state="); diagnostic_hex(tx);
            diagnostic_text(" age="); diagnostic_hex(now - time);
            diagnostic_text(" owner="); diagnostic_hex(owner);
            diagnostic_text("\n");
        }
    }
}
static void check_status(struct virtio_net_device *d)
{
    if (d->configured && !d->failed && d->version == 2) {
        uint32_t status = rd(d, VIRTIO_REG_STATUS);
        /* 即使没有TX或配置IRQ丢失，NEEDS_RESET也不能继续发布DMA。 */
        if (status & 64U) fail(d, "needs-reset", 0, status, 0);
    }
}
static void tx_slot_return(struct virtio_net_device *d, unsigned b)
{
    d->tx_state[b] = TX_FREE;
    d->tx_available |= UINT64_C(1) << b;
    d->tx_capacity_generation++;
}
static int harvest(struct virtio_net_device *d)
{
    if (!d->configured || d->failed) return 0;
    int progress = 0;
    for (unsigned q = 0; q < 2; q++) {
        struct virtio_split_queue *ring = &d->split[q];
        uint16_t index = virtio_split_completion_index(ring);
        unsigned count = (uint16_t)(index - ring->last_used);
        if (count > ring->inflight) { fail(d, "used-index", q, index, count); return 1; }
        progress |= count != 0;
        while (ring->last_used != index) {
            struct virtio_completion e;
            enum virtio_status status = virtio_split_take_before(ring, index, &e);
            if (status != VIRTIO_OK) {
                struct virtio_queue_fault *f = &ring->fault;
                const char *reason = f->reason == VIRTIO_QUEUE_BAD_LENGTH ?
                    (q ? "tx-length-owner" : "rx-length-owner") : "head-owner";
                fail(d, reason, q, f->head, f->length); return 1;
            }
            unsigned b = q ? d->tx_map[e.head] : d->rx_map[e.head];
            void *token = q ? (void *)&d->tx_state[b] : (void *)&d->rx_state[b];
            if (e.token != token || (q && !(d->tx_posted & (UINT64_C(1) << e.head))) ||
                (q ? d->tx_state[b] != TX_POSTED : d->rx_state[b] != RX_POSTED)) __builtin_trap();
            if (!q) {
                const uint8_t *network_header = rx_data(d, b);
                /* 未协商checksum/GSO：不能把待补校验或合并包当作完整Ethernet帧。 */
                if (network_header[0] || network_header[1]) {
                    fail(d, "unnegotiated-offload", q, e.head, e.length); return 1;
                }
            }
            if (q) {
                d->tx_posted &= ~(UINT64_C(1) << e.head);
                tx_watchdog_complete(d, e.head);
#if BOAROS_COST_DIAGNOSTICS
                d->tx_done_time[b] = arch_time_read();
                d->tx_done_valid |= UINT64_C(1) << b;
                COST_ADD(NET_TX_POST_DONE_TICKS, d->tx_done_time[b] - d->tx_time[b]);
#endif
                if (d->tx_owner[b]) {
                    /* Retire references without running protocol callbacks
                     * in the device lock or delaying reuse of a DMA slot.
                     * A full retirement queue falls back to holding slots. */
                    if (d->tx_retired_count == VIRTIO_NET_TX_RETIRE_SIZE || d->tx_done_count) {
                        if (d->tx_done_count == VIRTIO_NET_BUFFERS) __builtin_trap();
                        d->tx_state[b] = TX_DONE;
                        d->tx_done[(d->tx_done_head + d->tx_done_count++) %
                                   VIRTIO_NET_BUFFERS] = (uint16_t)b;
                        continue;
                    }
                    d->tx_retired[(d->tx_retired_head + d->tx_retired_count++) %
                                  VIRTIO_NET_TX_RETIRE_SIZE] = d->tx_owner[b];
                    d->tx_owner[b] = 0;
                }
                tx_slot_return(d, b);
#if BOAROS_COST_DIAGNOSTICS
                note_tx_free(d, b, d->tx_done_time[b]);
#endif
            }
            else {
                if (d->ready_count == VIRTIO_NET_RX_BUFFERS) __builtin_trap();
                d->rx_state[b] = RX_READY; d->rx_length[b] = (uint16_t)(e.length - header(d));
                d->rx_ready[(d->ready_head + d->ready_count++) % VIRTIO_NET_RX_BUFFERS] = (uint16_t)b;
                d->statistics.rx_packets++; d->statistics.rx_bytes += e.length - header(d);
            }
        }
    }
    return progress;
}
static int link_read(struct virtio_net_device *d)
{
    if (!(d->feature_low & (1U << 16))) { d->link_up = 1; return 0; }
    uint32_t value;
    if (virtio_transport_config_read(&d->transport, 6, 2, &value) != VIRTIO_OK) return -KERNEL_EIO;
    d->link_up = (value & 1) != 0; return 0;
}
static void start_poll_locked(struct virtio_net_device *d)
{
    if (d->configured && !d->failed && !d->stopping && !d->polling) {
        d->split[0].available->flags = VIRTIO_AVAIL_NO_INTERRUPT;
        d->split[1].available->flags = VIRTIO_AVAIL_NO_INTERRUPT;
        d->polling = 1;
    }
}
static void refill_rx_under_pressure(struct virtio_net_device *d)
{
    const struct virtio_split_queue *ring = &d->split[0];
    /* The worker balances refill with transmission when both are backlogged. */
    if (ring->inflight <= ring->size / 2 && !d->tx_posted &&
        !d->tx_count && !d->tx_deferred_count && rx_refill_pending(d)) {
        check_status(d);
        refill_rx(d);
    }
}
static void interrupt(void *owner)
{
    struct virtio_net_device *d = owner;
    int notify = 0;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        /* Acknowledge first. A zero status can be a peer's shared INTx
         * interrupt or our MSI-X queue vector, so still check both rings. */
        uint32_t pending = d->transport.ops.ack_interrupt(d->transport.context);
        arch_io_barrier();
        if (pending & VIRTIO_INTERRUPT_CONFIG) {
            int was_failed = d->failed, was_up = d->link_up;
            check_status(d);
            if (d->configured && !d->failed && link_read(d))
                fail(d, "configuration", 0, 0, 0);
            notify = (!was_failed && d->failed) || was_up != d->link_up;
        }
        d->statistics.interrupts++;
        /* A drained RX ring can take spare buffers before the worker runs. */
        if (harvest(d)) {
            notify = 1;
            start_poll_locked(d);
            refill_rx_under_pressure(d);
        }
    }
    if (notify) wake(d);
}
static int reset_locked(struct virtio_net_device *d)
{
    if (virtio_transport_reset(&d->transport) != VIRTIO_OK) return -KERNEL_EIO;
    d->configured = 0;
    d->polling = 0;
    for (unsigned q = 0; q < 2; q++) if (d->split[q].size &&
        virtio_split_reset(&d->split[q], &d->transport) != VIRTIO_OK) __builtin_trap();
    d->tx_posted = 0;
    d->tx_oldest = d->tx_newest = TX_NO_DESCRIPTOR;
    return 0;
}
static int allocate(struct virtio_net_device *d, unsigned order, uint64_t *phys, void **data)
{
    enum physical_page_status status = physical_page_allocate_order(d->allocator, order, phys);
    if (status == PHYSICAL_PAGE_STATUS_EMPTY) return -KERNEL_ENOMEM;
    if (status != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    if (physical_page_resolve(d->allocator, *phys, data) != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    memset(*data, 0, (size_t)BOAROS_PAGE_SIZE << order);
    if (d->transport.dma_isolated) {
        int error = d->transport.ops.dma_map(d->transport.context, *phys, order);
        if (error) {
            if (physical_page_release_order(d->allocator, *phys, order) != PHYSICAL_PAGE_STATUS_OK)
                __builtin_trap();
            *phys = 0;
            *data = NULL;
            return error;
        }
    }
    return 0;
}
static enum virtio_status setup_queue(struct virtio_net_device *d, unsigned q, unsigned size)
{
    unsigned available = 16U * size;
    unsigned used = used_offset(d, size);
    if (virtio_split_initialize(&d->split[q], queue(d, q), stride(d), size,
        available, used) != VIRTIO_OK) __builtin_trap();
    return virtio_transport_queue(&d->transport, q, size, d->queue_phys + q * stride(d),
        available, used, BOAROS_PAGE_SIZE);
}
int virtio_net_init(struct virtio_net_device *d, const struct virtio_transport *transport,
    struct physical_page_allocator *allocator, uint64_t frequency, uint32_t source)
{
    if (!d || d->transport.context || !transport || !transport->context || !allocator ||
        !frequency || frequency > UINT64_MAX / 5 || !source || !transport->ops.read ||
        !transport->ops.write || !transport->ops.config_read || !transport->ops.ack_interrupt ||
        !transport->ops.register_irq || !transport->ops.unregister_irq) return -KERNEL_EINVAL;
    if (transport->device_id != 1 || (transport->version != 1 && transport->version != 2) ||
        transport->config_size < 6) return -KERNEL_ENODEV;
    if (transport->dma_isolated && (!transport->ops.dma_map || !transport->ops.dma_unmap))
        return -KERNEL_EINVAL;
    kernel_raw_lock_init(&d->state, KERNEL_RAW_RANK_OBJECT);
    d->transport = *transport; d->allocator = allocator; d->frequency = frequency;
    d->irq_source = source; d->version = transport->version;
    d->queue_order = d->version == 1 ? 2 : (BOAROS_PAGE_SHIFT < 13 ? 13 - BOAROS_PAGE_SHIFT : 0);
    d->buffer_order = 17 - BOAROS_PAGE_SHIFT;
    d->rx_buffer_order = 19 - BOAROS_PAGE_SHIFT;
    kernel_wait_queue_init(&d->progress);
    uint64_t features;
    enum virtio_status status = virtio_transport_begin(&d->transport,
        (UINT64_C(1) << 5) | (UINT64_C(1) << 16) | (UINT64_C(1) << 28), UINT64_C(1) << 5, &features);
    int error = status == VIRTIO_UNSUPPORTED ? -KERNEL_ENOTSUP : -KERNEL_EIO;
    if (status != VIRTIO_OK) goto failed;
    d->feature_low = (uint32_t)features;
    unsigned attempts = 0;
    uint32_t generation;
    do {
        if (++attempts > 4) { error = -KERNEL_EIO; goto failed; }
        generation = d->version == 2 ? rd(d, VIRTIO_REG_CONFIG_GENERATION) : 0;
        for (unsigned i = 0; i < 6; i++) {
            uint32_t value;
            if (virtio_transport_config_read(&d->transport, i, 1, &value) != VIRTIO_OK) goto failed;
            d->mac[i] = (uint8_t)value;
        }
        arch_dma_barrier();
    } while (d->version == 2 && rd(d, VIRTIO_REG_CONFIG_GENERATION) != generation);
    if ((d->mac[0] & 1) || !memcmp(d->mac, "\0\0\0\0\0\0", 6)) { error = -KERNEL_EIO; goto failed; }
    if (link_read(d)) goto failed;
    if ((error = allocate(d, d->queue_order, &d->queue_phys, &d->queues)) ||
        (error = allocate(d, d->rx_buffer_order, &d->rx_phys, &d->rx_memory)) ||
        (error = allocate(d, d->buffer_order, &d->tx_phys, &d->tx_memory))) goto failed;
    status = setup_queue(d, 0, VIRTIO_NET_RX_QUEUE_SIZE);
    if (status == VIRTIO_UNSUPPORTED) status = setup_queue(d, 0, 64U);
    if (status == VIRTIO_UNSUPPORTED) status = setup_queue(d, 0, 32U);
    if (status != VIRTIO_OK) { error = status == VIRTIO_UNSUPPORTED ? -KERNEL_ENOTSUP : -KERNEL_EIO; goto failed; }
    status = setup_queue(d, 1, VIRTIO_NET_TX_QUEUE_SIZE);
    if (status == VIRTIO_UNSUPPORTED) status = setup_queue(d, 1, 32U);
    if (status != VIRTIO_OK) { error = status == VIRTIO_UNSUPPORTED ? -KERNEL_ENOTSUP : -KERNEL_EIO; goto failed; }
    for (unsigned i = 0; i < VIRTIO_NET_RX_BUFFERS; i++) d->rx_free[i] = (uint16_t)i;
    d->rx_count = VIRTIO_NET_RX_BUFFERS;
    d->tx_available = UINT64_MAX >> (64 - VIRTIO_NET_BUFFERS);
    d->tx_oldest = d->tx_newest = TX_NO_DESCRIPTOR;
    if (!d->transport.ops.register_irq(d->transport.context, source, interrupt, d)) { error = -KERNEL_EIO; goto failed; }
    d->irq_registered = 1;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        if (virtio_transport_start(&d->transport) != VIRTIO_OK) { error = -KERNEL_EIO; goto failed; }
        d->configured = 1;
        refill_rx(d);
    }
    return 0;
failed:
    if (virtio_net_stop(d)) return -KERNEL_EIO;
    return error;
}
static struct virtio_net_progress progress_locked(struct virtio_net_device *d)
{
    return (struct virtio_net_progress){
        .tx_capacity_generation = d->tx_capacity_generation,
        .tx_done_count = d->tx_retired_count + d->tx_done_count,
        .ready_count = d->ready_count, .loaned = d->loaned,
        .configured = d->configured, .link_up = d->link_up, .stopping = d->stopping,
        .failed = d->failed, .rx_refill_pending = rx_refill_pending(d), .polling = d->polling,
    };
}
struct virtio_net_progress virtio_net_get_progress(struct virtio_net_device *d)
{
    if (!d->state.initialized) return (struct virtio_net_progress){0};
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    return progress_locked(d);
}

uint64_t virtio_net_watchdog_deadline(struct virtio_net_device *d)
{
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    uint64_t now = arch_time_read();
    uint64_t interval = d->frequency * 5;
    uint64_t remaining = interval;
    if (!d->failed && d->tx_posted) {
        uint64_t age = now - d->tx_time[d->tx_map[d->tx_oldest]];
        remaining = age < interval ? interval - age : 0;
    }
    /* Even an empty queue sets a deadline no later than the expiry of a
     * descriptor published after this snapshot. Submission need not wake. */
    return now + remaining;
}
static int service(struct virtio_net_device *d, int poll)
{
    int result, notify;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        int failed = d->failed;
        if (!poll) check_status(d);
        if (poll) start_poll_locked(d);
        else if (d->polling) {
            d->split[0].available->flags = 0;
            d->split[1].available->flags = 0;
            d->polling = 0;
            /* Enable notification before sampling used indexes, to cover
             * completions produced while IRQs were suppressed. */
            arch_dma_barrier();
        }
        harvest(d);
        if (!d->failed && d->tx_posted) {
            unsigned i = d->tx_oldest;
            uint64_t now = arch_time_read();
            if (now - d->tx_time[d->tx_map[i]] >= d->frequency * 5)
                fail(d, "tx-timeout", 1, i, 0);
        }
        /* Polling only skips the status read when there is nothing to publish. */
        if (poll && (rx_refill_pending(d) ||
            (d->tx_posted != tx_descriptor_mask(d) &&
             (d->tx_count || (d->tx_deferred_count && d->tx_available)))))
            check_status(d);
        if (!d->failed) {
            refill_rx(d); flush_tx(d);
        }
        result = d->failed ? -KERNEL_EIO : 0;
        notify = !failed && d->failed;
    }
    if (notify) wake(d);
    if (result) report_failure(d);
    return result;
}
int virtio_net_poll_service(struct virtio_net_device *d) { return service(d, 1); }
int virtio_net_service(struct virtio_net_device *d) { return service(d, 0); }

static unsigned receive_batch_internal(struct virtio_net_device *d,
    struct virtio_net_frame *frames, unsigned capacity, int pre_lend)
{
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    if (!capacity || d->stopping || d->failed) return 0;
    /* A writer helping with receive need not wait for the worker to re-arm
     * interrupts if the device has already published another frame. */
    if (!d->ready_count && d->polling && d->split[0].used->index != d->split[0].last_used) {
        harvest(d);
        refill_rx_under_pressure(d);
    }
    if (d->failed) return 0;
    unsigned count = d->ready_count < capacity ? d->ready_count : capacity;
    unsigned h = header(d);
    uint16_t loaned = d->loaned;
    for (unsigned i = 0; i < count; i++) {
        unsigned b = d->rx_ready[d->ready_head++ % VIRTIO_NET_RX_BUFFERS];
        if (d->rx_state[b] != RX_READY) __builtin_trap();
        uint8_t lent = 0;
        if (pre_lend && loaned < VIRTIO_NET_LOAN_LIMIT) {
            d->rx_state[b] = RX_LOAN;
            loaned++;
            d->statistics.loan_packets++;
            d->statistics.loan_bytes += d->rx_length[b];
            lent = 1;
        } else {
            d->rx_state[b] = RX_CPU;
        }
        frames[i] = (struct virtio_net_frame){
            .data = (char *)rx_data(d, b) + h, .size = d->rx_length[b],
            .buffer = (uint16_t)b, .more_ready = i + 1 < d->ready_count ? 1U : 0U,
            .lent = lent,
        };
    }
    if (loaned != d->loaned) {
        __atomic_store_n(&d->loaned, loaned, __ATOMIC_RELAXED);
        if (loaned > d->statistics.loan_peak) d->statistics.loan_peak = loaned;
    }
    d->ready_count -= (uint16_t)count;
    return count;
}
unsigned virtio_net_receive_batch(struct virtio_net_device *d,
    struct virtio_net_frame *frames, unsigned capacity)
{ return receive_batch_internal(d, frames, capacity, 0); }
unsigned virtio_net_receive_batch_lend(struct virtio_net_device *d,
    struct virtio_net_frame *frames, unsigned capacity)
{ return receive_batch_internal(d, frames, capacity, 1); }
int virtio_net_receive(struct virtio_net_device *d, struct virtio_net_frame *frame)
{ return (int)virtio_net_receive_batch(d, frame, 1); }

unsigned virtio_net_loan_count(const struct virtio_net_device *d)
{ return __atomic_load_n(&d->loaned, __ATOMIC_RELAXED); }

int virtio_net_lend(struct virtio_net_device *d, unsigned b)
{
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    if (b >= VIRTIO_NET_RX_BUFFERS || d->rx_state[b] != RX_CPU) __builtin_trap();
    if (d->loaned == VIRTIO_NET_LOAN_LIMIT) return -KERNEL_EAGAIN;
    d->rx_state[b] = RX_LOAN;
    __atomic_store_n(&d->loaned, d->loaned + 1, __ATOMIC_RELAXED);
    d->statistics.loan_packets++; d->statistics.loan_bytes += d->rx_length[b];
    if (d->loaned > d->statistics.loan_peak) d->statistics.loan_peak = d->loaned;
    return 0;
}
static void rx_return_locked(struct virtio_net_device *d, unsigned b)
{
    if (b >= VIRTIO_NET_RX_BUFFERS || (d->rx_state[b] != RX_CPU && d->rx_state[b] != RX_LOAN)) __builtin_trap();
    if (d->rx_state[b] == RX_LOAN) {
        if (!d->loaned) __builtin_trap();
        __atomic_store_n(&d->loaned, d->loaned - 1, __ATOMIC_RELAXED);
    }
    d->rx_state[b] = RX_FREE;
    if (d->rx_count == VIRTIO_NET_RX_BUFFERS) __builtin_trap();
    d->rx_free[(d->rx_head + d->rx_count++) % VIRTIO_NET_RX_BUFFERS] = (uint16_t)b;
}
int virtio_net_release_quiet(struct virtio_net_device *d, unsigned b)
{
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    if (!d->rx_count) return 0;
    rx_return_locked(d, b);
    return 1;
}
void virtio_net_release(struct virtio_net_device *d, unsigned b)
{
    int notify;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        notify = !d->rx_count;
        rx_return_locked(d, b);
        notify = notify && rx_refill_pending(d);
    }
    if (notify) {
        COST_ADD(NET_RX_RETURN_WAKE, 1);
        wake(d);
    }
}
static int tx_status(const struct virtio_net_device *d)
{
    if (d->failed) return -KERNEL_EIO;
    return d->stopping || !d->configured || !d->link_up ? -KERNEL_ENETDOWN : 0;
}
static int tx_publish_due(unsigned pending, uint64_t available, int more)
{ return !more || pending >= TX_NOTIFY_BATCH || !available; }

/* While the worker polls it flushes at each turn and again when rearming
 * interrupts, under this same lock. Leave a short tail for that turn only
 * behind an in-flight packet. A full batch or the last free slot still
 * publishes immediately, and existing deferred senders keep priority. */
static int tx_poll_batch(const struct virtio_net_device *d)
{
    return d->parallel_tx && d->polling && d->tx_posted && d->tx_available && !d->tx_deferred_count;
}

static int tx_slot(struct virtio_net_device *d, int *notify, int more, int copying)
{
    int failed = d->failed;
    uint64_t slots = d->tx_available;
    /* Copiers and tails delegated to the poller check status when they
     * publish. Check here before a direct publication or capacity retry. */
    if (d->tx_deferred_count || !slots ||
        (!copying && ((!d->tx_count && !tx_poll_batch(d)) ||
         tx_publish_due(d->tx_count + 1, slots & (slots - 1), more))))
        check_status(d);
    *notify = !failed && d->failed;
    int status = tx_status(d);
    if (status) return status;
    if (!d->tx_available) {
        /* IRQ and service normally harvest completions. At capacity, check
         * once before returning EAGAIN in case the device just made progress. */
        *notify = harvest(d);
        if (d->failed) return -KERNEL_EIO;
    }
    /* Claim completed slots for earlier accepted frames first. */
    if (d->tx_deferred_count && d->tx_available) flush_tx(d);
    if (!d->tx_available) {
        COST_ADD(NET_TX_NOSLOT, 1);
        return -KERNEL_EAGAIN;
    }
    return (int)tx_take_slot(d);
}
static void tx_publish(struct virtio_net_device *d, unsigned b, uint32_t size, int more)
{
    if (!d->tx_count && d->parallel_tx)
        __atomic_store_n(&d->poll_tail, tx_poll_batch(d), __ATOMIC_RELAXED);
    tx_queue_slot(d, b);
    d->statistics.tx_packets++; d->statistics.tx_bytes += size;
    /* Keep the first packets flowing in long batches and alongside senders
     * that are waiting for queue capacity. */
    if (tx_publish_due(d->tx_count, d->tx_available, more)) flush_tx(d);
}

void virtio_net_tx_flush(struct virtio_net_device *d)
{
    /* Every producer reserved its slots under state. A poll-owned tail
     * is flushed by service before the worker can sleep. A new batch
     * replaces this hint at its first admission under the same lock. */
    if (__atomic_load_n(&d->poll_tail, __ATOMIC_RELAXED)) return;
    int failed;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        if ((!d->tx_count && !(d->tx_deferred_count && d->tx_available)) ||
            d->tx_posted == tx_descriptor_mask(d) || d->failed ||
            d->stopping || !d->configured) return;
        if (tx_poll_batch(d)) return;
        /* This batch can reach the device long after its slots were reserved. */
        check_status(d);
        failed = d->failed;
        flush_tx(d);
    }
    if (failed) wake(d);
}

int virtio_net_send_copy(struct virtio_net_device *d, uint32_t size,
    int (*copy)(const void *, void *, uint32_t), const void *context, int more)
{
    if (!copy || size > 1514) return -KERNEL_EMSGSIZE;
    int slot, notify;
    char *buffer = 0;
    unsigned h = 0;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        slot = tx_slot(d, &notify, more, 1);
        if (slot >= 0) {
            d->tx_state[slot] = TX_FILLING;
            buffer = tx_data(d, (unsigned)slot);
            h = header(d);
        }
    }
    if (notify) wake(d);
    if (slot < 0) return slot;
    /* The slot stays off the DMA ring and pins its storage until this copier
     * publishes or cancels; a concurrent reset does not free that storage. */
    memset(buffer, 0, h);
    int copied = copy(context, buffer + h, size);
    int result;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        if (d->tx_state[slot] != TX_FILLING) __builtin_trap();
        check_status(d);
        result = copied ? tx_status(d) : -KERNEL_EIO;
        if (result) {
            tx_slot_return(d, (unsigned)slot);
        } else {
            uint16_t length = (uint16_t)(size + h);
            memcpy((char *)d->tx_memory + slot * VIRTIO_NET_BUFFER_SIZE, &length, 2);
            d->statistics.tx_copy_packets++;
            tx_publish(d, (unsigned)slot, size, more);
            result = (int)size;
        }
    }
    if (result < 0) wake(d);
    return result;
}
static int copy_data(const void *source, void *destination, uint32_t size)
{ memcpy(destination, source, size); return 1; }
int virtio_net_send_segments(struct virtio_net_device *d,
    const struct virtio_net_tx_segment *segments, unsigned count, void *owner, int more)
{
    if (d->transport.dma_isolated) return -KERNEL_ENOTSUP;
    if (!segments || count == 0U || count > VIRTIO_NET_TX_SEGMENTS) return -KERNEL_EMSGSIZE;
    uint64_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        if (segments[i].length == 0U) return -KERNEL_EMSGSIZE;
        total += segments[i].length;
    }
    if (total > 1514U) return -KERNEL_EMSGSIZE;
    int slot, notify;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        if (!(d->feature_low & (1U << 28))) return -KERNEL_ENOTSUP;
        if (tx_poll_batch(d)) more=1;
        slot = tx_slot(d, &notify, more, 0);
        if (slot >= 0) {
            unsigned b = (unsigned)slot;
            tx_fill_segments(d, b, segments, count, owner);
            d->statistics.tx_sg_packets++;
            tx_publish(d, b, (uint32_t)total, more);
        } else if (slot == -KERNEL_EAGAIN && owner &&
                   d->tx_deferred_count < VIRTIO_NET_TX_DEFERRED_SIZE &&
                   (d->tx_deferred_count || !d->tx_done_count)) {
            /* If there is no backlog, let the caller reclaim known
             * completions before holding more live packet references. */
            unsigned index = (d->tx_deferred_head + d->tx_deferred_count++) % VIRTIO_NET_TX_DEFERRED_SIZE;
            struct virtio_net_deferred_tx *queued = &d->tx_deferred[index];
            memcpy(queued->segments, segments, count * sizeof(*segments));
            queued->count = count;
            queued->owner = owner;
            if (d->tx_deferred_count > d->statistics.tx_deferred_peak)
                d->statistics.tx_deferred_peak = d->tx_deferred_count;
            d->statistics.tx_sg_packets++;
            d->statistics.tx_packets++;
            d->statistics.tx_bytes += total;
            slot = 0;
        }
    }
    if (notify) {
        COST_ADD(NET_TX_POST_WAKE, 1);
        wake(d);
    }
    return slot >= 0 ? 0 : slot;
}
static void *tx_detach_owner(struct virtio_net_device *d, unsigned b)
{
    void *owner=d->tx_owner[b];
    d->tx_owner[b]=0;
    tx_slot_return(d,b);
#if BOAROS_COST_DIAGNOSTICS
    note_tx_free(d,b,arch_time_read());
#endif
    return owner;
}

static unsigned tx_take_completed(struct virtio_net_device *d)
{
    unsigned b=d->tx_done[d->tx_done_head++ % VIRTIO_NET_BUFFERS];
    d->tx_done_count--;
    if (d->tx_state[b]!=TX_DONE || !d->tx_owner[b]) __builtin_trap();
    return b;
}

int virtio_net_tx_reclaim(struct virtio_net_device *d,
    void (*release)(void *const *owners, unsigned count))
{
    void *owners[8];
    unsigned count=0;
    int available, notify=0;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,&d->state);
        /* Entries already moved to tx_retired no longer hold a slot.
         * Leave those references to the worker. */
        if (!d->tx_available && !tx_status(d)) {
            /* A completion can arrive between failed admission and this
             * retry while the interrupt is masked for polling. */
            if (!d->tx_done_count && d->split[1].used->index != d->split[1].last_used)
                notify=harvest(d);
            if (!d->failed && !d->tx_available)
                while (d->tx_done_count && count<sizeof(owners)/sizeof(*owners))
                    owners[count++]=tx_detach_owner(d,tx_take_completed(d));
        }
        available=d->tx_available && !tx_status(d);
    }
    if (notify) wake(d);
    if (count) {
        COST_ADD(NET_TX_RETURN,count);
        COST_ADD(NET_TX_RETURN_BATCHES,1);
        release(owners,count);
    }
    return available;
}

unsigned virtio_net_tx_release(struct virtio_net_device *d,
    void (*release)(void *const *owners, unsigned count), int abandon)
{
    if (!d || !release) return 0;
    if (!abandon && !__atomic_load_n(&d->tx_retired_count, __ATOMIC_RELAXED) &&
        !__atomic_load_n(&d->tx_done_count, __ATOMIC_RELAXED))
        return 0;
    void *owners[VIRTIO_NET_BUFFERS + VIRTIO_NET_TX_RETIRE_SIZE + VIRTIO_NET_TX_DEFERRED_SIZE];
    unsigned released = 0;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        if (abandon && (!d->transport.quiescent || d->transport.started)) __builtin_trap();
        while (d->tx_retired_count) {
            unsigned i = d->tx_retired_head++ % VIRTIO_NET_TX_RETIRE_SIZE;
            owners[released++] = d->tx_retired[i];
            d->tx_retired[i] = 0;
            d->tx_retired_count--;
        }
        unsigned next = 0;
        while (abandon ? next < VIRTIO_NET_BUFFERS : d->tx_done_count != 0) {
            unsigned b;
            if (abandon) {
                b = next++;
                if (!d->tx_owner[b]) continue;
            } else b=tx_take_completed(d);
            /* 先归还槽位与capacity，再在IRQ外释放已摘下的独立owner。 */
            owners[released++]=tx_detach_owner(d,b);
        }
        if (abandon) {
            while (d->tx_deferred_count) {
                struct virtio_net_deferred_tx *queued =
                    &d->tx_deferred[d->tx_deferred_head++ % VIRTIO_NET_TX_DEFERRED_SIZE];
                owners[released++] = queued->owner;
                queued->owner = NULL;
                d->tx_deferred_count--;
            }
            d->tx_deferred_head = 0;
            d->tx_head = d->tx_count = d->tx_done_head = d->tx_done_count = 0;
            d->tx_retired_head = 0;
        }
    }
    if (released) {
        COST_ADD(NET_TX_RETURN, released);
        COST_ADD(NET_TX_RETURN_BATCHES, 1);
        release(owners, released);
    }
    return released;
}

int virtio_net_send(struct virtio_net_device *d, const void *data, uint32_t size)
{
    if (!data) return -KERNEL_EINVAL;
    return virtio_net_send_copy(d, size, copy_data, data, 0);
}
void virtio_net_begin_stop(struct virtio_net_device *d)
{
    KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
    d->stopping = 1;
}
int virtio_net_quiesce(struct virtio_net_device *d)
{
    if (!d || !d->transport.context) return 0;
    report_failure(d);
    KERNEL_IRQ_SCOPE(irq);
    int unregister;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        d->stopping = 1;
        if (reset_locked(d)) return -KERNEL_EIO;
        unregister = d->irq_registered;
        d->irq_registered = 0;
    }
    /* A remote completion may already be waiting for the device state lock. */
    if (unregister) d->transport.ops.unregister_irq(d->transport.context, d->irq_source, d);
    return 0;
}
int virtio_net_stop(struct virtio_net_device *d)
{
    if (!d || !d->transport.context) return 0;
    if (virtio_net_quiesce(d)) return -KERNEL_EIO;
    uint64_t queue_phys, rx_phys, tx_phys;
    struct virtio_transport transport;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &d->state);
        /* DMA stop does not revoke a CPU copy, RX lease or protocol reference. */
        if (d->loaned || d->tx_retired_count || d->tx_deferred_count) return -KERNEL_EBUSY;
        for (unsigned i = 0; i < VIRTIO_NET_RX_BUFFERS; i++)
            if (d->rx_state[i] == RX_CPU) return -KERNEL_EBUSY;
        for (unsigned i = 0; i < VIRTIO_NET_BUFFERS; i++)
            if (d->tx_state[i] == TX_FILLING || d->tx_owner[i]) return -KERNEL_EBUSY;
        queue_phys = d->queue_phys; rx_phys = d->rx_phys; tx_phys = d->tx_phys;
        transport = d->transport;
        d->queue_phys = d->rx_phys = d->tx_phys = 0;
        d->queues = d->rx_memory = d->tx_memory = 0;
        memset(d->split, 0, sizeof(d->split)); d->transport.context = 0;
    }
    if (transport.dma_isolated) {
        if (tx_phys) transport.ops.dma_unmap(transport.context, tx_phys, d->buffer_order);
        if (rx_phys) transport.ops.dma_unmap(transport.context, rx_phys, d->rx_buffer_order);
        if (queue_phys) transport.ops.dma_unmap(transport.context, queue_phys, d->queue_order);
    }
    if (queue_phys && physical_page_release_order(d->allocator, queue_phys, d->queue_order) != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    if (rx_phys && physical_page_release_order(d->allocator, rx_phys, d->rx_buffer_order) != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    if (tx_phys && physical_page_release_order(d->allocator, tx_phys, d->buffer_order) != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    return 0;
}
