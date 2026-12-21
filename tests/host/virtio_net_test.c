#include <arch/riscv/virtio_mmio_net.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/page.h>
#include <assert.h>
#include <arch/context.h>
_Thread_local uintptr_t network_host_irq = RISCV_SSTATUS_SIE;
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

extern void *calloc(size_t, size_t);
extern void free(void *);

/* Decode the device protocol without importing the driver's queue layout. */
enum {
    MMIO_MAGIC = 0x00, MMIO_VERSION = 0x04, MMIO_DEVICE_ID = 0x08,
    MMIO_DEVICE_FEATURES = 0x10, MMIO_DEVICE_FEATURES_SEL = 0x14,
    MMIO_DRIVER_FEATURES = 0x20, MMIO_DRIVER_FEATURES_SEL = 0x24,
    MMIO_GUEST_PAGE_SIZE = 0x28, MMIO_QUEUE_SEL = 0x30,
    MMIO_QUEUE_NUM_MAX = 0x34, MMIO_QUEUE_NUM = 0x38,
    MMIO_QUEUE_ALIGN = 0x3c, MMIO_QUEUE_PFN = 0x40,
    MMIO_QUEUE_READY = 0x44, MMIO_QUEUE_NOTIFY = 0x50,
    MMIO_INTERRUPT_STATUS = 0x60, MMIO_INTERRUPT_ACK = 0x64,
    MMIO_STATUS = 0x70, MMIO_QUEUE_DESC_LOW = 0x80,
    MMIO_QUEUE_DESC_HIGH = 0x84, MMIO_QUEUE_AVAIL_LOW = 0x90,
    MMIO_QUEUE_AVAIL_HIGH = 0x94, MMIO_QUEUE_USED_LOW = 0xa0,
    MMIO_QUEUE_USED_HIGH = 0xa4, MMIO_CONFIG = 0x100,
};
enum { FEATURE_MAC = 1U << 5, FEATURE_STATUS = 1U << 16, FEATURE_INDIRECT = 1U << 28 };
enum { DESC_NEXT = 1U, DESC_WRITE = 2U, DESC_INDIRECT = 4U };
enum { STATUS_FEATURES_OK = 8, STATUS_DRIVER_OK = 4, STATUS_DEVICE_NEEDS_RESET = 64 };

struct allocation { uint64_t phys; void *data; unsigned order; };
struct model_queue {
    uint32_t maximum, number, alignment, pfn, ready;
    uint64_t descriptor, available, used;
    uint16_t observed_available;
    uint16_t pending[256];
    unsigned pending_count, notifications;
};
struct wire_descriptor { uint64_t address; uint32_t length; uint16_t flags, next; };

static const unsigned char device_mac[6] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static struct physical_page_allocator allocator;
static struct allocation memory[8];
static struct model_queue queues[2];
static uint32_t regs[128], selected, low_features, high_features;
static uint32_t driver_features[2], guest_page_size;
static unsigned allocation_count, allocation_calls, live, allocation_fail;
static unsigned reset_calls, reject_reset_from, reject_features, reject_plic;
static unsigned status_reads;
static _Thread_local unsigned queue_wakes;
static uint64_t now, dma_base;
static void (*interrupt_fn)(void *);
static void *interrupt_owner;

static uint16_t read16(const void *data)
{
    const unsigned char *p = data;
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint32_t read32(const void *data)
{
    const unsigned char *p = data;
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t read64(const void *data)
{
    const unsigned char *p = data;
    return read32(p) | ((uint64_t)read32(p + 4) << 32);
}
static void write16(void *data, uint16_t value)
{
    unsigned char *p = data;
    p[0] = (unsigned char)value; p[1] = (unsigned char)(value >> 8);
}
static void write32(void *data, uint32_t value)
{
    unsigned char *p = data;
    for (unsigned i = 0; i < 4; i++) p[i] = (unsigned char)(value >> (8 * i));
}
static void *resolve(uint64_t p)
{
    for (unsigned i = 0; i < allocation_count; i++) {
        if (memory[i].data && p >= memory[i].phys &&
            p - memory[i].phys < ((uint64_t)BOAROS_PAGE_SIZE << memory[i].order))
            return (char *)memory[i].data + p - memory[i].phys;
    }
    assert(0); return 0;
}
/* 测试自有的 DMA 可见缓冲：不参与驱动分配计数（live/allocation_calls）。 */
static void *model_extra_memory(uint64_t *phys)
{
    unsigned i = allocation_count++;
    assert(i < 8);
    memory[i] = (struct allocation){dma_base + i * UINT64_C(0x100000), calloc(1, BOAROS_PAGE_SIZE), 0};
    assert(memory[i].data); *phys = memory[i].phys; return memory[i].data;
}
static void model_extra_free(uint64_t phys)
{
    for (unsigned i = 0; i < allocation_count; i++)
        if (memory[i].data && memory[i].phys == phys) { free(memory[i].data); memory[i].data = 0; return; }
    assert(0);
}
static void *released_owner[VIRTIO_NET_BUFFERS + VIRTIO_NET_TX_RETIRE_SIZE +
                            VIRTIO_NET_TX_DEFERRED_SIZE];
static unsigned released_count, release_batches;
static void collect_owner(void *const *owners, unsigned count)
{
    assert(arch_interrupt_is_enabled());
    assert(count && released_count + count <= sizeof(released_owner) / sizeof(released_owner[0]));
    release_batches++;
    for (unsigned i = 0; i < count; i++) released_owner[released_count++] = owners[i];
}
static struct wire_descriptor raw_descriptor(uint64_t table, unsigned id)
{
    const unsigned char *p = resolve(table + 16U * id);
    return (struct wire_descriptor){read64(p), read32(p + 8), read16(p + 12), read16(p + 14)};
}
static struct wire_descriptor descriptor(unsigned q, unsigned id)
{
    assert(q < 2 && id < queues[q].number);
    struct wire_descriptor result = raw_descriptor(queues[q].descriptor, id);
    if (result.flags & DESC_INDIRECT) {
        assert(q == 1 && !(result.flags & ~DESC_INDIRECT) && result.next == 0);
        assert(result.length && result.length % 16U == 0);
        (void)resolve(result.address + result.length - 1U);
        return result;
    }
    assert(!(result.flags & ~DESC_WRITE) && result.next == 0);
    assert((result.flags & DESC_WRITE) == (q == 0 ? DESC_WRITE : 0U));
    (void)resolve(result.address + result.length - 1U);
    return result;
}
static struct wire_descriptor table_entry(uint64_t table, unsigned index)
{
    struct wire_descriptor entry = raw_descriptor(table, index);
    (void)resolve(entry.address + entry.length - 1U);
    return entry;
}
static uint16_t available_index(unsigned q)
{ return read16((char *)resolve(queues[q].available) + 2); }
static uint16_t used_index(unsigned q)
{ return read16((char *)resolve(queues[q].used) + 2); }
static void observe_notification(unsigned q)
{
    assert(q < 2 && (regs[MMIO_STATUS / 4] & STATUS_DRIVER_OK));
    struct model_queue *queue = &queues[q];
    assert(queue->number && (queue->pfn || queue->ready));
    uint16_t index = available_index(q);
    unsigned count = (uint16_t)(index - queue->observed_available);
    assert(count <= queue->number - queue->pending_count);
    const unsigned char *a = resolve(queue->available);
    while (queue->observed_available != index) {
        unsigned id = read16(a + 4 + 2U * (queue->observed_available % queue->number));
        assert(id < queue->number);
        for (unsigned i = 0; i < queue->pending_count; i++) assert(queue->pending[i] != id);
        (void)descriptor(q, id);
        queue->pending[queue->pending_count++] = (uint16_t)id;
        queue->observed_available++;
    }
    queue->notifications++;
}
uint32_t virtio_mmio_read32(volatile void *context, unsigned offset)
{
    assert(context == (volatile void *)regs && offset < sizeof(regs) && !(offset & 3U));
    if (offset == MMIO_STATUS) status_reads++;
    struct model_queue *queue = &queues[selected];
    switch (offset) {
    case MMIO_DEVICE_FEATURES:
        if (!regs[MMIO_DEVICE_FEATURES_SEL / 4]) return low_features;
        return regs[MMIO_VERSION / 4] == 1 ? 0U : high_features;
    case MMIO_QUEUE_NUM_MAX: return queue->maximum;
    case MMIO_QUEUE_NUM: return queue->number;
    case MMIO_QUEUE_ALIGN: return queue->alignment;
    case MMIO_QUEUE_PFN: return queue->pfn;
    case MMIO_QUEUE_READY: return queue->ready;
    case MMIO_QUEUE_DESC_LOW: return (uint32_t)queue->descriptor;
    case MMIO_QUEUE_DESC_HIGH: return (uint32_t)(queue->descriptor >> 32);
    case MMIO_QUEUE_AVAIL_LOW: return (uint32_t)queue->available;
    case MMIO_QUEUE_AVAIL_HIGH: return (uint32_t)(queue->available >> 32);
    case MMIO_QUEUE_USED_LOW: return (uint32_t)queue->used;
    case MMIO_QUEUE_USED_HIGH: return (uint32_t)(queue->used >> 32);
    default: return regs[offset / 4];
    }
}
static void address_part(uint64_t *address, unsigned high, uint32_t value)
{
    if (high) *address = (*address & UINT32_MAX) | ((uint64_t)value << 32);
    else *address = (*address & UINT64_C(0xffffffff00000000)) | value;
}
void virtio_mmio_write32(volatile void *context, unsigned offset, uint32_t value)
{
    assert(context == (volatile void *)regs && offset < MMIO_CONFIG && !(offset & 3U));
    if (offset == MMIO_STATUS && value == 0) {
        reset_calls++;
        if (reject_reset_from && reset_calls >= reject_reset_from) return;
        for (unsigned q = 0; q < 2; q++) {
            uint32_t maximum = queues[q].maximum;
            memset(&queues[q], 0, sizeof(queues[q])); queues[q].maximum = maximum;
        }
        regs[MMIO_INTERRUPT_STATUS / 4] = 0;
    }
    if (offset == MMIO_STATUS && reject_features && (value & STATUS_FEATURES_OK))
        value &= ~STATUS_FEATURES_OK;
    if (offset == MMIO_INTERRUPT_ACK) {
        regs[MMIO_INTERRUPT_STATUS / 4] &= ~value; return;
    }
    regs[offset / 4] = value;
    if (offset == MMIO_QUEUE_SEL) { assert(value < 2); selected = value; }
    struct model_queue *queue = &queues[selected];
    switch (offset) {
    case MMIO_DEVICE_FEATURES_SEL: case MMIO_DRIVER_FEATURES_SEL: assert(value < 2); break;
    case MMIO_DRIVER_FEATURES: driver_features[regs[MMIO_DRIVER_FEATURES_SEL / 4]] = value; break;
    case MMIO_GUEST_PAGE_SIZE: guest_page_size = value; break;
    case MMIO_QUEUE_NUM:
        assert(value && value <= queue->maximum && !(value & (value - 1U)));
        queue->number = value; break;
    case MMIO_QUEUE_ALIGN: assert(value && !(value & (value - 1U))); queue->alignment = value; break;
    case MMIO_QUEUE_PFN:
        assert(regs[MMIO_VERSION / 4] == 1 && guest_page_size && queue->alignment);
        queue->pfn = value; queue->descriptor = (uint64_t)value * guest_page_size;
        queue->available = queue->descriptor + 16U * queue->number;
        queue->used = (queue->available + 4 + 2U * queue->number + queue->alignment - 1U) &
                      ~(uint64_t)(queue->alignment - 1U);
        break;
    case MMIO_QUEUE_READY: assert(regs[MMIO_VERSION / 4] == 2); queue->ready = value; break;
    case MMIO_QUEUE_DESC_LOW: address_part(&queue->descriptor, 0, value); break;
    case MMIO_QUEUE_DESC_HIGH: address_part(&queue->descriptor, 1, value); break;
    case MMIO_QUEUE_AVAIL_LOW: address_part(&queue->available, 0, value); break;
    case MMIO_QUEUE_AVAIL_HIGH: address_part(&queue->available, 1, value); break;
    case MMIO_QUEUE_USED_LOW: address_part(&queue->used, 0, value); break;
    case MMIO_QUEUE_USED_HIGH: address_part(&queue->used, 1, value); break;
    case MMIO_QUEUE_NOTIFY: observe_notification(value); break;
    default: break;
    }
}
uint64_t riscv_time_read(void) { return now; }
void kernel_cpu_flush_notifications(void) { assert(!kernel_cpu_current()->outbound); }
#if BOAROS_COST_DIAGNOSTICS
uint64_t kernel_cost_clock(void) { return now; }
struct kernel_cost_tag kernel_cost_capture(void) { return (struct kernel_cost_tag){0}; }
void kernel_cost_raw_lock(struct kernel_cost_tag tag, unsigned rank, uint64_t wait, uint64_t hold)
{ (void)tag; (void)rank; (void)wait; (void)hold; }
#endif
void kernel_wait_queue_init(struct kernel_wait_queue *q) { memset(q, 0, sizeof(*q)); }
enum kernel_scheduler_status kernel_wait_queue_wake_all(struct kernel_wait_queue *q)
{
    (void)q;
    assert(!kernel_cpu_current()->raw_locks && !arch_interrupt_is_enabled());
    queue_wakes++;
    return KERNEL_SCHEDULER_STATUS_OK;
}
int riscv_plic_register(uint32_t source, void (*fn)(void *), void *owner)
{
    assert(source == 7 && !interrupt_fn);
    if (reject_plic) return 0;
    interrupt_fn = fn; interrupt_owner = owner; return 1;
}
void riscv_plic_unregister(uint32_t source, void *owner)
{
    assert(source == 7 && interrupt_fn && owner == interrupt_owner);
    interrupt_fn = 0; interrupt_owner = 0;
}
static char console_text[16384]; static size_t console_length;
static int console_contains(const char *needle)
{
    size_t n = 0; while (needle[n]) n++;
    for (size_t i = 0; i + n <= console_length; i++) {
        size_t j = 0; while (j < n && console_text[i + j] == needle[j]) j++;
        if (j == n) return 1;
    }
    return 0;
}
void kernel_console_putc(char character)
{
    if (console_length + 1 < sizeof(console_text)) console_text[console_length++] = character;
    console_text[console_length] = 0;
}
enum physical_page_status physical_page_allocate_order(struct physical_page_allocator *a,
    uint32_t order, uint64_t *p)
{
    assert(a == &allocator);
    if (++allocation_calls == allocation_fail) return PHYSICAL_PAGE_STATUS_EMPTY;
    unsigned i = allocation_count++; assert(i < 8 && order <= 7);
    memory[i] = (struct allocation){dma_base + i * UINT64_C(0x100000),
                                    calloc(1, BOAROS_PAGE_SIZE << order), order};
    assert(memory[i].data); *p = memory[i].phys; live++; return PHYSICAL_PAGE_STATUS_OK;
}
enum physical_page_status physical_page_resolve(const struct physical_page_allocator *a,
    uint64_t p, void **out)
{ assert(a == &allocator); *out = resolve(p); return PHYSICAL_PAGE_STATUS_OK; }
enum physical_page_status physical_page_release_order(struct physical_page_allocator *a,
    uint64_t p, uint32_t order)
{
    assert(a == &allocator && regs[MMIO_STATUS / 4] == 0 && !interrupt_fn);
    assert(!queues[0].pfn && !queues[0].ready && !queues[1].pfn && !queues[1].ready);
    for (unsigned i = 0; i < allocation_count; i++) if (memory[i].phys == p) {
        assert(memory[i].data && memory[i].order == order);
        free(memory[i].data); memory[i].data = 0; live--; return PHYSICAL_PAGE_STATUS_OK;
    }
    assert(0); return PHYSICAL_PAGE_STATUS_INVALID;
}
static void setup(unsigned version)
{
    assert(!live && !interrupt_fn);
    memset(regs, 0, sizeof(regs)); memset(memory, 0, sizeof(memory));
    memset(queues, 0, sizeof(queues)); memset(driver_features, 0, sizeof(driver_features));
    selected = guest_page_size = allocation_count = allocation_calls = allocation_fail = 0;
    reset_calls = reject_reset_from = reject_features = reject_plic = 0;
    status_reads = 0;
    regs[MMIO_MAGIC / 4] = UINT32_C(0x74726976); regs[MMIO_VERSION / 4] = version;
    regs[MMIO_DEVICE_ID / 4] = 1; low_features = FEATURE_MAC | FEATURE_STATUS | FEATURE_INDIRECT; high_features = 1;
    memcpy((char *)regs + MMIO_CONFIG, device_mac, sizeof(device_mac));
    ((unsigned char *)regs)[MMIO_CONFIG + 6] = 1;
    for (unsigned q = 0; q < 2; q++) queues[q].maximum = 256;
    /* Modern queue addresses must exercise the high register banks as well. */
    dma_base = version == 1 ? UINT64_C(0x81000000) : UINT64_C(0x181000000);
    now = 100;
}
#if BOAROS_COST_DIAGNOSTICS
void kernel_cost_add(enum kernel_cost_metric metric, uint64_t value)
{
    (void)metric;
    (void)value;
}
#endif
static void start_with_tx_limit(unsigned version, struct riscv_virtio_mmio_net *d, unsigned maximum)
{
    setup(version); memset(d, 0, sizeof(*d));
    queues[1].maximum = maximum;
    assert(riscv_virtio_mmio_net_init(d, regs, sizeof(regs), &allocator, 100, 7) == 0);
    assert(live == 3 && d->link_up && !memcmp(d->mac, device_mac, sizeof(device_mac)));
    assert(driver_features[0] == (FEATURE_MAC | FEATURE_STATUS | (low_features & FEATURE_INDIRECT)));
    assert(driver_features[1] == (version == 2 ? 1U : 0U));
    assert(queues[0].pending_count == queues[0].number && queues[1].pending_count == 0);
}
static void start(unsigned version, struct riscv_virtio_mmio_net *d)
{ start_with_tx_limit(version, d, 256); }
static void stop(struct riscv_virtio_mmio_net *d)
{ assert(riscv_virtio_mmio_net_stop(d) == 0 && !live && !d->transport.context); }
static void trigger_interrupt(unsigned bits)
{
    assert(interrupt_fn); regs[MMIO_INTERRUPT_STATUS / 4] |= bits;
    interrupt_fn(interrupt_owner);
    assert(!regs[MMIO_INTERRUPT_STATUS / 4]);
}
static unsigned next_head(unsigned q)
{ assert(queues[q].pending_count); return queues[q].pending[0]; }
static void complete(unsigned q, unsigned id, unsigned length, int interrupt)
{
    struct model_queue *queue = &queues[q];
    for (unsigned i = 0; i < queue->pending_count; i++) if (queue->pending[i] == id) {
        for (unsigned j = i + 1; j < queue->pending_count; j++) queue->pending[j - 1] = queue->pending[j];
        queue->pending_count--; break;
    }
    unsigned char *p = resolve(queue->used); uint16_t index = read16(p + 2);
    unsigned char *entry = p + 4 + 8U * (index % queue->number);
    write32(entry, id); write32(entry + 4, length); write16(p + 2, (uint16_t)(index + 1U));
    if (interrupt) trigger_interrupt(1);
}
static unsigned prepare_rx(const void *payload, unsigned length, unsigned flags, unsigned gso)
{
    unsigned id = next_head(0); struct wire_descriptor desc = descriptor(0, id);
    unsigned h = regs[MMIO_VERSION / 4] == 1 ? 10 : 12;
    assert(length + h <= desc.length);
    unsigned char *p = resolve(desc.address); memset(p, 0, h);
    p[0] = (unsigned char)flags; p[1] = (unsigned char)gso;
    memcpy(p + h, payload, length); return id;
}
static void receive(const void *payload, unsigned length)
{
    unsigned id = prepare_rx(payload, length, 0, 0);
    complete(0, id, length + (regs[MMIO_VERSION / 4] == 1 ? 10 : 12), 1);
}
static void failed_owner(struct riscv_virtio_mmio_net *d)
{
    unsigned notifications = queues[0].notifications + queues[1].notifications;
    assert(riscv_virtio_mmio_net_service(d) == -KERNEL_EIO && live == 3);
    assert(d->statistics.errors == 1);
    assert(riscv_virtio_mmio_net_send(d, "x", 1) == -KERNEL_EIO);
    assert(queues[0].notifications + queues[1].notifications == notifications);
}
static void test_loan_budget(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d); struct riscv_net_frame frames[VIRTIO_NET_LOAN_LIMIT];
    for (unsigned i = 0; i < VIRTIO_NET_LOAN_LIMIT; i++) {
        receive("owned", 5); assert(riscv_virtio_mmio_net_receive(&d, &frames[i]) == 1);
        assert(frames[i].size == 5 && !memcmp(frames[i].data, "owned", 5));
        assert(!riscv_virtio_mmio_net_lend(&d, frames[i].buffer));
        assert(!riscv_virtio_mmio_net_service(&d));
    }
    assert(d.loaned == VIRTIO_NET_LOAN_LIMIT); receive("later", 5); struct riscv_net_frame frame;
    assert(riscv_virtio_mmio_net_receive(&d, &frame) == 1);
    assert(riscv_virtio_mmio_net_lend(&d, frame.buffer) == -KERNEL_EAGAIN);
    unsigned wakes = queue_wakes;
    assert(!virtio_net_release_quiet(&d, frame.buffer));
    assert(queue_wakes == wakes && d.loaned == VIRTIO_NET_LOAN_LIMIT);
    riscv_virtio_mmio_net_release(&d, frame.buffer);
    assert(queue_wakes == wakes + 1 && virtio_net_get_progress(&d).rx_refill_pending);
    for (unsigned i = 0; i < 2; i++) {
        assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && d.transport.context);
        for (unsigned j = 0; j < VIRTIO_NET_LOAN_LIMIT; j++) assert(!memcmp(frames[j].data, "owned", 5));
    }
    for (unsigned i = 0; i < VIRTIO_NET_LOAN_LIMIT; i++) riscv_virtio_mmio_net_release(&d, frames[i].buffer);
    stop(&d); printf("PASS: VirtIO-net v%u DMA loans survive reset, %u-loan budget and final owner release\n",
                     version, VIRTIO_NET_LOAN_LIMIT);
}
static void test_tx_copy_budget(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d); char input[64]; memset(input, 'x', sizeof(input));
    unsigned h = version == 1 ? 10 : 12;
    unsigned rx = prepare_rx("x", 1, 0, 0);
    complete(0, rx, h + 1, 0);
    assert(riscv_virtio_mmio_net_send(&d, input, sizeof(input)) == 64);
    assert(d.split[0].last_used == 0);
    assert(!riscv_virtio_mmio_net_service(&d));
    struct riscv_net_frame frame;
    assert(riscv_virtio_mmio_net_receive(&d, &frame) == 1 && frame.size == 1);
    unsigned wakes = queue_wakes;
    riscv_virtio_mmio_net_release(&d, frame.buffer);
    assert(queue_wakes == wakes);
    for (unsigned i = 1; i < 64; i++) assert(riscv_virtio_mmio_net_send(&d, input, sizeof(input)) == 64);
    assert(riscv_virtio_mmio_net_send(&d, input, sizeof(input)) == -KERNEL_EAGAIN);
    memset(input, 'z', sizeof(input));
    unsigned id = queues[1].pending[queues[1].pending_count - 1];
    assert(id == VIRTIO_NET_TX_QUEUE_SIZE - 1);
    struct wire_descriptor desc = descriptor(1, id);
    assert(desc.length == h + sizeof(input));
    assert(((char *)resolve(desc.address))[h] == 'x');
    complete(1, id, 0, 0);
    assert(riscv_virtio_mmio_net_send(&d, input, sizeof(input)) == 64);
    assert(d.tx_capacity_generation == 1);
#if BOAROS_COST_DIAGNOSTICS
    assert(d.statistics.tx_done_free_count == 1 && d.statistics.tx_done_free_ticks == 0 &&
           d.statistics.tx_done_free_max == 0 && !d.statistics.tx_latency_overflow);
#endif
    /* The next frame completes after failed admission, without an IRQ. */
    assert(virtio_net_send(&d, input, sizeof(input)) == -KERNEL_EAGAIN);
    complete(1, next_head(1), 0, 0);
    assert(virtio_net_tx_reclaim(&d, collect_owner) && d.tx_capacity_generation == 2);
    complete(1, 99, 0, 1); failed_owner(&d); stop(&d);
    printf("PASS: VirtIO-net v%u TX copies, 64-buffer budget and out-of-range used ID\n", version);
}
static void seed_ring(struct riscv_virtio_mmio_net *d, unsigned q, uint16_t consumed, uint16_t advertised)
{
    /* Public split-ring indices model long prior history; no private FIFO state is patched. */
    write16((char *)resolve(queues[q].used) + 2, consumed);
    write16((char *)resolve(queues[q].available) + 2, advertised);
    d->split[q].last_used = consumed; d->split[q].next_available = advertised;
    d->split[q].published_available = advertised;
    queues[q].observed_available = advertised;
    unsigned char *a = resolve(queues[q].available);
    for (unsigned i = 0; i < queues[q].pending_count; i++)
        write16(a + 4 + 2U * ((consumed + i) % queues[q].number), queues[q].pending[i]);
}
static void test_index_wrap(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned rx_size = queues[0].number;
    uint16_t rx_consumed = (uint16_t)(65530U - rx_size);
    seed_ring(&d, 0, rx_consumed, 65530U); seed_ring(&d, 1, 65530U, 65530U);
    unsigned packets = rx_size + 8U;
    for (unsigned i = 0; i < packets; i++) {
        unsigned char payload[4] = {'w', (unsigned char)i, 'r', 'p'};
        receive(payload, sizeof(payload)); struct riscv_net_frame frame;
        assert(riscv_virtio_mmio_net_receive(&d, &frame) == 1 && frame.size == sizeof(payload));
        assert(!memcmp(frame.data, payload, sizeof(payload)));
        riscv_virtio_mmio_net_release(&d, frame.buffer); assert(!riscv_virtio_mmio_net_service(&d));
        assert(riscv_virtio_mmio_net_send(&d, payload, sizeof(payload)) == 4);
        unsigned id = next_head(1); struct wire_descriptor desc = descriptor(1, id);
        assert(!memcmp((char *)resolve(desc.address) + (version == 1 ? 10 : 12), payload, sizeof(payload)));
        complete(1, id, 0, 1); assert(!riscv_virtio_mmio_net_service(&d));
    }
    uint16_t expected_rx_used = (uint16_t)(rx_consumed + packets);
    uint16_t expected_avail = (uint16_t)(65530U + packets);
    assert(used_index(0) == expected_rx_used && d.split[0].last_used == expected_rx_used &&
           available_index(0) == expected_avail && d.split[0].next_available == expected_avail);
    assert(used_index(1) == expected_avail && d.split[1].last_used == expected_avail &&
           available_index(1) == expected_avail && d.split[1].next_available == expected_avail);
    assert(d.statistics.rx_packets == packets && d.statistics.tx_packets == packets);
    assert(queues[0].pending_count == queues[0].number && queues[1].pending_count == 0);
    stop(&d); printf("PASS: VirtIO-net v%u RX/TX available and used indices cross 65535 to 0\n", version);
}
static void test_used_index(unsigned version, unsigned q, int backwards)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    if (q) assert(riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
    uint16_t index = backwards ? UINT16_MAX : (uint16_t)(queues[q].pending_count + 1U);
    unsigned wakes = queue_wakes;
    write16((char *)resolve(queues[q].used) + 2, index); trigger_interrupt(1);
    assert(queue_wakes == wakes + 1);
    failed_owner(&d);
    /* A later duplicate-ID failure must not hide a missing index-range guard. */
    assert(d.split[q].last_used == 0 && d.statistics.rx_packets == 0);
    stop(&d);
    printf("PASS: VirtIO-net v%u queue%u %s used-index rejected with live DMA owner\n", version, q, backwards ? "backwards" : "excess");
}
static void test_duplicate_id(unsigned version, unsigned q)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned length = 0;
    if (q) {
        assert(riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
        assert(riscv_virtio_mmio_net_send(&d, "y", 1) == 1);
    } else length = version == 1 ? 10 : 12;
    unsigned id = next_head(q);
    if (!q) (void)prepare_rx("", 0, 0, 0);
    complete(q, id, length, 0); complete(q, id, length, 1);
    failed_owner(&d); assert(q ? d.tx_posted != 0 : d.statistics.rx_packets == 1); stop(&d);
    printf("PASS: VirtIO-net v%u queue%u duplicate used ID rejected before second owner release\n", version, q);
}
static void test_rx_length(unsigned version, int oversized)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned id = prepare_rx("x", 1, 0, 0); struct wire_descriptor desc = descriptor(0, id);
    unsigned length = oversized ? desc.length + 1U : (version == 1 ? 9U : 11U);
    complete(0, id, length, 1); failed_owner(&d); struct riscv_net_frame frame;
    assert(riscv_virtio_mmio_net_receive(&d, &frame) == 0 && d.statistics.rx_packets == 0);
    stop(&d); printf("PASS: VirtIO-net v%u RX %s used length rejected before exposing data\n", version, oversized ? "oversized" : "short-header");
}
static unsigned test_rx_offload(unsigned version, unsigned flags, unsigned gso)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned id = prepare_rx("bad", 3, flags, gso);
    complete(0, id, (version == 1 ? 10 : 12) + 3, 1); struct riscv_net_frame frame;
    int accepted = riscv_virtio_mmio_net_receive(&d, &frame);
    if (accepted) {
        fprintf(stderr, "FAIL: VirtIO-net v%u unnegotiated RX flags=%u gso=%u delivered size=%u\n", version, flags, gso, frame.size);
        riscv_virtio_mmio_net_release(&d, frame.buffer);
    } else {
        failed_owner(&d); assert(d.statistics.rx_packets == 0);
        printf("PASS: VirtIO-net v%u unnegotiated RX flags=%u gso=%u rejected\n", version, flags, gso);
    }
    stop(&d); return accepted != 0;
}
static void test_tx_timeout(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned wakes = queue_wakes;
    uint64_t initial = virtio_net_watchdog_deadline(&d);
    assert(initial == 600);
    now = 120;
    assert(riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
    assert(queue_wakes == wakes);
    now = 140;
    assert(riscv_virtio_mmio_net_send(&d, "y", 1) == 1);
    unsigned middle = queues[1].pending[1];
    now = 160;
    assert(riscv_virtio_mmio_net_send(&d, "z", 1) == 1);
    now = initial;
    assert(!riscv_virtio_mmio_net_service(&d) && virtio_net_watchdog_deadline(&d) == 620);
    complete(1, middle, 0, 1);
    assert(virtio_net_watchdog_deadline(&d) == 620);
    assert(riscv_virtio_mmio_net_send(&d, "w", 1) == 1);
    assert(queues[1].pending[2] == middle);
    complete(1, next_head(1), 0, 1);
    assert(virtio_net_watchdog_deadline(&d) == 660);
    now = 659; assert(!riscv_virtio_mmio_net_service(&d) && live == 3);
    now = 660; failed_owner(&d); stop(&d);
    printf("PASS: VirtIO-net v%u oldest TX timeout after out-of-order completion and reuse\n", version);
}
static void test_interrupt_progress(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    unsigned wakes = queue_wakes;
    uint64_t interrupts = d.statistics.interrupts;
    /* A peer's shared INTx can enter with no ISR bits. A delayed ring
     * interrupt after harvest or an unchanged configuration is also idle. */
    for (unsigned i = 0; i < 1024; i++) trigger_interrupt(0);
    trigger_interrupt(1);
    trigger_interrupt(2);
    printf("VirtIO-net v%u idle IRQ callbacks=%llu worker wake calls=%u\n",
           version, (unsigned long long)(d.statistics.interrupts - interrupts),
           queue_wakes - wakes);
    assert(d.statistics.interrupts == interrupts + 1026 && queue_wakes == wakes &&
           !d.polling && !d.failed);

    /* MSI-X queue callbacks have no cause bits. With that status, the same
     * handler must still observe RX and TX DMA completions independently. */
    unsigned id = prepare_rx("hello", 5, 0, 0);
    complete(0, id, (version == 1 ? 10U : 12U) + 5U, 0);
    trigger_interrupt(0);
    assert(queue_wakes == ++wakes && d.polling);
    struct virtio_net_frame frame;
    assert(virtio_net_receive(&d, &frame) && frame.size == 5 &&
           !memcmp(frame.data, "hello", 5));
    virtio_net_release(&d, frame.buffer);
    assert(!virtio_net_service(&d));

    wakes = queue_wakes;
    assert(virtio_net_send(&d, "x", 1) == 1);
    complete(1, next_head(1), 0, 0);
    trigger_interrupt(0);
    assert(queue_wakes == wakes + 1 && d.tx_capacity_generation == 1);
    assert(!virtio_net_service(&d));
    stop(&d);
    printf("PASS: VirtIO-net v%u only wakes for RX/TX progress regardless of IRQ cause bits\n", version);
}

static void test_configuration_irq(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    assert(riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
    ((unsigned char *)regs)[MMIO_CONFIG + 6] = 0;
    unsigned reads=status_reads;
    complete(1, next_head(1), 0, 1);
    assert(d.link_up && d.tx_capacity_generation == 1 && status_reads == reads);
    unsigned wakes = queue_wakes;
    trigger_interrupt(2);
    assert(queue_wakes == wakes + 1 && !d.link_up &&
           riscv_virtio_mmio_net_send(&d, "x", 1) == -KERNEL_ENETDOWN);
    ((unsigned char *)regs)[MMIO_CONFIG + 6] = 1; trigger_interrupt(3);
    assert(queue_wakes == wakes + 2 && d.link_up &&
           riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
    complete(1, next_head(1), 0, 1); stop(&d);
    printf("PASS: VirtIO-net v%u MAC/config registers and link interrupt decoded independently\n", version);
}
static void test_negotiation_failure(unsigned version, unsigned which)
{
    struct riscv_virtio_mmio_net d = {0}; setup(version);
    int expected = -KERNEL_ENOTSUP; const char *name;
    if (which == 0) { low_features &= ~FEATURE_MAC; name = "missing MAC"; }
    else if (which == 1) { assert(version == 2); high_features = 0; name = "missing VERSION_1"; }
    else { assert(version == 2); reject_features = 1; expected = -KERNEL_EIO; name = "FEATURES_OK refusal"; }
    assert(riscv_virtio_mmio_net_init(&d, regs, sizeof(regs), &allocator, 100, 7) == expected);
    assert(!live && !d.transport.context && !interrupt_fn && allocation_calls == 0);
    printf("PASS: VirtIO-net v%u %s resets and leaves no published owner\n", version, name);
}
static void test_allocation_failure(unsigned version, unsigned nth, int reset_rejected)
{
    struct riscv_virtio_mmio_net d = {0}; setup(version); allocation_fail = nth;
    if (reset_rejected) reject_reset_from = 2;
    int expected = reset_rejected ? -KERNEL_EIO : -KERNEL_ENOMEM;
    assert(riscv_virtio_mmio_net_init(&d, regs, sizeof(regs), &allocator, 100, 7) == expected);
    assert(allocation_calls == nth);
    if (reset_rejected) {
        assert(live == nth - 1U && d.transport.context);
        uint64_t physical[3] = {d.queue_phys, d.rx_phys, d.tx_phys};
        void *data[3] = {d.queues, d.rx_memory, d.tx_memory};
        for (unsigned i = 0; i < 2; i++) {
            assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == nth - 1U && d.transport.context);
            assert(d.queue_phys == physical[0] && d.rx_phys == physical[1] && d.tx_phys == physical[2]);
            assert(d.queues == data[0] && d.rx_memory == data[1] && d.tx_memory == data[2]);
            for (unsigned j = 0; j < allocation_count; j++) assert(resolve(memory[j].phys) == memory[j].data);
        }
        reject_reset_from = 0; stop(&d);
    } else assert(!live && !d.transport.context && !interrupt_fn);
    printf("PASS: VirtIO-net v%u allocation%u failure %s\n", version, nth,
           reset_rejected ? "retains owner through two refused resets, releases after acknowledgement" : "rolls back after reset acknowledgement");
}
static void test_plic_failure(unsigned version, int reset_rejected)
{
    struct riscv_virtio_mmio_net d = {0}; setup(version); reject_plic = 1;
    if (reset_rejected) reject_reset_from = 2;
    assert(riscv_virtio_mmio_net_init(&d, regs, sizeof(regs), &allocator, 100, 7) == -KERNEL_EIO);
    assert(!interrupt_fn);
    if (reset_rejected) {
        assert(live == 3 && d.transport.context);
        assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == 3 && d.transport.context);
        reject_reset_from = 0; stop(&d);
    } else assert(!live && !d.transport.context);
    printf("PASS: VirtIO-net v%u PLIC registration failure %s\n", version,
           reset_rejected ? "retains DMA owner while reset refused" : "rolls back all DMA allocations");
}
static void test_reset_owner(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d); receive("borrow", 6); struct riscv_net_frame frame;
    assert(riscv_virtio_mmio_net_receive(&d, &frame) == 1 && !riscv_virtio_mmio_net_lend(&d, frame.buffer));
    reject_reset_from = reset_calls + 1;
    for (unsigned i = 0; i < 2; i++) {
        assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == 3 && d.transport.context && interrupt_fn);
        assert(!memcmp(frame.data, "borrow", 6));
    }
    reject_reset_from = 0;
    assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && d.transport.context && !interrupt_fn);
    assert(!memcmp(frame.data, "borrow", 6)); riscv_virtio_mmio_net_release(&d, frame.buffer); stop(&d);
    printf("PASS: VirtIO-net v%u repeated reset refusal and borrowed frame retain the same DMA owner\n", version);
}

static void test_rx_cpu_lease(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    receive("before-protocol-owner", 21);
    struct riscv_net_frame held;
    assert(riscv_virtio_mmio_net_receive(&d, &held) == 1);
    assert(!d.loaned && !memcmp(held.data, "before-protocol-owner", 21));
    /* receive 已摘下帧，但调用者尚未取得协议 owner 或转成 pbuf loan。 */
    for (unsigned i = 0; i < 80; i++) {
        receive("interrupt-progress", 18);
        struct riscv_net_frame other;
        assert(riscv_virtio_mmio_net_receive(&d, &other) == 1 && other.buffer != held.buffer);
        riscv_virtio_mmio_net_release(&d, other.buffer);
        assert(!riscv_virtio_mmio_net_service(&d));
        assert(!memcmp(held.data, "before-protocol-owner", 21));
    }
    reject_reset_from = reset_calls + 1;
    assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == 3 && interrupt_fn);
    assert(!memcmp(held.data, "before-protocol-owner", 21));
    reject_reset_from = 0;
    assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && !interrupt_fn);
    assert(!memcmp(held.data, "before-protocol-owner", 21));
    riscv_virtio_mmio_net_release(&d, held.buffer);
    stop(&d);
    printf("PASS: VirtIO-net v%u CPU RX lease survives IRQ/ring progress and refused/acknowledged stop before lend\n", version);
}

static unsigned test_device_needs_reset(unsigned entry)
{
    static const char *const names[] = {
        "config-IRQ", "service-without-IRQ", "send-without-IRQ", "poll-refill-without-IRQ"
    };
    struct riscv_virtio_mmio_net d; start(2, &d);
    if (entry == 3) receive("ready", 5);
    uint16_t advertised[2] = {available_index(0), available_index(1)};
    unsigned notifications = queues[0].notifications + queues[1].notifications;
    /* QEMU virtio_error publishes this modern status bit, then config IRQ. */
    regs[MMIO_STATUS / 4] |= STATUS_DEVICE_NEEDS_RESET;
    unsigned wakes = queue_wakes;
    if (entry == 0) trigger_interrupt(2);
    int irq_reported = entry != 0 || (d.failed == 1 && d.statistics.errors == 1 &&
                                      queue_wakes == wakes + 1);
    int result = entry == 3 ? virtio_net_poll_service(&d) :
        entry == 2 ? riscv_virtio_mmio_net_send(&d, "x", 1) :
        riscv_virtio_mmio_net_service(&d);
    int correct = result == -KERNEL_EIO && irq_reported &&
                  d.failed == 1 && d.statistics.errors == 1 && live == 3 &&
                  d.statistics.tx_packets == 0 &&
                  available_index(0) == advertised[0] && available_index(1) == advertised[1] &&
                  queues[0].notifications + queues[1].notifications == notifications;
    if (!correct) {
        fprintf(stderr, "FAIL: VirtIO-net v2 DEVICE_NEEDS_RESET entry=%s result=%d IRQ_reported=%d failed=%u errors=%llu tx_packets=%llu notifications_before=%u notifications_after=%u\n",
                names[entry], result, irq_reported, d.failed, (unsigned long long)d.statistics.errors,
                (unsigned long long)d.statistics.tx_packets, notifications,
                queues[0].notifications + queues[1].notifications);
    } else {
        failed_owner(&d);
        printf("PASS: VirtIO-net v2 DEVICE_NEEDS_RESET via %s fails once and publishes no descriptors\n", names[entry]);
    }
    stop(&d); return !correct;
}

static unsigned test_device_needs_reset_loan(void)
{
    struct riscv_virtio_mmio_net d; start(2, &d); receive("status-loan", 11);
    struct riscv_net_frame frame;
    assert(riscv_virtio_mmio_net_receive(&d, &frame) == 1 && !riscv_virtio_mmio_net_lend(&d, frame.buffer));
    assert(!riscv_virtio_mmio_net_service(&d));
    uint64_t physical[3] = {d.queue_phys, d.rx_phys, d.tx_phys};
    void *data[3] = {d.queues, d.rx_memory, d.tx_memory};
    unsigned notifications = queues[0].notifications + queues[1].notifications;
    regs[MMIO_STATUS / 4] |= STATUS_DEVICE_NEEDS_RESET; trigger_interrupt(2);
    int result = riscv_virtio_mmio_net_service(&d);
    int correct = result == -KERNEL_EIO && d.failed == 1 && d.statistics.errors == 1 &&
                  queues[0].notifications + queues[1].notifications == notifications;
    if (!correct)
        fprintf(stderr, "FAIL: VirtIO-net v2 DEVICE_NEEDS_RESET with loan result=%d failed=%u errors=%llu\n",
                result, d.failed, (unsigned long long)d.statistics.errors);
    reject_reset_from = reset_calls + 1;
    for (unsigned i = 0; i < 2; i++) {
        assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == 3 && d.transport.context);
        assert(d.queue_phys == physical[0] && d.rx_phys == physical[1] && d.tx_phys == physical[2]);
        assert(d.queues == data[0] && d.rx_memory == data[1] && d.tx_memory == data[2]);
        assert(d.loaned == 1 && !memcmp(frame.data, "status-loan", 11));
    }
    reject_reset_from = 0;
    assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && d.transport.context);
    assert(d.loaned == 1 && !memcmp(frame.data, "status-loan", 11));
    riscv_virtio_mmio_net_release(&d, frame.buffer); assert(!d.loaned); stop(&d);
    if (correct)
        puts("PASS: VirtIO-net v2 DEVICE_NEEDS_RESET and refused resets retain DMA owner until final loan return");
    return !correct;
}

static void test_device_needs_reset_flush(void)
{
    struct riscv_virtio_mmio_net d; start(2, &d);
    uint64_t phys;
    *(unsigned char *)model_extra_memory(&phys) = 'x';
    struct riscv_net_tx_segment segment = {phys, 1};
    int owner;
    assert(!virtio_net_send_segments(&d, &segment, 1, &owner, 1));
    assert(d.tx_count == 1 && !available_index(1));
    unsigned wakes=queue_wakes;
    regs[MMIO_STATUS / 4] |= STATUS_DEVICE_NEEDS_RESET;
    virtio_net_tx_flush(&d);
    assert(d.failed && d.tx_count == 1 && !available_index(1) && !queues[1].notifications);
    assert(queue_wakes == wakes + 1);
    assert(virtio_net_tx_release(&d, collect_owner, 0) == 0);
    assert(!virtio_net_quiesce(&d));
    released_count=0;
    assert(virtio_net_tx_release(&d, collect_owner, 1) == 1 && released_owner[0] == &owner);
    model_extra_free(phys); stop(&d);
    puts("PASS: VirtIO-net v2 reset ahead of a deferred flush leaves descriptors unpublished");
}

static void test_poll_tail_reset(void)
{
    struct virtio_net_device d;
    start(2,&d);
    d.parallel_tx=1;
    uint64_t phys;
    *(unsigned char *)model_extra_memory(&phys)='x';
    struct virtio_net_tx_segment segment={phys,1};
    unsigned owners[2];
    assert(!virtio_net_poll_service(&d));
    assert(!virtio_net_send_segments(&d,&segment,1,&owners[0],0));
    unsigned reads=status_reads;
    assert(!virtio_net_send_segments(&d,&segment,1,&owners[1],0));
    virtio_net_tx_flush(&d);
    assert(status_reads==reads && d.tx_count==1 && available_index(1)==1);
    regs[MMIO_STATUS/4]|=STATUS_DEVICE_NEEDS_RESET;
    assert(virtio_net_service(&d)==-KERNEL_EIO);
    assert(d.failed && available_index(1)==1 && d.tx_count==1);
    assert(!virtio_net_tx_release(&d,collect_owner,0));
    assert(!virtio_net_quiesce(&d));
    released_count=0;
    assert(virtio_net_tx_release(&d,collect_owner,1)==2);
    assert(released_owner[0]==&owners[0] && released_owner[1]==&owners[1]);
    model_extra_free(phys);
    stop(&d);
    puts("PASS: polling tail stays unpublished on device reset, both owners return after quiescence");
}

static void test_device_needs_reset_batch_publish(void)
{
    struct riscv_virtio_mmio_net d;
    start(2, &d);
    uint64_t phys;
    *(unsigned char *)model_extra_memory(&phys) = 'x';
    struct riscv_net_tx_segment segment = {phys, 1};
    int owners[3];
    unsigned reads = status_reads;
    assert(!virtio_net_send_segments(&d, &segment, 1, &owners[0], 1));
    assert(!virtio_net_send_segments(&d, &segment, 1, &owners[1], 1));
    assert(status_reads == reads + 1 && d.tx_count == 2 && !available_index(1));
    regs[MMIO_STATUS / 4] |= STATUS_DEVICE_NEEDS_RESET;
    assert(virtio_net_send_segments(&d, &segment, 1, &owners[2], 0) == -KERNEL_EIO);
    assert(status_reads == reads + 2 && d.failed && d.tx_count == 2 && !available_index(1));
    assert(!virtio_net_quiesce(&d));
    released_count = 0;
    assert(virtio_net_tx_release(&d, collect_owner, 1) == 2);
    assert(released_owner[0] == &owners[0] && released_owner[1] == &owners[1]);
    model_extra_free(phys);
    stop(&d);
    puts("PASS: VirtIO-net reads status at TX batch boundaries and rejects publication after reset");
}

static void test_legacy_reserved_status(void)
{
    struct riscv_virtio_mmio_net d; start(1, &d);
    regs[MMIO_STATUS / 4] |= STATUS_DEVICE_NEEDS_RESET; trigger_interrupt(2);
    assert(!riscv_virtio_mmio_net_service(&d) && !d.failed && !d.statistics.errors);
    assert(riscv_virtio_mmio_net_send(&d, "x", 1) == 1);
    complete(1, next_head(1), 0, 1); stop(&d);
    puts("PASS: VirtIO-net v1 reserved status bit does not imply unnegotiated modern reset semantics");
}
static void test_failure_slot_dump(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    console_length = 0; console_text[0] = 0;
    /* 两个在借 RX、一个在途 TX，再以越界 used id 触发失败快照。 */
    struct riscv_net_frame frames[2];
    receive("ab", 2); assert(riscv_virtio_mmio_net_receive(&d, &frames[0]) == 1);
    receive("cd", 2); assert(riscv_virtio_mmio_net_receive(&d, &frames[1]) == 1);
    assert(!riscv_virtio_mmio_net_lend(&d, frames[0].buffer));
    assert(!riscv_virtio_mmio_net_lend(&d, frames[1].buffer));
    assert(riscv_virtio_mmio_net_send(&d, "xyz", 3) == 3);
    complete(1, 99, 0, 1);
    assert(riscv_virtio_mmio_net_service(&d) == -KERNEL_EIO);
    assert(console_contains("VirtIO-net failed reason=head-owner") != 0);
    assert(console_contains("VirtIO-net slots version=") != 0);
    /* diagnostic_hex 固定输出 16 位十六进制，槽快照断言按同一格式。 */
    assert(console_contains("loaned=0x0000000000000002") != 0 &&
           console_contains("pending=0x0000000000000000") != 0 &&
           console_contains("done=0x0000000000000000") != 0);
    assert(console_contains("VirtIO-net rx buffer=0x0000000000000000"
                            " state=0x0000000000000004") != 0);
    assert(console_contains("VirtIO-net tx buffer=0x") != 0 &&
           console_contains("owner=0x0000000000000000") != 0);
    riscv_virtio_mmio_net_release(&d, frames[0].buffer);
    riscv_virtio_mmio_net_release(&d, frames[1].buffer);
    stop(&d);
    printf("PASS: VirtIO-net v%u failure keeps a device/queue/slot snapshot\n", version);
}

static void test_tx_segments(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    uint64_t phys[2]; unsigned char *data[2] = {model_extra_memory(&phys[0]), model_extra_memory(&phys[1])};
    memset(data[0], 'a', 64); memset(data[1], 'b', 37);
    struct riscv_net_tx_segment segments[2] = {{phys[0], 64}, {phys[1], 37}};
    int owner = 42; released_count = 0;
    assert(riscv_virtio_mmio_net_send_segments(&d, segments, 2, &owner, 0) == 0);
    assert(d.statistics.tx_sg_packets == 1 && d.statistics.tx_copy_packets == 0);
    unsigned id = next_head(1); struct wire_descriptor desc = descriptor(1, id);
    assert(desc.flags == DESC_INDIRECT && desc.length == 3U * 16U);
    unsigned h = version == 1 ? 10 : 12;
    struct wire_descriptor header = table_entry(desc.address, 0);
    struct wire_descriptor first = table_entry(desc.address, 1);
    struct wire_descriptor second = table_entry(desc.address, 2);
    assert(header.flags == DESC_NEXT && header.next == 1 && header.length == h);
    assert(first.flags == DESC_NEXT && first.next == 2 && first.length == 64 &&
           !memcmp(resolve(first.address), data[0], 64));
    assert(second.flags == 0 && second.length == 37 && !memcmp(resolve(second.address), data[1], 37));
    complete(1, id, 0, 1); assert(!riscv_virtio_mmio_net_service(&d));
    assert(d.tx_capacity_generation == 1 && virtio_net_get_progress(&d).tx_done_count == 1);
    assert(d.tx_owner[0] == NULL && released_count == 0);
    now += 7;
    assert(riscv_virtio_mmio_net_tx_release(&d, collect_owner, 0) == 1 && d.tx_capacity_generation == 1);
    assert(released_count == 1 && released_owner[0] == &owner);
    assert(riscv_virtio_mmio_net_tx_release(&d, collect_owner, 0) == 0 && d.tx_capacity_generation == 1);
    assert(released_count == 1);
#if BOAROS_COST_DIAGNOSTICS
    assert(d.statistics.tx_done_free_count == 1 && d.statistics.tx_done_free_ticks == 0 &&
           d.statistics.tx_done_free_max == 0 && d.statistics.tx_free_post_count == 0);
#endif
    /* abandon 释放仍持有的在途 owner 且不重复释放。 */
    now += 11;
    assert(riscv_virtio_mmio_net_send_segments(&d, segments, 1, &owner, 0) == 0);
#if BOAROS_COST_DIAGNOSTICS
    assert(d.statistics.tx_free_post_count == 1 && d.statistics.tx_free_post_ticks == 18 &&
           d.statistics.tx_free_post_max == 18);
#endif
    reject_reset_from = reset_calls + 1;
    assert(virtio_net_quiesce(&d) == -KERNEL_EIO);
    assert(released_count == 1 && d.tx_owner[0] == &owner);
    reject_reset_from = 0;
    assert(virtio_net_quiesce(&d) == 0);
    riscv_virtio_mmio_net_tx_release(&d, collect_owner, 1);
    assert(released_count == 2);
    riscv_virtio_mmio_net_tx_release(&d, collect_owner, 1);
    assert(released_count == 2);
    stop(&d); model_extra_free(phys[0]); model_extra_free(phys[1]);
#if BOAROS_COST_DIAGNOSTICS
    assert(d.statistics.tx_done_free_count == 1 && !d.statistics.tx_latency_overflow);
#endif
    printf("PASS: VirtIO-net v%u TX segments post an indirect table and release owners once\n", version);
}

static void test_tx_segments_unsupported(unsigned version)
{
    setup(version); low_features = FEATURE_MAC | FEATURE_STATUS;
    struct riscv_virtio_mmio_net d; memset(&d, 0, sizeof(d));
    assert(riscv_virtio_mmio_net_init(&d, regs, sizeof(regs), &allocator, 100, 7) == 0);
    struct riscv_net_tx_segment segment = {UINT64_C(0x81000000), 16};
    assert(riscv_virtio_mmio_net_send_segments(&d, &segment, 1, 0, 0) == -KERNEL_ENOTSUP);
    stop(&d);
    printf("PASS: VirtIO-net v%u TX segments require the negotiated indirect feature\n", version);
}

static void test_tx_retirement_pressure(unsigned version)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    uint64_t phys;
    *(unsigned char *)model_extra_memory(&phys) = 'p';
    struct riscv_net_tx_segment segment = {phys, 1};
    enum { COUNT = VIRTIO_NET_TX_RETIRE_SIZE + VIRTIO_NET_BUFFERS };
    unsigned owners[COUNT];
    for (unsigned i = 0; i < COUNT; i++) {
        owners[i] = i;
        assert(!riscv_virtio_mmio_net_send_segments(&d, &segment, 1, &owners[i], 0));
        complete(1, next_head(1), 0, 1);
    }
    assert(d.tx_capacity_generation == VIRTIO_NET_TX_RETIRE_SIZE);
    assert(d.tx_retired_count == VIRTIO_NET_TX_RETIRE_SIZE && d.tx_done_count == VIRTIO_NET_BUFFERS);
    assert(virtio_net_get_progress(&d).tx_done_count == COUNT);
    assert(virtio_net_send(&d,"x",1)==-KERNEL_EAGAIN);
    assert(virtio_net_send_segments(&d, &segment, 1, &owners[0], 0)==-KERNEL_EAGAIN);
    assert(!d.tx_deferred_count);
    released_count = release_batches = 0;
    assert(virtio_net_tx_reclaim(&d, collect_owner));
    assert(released_count==8 && release_batches==1 && d.tx_capacity_generation==VIRTIO_NET_TX_RETIRE_SIZE+8);
    for (unsigned i=0;i<8;i++) assert(released_owner[i]==&owners[VIRTIO_NET_TX_RETIRE_SIZE+i]);
    assert(virtio_net_tx_reclaim(&d, collect_owner) && released_count==8);
    /* Reset must retain the old references, including those no longer
     * attached to a descriptor slot. */
    assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY);
    released_count = release_batches = 0;
    assert(riscv_virtio_mmio_net_tx_release(&d, collect_owner, 0) == COUNT-8);
    assert(released_count == COUNT-8 && release_batches == 1 && d.tx_capacity_generation == COUNT);
    for (unsigned i=0;i<VIRTIO_NET_TX_RETIRE_SIZE;i++) assert(released_owner[i]==&owners[i]);
    for (unsigned i=VIRTIO_NET_TX_RETIRE_SIZE;i<COUNT-8;i++) assert(released_owner[i]==&owners[i+8]);
    assert(!riscv_virtio_mmio_net_tx_release(&d, collect_owner, 1));
    stop(&d);
    model_extra_free(phys);
    printf("PASS: VirtIO-net v%u reuses completed slots with bounded callback backlog\n", version);
}

static void test_tx_deferred(unsigned version, unsigned tx_size)
{
    struct riscv_virtio_mmio_net d;
    start_with_tx_limit(version, &d, tx_size);
    enum { COUNT = VIRTIO_NET_BUFFERS + VIRTIO_NET_TX_DEFERRED_SIZE };
    uint64_t phys;
    unsigned char *bytes = model_extra_memory(&phys);
    for (unsigned i = 0; i < COUNT; i++) {
        bytes[i] = (unsigned char)i;
        struct riscv_net_tx_segment segment = {phys+i, 1};
        assert(!virtio_net_send_segments(&d, &segment, 1, bytes+i, 0));
    }
    assert(queues[1].pending_count == tx_size);
    assert(d.tx_count == VIRTIO_NET_BUFFERS - tx_size && d.tx_deferred_count == VIRTIO_NET_TX_DEFERRED_SIZE);
    assert(d.statistics.tx_packets == COUNT && d.statistics.tx_sg_packets == COUNT);
    struct riscv_net_tx_segment overflow = {phys, 1};
    assert(virtio_net_send_segments(&d, &overflow, 1, bytes, 0) == -KERNEL_EAGAIN);
    assert(virtio_net_send(&d, "x", 1) == -KERNEL_EAGAIN);

    complete(1, next_head(1), 0, 0);
    assert(!virtio_net_service(&d));
    assert(queues[1].pending_count == tx_size && d.tx_deferred_count == VIRTIO_NET_TX_DEFERRED_SIZE - 1);
    unsigned last = queues[1].pending[tx_size - 1];
    struct wire_descriptor desc = descriptor(1, last);
    assert(desc.flags == 4 && resolve(desc.address));
    assert(read64((char *)resolve(desc.address) + 16) == phys+tx_size);
    assert(d.statistics.tx_packets == COUNT && d.statistics.tx_sg_packets == COUNT);
    assert(d.statistics.tx_deferred_peak == VIRTIO_NET_TX_DEFERRED_SIZE);

    complete(1, next_head(1), 0, 0);
    struct riscv_net_tx_segment following = {phys+COUNT, 1};
    bytes[COUNT] = COUNT;
    assert(!virtio_net_send_segments(&d, &following, 1, bytes+COUNT, 0));
    assert(queues[1].pending_count == tx_size && d.tx_deferred_count == VIRTIO_NET_TX_DEFERRED_SIZE - 1);
    desc = descriptor(1, queues[1].pending[tx_size - 1]);
    assert(read64((char *)resolve(desc.address) + 16) == phys+tx_size+1);

    assert(virtio_net_stop(&d) == -KERNEL_EBUSY);
    released_count = release_batches = 0;
    assert(virtio_net_tx_release(&d, collect_owner, 1) == COUNT+1 && release_batches == 1);
    unsigned seen[COUNT+1] = {0};
    for (unsigned i = 0; i < released_count; i++) {
        ptrdiff_t offset = (unsigned char *)released_owner[i] - bytes;
        assert(offset >= 0 && offset <= COUNT && !seen[offset]++);
    }
    assert(!virtio_net_tx_release(&d, collect_owner, 1));
    stop(&d);
    model_extra_free(phys);
    printf("PASS: VirtIO-net v%u %u-deep TX preserves deferred FIFO and returns all owners on reset\n",
           version, tx_size);
}

struct tx_release_probe {
    struct riscv_virtio_mmio_net *device;
    struct riscv_net_tx_segment segment;
    unsigned owner[3], returned[3], abandon;
};
static struct tx_release_probe *active_release_probe;

static void reenter_tx_release(void *const *owners, unsigned count);

static void reenter_tx_owner(void *owner)
{
    struct tx_release_probe *probe = active_release_probe;
    struct riscv_virtio_mmio_net *d = probe->device;
    assert(arch_interrupt_is_enabled());
    unsigned which;
    for (which = 0; which < 3 && owner != &probe->owner[which]; which++) {}
    assert(which < 3 && !probe->returned[which]++);
    /* 回调开始前，整批旧 owner 已从设备状态摘除，而非仅摘当前这一项。 */
    for (unsigned b = 0; b < VIRTIO_NET_BUFFERS; b++) {
        assert(d->tx_owner[b] != &probe->owner[0] && d->tx_owner[b] != &probe->owner[1]);
    }
    if (!which) {
        assert(d->tx_capacity_generation == 2);
        assert(!riscv_virtio_mmio_net_tx_release(d, reenter_tx_release, probe->abandon));
        if (!probe->abandon) {
            assert(!riscv_virtio_mmio_net_send_segments(d, &probe->segment, 1, &probe->owner[2], 0));
            complete(1, next_head(1), 0, 1);
            assert(riscv_virtio_mmio_net_tx_release(d, reenter_tx_release, 0) == 1);
        }
    }
}

static void reenter_tx_release(void *const *owners, unsigned count)
{
    for (unsigned i = 0; i < count; i++) reenter_tx_owner(owners[i]);
}

static void test_tx_release_reentry(unsigned version, unsigned abandon)
{
    struct riscv_virtio_mmio_net d; start(version, &d);
    uint64_t phys;
    unsigned char *data = model_extra_memory(&phys);
    memset(data, 'r', 64);
    struct tx_release_probe probe = {.device = &d, .segment = {phys, 64}, .abandon = abandon};
    active_release_probe = &probe;
    for (unsigned i = 0; i < 2; i++)
        assert(!riscv_virtio_mmio_net_send_segments(&d, &probe.segment, 1, &probe.owner[i], 0));
    if (abandon) {
        reject_reset_from = reset_calls + 1;
        for (unsigned i = 0; i < 2; i++) {
            assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EIO && live == 3 && interrupt_fn);
            assert(!probe.returned[0] && !probe.returned[1] && !d.tx_capacity_generation);
            assert(!memcmp(data, "rrrr", 4) && queues[1].pending_count == 2);
        }
        reject_reset_from = 0;
        assert(riscv_virtio_mmio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && !interrupt_fn);
    } else {
        for (unsigned i = 0; i < 2; i++) complete(1, next_head(1), 0, 1);
    }
    assert(riscv_virtio_mmio_net_tx_release(&d, reenter_tx_release, abandon) == 2);
    assert(probe.returned[0] == 1 && probe.returned[1] == 1 && probe.returned[2] == !abandon);
    assert(d.tx_capacity_generation == (abandon ? 2U : 3U));
    assert(!riscv_virtio_mmio_net_tx_release(&d, reenter_tx_release, abandon));
    stop(&d); model_extra_free(phys); active_release_probe = NULL;
    printf("PASS: VirtIO-net v%u %s TX callbacks run IRQ-on after whole-batch detach, permit reentry, and return each owner once\n",
           version, abandon ? "reset-abandon" : "completed");
}

static void test_batch_notify(unsigned version, unsigned tx_size)
{
    struct riscv_virtio_mmio_net d; start_with_tx_limit(version,&d,tx_size);
    assert(queues[0].number == VIRTIO_NET_RX_QUEUE_SIZE && queues[1].number == tx_size);
    assert(queues[0].notifications==1 && !queues[1].notifications);
    unsigned rx_before=queues[0].notifications;
    for(unsigned i=0;i<8;i++) {
        unsigned id=prepare_rx("batch",5,0,0);
        complete(0,id,(version==1?10:12)+5,0);
    }
    assert(!virtio_net_service(&d));
    assert(queues[0].notifications==rx_before+1);
    uint64_t phys;
    unsigned char *data = model_extra_memory(&phys);
    *data = 'q';
    struct riscv_net_tx_segment seg = {phys, 1};
    unsigned owner[2] = {1, 2};
    assert(!virtio_net_send_segments(&d, &seg, 1, &owner[0], 1));
    assert(!virtio_net_send_segments(&d, &seg, 1, &owner[1], 1));
    assert(d.tx_count == 2 && !queues[1].pending_count && !queues[1].notifications);
    virtio_net_tx_flush(&d);
    assert(!d.tx_count && queues[1].pending_count == 2 && queues[1].notifications == 1);
    for (unsigned i = 0; i < 2; i++) complete(1, next_head(1), 0, 0);
    assert(!virtio_net_service(&d));
    released_count = 0;
    assert(virtio_net_tx_release(&d, collect_owner, 0) == 2);
    assert(released_owner[0] == &owner[0] && released_owner[1] == &owner[1]);

    /* A lone producer ends its own batches even while polling. */
    assert(!virtio_net_poll_service(&d));
    for (unsigned i=0;i<2;i++) assert(!virtio_net_send_segments(&d,&seg,1,&owner[i],0));
    assert(!d.tx_count && queues[1].pending_count==2);
    for (unsigned i=0;i<2;i++) complete(1,next_head(1),0,0);
    assert(!virtio_net_service(&d));
    released_count=0;
    assert(virtio_net_tx_release(&d,collect_owner,0)==2);

    /* Two producers end their batches independently. An active poller
     * delivers the tail before sleeping even if no new packet arrives. */
    d.parallel_tx=1;
    assert(!virtio_net_poll_service(&d));
    assert(!virtio_net_send_segments(&d,&seg,1,&owner[0],0));
    assert(!virtio_net_send_segments(&d,&seg,1,&owner[1],0));
    virtio_net_tx_flush(&d);
    assert(d.tx_count==1 && queues[1].pending_count==1);
    assert(!virtio_net_service(&d) && !d.polling);
    assert(!d.tx_count && queues[1].pending_count==2);
    for (unsigned i=0; i<2; i++) complete(1,next_head(1),0,0);
    assert(!virtio_net_service(&d));
    released_count=0;
    assert(virtio_net_tx_release(&d,collect_owner,0)==2);
    assert(released_owner[0]==&owner[0] && released_owner[1]==&owner[1]);
    model_extra_free(phys);
    for(unsigned i=0;i<64;i++) assert(virtio_net_send(&d,"x",1)==1);
    unsigned pending = VIRTIO_NET_BUFFERS - tx_size;
    assert(d.tx_count==pending && queues[1].pending_count==tx_size);
    unsigned tx_before=queues[1].notifications;
    for(unsigned i=0;i<8;i++) complete(1,next_head(1),0,0);
    assert(!virtio_net_service(&d));
    unsigned posted = pending < 8 ? pending : 8;
    assert(d.tx_count==pending-posted && queues[1].pending_count==tx_size-8+posted &&
           queues[1].notifications==tx_before+(posted!=0));
    rx_before=queues[0].notifications;tx_before=queues[1].notifications;
    assert(!virtio_net_service(&d));
    assert(queues[0].notifications==rx_before && queues[1].notifications==tx_before);
    stop(&d);
    printf("PASS: VirtIO-net v%u RX/TX batch notifies once, partial full batch publishes, empty batch silent\n",version);
}

static void test_receive_batch(unsigned version)
{
    struct riscv_virtio_mmio_net d;
    start(version, &d);
    /* Cross both FIFO wrap points with alternating individual and batch loans. */
    for (unsigned pass = 0; pass < VIRTIO_NET_RX_BUFFERS/24+2; pass++) {
        assert(!virtio_net_poll_service(&d));
        for (unsigned i = 0; i < 24; i++) {
            unsigned char value = (unsigned char)(pass * 24 + i);
            unsigned id = prepare_rx(&value, 1, 0, 0);
            complete(0, id, (version == 1 ? 10 : 12) + 1, 0);
        }
        for (unsigned i = 0; i < 24; i += 7) {
            struct virtio_net_frame frames[7];
            unsigned count = pass%2 ? virtio_net_receive_batch_lend(&d,frames,7) :
                                      virtio_net_receive_batch(&d,frames,7);
            assert(count == (24 - i < 7 ? 24 - i : 7));
            assert(virtio_net_loan_count(&d)==(pass%2 ? count : 0));
            for (unsigned j = 0; j < count; j++) {
                assert(frames[j].size == 1 &&
                       *(unsigned char *)frames[j].data == (unsigned char)(pass*24+i+j));
                assert(frames[j].more_ready == (i + j + 1 < 24));
                assert(frames[j].lent==pass%2);
                if (frames[j].lent) {
                    assert(virtio_net_release_quiet(&d,frames[j].buffer));
                    assert(virtio_net_loan_count(&d)==count-j-1);
                    continue;
                }
                /* Reset, lend and release see each batch item as its own
                 * CPU lease until the corresponding ownership transfer. */
                assert(!virtio_net_lend(&d, frames[j].buffer));
                assert(virtio_net_loan_count(&d) == 1);
                virtio_net_release(&d, frames[j].buffer);
            }
        }
        assert(!virtio_net_service(&d));
    }
    stop(&d);
    printf("PASS: VirtIO-net v%u receives bounded FIFO batches with separate leases\n", version);
}

static void test_poll_reenable(unsigned version)
{
    struct riscv_virtio_mmio_net d;
    start(version, &d);
    assert(!virtio_net_poll_service(&d) && !virtio_net_get_progress(&d).ready_count);
    assert(d.split[0].available->flags == VIRTIO_AVAIL_NO_INTERRUPT &&
           d.split[1].available->flags == VIRTIO_AVAIL_NO_INTERRUPT);

    /* Device completes without an interrupt while software owns the poll
     * turn. Re-arming must discover it before the worker prepares to wait. */
    unsigned id = prepare_rx("poll", 4, 0, 0);
    complete(0, id, (version == 1 ? 10 : 12) + 4, 0);
    assert(!virtio_net_get_progress(&d).ready_count);
    assert(!virtio_net_service(&d));
    assert(!d.split[0].available->flags && !d.split[1].available->flags);
    struct virtio_net_frame frame;
    assert(virtio_net_receive(&d, &frame) && frame.size == 4 && !memcmp(frame.data, "poll", 4));
    /* A plain IPv4 UDP header occupies 42 bytes of an Ethernet frame. */
    assert(!(((uintptr_t)frame.data+42U)&7U));
    virtio_net_release(&d, frame.buffer);
    stop(&d);
    printf("PASS: VirtIO-net v%u re-arms interrupts and harvests completions from the poll turn\n",version);
}

static void test_interrupt_poll_turn(unsigned version)
{
    struct riscv_virtio_mmio_net d;
    start(version, &d);
    receive("first", 5);
    assert(d.polling && d.split[0].available->flags == VIRTIO_AVAIL_NO_INTERRUPT &&
           d.split[1].available->flags == VIRTIO_AVAIL_NO_INTERRUPT);
    unsigned header = version == 1 ? 10 : 12;
    unsigned id = prepare_rx("quiet", 5, 0, 0);
    complete(0, id, header + 5, 0);
    assert(!virtio_net_poll_service(&d) && d.polling);
    struct virtio_net_frame frame;
    assert(virtio_net_receive(&d, &frame) && !memcmp(frame.data, "first", 5));
    assert(!virtio_net_lend(&d, frame.buffer));
    unsigned wakes = queue_wakes;
    assert(virtio_net_release_quiet(&d, frame.buffer));
    assert(!d.loaned && queue_wakes == wakes);
    assert(virtio_net_receive(&d, &frame) && !memcmp(frame.data, "quiet", 5));
    virtio_net_release(&d, frame.buffer);

    id = prepare_rx("assist", 6, 0, 0);
    complete(0, id, header + 6, 0);
    assert(virtio_net_receive(&d, &frame) && !memcmp(frame.data, "assist", 6));
    virtio_net_release(&d, frame.buffer);

    id = prepare_rx("last", 4, 0, 0);
    complete(0, id, header + 4, 0);
    assert(!virtio_net_service(&d) && !d.polling);
    assert(!d.split[0].available->flags && !d.split[1].available->flags);
    assert(virtio_net_receive(&d, &frame) && !memcmp(frame.data, "last", 4));
    virtio_net_release(&d, frame.buffer);

    unsigned drained = d.split[0].size / 2;
    unsigned before = queues[0].notifications;
    for (unsigned i = 0; i < drained; i++) {
        id = prepare_rx(&i, sizeof(i), 0, 0);
        complete(0, id, header + sizeof(i), 0);
    }
    trigger_interrupt(1);
    assert(queues[0].notifications == before + 1 && d.split[0].inflight == d.split[0].size);
    for (unsigned i = 0; i < drained; i++) {
        assert(virtio_net_receive(&d, &frame) && frame.size == sizeof(i) &&
               !memcmp(frame.data, &i, sizeof(i)));
        virtio_net_release(&d, frame.buffer);
    }
    stop(&d);
    printf("PASS: VirtIO-net v%u IRQ hands off polling through assist and rearm\n",version);
}

struct paused_copy {
    struct virtio_net_device *device;
    pthread_mutex_t mutex;
    pthread_cond_t changed;
    int entered, resume, result;
};
static int hold_tx_copy(const void *context, void *destination, uint32_t size)
{
    struct paused_copy *copy = (void *)context;
    assert(!pthread_mutex_lock(&copy->mutex));
    copy->entered = 1;
    assert(!pthread_cond_signal(&copy->changed));
    while (!copy->resume) assert(!pthread_cond_wait(&copy->changed, &copy->mutex));
    assert(!pthread_mutex_unlock(&copy->mutex));
    assert(size == 4);
    memcpy(destination, "held", size);
    return 1;
}
static void *paused_send(void *context)
{
    struct paused_copy *copy = context;
    copy->result = virtio_net_send_copy(copy->device, 4, hold_tx_copy, copy, 0);
    return 0;
}
static void test_concurrent_copy(unsigned version, int stop_during_copy)
{
    struct virtio_net_device d; start(version, &d);
    struct paused_copy copy = { .device = &d, .mutex = PTHREAD_MUTEX_INITIALIZER,
                                .changed = PTHREAD_COND_INITIALIZER };
    pthread_t sender;
    assert(!pthread_create(&sender, 0, paused_send, &copy));
    assert(!pthread_mutex_lock(&copy.mutex));
    while (!copy.entered) assert(!pthread_cond_wait(&copy.changed, &copy.mutex));
    assert(!pthread_mutex_unlock(&copy.mutex));
    if (stop_during_copy) {
        assert(virtio_net_stop(&d) == -KERNEL_EBUSY && live == 3 && !interrupt_fn);
    } else {
        assert(virtio_net_send(&d, "peer", 4) == 4);
        receive("rx", 2);
        receive("ry", 2);
        struct virtio_net_frame frame;
        assert(virtio_net_receive(&d, &frame) && !virtio_net_lend(&d, frame.buffer));
        assert(frame.more_ready && frame.size == 2 && !memcmp(frame.data, "rx", 2));
        virtio_net_release(&d, frame.buffer);
        assert(virtio_net_receive(&d, &frame) && !virtio_net_lend(&d, frame.buffer));
        assert(!frame.more_ready && frame.size == 2 && !memcmp(frame.data, "ry", 2));
        virtio_net_release(&d, frame.buffer);
    }
    assert(!pthread_mutex_lock(&copy.mutex));
    copy.resume = 1;
    assert(!pthread_cond_signal(&copy.changed));
    assert(!pthread_mutex_unlock(&copy.mutex));
    assert(!pthread_join(sender, 0));
    assert(!pthread_cond_destroy(&copy.changed) && !pthread_mutex_destroy(&copy.mutex));
    if (stop_during_copy) {
        assert(copy.result == -KERNEL_ENETDOWN);
    } else {
        assert(copy.result == 4 && queues[1].pending_count == 2);
        struct wire_descriptor peer = descriptor(1, queues[1].pending[0]);
        struct wire_descriptor held = descriptor(1, queues[1].pending[1]);
        unsigned header = version == 1 ? 10 : 12;
        assert(peer.address != held.address);
        assert(!memcmp((char *)resolve(peer.address) + header, "peer", 4));
        assert(!memcmp((char *)resolve(held.address) + header, "held", 4));
        complete(1, next_head(1), 0, 1);
        complete(1, next_head(1), 0, 1);
        assert(d.tx_capacity_generation == 2 && !d.loaned);
    }
    stop(&d);
    printf("PASS: VirtIO-net v%u copying TX slot survives %s\n", version,
           stop_during_copy ? "quiesce" : "concurrent TX and IRQ harvest");
}

int main(void)
{
    test_batch_notify(1, VIRTIO_NET_TX_QUEUE_SIZE); test_batch_notify(2, VIRTIO_NET_TX_QUEUE_SIZE);
    test_batch_notify(1, 32U); test_batch_notify(2, 32U);
    test_tx_deferred(1, VIRTIO_NET_TX_QUEUE_SIZE);
    test_tx_deferred(2, 32U);
    test_receive_batch(1); test_receive_batch(2);
    test_poll_reenable(1); test_poll_reenable(2);
    test_interrupt_poll_turn(1); test_interrupt_poll_turn(2);
    setvbuf(stdout, 0, _IONBF, 0); unsigned errors = 0;
    for (unsigned version = 1; version <= 2; version++) {
        test_concurrent_copy(version, 0); test_concurrent_copy(version, 1);
        test_loan_budget(version); test_tx_copy_budget(version); test_failure_slot_dump(version);
        test_tx_segments(version);
        test_tx_retirement_pressure(version);
        test_tx_segments_unsupported(version); test_index_wrap(version);
        for (unsigned q = 0; q < 2; q++) { test_used_index(version, q, 0); test_used_index(version, q, 1); test_duplicate_id(version, q); }
        test_rx_length(version, 0); test_rx_length(version, 1);
        errors += test_rx_offload(version, 1, 0); errors += test_rx_offload(version, 0, 1);
        test_tx_timeout(version); test_interrupt_progress(version); test_configuration_irq(version);
        test_negotiation_failure(version, 0);
        if (version == 2) { test_negotiation_failure(version, 1); test_negotiation_failure(version, 2); }
        for (unsigned nth = 1; nth <= 3; nth++) { test_allocation_failure(version, nth, 0); test_allocation_failure(version, nth, 1); }
        test_plic_failure(version, 0); test_plic_failure(version, 1); test_reset_owner(version);
        test_rx_cpu_lease(version);
        test_tx_release_reentry(version, 0); test_tx_release_reentry(version, 1);
    }
    test_legacy_reserved_status();
    for (unsigned entry = 0; entry < 4; entry++) errors += test_device_needs_reset(entry);
    errors += test_device_needs_reset_loan();
    test_device_needs_reset_flush();
    test_device_needs_reset_batch_publish();
    test_poll_tail_reset();
    return errors ? 1 : 0;
}
