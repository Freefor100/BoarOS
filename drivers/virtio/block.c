#include <kernel/cost.h>
#include <kernel/bpf.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/task_state.h>
#include <kernel/virtio_block.h>
#include <kernel/page.h>
#include <kernel/sync.h>
#include <kernel/wait_internal.h>
#include <kernel/irq.h>
#include <arch/context.h>
#include <arch/timer.h>
#include <arch/platform_io.h>
#include <arch/bus.h>
#include <kernel/console.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define BLOCK_TIMEOUT_SECONDS 30U
#define VIRTIO_STATUS_ACKNOWLEDGE 1U
#define VIRTIO_STATUS_DRIVER 2U
#define VIRTIO_STATUS_DRIVER_OK 4U
#define VIRTIO_STATUS_FEATURES_OK 8U
#define VIRTIO_STATUS_FAILED 128U

#define VIRTIO_FEATURE_VERSION_1_LOW_BIT 0U
#define VIRTIO_FEATURE_VERSION_1_HIGH_MASK \
    (UINT32_C(1) << VIRTIO_FEATURE_VERSION_1_LOW_BIT)

#define VIRTIO_BLOCK_FEATURE_SIZE_MAX (UINT32_C(1) << 1)
#define VIRTIO_BLOCK_FEATURE_SEG_MAX (UINT32_C(1) << 2)
#define VIRTIO_BLOCK_FEATURE_RO (UINT32_C(1) << 5)
#define VIRTIO_BLOCK_FEATURE_FLUSH (UINT32_C(1) << 9)
#define VIRTIO_BLOCK_FEATURE_MQ (UINT32_C(1) << 12)
#define VIRTIO_BLOCK_CONFIG_NUM_QUEUES 34U
#define VIRTIO_BLOCK_FEATURE_WRITE_ZEROES (UINT32_C(1) << 14)
#define VIRTIO_BLOCK_CONFIG_MAX_WRITE_ZEROES_SECTORS 48U
#define VIRTIO_BLOCK_CONFIG_MAX_WRITE_ZEROES_SEG 52U

#define VIRTIO_BLOCK_REQUEST_IN 0U
#define VIRTIO_BLOCK_REQUEST_OUT 1U
#define VIRTIO_BLOCK_REQUEST_FLUSH 4U
#define VIRTIO_BLOCK_REQUEST_WRITE_ZEROES 13U
#define VIRTIO_BLOCK_STATUS_OK 0U
#define VIRTIO_BLOCK_STATUS_IO_ERROR 1U
#define VIRTIO_BLOCK_TRANSFER_BYTES (128U * 1024U)
#define VIRTIO_BLOCK_INDIRECT_BYTES (512U * 1024U)
#if defined(__loongarch__) && BOAROS_USER_SMP
#define VIRTIO_BLOCK_INDIRECT_READ_BYTES (2U * 1024U * 1024U)
#elif defined(__loongarch__) || BOAROS_USER_SMP
#define VIRTIO_BLOCK_INDIRECT_READ_BYTES (1024U * 1024U)
#else
#define VIRTIO_BLOCK_INDIRECT_READ_BYTES VIRTIO_BLOCK_INDIRECT_BYTES
#endif
#define VIRTIO_BLOCK_STATUS_UNSUPPORTED 2U
#define VIRTIO_BLOCK_SECTOR_SIZE 512U

#define VIRTQ_DESC_NEXT UINT16_C(1)
#define VIRTQ_DESC_WRITE UINT16_C(2)
#define VIRTIO_QUEUE_SIZE 64U
#define REQUEST_SLOTS VIRTIO_BLOCK_REQUEST_SLOTS
#define REQUEST_STRIDE 768U

#define VIRTIO_QUEUE_DESC_OFFSET 0U
#define VIRTIO_REQUEST_HEADER_OFFSET 2048U
#define VIRTIO_QUEUE_ALLOCATION_ORDER 1U
#define VIRTIO_LEGACY_QUEUE_USED_OFFSET BOAROS_PAGE_SIZE
#define VIRTIO_LEGACY_REQUEST_HEADER_OFFSET (2U * BOAROS_PAGE_SIZE)
#define VIRTIO_LEGACY_QUEUE_ALLOCATION_ORDER 2U
#define VIRTIO_LEGACY_QUEUE_ALIGNMENT BOAROS_PAGE_SIZE

#define VIRTIO_BLOCK_STATE_EMPTY 0U
#define VIRTIO_BLOCK_STATE_LIVE UINT32_C(0x56424c4b)
#define VIRTIO_BLOCK_STATE_FAILED UINT32_C(0x56464149)
#define VIRTIO_BLOCK_STATE_DESTROYED UINT32_C(0x56444541)

struct virtio_block_request_header {
    uint32_t type;
    uint32_t reserved;
    uint64_t sector;
} __attribute__((packed));

struct virtio_block_zero_range {
    uint64_t sector;
    uint32_t sectors;
    uint32_t flags;
};
_Static_assert(sizeof(struct virtio_block_zero_range) == 16, "invalid zero range payload");

struct block_request_wire {
    struct virtio_block_request_header header;
    volatile unsigned char status;
    union {
        unsigned char bounce[VIRTIO_BLOCK_SECTOR_SIZE];
        struct virtio_block_zero_range zero_range;
    };
};

struct block_request {
    struct block_request_wire wire;
    unsigned state; /* 0 free, 1 reserved, 2 submitted, 3 completed */
    enum kernel_block_status result;
    uint8_t priority;
    uint16_t trace_ioprio;
    struct kernel_io_context *owner;
    struct kernel_wait_queue done;
    struct kernel_wait_queue *completion;
    uint64_t deadline;
    uint32_t data_length;
    uint32_t batch_members;
    int bounce_used;
    uint64_t trace_id;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t publish_time;
    struct kernel_cost_tag cost_tag;
    uint64_t cost_start;
    uint64_t cost_completed;
    unsigned cost_device;
    unsigned cost_woken;
#endif
};
enum { BLOCK_BOUNCE_DMA_BUFFER = 2 };

struct batch_transfer {
    struct block_request *request;
    uint64_t offset;
    unsigned char *buffer;
    size_t remaining;
    uint32_t copied;
    uint8_t modify_ready, next_ready;
};

struct block_batch_workspace {
    union {
        struct batch_transfer parts[KERNEL_BLOCK_BATCH_MAX];
        struct kernel_block_span ordered_phase[KERNEL_BLOCK_BATCH_MAX];
    };
    struct kernel_wait_queue done;
    uint32_t predecessors[KERNEL_BLOCK_BATCH_MAX];
    /* Published descriptors contain the SG addresses and lengths. The same
     * workspace can then hold a capacity registration until wait_finish. */
    union {
        struct virtio_descriptor segments[KERNEL_BLOCK_BATCH_MAX];
        struct kernel_wait_node capacity_node;
    };
};
_Static_assert(sizeof(struct block_batch_workspace) <= VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES, "batch workspace exceeds pool slot");

_Static_assert(BOAROS_PAGE_SIZE >= VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES &&
    BOAROS_PAGE_SIZE % VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES == 0, "batch slots must fit whole pages");
_Static_assert(BOAROS_PAGE_SIZE % VIRTIO_BLOCK_INDIRECT_TABLE_BYTES == 0 &&
    VIRTIO_BLOCK_INDIRECT_TABLE_BYTES == VIRTIO_QUEUE_SIZE * sizeof(struct virtio_descriptor),
    "indirect tables must fit within one DMA page");
_Static_assert(sizeof(struct block_request) <= REQUEST_STRIDE, "request slot overflow");
_Static_assert((((16U * VIRTIO_QUEUE_SIZE + 6U + 2U * VIRTIO_QUEUE_SIZE + 15U) & ~15U) +
    6U + 8U * VIRTIO_QUEUE_SIZE) <= VIRTIO_REQUEST_HEADER_OFFSET, "modern ring overlaps requests");
_Static_assert(VIRTIO_REQUEST_HEADER_OFFSET + REQUEST_SLOTS * REQUEST_STRIDE <=
    (BOAROS_PAGE_SIZE << VIRTIO_QUEUE_ALLOCATION_ORDER), "modern queue overflow");
_Static_assert(VIRTIO_LEGACY_REQUEST_HEADER_OFFSET + REQUEST_SLOTS * REQUEST_STRIDE <= (4U * BOAROS_PAGE_SIZE), "legacy queue overflow");

static int legacy_transport(const struct virtio_block_device *device)
{
    return device->transport_version == 1U;
}

static uint32_t queue_avail_offset(const struct virtio_block_device *device)
{ return device->queue_size * sizeof(struct virtio_descriptor); }
static uint32_t queue_used_offset(const struct virtio_block_device *device)
{
    return legacy_transport(device) ? VIRTIO_LEGACY_QUEUE_USED_OFFSET :
        (queue_avail_offset(device) + 6 + 2 * device->queue_size + 15) & ~15U;
}
static uint32_t request_header_offset(const struct virtio_block_device *device)
{ return legacy_transport(device) ? VIRTIO_LEGACY_REQUEST_HEADER_OFFSET : VIRTIO_REQUEST_HEADER_OFFSET; }
static unsigned slot_count(const struct virtio_block_device *device)
{ unsigned n = device->queue_size / 3; return n < REQUEST_SLOTS ? n : REQUEST_SLOTS; }
static unsigned batch_slot_count(const struct virtio_block_device *device)
{
    unsigned slots=slot_count(device);
    return slots<VIRTIO_BLOCK_BATCH_SLOTS?slots:VIRTIO_BLOCK_BATCH_SLOTS;
}
static struct block_request *request_at(struct virtio_block_device *device, unsigned index)
{
    unsigned char *base = device->private_requests.memory;
    if (!base) base = (unsigned char *)device->queue_memory + request_header_offset(device);
    return (void *)(base + index * REQUEST_STRIDE);
}
static unsigned request_index(struct virtio_block_device *device, const struct block_request *request)
{ return ((const unsigned char *)request - (const unsigned char *)request_at(device, 0)) / REQUEST_STRIDE; }
static struct block_request_wire *wire_request(struct virtio_block_device *device,
                                              struct block_request *request)
{
    if (!device->private_requests.memory) return &request->wire;
    return (void *)((unsigned char *)device->queue_memory + request_header_offset(device) +
                    request_index(device, request) * REQUEST_STRIDE);
}
static uint64_t request_physical(struct virtio_block_device *device, struct block_request *request)
{
    return device->queue_physical_address +
        ((unsigned char *)wire_request(device, request) - (unsigned char *)device->queue_memory);
}
static uint32_t bounce_offset(struct virtio_block_device *device, struct block_request *request)
{ return wire_request(device, request)->bounce - (unsigned char *)device->queue_memory; }

static uint32_t dma_buffer_offset(struct virtio_block_device *device, const struct block_request *request)
{ return request_index(device, request) * VIRTIO_BLOCK_TRANSFER_BYTES; }

static uint32_t dma_buffer_length(const struct virtio_block_device *device, size_t pending)
{
    if (pending > VIRTIO_BLOCK_TRANSFER_BYTES) pending = VIRTIO_BLOCK_TRANSFER_BYTES;
    if (pending > device->max_segment_size) pending = device->max_segment_size;
    return (uint32_t)pending & ~(VIRTIO_BLOCK_SECTOR_SIZE - 1U);
}

static struct virtio_block_device *block_disk(struct virtio_block_device *queue)
{
    return queue->disk ? queue->disk : queue;
}

static struct virtio_block_device *block_queue(struct virtio_block_device *disk, unsigned index)
{
    return index ? &disk->extra_queues[index - 1] : disk;
}

static struct virtio_block_device *current_queue(struct virtio_block_device *disk)
{
    if (disk->queue_count <= 1) return disk;
    unsigned cpu = kernel_cpu_logical_id();
    return block_queue(disk, cpu < disk->queue_count ? cpu : cpu % disk->queue_count);
}

static struct virtio_transport *block_transport(struct virtio_block_device *queue)
{
    return &block_disk(queue)->transport;
}

static struct kernel_raw_lock *block_metadata(struct virtio_block_device *queue)
{
    return queue->separate_rings ? &queue->metadata : &block_disk(queue)->metadata;
}

/* Only exceptional device-wide operations nest ring locks. Queue zero
 * comes first, followed by the contiguous extra queues in address order. */
#if BOAROS_MAX_CPUS > 1
struct other_rings {
    unsigned count;
    struct kernel_raw_guard guards[VIRTIO_BLOCK_MAX_QUEUES - 1];
};
static void unlock_other_rings(struct other_rings *set)
{
    while (set->count) kernel_raw_lock_release(&set->guards[--set->count]);
}
static void lock_other_rings(struct virtio_block_device *disk,struct other_rings *set)
{
    if (disk->separate_rings)
        for (unsigned i=1; i<disk->queue_count; i++)
            kernel_raw_lock_acquire(&block_queue(disk,i)->metadata,&set->guards[set->count++]);
}
#define LOCK_OTHER_RINGS(disk) \
    struct other_rings others __attribute__((cleanup(unlock_other_rings)))={0}; \
    lock_other_rings((disk),&others)

static void block_lock(struct virtio_block_device *queue,kernel_irq_lock_guard *guard)
{
    for (;;) {
        kernel_irq_lock_acquire(block_metadata(queue),guard);
        if (!queue->separate_rings ||
            !__atomic_load_n(&block_disk(queue)->resetting,__ATOMIC_ACQUIRE)) return;
        kernel_irq_lock_release(guard);
        while (__atomic_load_n(&block_disk(queue)->resetting,__ATOMIC_ACQUIRE)) {}
    }
}
#define BLOCK_SCOPE(name,queue) \
    struct kernel_raw_guard name __attribute__((cleanup(kernel_raw_scope_release)))={0}; \
    block_lock((queue),&name)
#else
#define LOCK_OTHER_RINGS(disk) ((void)0)
#define block_lock(queue,guard) kernel_irq_lock_acquire(block_metadata(queue),guard)
#define BLOCK_SCOPE(name,queue) KERNEL_IRQ_LOCK_SCOPE(name,block_metadata(queue))
#endif

static int device_live(const struct virtio_block_device *device)
{
    if (device && device->disk) device = device->disk;
    return device != 0 && __atomic_load_n(&device->state,__ATOMIC_RELAXED) == VIRTIO_BLOCK_STATE_LIVE;
}

static void block_puts(const char *text)
{ while (*text) kernel_console_putc(*text++); }
static void block_hex(unsigned long value)
{
    char digits[16];unsigned count=0;
    block_puts("0x");
    do { digits[count++]="0123456789abcdef"[value&15];value>>=4; } while(value);
    while(count) kernel_console_putc(digits[--count]);
}
static uint32_t reg_read(const struct virtio_block_device *device,enum virtio_register reg)
{
    const struct virtio_transport *transport = device->disk ? &device->disk->transport : &device->transport;
    return transport->ops.read(transport->context, reg);
}
static void reg_write(struct virtio_block_device *device,enum virtio_register reg,uint32_t value)
{
    struct virtio_transport *transport = block_transport(device);
    transport->ops.write(transport->context, reg, value);
}
static void memory_barrier(void) { arch_dma_barrier(); }
static uint64_t time_now(void) { return arch_time_read(); }

/* 在途深度变化前结算一段时间：累计 Σ深度·Δt 与忙时。 */
#if BOAROS_COST_DIAGNOSTICS
static void account_inflight(struct virtio_block_device *device)
{
    uint64_t now = time_now();
    uint64_t elapsed = now - device->statistics_last;

    device->statistics.inflight_ticks += (uint64_t)device->queue.inflight * elapsed;
    if (device->queue.inflight) device->statistics.busy_ticks += elapsed;
    device->statistics_last = now;
}
#else
#define account_inflight(device) ((void)0)
#endif

#if BOAROS_COST_DIAGNOSTICS
static void capacity_change(struct virtio_capacity_statistics *s,unsigned limit,unsigned used)
{
    if (used>limit) __builtin_trap();
    if (s->used==limit && used<limit) s->full_ticks+=time_now()-s->full_since;
    else if (s->used<limit && used==limit) s->full_since=time_now();
    s->used=used;
    if (used>s->peak) s->peak=used;
}
static unsigned occupied_count(uint64_t bits)
{
    unsigned count=0;
    while (bits) { bits&=bits-1;count++; }
    return count;
}
#define SLOT_CHANGE(d) capacity_change(&(d)->statistics.slots,slot_count(d),slot_count(d)-occupied_count((d)->free_slots))
#define DESCRIPTOR_CHANGE(d) capacity_change(&(d)->statistics.descriptors,(d)->queue_size,occupied_count((d)->queue.claimed))
#define WORKSPACE_CHANGE(d) capacity_change(&(d)->statistics.workspaces,batch_slot_count(d),occupied_count((d)->batch_claimed))
#else
#define SLOT_CHANGE(d) ((void)0)
#define DESCRIPTOR_CHANGE(d) ((void)0)
#define WORKSPACE_CHANGE(d) ((void)0)
#endif

static void bytes_zero(void *pointer, size_t size)
{
    unsigned char *bytes = pointer;
    size_t index;

    for (index = 0U; index < size; index++) {
        bytes[index] = 0U;
    }
}

static void bytes_copy(void *destination,
                       const void *source,
                       size_t size)
{
    unsigned char *output = destination;
    const unsigned char *input = source;
    size_t index;

    COST_ADD(DEVICE_BOUNCE_COPY, size);
    for (index = 0U; index < size; index++) {
        output[index] = input[index];
    }
}

static void device_reset(struct virtio_block_device *device)
{
    /* QEMU synchronous reset must confirm before returning borrowed caller DMA. */
    if (virtio_transport_reset(&device->transport) != VIRTIO_OK) __builtin_trap();
    unsigned queues = device->extra_queues ? device->queue_count : 1;
    for (unsigned i = 0; i < queues; ++i) {
        struct virtio_block_device *queue = block_queue(device, i);
        if (queue->queue.size && virtio_split_reset(&queue->queue, &device->transport) != VIRTIO_OK)
            __builtin_trap();
    }
}

static enum virtio_block_status allocate_pool(struct virtio_block_device *device,
    uint64_t *physical, void **memory, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        enum physical_page_status status = physical_page_allocate_order(device->page_allocator, 0, &physical[i]);
        if (status != PHYSICAL_PAGE_STATUS_OK)
            return status == PHYSICAL_PAGE_STATUS_EMPTY ? VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY : VIRTIO_BLOCK_DRIVER_STATUS_STATE;
        if (physical_page_resolve(device->page_allocator, physical[i], &memory[i]) != PHYSICAL_PAGE_STATUS_OK)
            return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    }
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

static void release_pool(struct virtio_block_device *device, uint64_t *physical, void **memory, unsigned count)
{
    for (unsigned i = 0; i < count; i++) {
        if (!physical[i]) continue;
        if (physical_page_release_order(device->page_allocator, physical[i], 0) != PHYSICAL_PAGE_STATUS_OK)
            __builtin_trap();
        physical[i] = 0;
        memory[i] = NULL;
    }
}

static void release_request_pools(struct virtio_block_device *device)
{
    release_pool(device, device->batch_physical, device->batch_memory, VIRTIO_BLOCK_BATCH_POOL_PAGES);
    release_pool(device, device->indirect_physical, device->indirect_memory, VIRTIO_BLOCK_INDIRECT_POOL_PAGES);
}

static enum virtio_block_status allocate_private_storage(struct virtio_block_device *queue,
    struct virtio_block_allocation *storage, size_t size, bool dma)
{
    unsigned order = 0;
    while (((size_t)BOAROS_PAGE_SIZE << order) < size) ++order;
    uint64_t physical;
    enum physical_page_status pages = physical_page_allocate_order(queue->page_allocator, order, &physical);
    if (pages != PHYSICAL_PAGE_STATUS_OK)
        return pages == PHYSICAL_PAGE_STATUS_EMPTY ? VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY :
                                                     VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    void *memory;
    if (physical_page_resolve(queue->page_allocator, physical, &memory) == PHYSICAL_PAGE_STATUS_OK) {
        memset(memory, 0, (size_t)BOAROS_PAGE_SIZE << order);
        struct virtio_transport *transport = block_transport(queue);
        if (!dma || !transport->ops.dma_map(transport->context, physical, order)) {
            *storage = (struct virtio_block_allocation){memory, physical, order};
            return VIRTIO_BLOCK_DRIVER_STATUS_OK;
        }
    }
    if (physical_page_release_order(queue->page_allocator, physical, order) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    return VIRTIO_BLOCK_DRIVER_STATUS_DEVICE;
}

static void release_private_storage(struct virtio_block_device *queue,
    struct virtio_block_allocation *storage, bool dma)
{
    if (!storage->memory) return;
    struct virtio_transport *transport = block_transport(queue);
    if (dma) transport->ops.dma_unmap(transport->context, storage->physical, storage->order);
    if (physical_page_release_order(queue->page_allocator, storage->physical, storage->order)
        != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    *storage = (struct virtio_block_allocation){0};
}

static void release_queue_storage(struct virtio_block_device *queue)
{
    struct virtio_transport *transport = block_transport(queue);
    while (queue->indirect_mapped) {
        unsigned i = --queue->indirect_mapped;
        transport->ops.dma_unmap(transport->context, queue->indirect_physical[i], 0);
    }
    release_private_storage(queue, &queue->dma_buffers, true);
    release_private_storage(queue, &queue->private_requests, false);
    if (queue->queue_dma_mapped) {
        transport->ops.dma_unmap(transport->context, queue->queue_physical_address,
                                 queue->queue_allocation_order);
        queue->queue_dma_mapped = false;
    }
    release_request_pools(queue);
    if (queue->queue_physical_address &&
        physical_page_release_order(queue->page_allocator, queue->queue_physical_address,
                                    queue->queue_allocation_order) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
}

static void release_extra_queues(struct virtio_block_device *disk, unsigned count)
{
    if (!disk->extra_queue_pages) return;
    for (unsigned i = 1; i < count; ++i)
        release_queue_storage(block_queue(disk, i));
    if (physical_page_release_order(disk->page_allocator, disk->extra_queue_pages,
                                    disk->extra_queue_order) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    disk->extra_queues = NULL;
    disk->extra_queue_pages = 0;
}

static enum virtio_block_status init_failure(
    struct virtio_block_device *device,
    enum virtio_block_status status,
    int reset,
    int release_queue)
{
    if (reset) {
        reg_write(device,
                     VIRTIO_REG_STATUS,
                     VIRTIO_STATUS_FAILED);
        device_reset(device);
    }
    if (release_queue) {
        release_extra_queues(device, device->queue_count);
        release_queue_storage(device);
    }
    return status;
}

static enum virtio_block_status negotiate_features(
    struct virtio_block_device *device)
{
    uint64_t features;
    uint64_t multiqueue = !legacy_transport(device) && kernel_cpu_get_boot_count() > 1 ?
        VIRTIO_BLOCK_FEATURE_MQ : 0;
    enum virtio_status status = virtio_transport_begin(&device->transport,
        VIRTIO_BLOCK_FEATURE_RO | VIRTIO_BLOCK_FEATURE_FLUSH |
        VIRTIO_BLOCK_FEATURE_SIZE_MAX | VIRTIO_BLOCK_FEATURE_SEG_MAX |
        VIRTIO_BLOCK_FEATURE_WRITE_ZEROES |
        VIRTIO_FEATURE_INDIRECT_DESC | multiqueue, 0, &features);
    if (status != VIRTIO_OK) return status == VIRTIO_UNSUPPORTED ?
        VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED : VIRTIO_BLOCK_DRIVER_STATUS_DEVICE;
    device->read_only = (features & VIRTIO_BLOCK_FEATURE_RO) != 0;
    /* 不协商CONFIG_WCE：原FLUSH/write-through业务契约保持。 */
    device->block.cache_mode = (features & VIRTIO_BLOCK_FEATURE_FLUSH) ?
        KERNEL_BLOCK_CACHE_WRITEBACK : KERNEL_BLOCK_CACHE_WRITETHROUGH;
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

static int read_segment_limits(struct virtio_block_device *device)
{
    struct virtio_transport *transport = block_transport(device);
    for (unsigned attempt = 0; attempt < 8; attempt++) {
        uint32_t generation = legacy_transport(device) ? 0 : reg_read(device, VIRTIO_REG_CONFIG_GENERATION);
        uint32_t size = UINT32_MAX, count = device->queue_size - 2U;
        if ((transport->features & VIRTIO_BLOCK_FEATURE_SIZE_MAX) &&
            virtio_transport_config_read(transport, 8, 4, &size) != VIRTIO_OK) return 0;
        if ((transport->features & VIRTIO_BLOCK_FEATURE_SEG_MAX) &&
            virtio_transport_config_read(transport, 12, 4, &count) != VIRTIO_OK) return 0;
        uint32_t zero_sectors=0, zero_segments=0;
        if (transport->features & VIRTIO_BLOCK_FEATURE_WRITE_ZEROES) {
            if (virtio_transport_config_read(transport,
                    VIRTIO_BLOCK_CONFIG_MAX_WRITE_ZEROES_SECTORS, 4, &zero_sectors) != VIRTIO_OK ||
                virtio_transport_config_read(transport,
                    VIRTIO_BLOCK_CONFIG_MAX_WRITE_ZEROES_SEG, 4, &zero_segments) != VIRTIO_OK)
                zero_segments=0;
        }
        if (!legacy_transport(device) && generation != reg_read(device, VIRTIO_REG_CONFIG_GENERATION)) continue;
        if (zero_segments) {
            const uint32_t max = UINT32_MAX / VIRTIO_BLOCK_SECTOR_SIZE;
            device->max_zero_sectors = zero_sectors < max ? zero_sectors : max;
        }
        /* direct 与 bounce 都传完整扇区；不足一扇区的上限无法承载 RMW。 */
        size &= ~(VIRTIO_BLOCK_SECTOR_SIZE - 1U);
        if (!size || !count) return 0;
        device->max_segment_size = size;
        if (count > device->queue_size - 2U) count = device->queue_size - 2U;
        device->max_segments = count < KERNEL_BLOCK_BATCH_MAX ? count : KERNEL_BLOCK_BATCH_MAX;
        if (transport->features & VIRTIO_FEATURE_INDIRECT_DESC) {
            device->max_indirect_segments = count;
            uint64_t bytes = (uint64_t)count * size;
            if (!device->read_only)
                device->block.write_phase_bytes = bytes < VIRTIO_BLOCK_INDIRECT_BYTES ? bytes : VIRTIO_BLOCK_INDIRECT_BYTES;
        }
        return 1;
    }
    return 0;
}

static uint64_t read_capacity(struct virtio_block_device *device)
{
    uint32_t attempt;

    if (legacy_transport(device)) {
        uint32_t low, high;
        if (virtio_transport_config_read(&device->transport, 0, 4, &low) != VIRTIO_OK ||
            virtio_transport_config_read(&device->transport, 4, 4, &high) != VIRTIO_OK) return 0;

        return ((uint64_t)high << 32U) | low;
    }

    for (attempt = 0U; attempt < 8U; attempt++) {
        uint32_t generation_before =
            reg_read(device, VIRTIO_REG_CONFIG_GENERATION);
        uint32_t low, high;
        if (virtio_transport_config_read(&device->transport, 0, 4, &low) != VIRTIO_OK ||
            virtio_transport_config_read(&device->transport, 4, 4, &high) != VIRTIO_OK) return 0;
        uint32_t generation_after =
            reg_read(device, VIRTIO_REG_CONFIG_GENERATION);

        if (generation_before == generation_after) {
            return ((uint64_t)high << 32U) | low;
        }
    }

    return 0U;
}

static void wake(struct kernel_wait_queue *queue)
{
    /* 这些私有队列只在设备保护内登记；锁外finish只能移除节点。 */
    if (kernel_wait_queue_registrations(queue) &&
        kernel_wait_queue_wake_all(queue) != KERNEL_SCHEDULER_STATUS_OK)
        __builtin_trap();
}
static void diagnose_queue_fault(struct virtio_block_device *device,
    const char *reason, uint16_t used_index, uint16_t observed_count,
    uint32_t pending, const struct virtio_used_element *item);
static char trace_block_operation(const struct block_request *request)
{
    switch(request->wire.header.type){
    case VIRTIO_BLOCK_REQUEST_IN:return 'R';
    case VIRTIO_BLOCK_REQUEST_OUT:return 'W';
    case VIRTIO_BLOCK_REQUEST_WRITE_ZEROES:return 'Z';
    default:return 'F';
    }
}
static uint64_t trace_block_sector(const struct block_request *request)
{
    return request->wire.header.type == VIRTIO_BLOCK_REQUEST_WRITE_ZEROES ?
        request->wire.zero_range.sector : request->wire.header.sector;
}
static uint32_t trace_block_device(const struct virtio_block_device *device)
{
    if (device->disk) device = device->disk;
    uint32_t encoded=(uint32_t)device->block.device_number;
    return ((encoded&0xfff00U)<<12)|(encoded&255U)|((encoded>>12)&~255U);
}
static void trace_block_completion(const struct virtio_block_device *device,
    struct block_request *request)
{
    uint64_t trace_id=request->trace_id;
    if(trace_id)request->trace_id=0;
    if(!kernel_bpf_event_active(KERNEL_TRACE_BLOCK_COMPLETE))return;
    int error;
    switch(request->result){
    case KERNEL_BLOCK_STATUS_OK:error=0;break;
    case KERNEL_BLOCK_STATUS_TIMEOUT:error=-KERNEL_ETIMEDOUT;break;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED:error=-KERNEL_EOPNOTSUPP;break;
    default:error=-KERNEL_EIO;break;
    }
    struct kernel_trace_block_complete record={
        .dev=trace_block_device(device),.sector=trace_block_sector(request),
        .nr_sector=request->data_length/VIRTIO_BLOCK_SECTOR_SIZE,.error=error,
        .ioprio=trace_id?request->trace_ioprio:0,
        .rwbs={trace_block_operation(request)},
        .cmd=(1U<<16)|offsetof(struct kernel_trace_block_complete,cmd_text),
        .event_ns=kernel_time_monotonic_ns(),.request_id=trace_id,
    };
    kernel_bpf_trace_capture(KERNEL_TRACE_BLOCK_COMPLETE,&record);
}
static bool ordinary_capacity_waiters(const struct virtio_block_device *device)
{
    return kernel_wait_queue_registrations(&device->slots) ||
        kernel_wait_queue_registrations(&device->descriptors);
}

static void wake_single_read(struct virtio_block_device *device);
static void fail_single_reads(struct virtio_block_device *device);

static void fail_queue(struct virtio_block_device *device, enum kernel_block_status result)
{
    DESCRIPTOR_CHANGE(device);
    for (unsigned i = 0; i < slot_count(device); i++) {
        struct block_request *r = request_at(device, i);
        if (r->state == 2) {
            r->result = result; r->state = 3;
            trace_block_completion(device,r);
#if BOAROS_COST_DIAGNOSTICS
            enum kernel_cost_metric metric = (enum kernel_cost_metric)(COST_DEVICE0_REQUESTS + r->cost_device * 8);
            kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 1), 1);
            kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 2), 1);
            kernel_cost_sample_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 7), kernel_cost_clock() - r->cost_start);
            device->statistics.service_ticks += time_now() - r->publish_time;
#endif
        }
        /* 本轮收割中先完成的owner也必须收到通知，不能被后面的坏used项截断。 */
        if (r->state == 3) {
            if (kernel_wait_queue_registrations(r->completion)) {
                device->statistics.wakes++;
                if (kernel_wait_queue_wake_all(r->completion)) __builtin_trap();
            }
        }
    }
    wake(&device->slots);
    wake(&device->slots_low);
    wake(&device->descriptors);
    wake(&device->workspaces);
    if (device->single_read_first) fail_single_reads(device);
}

static void fail_device_locked(struct virtio_block_device *device, enum kernel_block_status result)
{
    struct virtio_block_device *disk = block_disk(device);
    __atomic_store_n(&disk->state,VIRTIO_BLOCK_STATE_FAILED,__ATOMIC_RELAXED);
    if (result == KERNEL_BLOCK_STATUS_TIMEOUT) {
        volatile struct virtio_used_ring *used = (void *)((unsigned char *)device->queue_memory + queue_used_offset(device));
        uint16_t used_index = used->index;
        memory_barrier();
        /* 纯超时没有非法 used 项；reset 前仍需保留设备身份与在途 owner。 */
        diagnose_queue_fault(device, "timeout", used_index,
            (uint16_t)(used_index - device->queue.last_used),
            disk->transport.ops.ack_interrupt(disk->transport.context), NULL);
        block_puts("BoarOS: block timeout; resetting device\n");
    }
    for (unsigned i = 0; i < disk->queue_count; ++i) account_inflight(block_queue(disk, i));
    device_reset(disk); /* No DMA owner is released before reset acknowledgement. */
    for (unsigned i = 0; i < disk->queue_count; ++i)
        fail_queue(block_queue(disk, i), result);
    wake(&disk->admission);
    wake(&disk->idle);
}

static __attribute__((noinline)) void fail_device(struct virtio_block_device *device,
                                                 enum kernel_block_status result)
{
#if BOAROS_MAX_CPUS > 1
    if (device->separate_rings) {
        struct virtio_block_device *disk=block_disk(device);
        struct kernel_raw_guard *local=kernel_cpu_current()->raw_locks;
        if (!local || local->lock!=block_metadata(device)) __builtin_trap();
        /* Never try to take queue zero from a failing secondary ring.
         * Close the gate before dropping this ring. Other faulting owners
         * also drop theirs, so only the first reset can retire DMA. */
        uintptr_t saved=local->interrupts;
        local->interrupts=arch_interrupt_save();
        __atomic_store_n(&disk->resetting,1U,__ATOMIC_RELEASE);
        kernel_raw_lock_release(local);
        {
            KERNEL_RAW_SCOPE(control,&disk->metadata);
            LOCK_OTHER_RINGS(disk);
            if (device_live(disk)) fail_device_locked(device,result);
            __atomic_store_n(&disk->resetting,0U,__ATOMIC_RELEASE);
        }
        block_lock(device,local);
        local->interrupts=saved;
        return;
    }
#endif
    fail_device_locked(device,result);
}

static void queue_fault_scalar(const char *name, uint64_t value)
{
    block_puts(name);
    block_hex((unsigned long)value);
}

static void diagnose_queue_fault(struct virtio_block_device *device,
    const char *reason, uint16_t used_index, uint16_t observed_count,
    uint32_t pending, const struct virtio_used_element *item)
{
    volatile struct virtio_available_ring *available = (void *)((unsigned char *)device->queue_memory + queue_avail_offset(device));
    unsigned reserved = 0, published = 0, complete = 0;
    for (unsigned i = 0; i < slot_count(device); i++) {
        unsigned state = request_at(device, i)->state;
        reserved += state == 1;
        published += state == 2;
        complete += state == 3;
    }
    /* reset前记录driver拥有的标量；owner/completion只打印值，不追指针。 */
    block_puts("BoarOS: block queue fault reason=");
    block_puts(reason);
    queue_fault_scalar(" transport_context=", (uintptr_t)block_transport(device)->context);
    queue_fault_scalar(" device_status=", reg_read(device, VIRTIO_REG_STATUS));
    queue_fault_scalar(" interrupt=", pending);
    queue_fault_scalar(" transport=", device->transport_version);
    queue_fault_scalar(" queue=", (uintptr_t)device->queue_memory);
    queue_fault_scalar(" physical=", device->queue_physical_address);
    queue_fault_scalar(" size=", device->queue_size);
    block_puts("\n");
    queue_fault_scalar(" used=", used_index);
    queue_fault_scalar(" consumed=", device->queue.last_used);
    queue_fault_scalar(" avail=", available->index);
    queue_fault_scalar(" observed_count=", observed_count);
    queue_fault_scalar(" inflight=", device->queue.inflight);
    queue_fault_scalar(" active=", __atomic_load_n(&block_disk(device)->active,__ATOMIC_RELAXED));
    queue_fault_scalar(" reserved=", reserved);
    queue_fault_scalar(" published=", published);
    queue_fault_scalar(" complete=", complete);
    block_puts("\n");
    if (item != NULL) {
        queue_fault_scalar(" item_index=", (uint16_t)(device->queue.last_used - 1));
        queue_fault_scalar(" id=", item->id);
        queue_fault_scalar(" length=", item->length);
        block_puts("\n");
    }
    for (unsigned i = 0; i < slot_count(device); i++) {
        struct block_request *r = request_at(device, i);
        queue_fault_scalar(" slot=", i);
        queue_fault_scalar(" state=", r->state);
        queue_fault_scalar(" owner=", (uintptr_t)r->owner);
        queue_fault_scalar(" completion=", (uintptr_t)r->completion);
        queue_fault_scalar(" status=", wire_request(device, r)->status);
        queue_fault_scalar(" type=", r->wire.header.type);
        queue_fault_scalar(" bytes=", r->data_length);
        queue_fault_scalar(" sector=", r->wire.header.sector);
        queue_fault_scalar(" deadline=", r->deadline);
        block_puts("\n");
    }
}

static unsigned first_descriptor(uint64_t bits);
struct block_irq_wake {
    struct kernel_wait_notification notification;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag;
    uint64_t completed;
#endif
};

struct block_irq_wakes {
    unsigned count;
    struct block_irq_wake waits[REQUEST_SLOTS];
};

static void harvest_used(struct virtio_block_device *device, uint32_t pending,
    struct block_irq_wakes *wakes)
{
    uint32_t completed = 0;
    struct kernel_wait_queue *last_completion = NULL;
    uint16_t used_index, observed_count;
snapshot:
    used_index = virtio_split_completion_index(&device->queue);
    observed_count = (uint16_t)(used_index - device->queue.last_used);
    if (observed_count > slot_count(device)) {
        diagnose_queue_fault(device, "used-overflow", used_index, observed_count, pending, NULL);
        fail_device(device, KERNEL_BLOCK_STATUS_IO); return;
    }
    while (device->queue.last_used != used_index) {
        struct virtio_completion completion;
        account_inflight(device);
        enum virtio_status status = virtio_split_take_before(&device->queue, used_index, &completion);
        if (status != VIRTIO_OK) {
            const struct virtio_queue_fault *fault = &device->queue.fault;
            struct virtio_used_element item = {fault->head, fault->length};
            const char *reason = fault->reason == VIRTIO_QUEUE_OVERFLOW ? "used-overflow" :
                fault->head >= device->queue.size || !fault->length ||
                (fault->reason == VIRTIO_QUEUE_BAD_HEAD && (device->queue.claimed & (UINT64_C(1) << fault->head))) ?
                "used-element" : fault->reason == VIRTIO_QUEUE_BAD_LENGTH ? "used-length" : "slot-state";
            diagnose_queue_fault(device, reason, used_index, observed_count, pending,
                fault->reason == VIRTIO_QUEUE_OVERFLOW ? NULL : &item);
            fail_device(device, KERNEL_BLOCK_STATUS_IO); return;
        }
        DESCRIPTOR_CHANGE(device);
        struct virtio_used_element item = {completion.head, completion.length};
        struct block_request *r = completion.token;
        uintptr_t offset = (uintptr_t)r - (uintptr_t)request_at(device, 0);
        if (offset / REQUEST_STRIDE >= slot_count(device) || offset % REQUEST_STRIDE || r->state != 2) {
            diagnose_queue_fault(device, "slot-state", used_index, observed_count, pending, &item);
            fail_device(device, KERNEL_BLOCK_STATUS_IO); return;
        }
        /* modern IN 的 status 在全部数据之后；短完成并不覆盖它。合法
         * used 已结束此请求 DMA，按请求失败归还，不因此复位其他 owner。 */
        int short_read = !legacy_transport(device) && r->wire.header.type == VIRTIO_BLOCK_REQUEST_IN &&
            completion.length != r->data_length + 1;
        unsigned char device_status = wire_request(device, r)->status;
        r->result = short_read ? KERNEL_BLOCK_STATUS_IO :
            device_status == VIRTIO_BLOCK_STATUS_OK ? KERNEL_BLOCK_STATUS_OK :
            device_status == VIRTIO_BLOCK_STATUS_UNSUPPORTED ? KERNEL_BLOCK_STATUS_UNSUPPORTED : KERNEL_BLOCK_STATUS_IO;
        if (!short_read && device_status > VIRTIO_BLOCK_STATUS_UNSUPPORTED) {
            diagnose_queue_fault(device, "device-status", used_index, observed_count, pending, &item);
            fail_device(device, KERNEL_BLOCK_STATUS_IO); return;
        }
        r->state = 3;
        trace_block_completion(device,r);
#if BOAROS_COST_DIAGNOSTICS
        r->cost_completed = kernel_cost_clock();
        r->cost_woken = kernel_wait_queue_registrations(r->completion) != 0;
        enum kernel_cost_metric metric = (enum kernel_cost_metric)(COST_DEVICE0_REQUESTS + r->cost_device * 8);
        kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 1), 1);
        if (r->result != KERNEL_BLOCK_STATUS_OK) kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 2), 1);
        kernel_cost_sample_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 7), kernel_cost_clock() - r->cost_start);
        device->statistics.service_ticks += time_now() - r->publish_time;
#endif
        if (r->result != KERNEL_BLOCK_STATUS_OK) device->statistics.io_errors++;
        int first = r->completion != last_completion;
        uint32_t previous = first && r->completion != &r->done ? completed : 0;
        last_completion = r->completion;
        while (previous) {
            unsigned j = first_descriptor(previous);
            previous &= previous - 1;
            if (request_at(device, j)->completion == r->completion) { first = 0; break; }
        }
        completed |= UINT32_C(1) << (offset / REQUEST_STRIDE);
        if (first && kernel_wait_queue_registrations(r->completion)) {
            if (!wakes) {
                device->statistics.wakes++;
#if BOAROS_MAX_CPUS == 1
                /* Only the owner of a successful synchronous read can retire
                 * and publish its pages now. Capacity and batch wakes can
                 * still have other prerequisites. */
                if (r->completion == &r->done && r->result == KERNEL_BLOCK_STATUS_OK &&
                    r->wire.header.type == VIRTIO_BLOCK_REQUEST_IN && r->data_length <= 8U * 1024U) {
                    struct kernel_wait_notification wake;
                    if (kernel_wait_notification_prepare(r->completion, &wake, 0)) {
                        if (wake.direct) wake.direct = KERNEL_WAIT_DELIVERY_READ;
                        kernel_wait_notification_wake(&wake);
                    }
                } else
#endif
                if (kernel_wait_queue_wake_all(r->completion)) __builtin_trap();
            } else {
                struct block_irq_wake *wake = &wakes->waits[wakes->count];
                if (kernel_wait_notification_prepare(r->completion, &wake->notification, 0)) {
                    device->statistics.wakes++;
                    if (wake->notification.direct) {
#if BOAROS_COST_DIAGNOSTICS
                        wake->tag = r->cost_tag;
                        wake->completed = r->cost_completed;
#endif
                        wakes->count++;
                        continue;
                    }
                    kernel_wait_notification_wake(&wake->notification);
                }
            }
        }
#if BOAROS_COST_DIAGNOSTICS
        if (r->cost_woken)
            kernel_cost_add_tag(r->cost_tag, COST_IO_COMPLETE_TO_READY, kernel_cost_clock() - r->cost_completed);
#endif
    }
    /* A later device update needs its own DMA barrier, once for the new batch. */
    if (device->queue.used->index != used_index) goto snapshot;
    if (completed) {
        wake(&device->descriptors);
        if (device->single_read_first) wake_single_read(device);
    }
}
static uint32_t acknowledge_interrupt(struct virtio_block_device *device)
{
    struct virtio_transport *transport = block_transport(device);
    uint32_t pending = transport->ops.ack_interrupt(transport->context);
    if (pending) arch_io_barrier();
    return pending;
}
static void collect_used_locked(struct virtio_block_device *device)
{
    if (device->queue.used->index == device->queue.last_used) return;
    /* Polling one ring must leave a shared interrupt pending for other rings. */
    uint32_t pending = block_disk(device)->queue_count == 1 ? acknowledge_interrupt(device) : 0;
    harvest_used(device, pending, NULL);
}
static int completion_wait_needed(struct virtio_block_device *device, const struct block_request *request)
{
    if (!device_live(device)) return 0;
    if (device->queue.used->index != device->queue.last_used) {
        collect_used_locked(device);
        if (!request) return 0;
    }
    return device_live(device) && (!request || request->state == 2);
}
#if BOAROS_VIRTIO_ICOUNT
/* Single virtual CPU. Poll only from the idle thread with IRQs enabled.
 * Sleeping immediately lets icount jump to the next timer even when the
 * host is still executing the request. Bound each poll by one recheck. */
static unsigned completion_waiters;
static uint64_t poll_until;

void virtio_block_idle_poll(void)
{
    while (__atomic_load_n(&completion_waiters, __ATOMIC_RELAXED) &&
           time_now() < __atomic_load_n(&poll_until, __ATOMIC_RELAXED)) {
        if (kernel_cpu_schedule_requested(kernel_cpu_current())) break;
    }
}
#endif

static enum kernel_wait_wake_reason wait_for_progress(
    struct virtio_block_device *device, struct kernel_wait_queue *queue,
    uint64_t deadline, const struct block_request *request, int submitted,
    struct kernel_wait_queue *also,struct kernel_wait_node *capacity_node,kernel_irq_lock_guard *guard)
{
    /* The direct-request owner already checked the ring under this guard. */
    if (!request && !completion_wait_needed(device, NULL)) return KERNEL_WAIT_WOKEN;
    struct kernel_wait_token token;
    enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
#if BOAROS_VIRTIO_ICOUNT
    /* A host-backed request can finish while all guest CPUs sleep.
     * Recheck the used ring after 1 ms of virtual idle time. This is a
     * progress check, not a deadline for revoking the device's buffers. */
    int recheck = submitted && !deadline;
    if (recheck) {
        const unsigned milliseconds = BLOCK_TIMEOUT_SECONDS * 1000U;
        deadline = time_now() + (device->timeout_ticks + milliseconds - 1) / milliseconds;
    }
#endif
    if (kernel_wait_prepare(queue, deadline, KERNEL_WAIT_BLOCK_IO, &token) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    if (also) {
        *capacity_node=(struct kernel_wait_node){.task=token.task};
        if (kernel_wait_node_bind(also,capacity_node,&token)) __builtin_trap();
    }
    /* 登记期间设备仍可完成DMA；先更新软件owner，再决定是否真正park。 */
    int needed=completion_wait_needed(device,request);
#if BOAROS_COST_DIAGNOSTICS
    uint64_t wait_start=needed ? time_now() : 0;
    struct virtio_capacity_statistics *capacity=NULL;
    if (needed && also) device->statistics.completion_or_capacity_waits++;
    else if (needed) {
        if (queue==&device->workspaces) capacity=&device->statistics.workspaces;
        if (queue==&device->descriptors) capacity=&device->statistics.descriptors;
        if (queue==&device->slots || queue==&device->slots_low) {
            capacity=&device->statistics.slots;
            if (queue==&device->slots_low && device->free_slots) device->statistics.priority_waits++;
        }
        if (capacity) capacity->waits++;
    }
#endif
    if (needed) {
        if (submitted) device->statistics.sleeps++; else device->statistics.queue_waits++;
    }
#if BOAROS_VIRTIO_ICOUNT
    if (needed && recheck) {
        __atomic_store_n(&poll_until, deadline, __ATOMIC_RELAXED);
        __atomic_fetch_add(&completion_waiters, 1, __ATOMIC_RELAXED);
    }
#endif
    /* 条件和登记连续完成；DMA/另一CPU的通知在解锁后也能命中PREPARED。 */
    kernel_irq_lock_release(guard);
    if (needed) {
        if (kernel_wait_park(&token, &reason) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    }
    if (kernel_wait_finish(&token) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    block_lock(device,guard);
#if BOAROS_VIRTIO_ICOUNT
    if (needed && recheck) __atomic_fetch_sub(&completion_waiters, 1, __ATOMIC_RELAXED);
#endif
    /* A legacy capacity waiter can relinquish the reserved floor just by
     * unbinding its registration, without returning a slot or descriptor. */
    if (device->single_read_first &&
        (queue==&device->slots || queue==&device->descriptors ||
         also==&device->slots || also==&device->descriptors) &&
        !ordinary_capacity_waiters(device))
        wake_single_read(device);
#if BOAROS_COST_DIAGNOSTICS
    if (needed) {
        uint64_t elapsed=time_now()-wait_start;
        device->statistics.queue_wait_ticks+=elapsed;
        if (capacity) capacity->wait_ticks+=elapsed;
    }
#endif
#if BOAROS_VIRTIO_ICOUNT
    /* Each submitter collects completions first on the next iteration. */
    if (recheck && reason == KERNEL_WAIT_TIMEOUT) return KERNEL_WAIT_WOKEN;
#endif
    if (reason == KERNEL_WAIT_TIMEOUT && device_live(device)) collect_used_locked(device);
    return reason;
}
/* The disk lock protects every last_used. Sample after interrupt acknowledgement
 * so a completion beyond this snapshot has its own interrupt. Polling may drain
 * any selected ring before we return to it, so only retain queue indices. */
static unsigned completed_rings(struct virtio_block_device *disk)
{
    unsigned ready = 0;
    for (unsigned i = 0; i < disk->queue_count; ++i) {
        const struct virtio_split_queue *q = &block_queue(disk, i)->queue;
        if (q->used->index != q->last_used) ready |= 1U << i;
    }
    return ready;
}

static unsigned block_irq_queue(struct virtio_block_device *device, bool shared)
{
    struct block_irq_wakes wakes;
    wakes.count = 0;
    unsigned remaining = 0;
    {
        BLOCK_SCOPE(guard,device);
        if (!shared || !device->queue_index) device->statistics.interrupts++;
        uint32_t pending = shared && device->queue_index ? 0 : acknowledge_interrupt(device);
        if (!device_live(device)) return 0;
        if (shared && !device->queue_index && device->queue_count > 1) {
            unsigned ready = completed_rings(device);
            if (!ready) return 0;
            device = block_queue(device, first_descriptor(ready));
            remaining = ready & (ready - 1);
        }
        harvest_used(device, pending, BOAROS_MAX_CPUS > 1 ? &wakes : NULL);
    }
    /* Each detached notification owns only the original task and wait
     * generation. The request slot and its queue can now be reused. */
    for (unsigned i = 0; i < wakes.count; i++) {
        struct block_irq_wake *wake = &wakes.waits[i];
        kernel_wait_notification_wake(&wake->notification);
#if BOAROS_COST_DIAGNOSTICS
        kernel_cost_add_tag(wake->tag, COST_IO_COMPLETE_TO_READY, kernel_cost_clock() - wake->completed);
#endif
    }
    return remaining;
}
static void block_queue_irq(void *owner)
{
    block_irq_queue(owner, false);
}

static void block_irq(void *owner)
{
    struct virtio_block_device *disk = owner;
    unsigned remaining = block_irq_queue(disk, true);
    while (remaining) {
        block_irq_queue(block_queue(disk, first_descriptor(remaining)), true);
        remaining &= remaining - 1;
    }
}

int virtio_block_enable_irq(struct virtio_block_device *device, uint32_t source)
{
    kernel_assert_service_context();
    struct virtio_transport *transport = &device->transport;
    if (!device_live(device) || device->active || device->irq_source ||
        !transport->ops.register_irq || !transport->ops.unregister_irq) return 0;

    bool routed = false;
    if (device->queue_count > 1 && transport->ops.register_queue_irqs) {
        void *owners[VIRTIO_BLOCK_MAX_QUEUES];
        for (unsigned i = 0; i < device->queue_count; ++i) owners[i] = block_queue(device, i);
        routed = transport->ops.register_queue_irqs(transport->context, source,
                                                   block_queue_irq, owners, device->queue_count);
    }
    if (!routed && !transport->ops.register_irq(transport->context, source, block_irq, device)) return 0;
    for (unsigned i = 0; i < device->queue_count; ++i) {
        struct virtio_block_device *queue=block_queue(device,i);
        queue->irq_source=source;
#if BOAROS_MAX_CPUS > 1
        queue->separate_rings=routed;
#endif
    }
    return 1;
}
enum block_call { BLOCK_CALL_READ, BLOCK_CALL_FLUSH, BLOCK_CALL_WRITE };
enum block_barrier { BLOCK_BARRIER_PREPARING = 1, BLOCK_BARRIER_SUBMITTED };

static int admission_available(const struct virtio_block_device *device, enum block_call call)
{
    /* A secondary ring has its own slots. Its reads can never keep
     * queue zero from publishing the disk flush. */
    if (call==BLOCK_CALL_READ && device->disk && device->separate_rings) return 1;
    if (device->disk) device = device->disk;
    /* A read has no effect on the durable write prefix. It can retain its
     * request while the flush acquires its own slot and descriptors. */
    if (call == BLOCK_CALL_FLUSH) return !device->barrier && !device->active_writers;
    return !device->barrier_waiters && (!device->barrier ||
        (call == BLOCK_CALL_READ && device->barrier == BLOCK_BARRIER_SUBMITTED));
}
static inline struct virtio_block_device *admission_owner(struct virtio_block_device *queue,
    enum block_call call)
{
    return call==BLOCK_CALL_READ && queue->separate_rings ? queue : block_disk(queue);
}
static void start_call_locked(struct virtio_block_device *device, enum block_call call)
{
    device = admission_owner(device,call);
    if (device->active == UINT32_MAX) __builtin_trap();
    __atomic_store_n(&device->active,device->active+1,__ATOMIC_RELAXED);
    if (call == BLOCK_CALL_WRITE) device->active_writers++;
}
static void check_io_context(const struct virtio_block_device *device)
{
    if (device->irq_source && (!kernel_scheduler_can_sleep() || arch_external_interrupt_active())) __builtin_trap();
}
static int begin_call(struct virtio_block_device *device, enum block_call call)
{
    device = admission_owner(device,call);
    int barrier = call == BLOCK_CALL_FLUSH;
    check_io_context(device);
    BLOCK_SCOPE(guard,device);
    if (barrier) device->barrier_waiters++;
    for (;;) {
        if (!device_live(device)) break;
        if (admission_available(device, call)) {
            start_call_locked(device, call);
            if (barrier) { device->barrier_waiters--; device->barrier = BLOCK_BARRIER_PREPARING; }
            return 1;
        }
        if (!device->irq_source) __builtin_trap();
        wait_for_progress(device,barrier ? &device->idle : &device->admission,0,NULL,0,NULL,NULL,&guard);
    }
    if (barrier) device->barrier_waiters--;
    return 0;
}
static void end_call_locked(struct virtio_block_device *device, enum block_call call)
{
    device = admission_owner(device,call);
    int barrier = call == BLOCK_CALL_FLUSH;
    if (!device->active || (barrier && !device->barrier)) __builtin_trap();
    __atomic_store_n(&device->active,device->active-1,__ATOMIC_RELAXED);
    if (call == BLOCK_CALL_WRITE) {
        if (!device->active_writers) __builtin_trap();
        device->active_writers--;
    }
    if (barrier) device->barrier = 0;
    if (call != BLOCK_CALL_READ && device->barrier_waiters &&
        !device->active_writers && !device->barrier) wake(&device->idle);
    if (barrier && !device->barrier_waiters) wake(&device->admission);
}
static void end_call(struct virtio_block_device *device, enum block_call call)
{
    device = admission_owner(device,call);
    BLOCK_SCOPE(guard,device);
    end_call_locked(device, call);
}
static unsigned batch_descriptor_minimum(const struct virtio_block_device *device,
    enum kernel_block_priority priority)
{
    /* Small negotiated rings must be able to dispatch a background request
     * even on an otherwise idle device. */
    if (priority == KERNEL_BLOCK_PRIO_LOW)
        return device->queue_size >= 12 ? 12 : 3;
    return device->max_indirect_segments ? 1 : 3;
}

static int low_slots_can_progress(const struct virtio_block_device *device)
{
    unsigned slots = device->free_slots;
    unsigned total = slot_count(device);
    unsigned reserve = total > 4 ? 2 : total > 1 ? 1 : 0;
    for (unsigned i = 0; i < reserve && slots; i++) slots &= slots - 1;
    return slots && !kernel_wait_queue_registrations(&device->slots) &&
        !kernel_wait_queue_registrations(&device->descriptors);
}

static struct block_request *try_reserve_request(struct virtio_block_device *device,
                                                 enum kernel_block_priority prio)
{
    if (!device_live(device) || !device->free_slots) return NULL;
    if (prio == KERNEL_BLOCK_PRIO_LOW && !low_slots_can_progress(device)) return NULL;
    unsigned index = first_descriptor(device->free_slots);
    struct block_request *first_free = request_at(device, index);
    if (first_free->state) __builtin_trap();
    device->free_slots &= device->free_slots - 1;
    SLOT_CHANGE(device);
    first_free->state = 1;
    first_free->priority = (uint8_t)prio;
    first_free->owner = kernel_io_context_current();
    first_free->completion = &first_free->done;
    return first_free;
}
static struct block_request *reserve_request_prio(struct virtio_block_device *device,
                                                  enum kernel_block_priority prio)
{
    BLOCK_SCOPE(guard,device);
    struct block_request *r = 0;
    while (device_live(device) && !(r = try_reserve_request(device, prio))) {
        if (!device->irq_source) __builtin_trap();
        struct kernel_wait_queue *wq = (prio == KERNEL_BLOCK_PRIO_LOW) ?
            &device->slots_low : &device->slots;
        wait_for_progress(device, wq, 0,NULL,0,NULL,NULL,&guard);
    }
    if (!device_live(device)) r = 0;
    return r;
}
static struct block_request *reserve_request(struct virtio_block_device *device)
{
    return reserve_request_prio(device, KERNEL_BLOCK_PRIO_NORMAL);
}
static void release_request_owner(struct virtio_block_device *device, struct block_request *r)
{
    if (r->state != 1 || r->owner != kernel_io_context_current() || (!device->active &&
        !__atomic_load_n(&block_disk(device)->active,__ATOMIC_RELAXED)))
        __builtin_trap();
#if BOAROS_LOCK_DEBUG
    {
        KERNEL_RAW_SCOPE(wait_guard,&r->done.lock);
        if (r->done.head || r->done.borrows) __builtin_trap();
    }
#endif
    unsigned index = request_index(device, r);
    device->free_slots |= 1U << index;
    SLOT_CHANGE(device);
    r->state = 0; r->priority = 0; r->owner = 0; r->completion = 0;
}
static void wake_request_slots(struct virtio_block_device *device)
{
    wake(&device->slots);
    if (device->single_read_first) wake_single_read(device);
    if (kernel_wait_queue_registrations(&device->slots_low) && low_slots_can_progress(device))
        wake(&device->slots_low);
}
static void release_request_locked(struct virtio_block_device *device, struct block_request *r)
{
    release_request_owner(device, r);
    wake_request_slots(device);
}
static void release_request(struct virtio_block_device *device, struct block_request *r)
{
    BLOCK_SCOPE(guard,device);
    release_request_locked(device, r);
}

static uint64_t free_descriptor_mask(const struct virtio_block_device *device)
{
    uint64_t mask = device->queue.size == 64 ? UINT64_MAX :
        (UINT64_C(1) << device->queue.size) - 1;
    return mask & ~device->queue.claimed;
}
static unsigned free_descriptors(const struct virtio_block_device *device)
{
    uint64_t bits = free_descriptor_mask(device);
    bits -= (bits >> 1) & UINT64_C(0x5555555555555555);
    bits = (bits & UINT64_C(0x3333333333333333)) + ((bits >> 2) & UINT64_C(0x3333333333333333));
    bits = (bits + (bits >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (unsigned)((bits * UINT64_C(0x0101010101010101)) >> 56);
}
static unsigned first_descriptor(uint64_t bits)
{
    unsigned first = 0;
    if (!(bits & UINT32_MAX)) { first += 32; bits >>= 32; }
    if (!(bits & UINT16_MAX)) { first += 16; bits >>= 16; }
    if (!(bits & UINT8_MAX)) { first += 8; bits >>= 8; }
    if (!(bits & 15U)) { first += 4; bits >>= 4; }
    if (!(bits & 3U)) { first += 2; bits >>= 2; }
    return first + !(bits & 1U);
}

/* The metadata lock covers selection through enqueue. A request slot owns its
 * header, status, bounce buffer and optional indirect table. */
static void enqueue_request(struct virtio_block_device *device, struct block_request *r,
    uint32_t type, uint64_t sector, uint16_t head, uint32_t data_length, int bounce,
    uint64_t direct_mask)
{
    if (r->state != 1 || r->owner != kernel_io_context_current()) __builtin_trap();
    int flushing = type == VIRTIO_BLOCK_REQUEST_FLUSH;
    struct block_request_wire *wire = wire_request(device, r);
    r->wire.header = (struct virtio_block_request_header){type, 0, sector};
    if (wire != &r->wire) wire->header = r->wire.header;
    wire->status = UINT8_MAX;
    r->state = 2;
    if (type == VIRTIO_BLOCK_REQUEST_WRITE_ZEROES) {
        if (wire != &r->wire) wire->zero_range = r->wire.zero_range;
        data_length = r->wire.zero_range.sectors * VIRTIO_BLOCK_SECTOR_SIZE;
    }
    r->data_length = data_length; r->bounce_used = bounce;
    uint64_t publish_now = time_now();
    r->deadline = publish_now + device->timeout_ticks;
#if BOAROS_VIRTIO_ICOUNT
    /* Once the queue has an interrupt route, wait for the used ring.
     * An idle guest can reach any timer deadline before the host runs.
     * Early boot polling still advances time by executing instructions. */
    if (device->irq_source) r->deadline = 0;
#endif
    account_inflight(device);
    device->statistics.requests++;
#if BOAROS_COST_DIAGNOSTICS
    r->publish_time = publish_now;
    r->cost_tag = kernel_cost_capture();
    r->cost_start = kernel_cost_clock();
    r->cost_completed = 0;
    r->cost_woken = 0;
    const struct kernel_block_device *block = &block_disk(device)->block;
    r->cost_device = block->registered && block->device_number == KERNEL_BLOCK_DEVICE_NUMBER(0) ? 0 :
        block->registered && block->device_number == KERNEL_BLOCK_DEVICE_NUMBER(1) ? 1 : 2;
    enum kernel_cost_metric metric = (enum kernel_cost_metric)(COST_DEVICE0_REQUESTS + r->cost_device * 8);
    kernel_cost_add_tag(r->cost_tag, metric, 1);
    kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + 6), device->queue.inflight + 1);
    unsigned phase = kernel_cost_current()->operation >> 4;
    if (r->cost_device < 2 && !flushing && type == VIRTIO_BLOCK_REQUEST_OUT && phase >= 1 && phase <= 4) {
        kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(COST_DEVICE0_DATA_WRITE + r->cost_device * 4 + phase - 1), data_length);
    } else if (r->cost_device < 2 && type == VIRTIO_BLOCK_REQUEST_IN && phase >= 5 && phase <= 7) {
        kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(COST_DEVICE0_FILE_READ + r->cost_device * 3 + phase - 5), data_length);
    } else kernel_cost_add_tag(r->cost_tag, (enum kernel_cost_metric)(metric + (flushing ? 3 : type == VIRTIO_BLOCK_REQUEST_IN ? 4 : 5)), flushing ? 1 : data_length);
#else
    (void)flushing;
#endif
    uint32_t minimum=!legacy_transport(device) && type==VIRTIO_BLOCK_REQUEST_IN ? 0 : 1;
    uint32_t maximum=1U+(type==VIRTIO_BLOCK_REQUEST_IN ? data_length : 0);
    enum virtio_status staged=direct_mask ?
        virtio_split_stage_direct64(&device->queue,block_transport(device),head,r,minimum,maximum,direct_mask) :
        virtio_split_stage(&device->queue,block_transport(device),head,r,minimum,maximum);
    if (staged!=VIRTIO_OK) __builtin_trap();
    DESCRIPTOR_CHANGE(device);
    if (device->queue.inflight > device->statistics.max_inflight) device->statistics.max_inflight = device->queue.inflight;
}

static inline uint64_t choose_direct_descriptors(const struct virtio_block_device *device,
    unsigned count,uint16_t *indices)
{
    uint64_t available = free_descriptor_mask(device), free = available;
    uint64_t next = free & (free - 1);
    if (!next) return 0;
    indices[0] = first_descriptor(free);
    indices[1] = first_descriptor(next);
    free = next & (next - 1);
    for (unsigned i = 2; i < count + 2; i++) {
        if (!free) return 0;
        indices[i] = first_descriptor(free);
        free &= free - 1;
    }
    return available ^ free;
}

static void publish_direct_chain(struct virtio_block_device *device,
    struct block_request *r,uint32_t type,uint64_t sector,
    const struct virtio_descriptor *segments,unsigned count,int bounce,
    const uint16_t *indices,uint64_t mask)
{
    uint32_t data_length = 0;
    struct virtio_descriptor *d = device->queue.descriptors;
    uint64_t physical = request_physical(device, r);
    d[indices[0]] = (struct virtio_descriptor){physical, sizeof(r->wire.header), VIRTQ_DESC_NEXT, indices[1]};
    for (unsigned i = 0; i < count; i++) {
        if (data_length > UINT32_MAX - segments[i].length ||
            segments[i].address > UINT64_MAX - segments[i].length) __builtin_trap();
        data_length += segments[i].length;
        d[indices[i + 1]] = (struct virtio_descriptor){segments[i].address, segments[i].length,
            VIRTQ_DESC_NEXT | (type == VIRTIO_BLOCK_REQUEST_IN ? VIRTQ_DESC_WRITE : 0), indices[i + 2]};
    }
    d[indices[count + 1]] = (struct virtio_descriptor){physical + offsetof(struct block_request_wire, status), 1, VIRTQ_DESC_WRITE, 0};
    enqueue_request(device,r,type,sector,indices[0],data_length,bounce,mask);
}

static void trace_block_publish(void *context,uint16_t previous)
{
    struct virtio_block_device *device=context;
    static uint64_t request_generation;
    int issue=kernel_bpf_event_active(KERNEL_TRACE_BLOCK_ISSUE);
    const struct kernel_task *actor=arch_current_thread_get();
    uint16_t published=device->queue.published_available;
    uint16_t count=(uint16_t)(published-previous);
    if(!count)return;
    uint64_t generation=__atomic_fetch_add(&request_generation,count,__ATOMIC_RELAXED);
    uint64_t timestamp=issue?kernel_time_monotonic_ns():0;
    for(;previous!=published;previous++){
        uint16_t descriptor=device->queue.available->ring[previous&device->queue.index_mask];
        struct block_request *request=device->queue.owners[descriptor].token;
        request->trace_id=++generation;
        request->trace_ioprio=request->wire.header.type==VIRTIO_BLOCK_REQUEST_IN?
            request->owner->block_read_ioprio:0;
        if(!issue)continue;
        struct kernel_trace_block_issue record={
            .dev=trace_block_device(device),.sector=trace_block_sector(request),.bytes=request->data_length,
            .nr_sector=request->data_length/VIRTIO_BLOCK_SECTOR_SIZE,
            .ioprio=request->trace_ioprio,
            .rwbs={trace_block_operation(request)},
            .cmd=(1U<<16)|offsetof(struct kernel_trace_block_issue,cmd_text),
            .event_ns=timestamp,.request_id=request->trace_id,
        };
        if(actor)memcpy(record.comm,actor->comm,sizeof(record.comm));
        kernel_bpf_trace_capture(KERNEL_TRACE_BLOCK_ISSUE,&record);
    }
}
static enum virtio_status notify_requests(struct virtio_block_device *device)
{
    if(__builtin_expect(kernel_bpf_events_active(
        (1U<<KERNEL_TRACE_BLOCK_ISSUE)|(1U<<KERNEL_TRACE_BLOCK_COMPLETE))!=0,0))
        return virtio_split_notify_observed(&device->queue,block_transport(device),device->queue_index,trace_block_publish,device);
    return virtio_split_notify(&device->queue,block_transport(device),device->queue_index);
}

static enum kernel_block_status publish_segments(struct virtio_block_device *device,
    struct block_request *r, uint32_t type, uint64_t sector,
    const struct virtio_descriptor *segments, unsigned count, int bounce)
{
    if (!device_live(device)) return KERNEL_BLOCK_STATUS_IO;
    if (device->queue.size < 2 || count > device->queue.size - 2U) __builtin_trap();
    uint16_t indices[VIRTIO_SPLIT_MAX_SIZE];
    uint64_t mask=choose_direct_descriptors(device,count,indices);
    if (!mask) return KERNEL_BLOCK_STATUS_NOT_SUBMITTED;
    publish_direct_chain(device,r,type,sector,segments,count,bounce,indices,mask);
    return KERNEL_BLOCK_STATUS_OK;
}

static struct virtio_descriptor *request_indirect_table(struct virtio_block_device *device,
    struct block_request *request, uint64_t *address)
{
    unsigned slot = request_index(device, request);
    unsigned per_page = BOAROS_PAGE_SIZE / VIRTIO_BLOCK_INDIRECT_TABLE_BYTES;
    unsigned offset = (slot % per_page) * VIRTIO_BLOCK_INDIRECT_TABLE_BYTES;
    *address = device->indirect_physical[slot / per_page] + offset;
    return (void *)((unsigned char *)device->indirect_memory[slot / per_page] + offset);
}

static void finish_indirect_table(struct virtio_block_device *device, struct block_request *request,
    struct virtio_descriptor *table, unsigned segments)
{
    uint64_t physical = request_physical(device, request);
    table[0] = (struct virtio_descriptor){physical, sizeof(request->wire.header), VIRTQ_DESC_NEXT, 1};
    table[segments + 1] = (struct virtio_descriptor){
        physical + offsetof(struct block_request_wire, status), 1, VIRTQ_DESC_WRITE, 0};
}

static void publish_indirect(struct virtio_block_device *device, struct block_request *request,
    uint32_t type, uint64_t sector, uint64_t address, unsigned descriptors, uint32_t bytes, int bounce)
{
    uint64_t free = free_descriptor_mask(device);
    if (!free) __builtin_trap();
    uint16_t head = first_descriptor(free);
    device->queue.descriptors[head] = (struct virtio_descriptor){address,
        descriptors * sizeof(struct virtio_descriptor), VIRTIO_DESC_INDIRECT, 0};
    enqueue_request(device, request, type, sector, head, bytes, bounce, 0);
}

static uint32_t append_dma_segment(const struct virtio_block_device *device,
    struct virtio_descriptor *segments, unsigned *count, unsigned limit,
    const void *buffer, uint32_t length, uint16_t flags)
{
    if (!length) return 0;
    struct virtio_descriptor *last = *count ? &segments[*count - 1] : NULL;
    if (*count == limit && last->length == device->max_segment_size) return 0;
    uint64_t address;
    if (!device->dma_address(buffer, length, &address)) {
        /* Physically disjoint pages can still use DMA one aligned prefix at
         * a time. Bounce only when no complete sector fits that prefix. */
        uint32_t page_prefix = BOAROS_PAGE_SIZE - ((uintptr_t)buffer % BOAROS_PAGE_SIZE);
        page_prefix &= ~(VIRTIO_BLOCK_SECTOR_SIZE - 1U);
        if (!page_prefix || page_prefix >= length || !device->dma_address(buffer, page_prefix, &address))
            return 0;
        length = page_prefix;
    }
    if (last && last->address + last->length == address && last->length < device->max_segment_size) {
        uint32_t room = device->max_segment_size - last->length;
        if (length > room) length = room;
        last->length += length;
    } else {
        if (*count == limit) return 0;
        segments[*count] = (struct virtio_descriptor){address, length, flags, *count + 2};
        (*count)++;
    }
    return length;
}

static enum kernel_block_status publish_request_locked(struct virtio_block_device *device,
    struct block_request *r, uint32_t type, uint64_t sector,
    uint64_t data_address, uint32_t data_length, int bounce)
{
    struct virtio_descriptor data = {.address = data_address, .length = data_length};
    enum kernel_block_status status = publish_segments(device, r, type, sector,
        &data, type == VIRTIO_BLOCK_REQUEST_FLUSH ? 0 : 1, bounce);
    if (status == KERNEL_BLOCK_STATUS_OK) {
        if (notify_requests(device) != VIRTIO_OK) __builtin_trap();
        if (type == VIRTIO_BLOCK_REQUEST_FLUSH) {
            /* FLUSH owns its queue slot and descriptors before readers can
             * join. New writes wait for the durable completion. */
            device->barrier = BLOCK_BARRIER_SUBMITTED;
            wake(&device->admission);
        }
    }
    return status;
}
static enum kernel_block_status finish_request(struct virtio_block_device *device,
                                               struct block_request *r)
{
    if (r->state != 3 || r->owner != kernel_io_context_current()) __builtin_trap();
    enum kernel_block_status result = r->result;
#if BOAROS_COST_DIAGNOSTICS
    if (r->cost_woken) kernel_cost_add_tag(r->cost_tag, COST_IO_COMPLETE_TO_RESUME, kernel_cost_clock() - r->cost_completed);
#endif
    r->state = 1;
    if (r->wire.header.type == VIRTIO_BLOCK_REQUEST_FLUSH) device->statistics.flush_requests++;
    else {
        if (r->wire.header.type == VIRTIO_BLOCK_REQUEST_IN) device->statistics.sectors_read += r->data_length / 512;
        else device->statistics.sectors_written += r->data_length / 512;
        if (r->bounce_used) device->statistics.bounce_requests++; else device->statistics.direct_requests++;
    }
    return result;
}
static enum kernel_block_status wait_request_locked(struct virtio_block_device *device,
    struct block_request *r, kernel_irq_lock_guard *guard)
{
    while (r->state == 2) {
        collect_used_locked(device);
        if (r->state != 2) break;
        if (device->irq_source) {
            /* The scheduler already checks this absolute deadline and the
             * waiter collects any racing completion before returning timeout. */
            if (wait_for_progress(device,&r->done,r->deadline,r,1,NULL,NULL,guard)!=KERNEL_WAIT_TIMEOUT)
                continue;
        } else {
            if ((int64_t)(time_now()-r->deadline)<0) continue;
            /* Time reads and DMA progress are independent. Harvest again at
             * the deadline before revoking the caller's borrowed buffer. */
            collect_used_locked(device);
        }
        if (r->state!=2) break;
        if (r->wire.header.type == VIRTIO_BLOCK_REQUEST_FLUSH) {
            /* A host backing-file flush has no bounded completion time. Keep
             * the request and barrier until the device publishes its result. */
            r->deadline = time_now() + device->timeout_ticks;
            block_puts("BoarOS: FLUSH still pending; waiting for completion device=");
            block_hex((uintptr_t)block_transport(device)->context);
            block_puts("\n");
            continue;
        }
        device->statistics.timeouts++;
        fail_device(device, KERNEL_BLOCK_STATUS_TIMEOUT);
        break;
    }
    enum kernel_block_status result = finish_request(device, r);
    return result;
}
static enum kernel_block_status wait_request(struct virtio_block_device *device,
    struct block_request *r)
{
    BLOCK_SCOPE(guard,device);
    return wait_request_locked(device, r, &guard);
}
static enum kernel_block_status submit_request(struct virtio_block_device *device,
    struct block_request *r, uint32_t type, uint64_t sector,
    uint64_t data_address, uint32_t data_length, int bounce)
{
    COST_SCOPE(device_cost, OPERATION_TICKS);
    enum kernel_block_status result;
    {
        BLOCK_SCOPE(guard,device);
        while ((result = publish_request_locked(device, r, type, sector,
                data_address, data_length, bounce)) == KERNEL_BLOCK_STATUS_NOT_SUBMITTED) {
            if (device->irq_source) wait_for_progress(device, &device->descriptors, 0,NULL,0,NULL,NULL,&guard);
            else collect_used_locked(device);
        }
    }
    if (result == KERNEL_BLOCK_STATUS_OK) result = wait_request(device, r);
    return result;
}
static enum kernel_block_status virtio_block_flush(void *context)
{
    struct virtio_block_device *device = context;
    if (!device_live(device)) return KERNEL_BLOCK_STATUS_IO;
    if (!begin_call(device, BLOCK_CALL_FLUSH)) return KERNEL_BLOCK_STATUS_IO;
    struct block_request *r = reserve_request(device);
    if (!r) { end_call(device, BLOCK_CALL_FLUSH); return KERNEL_BLOCK_STATUS_IO; }
    enum kernel_block_status result = device->block.cache_mode == KERNEL_BLOCK_CACHE_WRITETHROUGH
        ? KERNEL_BLOCK_STATUS_OK : submit_request(device, r, VIRTIO_BLOCK_REQUEST_FLUSH, 0, 0, 0, 0);
    release_request(device, r); end_call(device, BLOCK_CALL_FLUSH); return result;
}

static enum kernel_block_status virtio_block_zero(void *context, uint64_t offset, uint64_t size)
{
    struct virtio_block_device *device = current_queue(context);
    if (!begin_call(device, BLOCK_CALL_WRITE)) return KERNEL_BLOCK_STATUS_IO;
    struct block_request *request = reserve_request(device);
    enum kernel_block_status result = KERNEL_BLOCK_STATUS_IO;
    if (request) {
        uint64_t sector = offset / VIRTIO_BLOCK_SECTOR_SIZE;
        uint64_t remaining = size / VIRTIO_BLOCK_SECTOR_SIZE;
        uint64_t address = request_physical(device, request) + offsetof(struct block_request_wire, zero_range);
        do {
            uint32_t count = remaining < device->max_zero_sectors ? remaining : device->max_zero_sectors;
            request->wire.zero_range = (struct virtio_block_zero_range){.sector=sector, .sectors=count};
            result = submit_request(device, request, VIRTIO_BLOCK_REQUEST_WRITE_ZEROES,
                0, address, sizeof(request->wire.zero_range), 0);
            sector += count;
            remaining -= count;
        } while (remaining && result == KERNEL_BLOCK_STATUS_OK);
        release_request(device, request);
    }
    end_call(device, BLOCK_CALL_WRITE);
    return result;
}

static enum kernel_block_status transfer_read(struct virtio_block_device *device, struct block_request *r,
                                                  uint64_t offset,
                                                  void *buffer,
                                                  size_t size)
{
    unsigned char *output = buffer;

    if (!device_live(device)) {
        return KERNEL_BLOCK_STATUS_STATE;
    }

    while (size != 0U) {
        uint64_t sector = offset / VIRTIO_BLOCK_SECTOR_SIZE;
        uint32_t sector_offset =
            (uint32_t)(offset % VIRTIO_BLOCK_SECTOR_SIZE);
        uint64_t data_address;

        if (sector_offset == 0U && size >= VIRTIO_BLOCK_SECTOR_SIZE) {
            size_t direct_size = size;
            const size_t maximum_direct_size = device->max_segment_size;
            bool staged = device->dma_buffers.memory != NULL;

            if (staged) {
                direct_size = dma_buffer_length(device, size);
                data_address = device->dma_buffers.physical + dma_buffer_offset(device, r);
            } else {
                if (direct_size > maximum_direct_size)
                    direct_size = maximum_direct_size;
                direct_size &= ~(size_t)(VIRTIO_BLOCK_SECTOR_SIZE - 1U);
                if (!device->dma_address(output, direct_size, &data_address)) direct_size = 0;
            }
            if (direct_size != 0U) {
                enum kernel_block_status status = submit_request(
                    device, r,
                    VIRTIO_BLOCK_REQUEST_IN,
                    sector,
                    data_address,
                    (uint32_t)direct_size,
                    staged ? BLOCK_BOUNCE_DMA_BUFFER : 0);

                if (status != KERNEL_BLOCK_STATUS_OK) {
                    return status;
                }
                if (staged) bytes_copy(output, (unsigned char *)device->dma_buffers.memory +
                                      dma_buffer_offset(device, r), direct_size);
                output += direct_size;
                offset += direct_size;
                size -= direct_size;
                continue;
            }
        }
        {
            unsigned char *bounce =
                (unsigned char *)device->queue_memory + bounce_offset(device, r);
            size_t copied = VIRTIO_BLOCK_SECTOR_SIZE - sector_offset;
            enum kernel_block_status status;

            if (copied > size) {
                copied = size;
            }
            status = submit_request(device, r,
                                    VIRTIO_BLOCK_REQUEST_IN,
                                    sector,
                                    device->queue_physical_address +
                                        bounce_offset(device, r),
                                    VIRTIO_BLOCK_SECTOR_SIZE,
                                    1);
            if (status != KERNEL_BLOCK_STATUS_OK) {
                return status;
            }
            bytes_copy(output, bounce + sector_offset, copied);
            output += copied;
            offset += copied;
            size -= copied;
        }
    }

    return KERNEL_BLOCK_STATUS_OK;
}

static enum kernel_block_status transfer_write(struct virtio_block_device *device, struct block_request *r,
                                                   uint64_t offset,
                                                   const void *buffer,
                                                   size_t size)
{
    const unsigned char *input = buffer;

    if (!device_live(device)) {
        return KERNEL_BLOCK_STATUS_STATE;
    }
    if (device->read_only != 0U) {
        return KERNEL_BLOCK_STATUS_UNSUPPORTED;
    }

    while (size != 0U) {
        uint64_t sector = offset / VIRTIO_BLOCK_SECTOR_SIZE;
        uint32_t sector_offset =
            (uint32_t)(offset % VIRTIO_BLOCK_SECTOR_SIZE);
        uint64_t data_address;

        if (sector_offset == 0U && size >= VIRTIO_BLOCK_SECTOR_SIZE) {
            size_t direct_size = size;
            const size_t maximum_direct_size = device->max_segment_size;
            bool staged = device->dma_buffers.memory != NULL;

            if (staged) {
                direct_size = dma_buffer_length(device, size);
                uint32_t buffer_offset = dma_buffer_offset(device, r);
                data_address = device->dma_buffers.physical + buffer_offset;
                bytes_copy((unsigned char *)device->dma_buffers.memory + buffer_offset, input, direct_size);
            } else {
                if (direct_size > maximum_direct_size)
                    direct_size = maximum_direct_size;
                direct_size &= ~(size_t)(VIRTIO_BLOCK_SECTOR_SIZE - 1U);
                if (!device->dma_address(input, direct_size, &data_address)) direct_size = 0;
            }
            if (direct_size != 0U) {
                enum kernel_block_status status = submit_request(
                    device, r,
                    VIRTIO_BLOCK_REQUEST_OUT,
                    sector,
                    data_address,
                    (uint32_t)direct_size,
                    staged ? BLOCK_BOUNCE_DMA_BUFFER : 0);

                if (status != KERNEL_BLOCK_STATUS_OK) {
                    return status;
                }
                input += direct_size;
                offset += direct_size;
                size -= direct_size;
                continue;
            }
        }
        {
            unsigned char *bounce =
                (unsigned char *)device->queue_memory + bounce_offset(device, r);
            size_t copied = VIRTIO_BLOCK_SECTOR_SIZE - sector_offset;
            enum kernel_block_status status;

            if (copied > size) {
                copied = size;
            }
            if (sector_offset != 0U || copied < VIRTIO_BLOCK_SECTOR_SIZE) {
                status = submit_request(device, r,
                                        VIRTIO_BLOCK_REQUEST_IN,
                                        sector,
                                        device->queue_physical_address +
                                            bounce_offset(device, r),
                                        VIRTIO_BLOCK_SECTOR_SIZE,
                                        1);
                if (status != KERNEL_BLOCK_STATUS_OK) {
                    return status;
                }
            }
            bytes_copy(bounce + sector_offset, input, copied);
            status = submit_request(device, r,
                                    VIRTIO_BLOCK_REQUEST_OUT,
                                    sector,
                                    device->queue_physical_address +
                                        bounce_offset(device, r),
                                    VIRTIO_BLOCK_SECTOR_SIZE,
                                    1);
            if (status != KERNEL_BLOCK_STATUS_OK) {
                return status;
            }
            input += copied;
            offset += copied;
            size -= copied;
        }
    }

    return KERNEL_BLOCK_STATUS_OK;
}

static enum kernel_block_status virtio_block_read(void *context, uint64_t offset, void *buffer, size_t size)
{
    struct virtio_block_device *device = current_queue(context);
    if (!begin_call(device, BLOCK_CALL_READ)) return KERNEL_BLOCK_STATUS_IO;
    struct block_request *r = reserve_request_prio(device, KERNEL_BLOCK_PRIO_HIGH);
    if (!r) { end_call(device, BLOCK_CALL_READ); return KERNEL_BLOCK_STATUS_IO; }
    enum kernel_block_status result = transfer_read(device, r, offset, buffer, size);
    release_request(device, r); end_call(device, BLOCK_CALL_READ); return result;
}
static enum kernel_block_status virtio_block_write(void *context, uint64_t offset, const void *buffer, size_t size)
{
    struct virtio_block_device *device = current_queue(context);
    if (!begin_call(device, BLOCK_CALL_WRITE)) return KERNEL_BLOCK_STATUS_IO;
    struct block_request *r = reserve_request_prio(device, KERNEL_BLOCK_PRIO_NORMAL);
    if (!r) { end_call(device, BLOCK_CALL_WRITE); return KERNEL_BLOCK_STATUS_IO; }
    enum kernel_block_status result = transfer_write(device, r, offset, buffer, size);
    release_request(device, r); end_call(device, BLOCK_CALL_WRITE); return result;
}


/* A partial-sector write may keep a read-modify-write owner across two
 * submissions. Compute its original sector dependencies before admission. */
static void batch_sector_dependencies(const struct batch_transfer *parts,
    size_t count, uint32_t *predecessors)
{
    for (size_t i = 0; i < count; i++) {
        uint32_t earlier = 0;
        if (parts[i].remaining) {
            uint64_t first = parts[i].offset / VIRTIO_BLOCK_SECTOR_SIZE;
            uint64_t last = (parts[i].offset + parts[i].remaining - 1) / VIRTIO_BLOCK_SECTOR_SIZE;
            for (size_t j = 0; j < i; j++) {
                if (!parts[j].remaining) continue;
                uint64_t other_first = parts[j].offset / VIRTIO_BLOCK_SECTOR_SIZE;
                uint64_t other_last = (parts[j].offset + parts[j].remaining - 1) / VIRTIO_BLOCK_SECTOR_SIZE;
                if (first <= other_last && other_first <= last)
                    earlier |= UINT32_C(1) << j;
            }
        }
        predecessors[i] = earlier;
    }
}

static uint32_t batch_dma_buffer_length(const struct virtio_block_device *device,
                                        const struct batch_transfer *part)
{
    if (!device->dma_buffers.memory || part->modify_ready || part->offset % VIRTIO_BLOCK_SECTOR_SIZE)
        return 0;
    return dma_buffer_length(device, part->remaining);
}

static void publish_batch_part(struct virtio_block_device *device,
    struct batch_transfer *parts, size_t count, size_t index,
    int writing, int ordered, unsigned free, struct virtio_descriptor *scratch,
    const uint32_t *predecessors, uint32_t pending)
{
    struct batch_transfer *part = &parts[index];
    struct block_request *r = part->request;
    uint32_t staged = batch_dma_buffer_length(device, part);
    if (staged) {
        struct virtio_descriptor segment = {
            .address = device->dma_buffers.physical + dma_buffer_offset(device, r),
            .length = staged,
        };
        part->copied = staged;
        r->batch_members = UINT32_C(1) << index;
        uint32_t type = writing ? VIRTIO_BLOCK_REQUEST_OUT : VIRTIO_BLOCK_REQUEST_IN;
        uint64_t sector = part->offset / VIRTIO_BLOCK_SECTOR_SIZE;
        if (free < 3 && device->max_indirect_segments) {
            uint64_t address;
            struct virtio_descriptor *table = request_indirect_table(device, r, &address);
            table[1] = segment;
            table[1].flags = VIRTQ_DESC_NEXT | (writing ? 0 : VIRTQ_DESC_WRITE);
            table[1].next = 2;
            finish_indirect_table(device, r, table, 1);
            publish_indirect(device, r, type, sector, address, 3, staged, BLOCK_BOUNCE_DMA_BUFFER);
        } else if (publish_segments(device, r, type, sector, &segment, 1, BLOCK_BOUNCE_DMA_BUFFER)
                   != KERNEL_BLOCK_STATUS_OK)
            __builtin_trap();
        return;
    }
    /* Caller checked descriptor admission under the same device lock. */
    struct virtio_descriptor *table = NULL, *segments = scratch;
    uint64_t table_address = 0;
    unsigned limit = device->max_indirect_segments;
    uint32_t maximum = VIRTIO_BLOCK_TRANSFER_BYTES;
    if (limit) {
        table = request_indirect_table(device, r, &table_address);
        segments = table + 1;
        maximum = writing ? VIRTIO_BLOCK_INDIRECT_BYTES : VIRTIO_BLOCK_INDIRECT_READ_BYTES;
    } else {
        limit = free - 2 < device->max_segments ? free - 2 : device->max_segments;
    }
    unsigned segments_count = 0;
    uint32_t members = 0, total = 0;
    uint32_t type = writing ? VIRTIO_BLOCK_REQUEST_OUT : VIRTIO_BLOCK_REQUEST_IN;
    uint16_t flags = VIRTQ_DESC_NEXT | (writing ? 0 : VIRTQ_DESC_WRITE);
    size_t next = index;
    uint64_t offset = part->offset;
    if (!device->dma_buffers.memory && !part->modify_ready) {
        do {
            struct batch_transfer *candidate = &parts[next];
            if ((candidate->offset + candidate->copied) % VIRTIO_BLOCK_SECTOR_SIZE ||
                candidate->remaining - candidate->copied < VIRTIO_BLOCK_SECTOR_SIZE) break;
            size_t length = candidate->remaining - candidate->copied;
            if (length > device->max_segment_size) length = device->max_segment_size;
            if (length > maximum - total) length = maximum - total;
            length = append_dma_segment(device, segments, &segments_count, limit,
                candidate->buffer + candidate->copied,
                (uint32_t)length & ~(VIRTIO_BLOCK_SECTOR_SIZE - 1U), flags);
            if (!length) break;
            candidate->copied += length;
            members |= UINT32_C(1) << next;
            total += length; offset += length;
            if (total == maximum) break;
            if (candidate->copied < candidate->remaining) continue;
            if (ordered) {
                next = candidate->next_ready;
                if (next >= count || parts[next].offset != offset ||
                    !parts[next].remaining || parts[next].copied || parts[next].request) break;
                if (predecessors && (predecessors[next] & pending)) break;
                continue;
            }
            for (next = 0; next < count; next++) {
                if (!parts[next].remaining || parts[next].copied || parts[next].request ||
                    parts[next].offset != offset) continue;
                break;
            }
            if (next == count) break;
        } while (1);
    }
    int bounce = !segments_count;
    if (bounce) {
        unsigned skip = part->offset % VIRTIO_BLOCK_SECTOR_SIZE;
        part->copied = VIRTIO_BLOCK_SECTOR_SIZE - skip;
        if (part->copied > part->remaining) part->copied = part->remaining;
        members = UINT32_C(1) << index;
        if (writing) {
            if (!part->modify_ready && (skip || part->copied < VIRTIO_BLOCK_SECTOR_SIZE)) type = VIRTIO_BLOCK_REQUEST_IN;
            else bytes_copy(wire_request(device, r)->bounce + skip, part->buffer, part->copied);
        }
        segments[0] = (struct virtio_descriptor){
            device->queue_physical_address + bounce_offset(device, r), VIRTIO_BLOCK_SECTOR_SIZE,
            VIRTQ_DESC_NEXT | (type == VIRTIO_BLOCK_REQUEST_IN ? VIRTQ_DESC_WRITE : 0), 2};
        total = VIRTIO_BLOCK_SECTOR_SIZE;
        segments_count = 1;
    }
    r->batch_members = members;
    uint64_t sector = part->offset / VIRTIO_BLOCK_SECTOR_SIZE;
    if (!table || (segments_count == 1 && free >= 3)) {
        if (publish_segments(device, r, type, sector, segments, segments_count, bounce) != KERNEL_BLOCK_STATUS_OK)
            __builtin_trap();
        return;
    }
    finish_indirect_table(device, r, table, segments_count);
    publish_indirect(device, r, type, sector, table_address, segments_count + 2, total, bounce);
}

static void batch_ready_insert(struct batch_transfer *parts, uint8_t *head, unsigned index)
{
    while (*head != KERNEL_BLOCK_BATCH_MAX && parts[*head].offset < parts[index].offset)
        head = &parts[*head].next_ready;
    parts[index].next_ready = *head;
    *head = (uint8_t)index;
}

static enum kernel_block_status transfer_batch_parts(struct virtio_block_device *device, uint64_t base_bytes,
    const struct kernel_block_span *writes, struct block_read_span *reads, size_t count,
    struct block_batch_workspace *workspace,
    kernel_block_phase_next_fn next, const void *next_context, const void *cursor,
    const struct block_read_completion *completion,
    enum kernel_block_priority priority)
{
    struct batch_transfer *parts=workspace->parts;
    kernel_wait_queue_init(&workspace->done);
    int writing = writes || next;
    enum block_call call = writing ? BLOCK_CALL_WRITE : BLOCK_CALL_READ;
    COST_SCOPE(device_cost, OPERATION_TICKS);
    if (!begin_call(device, call)) {
        if (reads) for (size_t i = 0; i < count; i++) if (reads[i].size) reads[i].status = KERNEL_BLOCK_STATUS_IO;
        return KERNEL_BLOCK_STATUS_IO;
    }
    struct kernel_io_context *owner = kernel_io_context_current();
    struct kernel_block_span phase_span = {0};
    uint8_t ready_head = KERNEL_BLOCK_BATCH_MAX;
    uint8_t tail = KERNEL_BLOCK_BATCH_MAX;
    /* Spans with bytes left, spans borrowed by DMA, and request owners by
     * leading span. An RMW owner stays reserved between its two requests. */
    uint32_t ready_mask = 0, remaining_parts = 0, dma_parts = 0, owned = 0;
    uint64_t previous_end = 0;
    uint32_t *predecessors = workspace->predecessors;
    int ordered_reads = reads != NULL, serialize_sectors = 0;
    bytes_zero(parts, count * sizeof(*parts));
    for (size_t i = 0; !next && i < count; i++) {
        parts[i].offset = writes ? base_bytes + writes[i].offset : reads[i].offset;
        parts[i].buffer = writes ? (unsigned char *)writes[i].buffer : reads[i].buffer;
        parts[i].remaining = writes ? writes[i].size : reads[i].size;
        if (!parts[i].remaining) continue;
        remaining_parts |= UINT32_C(1) << i;
        parts[i].next_ready = KERNEL_BLOCK_BATCH_MAX;
        if (writes) {
            if ((parts[i].offset | parts[i].remaining) % VIRTIO_BLOCK_SECTOR_SIZE) serialize_sectors = 1;
            /* Disjoint writes keep their disk order as prefixes advance. */
            if (tail == KERNEL_BLOCK_BATCH_MAX) ready_head = i;
            else if (parts[tail].offset < parts[i].offset) parts[tail].next_ready = i;
            else { batch_ready_insert(parts, &ready_head, i); continue; }
        } else {
            /* Avoid a scan per adjacent read when the caller already
             * supplied sorted, disjoint disk ranges. */
            if (parts[i].offset < previous_end) ordered_reads = 0;
            previous_end = parts[i].offset + parts[i].remaining;
            if (tail != KERNEL_BLOCK_BATCH_MAX) parts[tail].next_ready = i;
        }
        tail = i;
    }
    if (serialize_sectors) batch_sector_dependencies(parts, count, predecessors);
    if (reads && !ordered_reads) {
        /* A shuffled batch of disjoint reads still has one physical
         * successor per span. Keep caller order for overlapping reads. */
        ready_head = KERNEL_BLOCK_BATCH_MAX;
        for (uint32_t unread = remaining_parts; unread; unread &= unread - 1)
            batch_ready_insert(parts, &ready_head, first_descriptor(unread));
        ordered_reads = 1;
        previous_end = 0;
        for (unsigned i = ready_head; i < count; i = parts[i].next_ready) {
            if (parts[i].offset < previous_end) {
                ordered_reads = 0;
                break;
            }
            previous_end = parts[i].offset + parts[i].remaining;
        }
    }
    enum kernel_block_status result = KERNEL_BLOCK_STATUS_OK;
    uint32_t completed_reads = 0;
    for (;;) {
        BLOCK_SCOPE(guard,device);
        if (owner != kernel_io_context_current()) __builtin_trap();
        if (device_live(device)) collect_used_locked(device);
        unsigned released = 0;
        /* 一个SG请求的成员共用设备状态；消费一次完成后再推进各span。
         * 写错误停止后续发布，已经借给设备的其他链仍须排空。 */
        for (uint32_t requests = owned; requests; requests &= requests - 1) {
            unsigned i = first_descriptor(requests);
            struct batch_transfer *part = &parts[i];
            struct block_request *r = part->request;
            if (r->state != 3) continue;
            enum kernel_block_status status = finish_request(device, r);
            if (writing && result == KERNEL_BLOCK_STATUS_OK && status != KERNEL_BLOCK_STATUS_OK) result = status;
            uint32_t members = r->batch_members;
            dma_parts &= ~members;
            if (writing && status == KERNEL_BLOCK_STATUS_OK && r->wire.header.type == VIRTIO_BLOCK_REQUEST_IN) {
                part->modify_ready = 1;
                continue;
            }
            while (members) {
                unsigned j = first_descriptor(members);
                members &= members - 1;
                struct batch_transfer *member = &parts[j];
                if (status == KERNEL_BLOCK_STATUS_OK) {
                    if (reads && r->bounce_used) {
                        const unsigned char *data = r->bounce_used == BLOCK_BOUNCE_DMA_BUFFER ?
                            (unsigned char *)device->dma_buffers.memory + dma_buffer_offset(device, r) :
                            wire_request(device, r)->bounce + member->offset % VIRTIO_BLOCK_SECTOR_SIZE;
                        kernel_irq_lock_release(&guard);
                        bytes_copy(member->buffer, data, member->copied);
                        block_lock(device,&guard);
                    }
                    member->offset += member->copied; member->buffer += member->copied;
                    member->remaining -= member->copied;
                    if (reads) {
                        reads[j].completed += member->copied;
                        if (!member->remaining) {
                            reads[j].status = KERNEL_BLOCK_STATUS_OK;
                            completed_reads |= UINT32_C(1) << j;
                        }
                    }
                } else if (reads) {
                    reads[j].status = status; member->remaining = 0;
                    completed_reads |= UINT32_C(1) << j;
                }
                member->copied = 0;
                if (!member->remaining) remaining_parts &= ~(UINT32_C(1) << j);
            }
            part->modify_ready = 0;
            release_request_owner(device, r); part->request = NULL;
            owned &= ~(UINT32_C(1) << i);
            released++;
        }
        if (released) wake_request_slots(device);
        released = 0;
        if (writing && !device_live(device) && result == KERNEL_BLOCK_STATUS_OK) result = KERNEL_BLOCK_STATUS_IO;
        /* Refill each free owner slot immediately. A slow DMA in another
         * slot never prevents admission beyond the previous 32-span window. */
        if (next && result == KERNEL_BLOCK_STATUS_OK) {
            kernel_irq_lock_release(&guard);
            for (size_t i = 0; i < count; i++) {
                if (parts[i].remaining || parts[i].copied || parts[i].request) continue;
                while (!phase_span.size && next(next_context, &cursor, &phase_span)) {}
                if (!phase_span.size) break;
                size_t length = phase_span.size < VIRTIO_BLOCK_TRANSFER_BYTES ?
                    phase_span.size : VIRTIO_BLOCK_TRANSFER_BYTES;
                parts[i].offset = phase_span.offset;
                parts[i].buffer = (unsigned char *)phase_span.buffer;
                parts[i].remaining = length;
                remaining_parts |= UINT32_C(1) << i;
                phase_span.offset += length;
                phase_span.buffer = (const unsigned char *)phase_span.buffer + length;
                phase_span.size -= length;
            }
            for (uint32_t candidates = remaining_parts & ~(ready_mask | dma_parts | owned);
                candidates; candidates &= candidates - 1) {
                unsigned i = first_descriptor(candidates);
                batch_ready_insert(parts, &ready_head, i);
                ready_mask |= UINT32_C(1) << i;
            }
            block_lock(device,&guard);
            if (!device_live(device)) result = KERNEL_BLOCK_STATUS_IO;
        }
        unsigned published = 0;
        unsigned min_free = batch_descriptor_minimum(device, priority);
        for (uint32_t candidates = remaining_parts & ~dma_parts; next ? ready_head < count : candidates;) {
            unsigned i = next ? ready_head : first_descriptor(candidates);
            uint32_t bit = UINT32_C(1) << i;
            candidates &= ~bit;
            struct batch_transfer *part = &parts[i];
            if (writing && result != KERNEL_BLOCK_STATUS_OK) break;
            if (serialize_sectors && (predecessors[i] & remaining_parts)) continue;
            if (!device_live(device)) {
                if (reads) {
                    reads[i].status = KERNEL_BLOCK_STATUS_IO;
                    part->remaining = 0;
                    remaining_parts &= ~bit;
                }
                continue;
            }
            unsigned free = free_descriptors(device);
            if (free < min_free) break;
            if (!part->request) {
                part->request = try_reserve_request(device, priority);
                if (!part->request) {
                    if (!serialize_sectors) break;
                    candidates &= owned;
                    continue;
                }
                part->request->completion = &workspace->done;
                owned |= bit;
            }
            uint32_t staging = writing && !part->copied ? batch_dma_buffer_length(device, part) : 0;
            if (staging) {
                /* Ownership of the reserved slot protects the buffer while
                 * another CPU submits or processes a completion. */
                unsigned char *buffer = (unsigned char *)device->dma_buffers.memory +
                    dma_buffer_offset(device, part->request);
                kernel_irq_lock_release(&guard);
                bytes_copy(buffer, part->buffer, staging);
                part->copied = staging;
                block_lock(device,&guard);
                if (!device_live(device)) {
                    result = KERNEL_BLOCK_STATUS_IO;
                    break;
                }
                free = free_descriptors(device);
                if (free < min_free) break;
            }
            publish_batch_part(device, parts, count, i, writing, writing || ordered_reads, free,
                workspace->segments, serialize_sectors ? predecessors : NULL, remaining_parts);
            published++;
            uint32_t members = part->request->batch_members;
            dma_parts |= members;
            candidates &= ~members;
            if (next) {
                while (ready_head < count && (members & (UINT32_C(1) << ready_head)))
                    ready_head = parts[ready_head].next_ready;
                ready_mask &= ~members;
            }
        }
        if (published && device_live(device) && notify_requests(device) != VIRTIO_OK) __builtin_trap();
        if (writing && result != KERNEL_BLOCK_STATUS_OK) {
            for (uint32_t requests = owned; requests; requests &= requests - 1) {
                unsigned i = first_descriptor(requests);
                if (parts[i].request->state == 1) {
                    release_request_owner(device, parts[i].request); parts[i].request = NULL;
                    owned &= ~(UINT32_C(1) << i);
                    released++;
                }
            }
            if (released) wake_request_slots(device);
        }
        /* 通知可以同步触发设备完成；先收割并消费它，不能为已完成DMA登记睡眠。 */
        if (device_live(device) && device->queue.used->index != device->queue.last_used) {
            collect_used_locked(device); kernel_irq_lock_release(&guard); continue;
        }
        unsigned pending = 0;
        int needs_capacity = (remaining_parts & ~dma_parts) != 0;
        int completed_while_unlocked = 0;
        uint64_t deadline = 0;
        for (uint32_t requests = owned; requests; requests &= requests - 1) {
            unsigned i = first_descriptor(requests);
            struct block_request *r = parts[i].request;
            if (r->state == 3) {
                completed_while_unlocked = 1;
                break;
            }
            if (r->state != 2) continue;
            pending++;
            if (!deadline || (int64_t)(r->deadline - deadline) < 0) deadline = r->deadline;
        }
        /* An IRQ can retire a sibling while the owner fills spans or copies
         * a bounce buffer. Consume its saved result before registering to wait. */
        if (completed_while_unlocked) continue;
        if (!pending && ((writing && result != KERNEL_BLOCK_STATUS_OK) || !remaining_parts)) {
            kernel_irq_lock_release(&guard); break;
        }
        if (deadline && (int64_t)(time_now() - deadline) >= 0) {
            if (device_live(device)) collect_used_locked(device);
            for (uint32_t requests = owned; requests; requests &= requests - 1) {
                unsigned i = first_descriptor(requests);
                struct block_request *r = parts[i].request;
                if (r->state == 2 && (int64_t)(time_now() - r->deadline) >= 0) {
                    device->statistics.timeouts++; fail_device(device, KERNEL_BLOCK_STATUS_TIMEOUT); break;
                }
            }
            kernel_irq_lock_release(&guard); continue;
        }
        /* 整批已排空就通过返回值交付；只在还要等待时跨层发布已完成项。 */
        if (completion && completed_reads) {
            uint32_t ready = completed_reads;
            completed_reads = 0;
            kernel_irq_lock_release(&guard);
            while (ready) {
                unsigned i = first_descriptor(ready);
                ready &= ready - 1;
                completion->complete(completion->context, i, &reads[i]);
            }
            continue;
        }
        if (device->irq_source) {
            struct kernel_wait_queue *capacity;
            if (free_descriptors(device) < min_free) {
                capacity = &device->descriptors;
            } else if (priority == KERNEL_BLOCK_PRIO_LOW) {
                capacity = &device->slots_low;
            } else {
                capacity = &device->slots;
            }
            wait_for_progress(device, pending ? &workspace->done : capacity, deadline, NULL,
                pending != 0, pending && needs_capacity ? capacity : NULL,&workspace->capacity_node,&guard);
        }
        kernel_irq_lock_release(&guard);
    }
    if (owned || dma_parts) __builtin_trap();
    for (size_t i = 0; reads && result == KERNEL_BLOCK_STATUS_OK && i < count; i++)
        result = reads[i].status;
    end_call(device, call);
    return result;
}

struct phase_source {
    kernel_block_phase_next_fn next;
    const void *context, *cursor;
    struct kernel_block_span span;
    struct kernel_block_span *ordered;
    unsigned ordered_index, ordered_count;
    int input_ended, ended;
};

struct phase_write {
    uint64_t table_address, sector;
    uint32_t bytes;
    uint16_t descriptors;
    int bounce;
};

/* Refill a private window outside the metadata lock. The caller can continue
 * building the same request if the first span of this window is adjacent. */
static void phase_order_refill(struct phase_source *source)
{
    source->ordered_index = 0;
    source->ordered_count = 0;
    while (source->ordered_count < KERNEL_BLOCK_BATCH_MAX) {
        struct kernel_block_span span;
        if (!source->next(source->context, &source->cursor, &span)) {
            source->input_ended = 1;
            break;
        }
        unsigned position = source->ordered_count++;
        while (position && source->ordered[position - 1].offset > span.offset) {
            source->ordered[position] = source->ordered[position - 1];
            position--;
        }
        source->ordered[position] = span;
    }
}

static int phase_source_ready(struct phase_source *source)
{
    if (source->span.size) return 1;
    if (source->ordered) {
        if (source->ordered_index == source->ordered_count && !source->input_ended)
            phase_order_refill(source);
        if (source->ordered_index == source->ordered_count) {
            source->ended = 1;
            return 0;
        }
        source->span = source->ordered[source->ordered_index++];
        return 1;
    }
    while (!source->span.size && !source->ended)
        source->ended = !source->next(source->context, &source->cursor, &source->span);
    return source->span.size != 0;
}

/* A reserved request has exclusive use of its table. Build it outside the
 * metadata lock, before publishing a head that gives the device access. */
static struct phase_write prepare_phase_write(struct virtio_block_device *device,
    struct block_request *request, struct phase_source *source)
{
    struct phase_write write = {0};
    if (!phase_source_ready(source)) return write;
    struct virtio_descriptor *table = request_indirect_table(device, request, &write.table_address);
    uint64_t offset = source->span.offset;
    write.sector = offset / VIRTIO_BLOCK_SECTOR_SIZE;
    unsigned segments = 0;
    uint32_t maximum = device->block.write_phase_bytes;
    if (device->dma_buffers.memory) {
        uint32_t buffer_offset = dma_buffer_offset(device, request);
        unsigned char *buffer = (unsigned char *)device->dma_buffers.memory + buffer_offset;
        do {
            struct kernel_block_span *span = &source->span;
            size_t length = span->size;
            if (length > maximum - write.bytes) length = maximum - write.bytes;
            bytes_copy(buffer + write.bytes, span->buffer, length);
            span->offset += length;
            span->buffer = (const unsigned char *)span->buffer + length;
            span->size -= length;
            write.bytes += length;
        } while (write.bytes < maximum && phase_source_ready(source) &&
            source->span.offset == offset + write.bytes);
        table[1] = (struct virtio_descriptor){device->dma_buffers.physical + buffer_offset,
                                             write.bytes, VIRTQ_DESC_NEXT, 2};
        finish_indirect_table(device, request, table, 1);
        write.descriptors = 3;
        write.bounce = BLOCK_BOUNCE_DMA_BUFFER;
        return write;
    }
    do {
        struct kernel_block_span *span = &source->span;
        size_t remaining = span->size;
        if (remaining > maximum - write.bytes) remaining = maximum - write.bytes;
        if (remaining > device->max_segment_size) remaining = device->max_segment_size;
        uint32_t length = append_dma_segment(device, table + 1, &segments, device->max_indirect_segments,
            span->buffer, (uint32_t)remaining, VIRTQ_DESC_NEXT);
        if (!length) {
            if (segments) break;
            length = VIRTIO_BLOCK_SECTOR_SIZE;
            bytes_copy(wire_request(device, request)->bounce, span->buffer, length);
            table[1] = (struct virtio_descriptor){
                device->queue_physical_address + bounce_offset(device, request), length, VIRTQ_DESC_NEXT, 2};
            segments = 1;
            write.bounce = 1;
        }
        span->offset += length;
        span->buffer = (const unsigned char *)span->buffer + length;
        span->size -= length;
        write.bytes += length;
    } while (!write.bounce && write.bytes < maximum && phase_source_ready(source) &&
        source->span.offset == offset + write.bytes);
    finish_indirect_table(device, request, table, segments);
    write.descriptors = segments + 2U;
    return write;
}

static enum kernel_block_status transfer_phase_indirect(struct virtio_block_device *device,
    struct block_batch_workspace *workspace, kernel_block_phase_next_fn next,
    const void *context, const void *first, int unordered)
{
    COST_SCOPE(device_cost, OPERATION_TICKS);
    if (!begin_call(device, BLOCK_CALL_WRITE)) return KERNEL_BLOCK_STATUS_IO;
    kernel_wait_queue_init(&workspace->done);
    struct phase_source source = {.next = next, .context = context, .cursor = first,
        .ordered = unordered ? workspace->ordered_phase : NULL};
    struct block_request *prepared = NULL;
    struct phase_write write = {0};
    unsigned owned = 0;
    enum kernel_block_status result = KERNEL_BLOCK_STATUS_OK;
    {
        BLOCK_SCOPE(guard,device);
        for (;;) {
            if (device_live(device)) collect_used_locked(device);
            uint64_t deadline = 0;
            unsigned released = 0;
            for (unsigned pending = owned; pending; pending &= pending - 1) {
                unsigned index = first_descriptor(pending);
                struct block_request *request = request_at(device, index);
                if (request->state == 3) {
                    enum kernel_block_status status = finish_request(device, request);
                    if (result == KERNEL_BLOCK_STATUS_OK) result = status;
                    release_request_owner(device, request);
                    owned &= ~(1U << index);
                    released++;
                } else if (!deadline || (int64_t)(request->deadline - deadline) < 0) deadline = request->deadline;
            }
            if (!device_live(device) && result == KERNEL_BLOCK_STATUS_OK) result = KERNEL_BLOCK_STATUS_IO;
            if (result != KERNEL_BLOCK_STATUS_OK && prepared) {
                release_request_owner(device, prepared);
                prepared = NULL;
                released++;
            }
            if (released) wake_request_slots(device);

            /* At the deadline, recheck the device's used index before reset. */
            if (deadline && (int64_t)(time_now() - deadline) >= 0) {
                if (device->queue.used->index != device->queue.last_used) continue;
                device->statistics.timeouts++;
                fail_device(device, KERNEL_BLOCK_STATUS_TIMEOUT);
                continue;
            }

            int published = 0, built = 0;
            while (result == KERNEL_BLOCK_STATUS_OK && (prepared || !source.ended) && free_descriptor_mask(device)) {
                if (!prepared) {
                    prepared = try_reserve_request(device, KERNEL_BLOCK_PRIO_NORMAL);
                    if (!prepared) break;
                    prepared->completion = &workspace->done;
                    kernel_irq_lock_release(&guard);
                    write = prepare_phase_write(device, prepared, &source);
                    block_lock(device,&guard);
                    built = 1;
                    if (!write.descriptors) {
                        release_request_owner(device, prepared);
                        prepared = NULL;
                        wake_request_slots(device);
                        break;
                    }
                    if (!device_live(device)) break;
                }
                if (!free_descriptor_mask(device)) break;
                publish_indirect(device, prepared, VIRTIO_BLOCK_REQUEST_OUT, write.sector,
                    write.table_address, write.descriptors, write.bytes, write.bounce);
                owned |= 1U << request_index(device, prepared);
                prepared = NULL;
                published = 1;
            }
            if (published && device_live(device) &&
                notify_requests(device) != VIRTIO_OK) __builtin_trap();
            /* An IRQ may have harvested a completion while the table was
             * built. Consume it before registering a new wait. */
            if (published || built) continue;
            if (!owned && (result != KERNEL_BLOCK_STATUS_OK || (!prepared && source.ended))) break;
            if (device->irq_source) {
                struct kernel_wait_queue *capacity = !free_descriptor_mask(device) ? &device->descriptors : &device->slots;
                wait_for_progress(device, owned ? &workspace->done : capacity, deadline, NULL, owned != 0,
                    owned && result == KERNEL_BLOCK_STATUS_OK && (prepared || !source.ended) ? capacity : NULL,
                    &workspace->capacity_node, &guard);
            }
        }
    }
    end_call(device, BLOCK_CALL_WRITE);
    return result;
}

static enum kernel_block_status transfer_batch(struct virtio_block_device *device, uint64_t base_bytes,
    const struct kernel_block_span *writes, struct block_read_span *reads, size_t count,
    kernel_block_phase_next_fn next, const void *next_context, const void *cursor,
    const struct block_read_completion *completion, int unordered,
    enum kernel_block_priority priority)
{
    BLOCK_SCOPE(guard,device);
    unsigned slots=batch_slot_count(device);
    unsigned slot=slots;
    while (device_live(device)) {
        for (slot = 0; slot < slots; slot++)
            if (!(device->batch_claimed & (1U << slot))) break;
        if (slot < slots) { device->batch_claimed |= 1U << slot; WORKSPACE_CHANGE(device); break; }
        if (!device->irq_source) __builtin_trap();
        wait_for_progress(device, &device->workspaces, 0,NULL,0,NULL,NULL,&guard);
    }
    if (!device_live(device)) {
        kernel_irq_lock_release(&guard);
        if (reads) for (size_t i = 0; i < count; i++) if (reads[i].size) reads[i].status = KERNEL_BLOCK_STATUS_IO;
        return KERNEL_BLOCK_STATUS_IO;
    }
    kernel_irq_lock_release(&guard);
    /* 初始化时保留元数据页，最后一个可回收脏页的写回也不依赖再次分配。 */
    unsigned per_page = BOAROS_PAGE_SIZE / VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES;
    struct block_batch_workspace *workspace = (void *)((unsigned char *)device->batch_memory[slot / per_page] +
        (slot % per_page) * VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES);
    enum kernel_block_status status = next && device->block.write_phase_bytes ?
        transfer_phase_indirect(device, workspace, next, next_context, cursor, unordered) :
        transfer_batch_parts(device, base_bytes, writes, reads, count, workspace, next, next_context, cursor, completion, priority);
    /* 全部本次 DMA 完成或 reset 确认后，才归还槽位供另一调用使用。 */
    block_lock(device,&guard);
    if (!(device->batch_claimed & (1U << slot))) __builtin_trap();
    device->batch_claimed &= ~(1U << slot);
    WORKSPACE_CHANGE(device);
    wake(&device->workspaces);
    kernel_irq_lock_release(&guard);
    return status;
}

static enum kernel_block_status virtio_block_write_batch(void *context,
    const struct kernel_block_span *spans, size_t count)
{ return transfer_batch(current_queue(context), 0, spans, NULL, count, NULL, NULL, NULL, NULL, 0, KERNEL_BLOCK_PRIO_NORMAL); }

static enum kernel_block_status virtio_block_write_batch_prio(void *context, uint64_t base_bytes,
    const struct kernel_block_span *spans, size_t count, enum kernel_block_priority priority)
{ return transfer_batch(current_queue(context), base_bytes, spans, NULL, count, NULL, NULL, NULL, NULL, 0, priority); }

enum { VIRTIO_BLOCK_INLINE_READ_SPANS = 4, SINGLE_READ_MAX_BYPASS = 8 };

struct virtio_single_read {
    struct virtio_single_read *next, *previous, *rank_next, *rank_previous;
    struct kernel_wait_queue ready;
    uint64_t arrival;
    unsigned rank;
    uint16_t ioprio;
};

static unsigned single_read_rank(uint16_t ioprio)
{
    unsigned level=ioprio&7U;
    switch (ioprio>>13) {
    case 0: return 8+4;  /* Untagged competes as BE4; it remains untagged on issue. */
    case 1: return level;
    case 2: return 8+level;
    case 3: return 16;
    default: __builtin_trap();
    }
}

/* Metadata owns both the arrival FIFO and the rank FIFOs. Waiters live
 * on their admitted caller's stack and own no slot or DMA descriptors. */
static void enqueue_single_read(struct virtio_block_device *device,
    struct virtio_single_read *waiter,uint16_t ioprio)
{
    unsigned rank=single_read_rank(ioprio);
    *waiter=(struct virtio_single_read){.arrival=device->single_read_epoch,
        .rank=rank,.ioprio=ioprio,.previous=device->single_read_last,
        .rank_previous=device->single_read_rank_last[rank]};
    kernel_wait_queue_init(&waiter->ready);
    if (waiter->previous) waiter->previous->next=waiter;
    else device->single_read_first=waiter;
    device->single_read_last=waiter;
    if (waiter->rank_previous) waiter->rank_previous->rank_next=waiter;
    else device->single_read_rank_first[rank]=waiter;
    device->single_read_rank_last[rank]=waiter;
    device->single_read_ranks|=UINT32_C(1)<<rank;
}

static void dequeue_single_read(struct virtio_block_device *device,struct virtio_single_read *waiter)
{
    unsigned rank=waiter->rank;
    if (waiter->previous) waiter->previous->next=waiter->next;
    else device->single_read_first=waiter->next;
    if (waiter->next) waiter->next->previous=waiter->previous;
    else device->single_read_last=waiter->previous;
    if (waiter->rank_previous) waiter->rank_previous->rank_next=waiter->rank_next;
    else device->single_read_rank_first[rank]=waiter->rank_next;
    if (waiter->rank_next) waiter->rank_next->rank_previous=waiter->rank_previous;
    else device->single_read_rank_last[rank]=waiter->rank_previous;
    if (!device->single_read_rank_first[rank]) device->single_read_ranks&=~(UINT32_C(1)<<rank);
}

static struct virtio_single_read *next_single_read(struct virtio_block_device *device)
{
    struct virtio_single_read *oldest=device->single_read_first;
    /* Count actual publications since arrival, including when the oldest
     * was not yet at the head. This can only promote it earlier. */
    if (!oldest || device->single_read_epoch-oldest->arrival>=SINGLE_READ_MAX_BYPASS)
        return oldest;
    return device->single_read_rank_first[first_descriptor(device->single_read_ranks)];
}

static bool at_least_three(uint64_t bits)
{
    bits &= bits - 1;
    bits &= bits - 1;
    return bits != 0;
}

static bool single_read_leaves_capacity(struct virtio_block_device *device,uint64_t remaining)
{
    if (!ordinary_capacity_waiters(device)) return true;
    /* A tagged waiter may not take the last slot or the last three
     * descriptors from already waiting ordinary paths outside this set. */
    return (device->free_slots & (device->free_slots - 1U)) && at_least_three(remaining);
}

static void wake_single_read(struct virtio_block_device *device)
{
    uint64_t descriptors=free_descriptor_mask(device);
    if (!device->free_slots || !at_least_three(descriptors)) return;
    struct virtio_single_read *next=next_single_read(device);
    if (!next) return;
    /* Wake the selected owner only, including when several chains completed. */
    wake(&next->ready);
}

static void fail_single_reads(struct virtio_block_device *device)
{
    for (struct virtio_single_read *waiter=device->single_read_first;waiter;waiter=waiter->next)
        wake(&waiter->ready);
}

static struct block_request *try_single_read(struct virtio_block_device *device,
    struct virtio_single_read *waiter,uint64_t sector,const struct virtio_descriptor *segment)
{
    if (!device_live(device) || !device->free_slots || next_single_read(device)!=waiter)
        return NULL;
    uint16_t indices[3];
    uint64_t mask=choose_direct_descriptors(device,1,indices);
    if (!mask || (waiter->ioprio && !single_read_leaves_capacity(device,free_descriptor_mask(device)&~mask))) return NULL;
    struct block_request *request=try_reserve_request(device,KERNEL_BLOCK_PRIO_HIGH);
    if (!request) return NULL;
    dequeue_single_read(device,waiter);
    device->single_read_epoch++;
    publish_direct_chain(device,request,VIRTIO_BLOCK_REQUEST_IN,sector,segment,1,0,indices,mask);
    if (notify_requests(device)!=VIRTIO_OK) __builtin_trap();
    if (device->single_read_first) wake_single_read(device);
    return request;
}

static enum kernel_block_status wait_single_read(struct virtio_block_device *device,
    uint64_t sector,const struct virtio_descriptor *segment)
{
    if (!begin_call(device,BLOCK_CALL_READ)) return KERNEL_BLOCK_STATUS_IO;
    /* Admission pins the disk until the stack waiter and any DMA owner
     * have both been retired. An admitted reader does not extend a flush. */
    COST_SCOPE(device_cost, OPERATION_TICKS);
    BLOCK_SCOPE(guard,device);
    struct virtio_single_read waiter;
    enqueue_single_read(device,&waiter,kernel_io_context_current()->block_read_ioprio);
    struct block_request *request=NULL;
    while (device_live(device) && !(request=try_single_read(device,&waiter,sector,segment)))
        wait_for_progress(device,&waiter.ready,0,NULL,0,NULL,NULL,&guard);
    enum kernel_block_status result=KERNEL_BLOCK_STATUS_IO;
    if (request) {
        result=wait_request_locked(device,request,&guard);
        release_request_locked(device,request);
    } else {
        dequeue_single_read(device,&waiter);
    }
    end_call_locked(device,BLOCK_CALL_READ);
    return result;
}

static enum kernel_block_status read_direct_segments(struct virtio_block_device *device,
    uint64_t offset, const struct virtio_descriptor *segments, unsigned count)
{
    const uint64_t sector = offset / VIRTIO_BLOCK_SECTOR_SIZE;
    bool order = false;
    check_io_context(device);
    {
        BLOCK_SCOPE(guard,device);
        /* The admission, slot and descriptors can be claimed together.
         * Waiting for the device drops metadata protection before parking. */
        uint16_t indices[VIRTIO_BLOCK_INLINE_READ_SPANS+2];
        bool indirect=count>2 && count<=device->max_indirect_segments;
        uint64_t mask=indirect ? free_descriptor_mask(device) :
            choose_direct_descriptors(device,count,indices);
        if (mask && (count!=1 || !device->single_read_first) &&
            admission_available(device,BLOCK_CALL_READ)) {
            struct block_request *request = try_reserve_request(device, KERNEL_BLOCK_PRIO_HIGH);
            if (request) {
                COST_SCOPE(device_cost, OPERATION_TICKS);
                start_call_locked(device, BLOCK_CALL_READ);
                if (indirect) {
                    uint64_t address;
                    struct virtio_descriptor *table=request_indirect_table(device,request,&address);
                    uint32_t length=0;
                    for (unsigned i=0;i<count;i++) {
                        table[i+1]=segments[i];
                        length+=segments[i].length;
                    }
                    finish_indirect_table(device,request,table,count);
                    publish_indirect(device,request,VIRTIO_BLOCK_REQUEST_IN,sector,address,count+2,length,0);
                } else {
                    publish_direct_chain(device,request,VIRTIO_BLOCK_REQUEST_IN,sector,segments,count,0,indices,mask);
                }
                if (notify_requests(device) != VIRTIO_OK)
                    __builtin_trap();
                enum kernel_block_status result=wait_request_locked(device,request,&guard);
                release_request_locked(device, request);
                end_call_locked(device, BLOCK_CALL_READ);
                return result;
            }
        }
        order = count==1 && device->irq_source &&
            (device->single_read_first || kernel_io_context_current()->block_read_ioprio);
    }
    if (count > 1) return KERNEL_BLOCK_STATUS_NOT_SUBMITTED;
    if (order) return wait_single_read(device,sector,segments);
    if (!begin_call(device, BLOCK_CALL_READ)) return KERNEL_BLOCK_STATUS_IO;
    struct block_request *request = reserve_request_prio(device, KERNEL_BLOCK_PRIO_HIGH);
    enum kernel_block_status result = KERNEL_BLOCK_STATUS_IO;
    if (request) {
        result = submit_request(device, request, VIRTIO_BLOCK_REQUEST_IN,
            sector, segments[0].address, segments[0].length, 0);
        release_request(device, request);
    }
    end_call(device, BLOCK_CALL_READ);
    return result;
}

static unsigned single_read_request(struct virtio_block_device *device,
    const struct block_read_span *spans, size_t count, struct virtio_descriptor *segments,
    bool allow_wide)
{
    if (!count || spans[0].offset % VIRTIO_BLOCK_SECTOR_SIZE) return 0;
    uint64_t offset = spans[0].offset;
    uint32_t total = 0;
    unsigned used = 0, limit=device->max_segments;
    uint32_t maximum = VIRTIO_BLOCK_TRANSFER_BYTES;
#if BOAROS_USER_SMP
    /* Known contiguous reads use one completion even for a streaming
     * window. Keep the negotiated descriptor limits and batch fallback. */
    if (allow_wide && device->max_indirect_segments)
        maximum = VIRTIO_BLOCK_INDIRECT_READ_BYTES;
#else
    (void)allow_wide;
#endif
    if (limit>VIRTIO_BLOCK_INLINE_READ_SPANS) limit=VIRTIO_BLOCK_INLINE_READ_SPANS;
    for (size_t i = 0; i < count; i++) {
        const struct block_read_span *span = &spans[i];
        if (span->offset != offset || !span->size || span->size % VIRTIO_BLOCK_SECTOR_SIZE ||
            span->size > maximum - total || span->size > device->max_segment_size ||
            append_dma_segment(device, segments, &used, limit, span->buffer,
                (uint32_t)span->size, VIRTQ_DESC_NEXT | VIRTQ_DESC_WRITE) != span->size) return 0;
        total += span->size;
        offset += span->size;
    }
    return used;
}

static enum kernel_block_status virtio_block_read_batch(void *context,
    struct block_read_span *spans, size_t count, const struct block_read_completion *completion)
{
    struct virtio_block_device *device = current_queue(context);
    struct virtio_descriptor segments[VIRTIO_BLOCK_INLINE_READ_SPANS];
    unsigned used = device->dma_buffers.memory ? 0 :
        single_read_request(device, spans, count, segments, !completion || count == 1);
    /* Adjacent disk spans that fit one request complete together. Their
     * original boundaries still determine how much each caller receives. */
    if (used) {
        enum kernel_block_status result = read_direct_segments(device,spans[0].offset,segments,used);
        if (result != KERNEL_BLOCK_STATUS_NOT_SUBMITTED) {
            for (size_t i = 0; i < count; i++) {
                spans[i].status = result;
                spans[i].completed = result == KERNEL_BLOCK_STATUS_OK ? spans[i].size : 0;
            }
            return result;
        }
    }
    return transfer_batch(device,0,NULL,spans,count,NULL,NULL,NULL,completion,0,KERNEL_BLOCK_PRIO_HIGH);
}

static enum kernel_block_status virtio_block_write_phase(void *context,
    kernel_block_phase_next_fn next, const void *next_context, const void *first, int unordered)
{
    return transfer_batch(current_queue(context), 0, NULL, NULL, KERNEL_BLOCK_BATCH_MAX, next, next_context, first, NULL,
        unordered, KERNEL_BLOCK_PRIO_NORMAL);
}

static enum virtio_block_status initialize_queue(struct virtio_block_device *queue)
{
    enum physical_page_status page_status;
    enum virtio_block_status status;
    uint32_t queue_max;
    void *queue_memory;
    reg_write(queue, VIRTIO_REG_QUEUE_SEL, queue->queue_index);
    queue_max = reg_read(queue, VIRTIO_REG_QUEUE_NUM_MAX);
    if (queue_max < 4 ||
        (!legacy_transport(queue) &&
         reg_read(queue, VIRTIO_REG_QUEUE_READY) != 0U)) {
        return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;
    }
    queue->queue_size = VIRTIO_QUEUE_SIZE;
    while (queue->queue_size > queue_max) queue->queue_size /= 2;
    queue->free_slots = (1U << slot_count(queue)) - 1;
    if (!read_segment_limits(queue))
        return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;

    page_status = physical_page_allocate_order(queue->page_allocator,
                                                queue->queue_allocation_order,
                                                &queue->queue_physical_address);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        return page_status == PHYSICAL_PAGE_STATUS_EMPTY ?
                                VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY :
                                VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    }
    page_status = physical_page_resolve(queue->page_allocator,
                                        queue->queue_physical_address,
                                        &queue_memory);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    }
    queue->queue_memory = queue_memory;
    bytes_zero(queue_memory,
               (size_t)BOAROS_PAGE_SIZE << queue->queue_allocation_order);
    struct virtio_transport *transport = block_transport(queue);
    if (transport->dma_isolated) {
        status = allocate_private_storage(queue, &queue->private_requests,
                                          slot_count(queue) * REQUEST_STRIDE, false);
        if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) return status;
        status = allocate_private_storage(queue, &queue->dma_buffers,
                                          slot_count(queue) * VIRTIO_BLOCK_TRANSFER_BYTES, true);
        if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) return status;
        if (transport->ops.dma_map(transport->context, queue->queue_physical_address,
                                   queue->queue_allocation_order))
            return VIRTIO_BLOCK_DRIVER_STATUS_DEVICE;
        queue->queue_dma_mapped = true;
        if (queue->block.write_phase_bytes)
            queue->block.write_phase_bytes = dma_buffer_length(queue, VIRTIO_BLOCK_TRANSFER_BYTES);
    }

    if (virtio_split_initialize(&queue->queue, queue_memory,
        (size_t)BOAROS_PAGE_SIZE << queue->queue_allocation_order, queue->queue_size,
        queue_avail_offset(queue), queue_used_offset(queue)) != VIRTIO_OK) __builtin_trap();
    if (virtio_transport_queue(transport, queue->queue_index, queue->queue_size,
        queue->queue_physical_address, queue_avail_offset(queue), queue_used_offset(queue),
        BOAROS_PAGE_SIZE) != VIRTIO_OK)
        return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;

    unsigned pool_pages = (batch_slot_count(queue) * VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES + BOAROS_PAGE_SIZE - 1U) / BOAROS_PAGE_SIZE;
    status = allocate_pool(queue, queue->batch_physical, queue->batch_memory, pool_pages);
    if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) return status;
    if (queue->max_indirect_segments) {
        unsigned table_pages = (slot_count(queue) * VIRTIO_BLOCK_INDIRECT_TABLE_BYTES + BOAROS_PAGE_SIZE - 1U) / BOAROS_PAGE_SIZE;
        status = allocate_pool(queue, queue->indirect_physical, queue->indirect_memory, table_pages);
        if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) {
            /* No request has published a table. A negotiated device still
             * accepts direct chains if the optional reservation fails. */
            release_pool(queue, queue->indirect_physical, queue->indirect_memory, VIRTIO_BLOCK_INDIRECT_POOL_PAGES);
            queue->max_indirect_segments = 0;
            queue->block.write_phase_bytes = 0;
        } else if (transport->dma_isolated) {
            for (unsigned i = 0; i < table_pages; ++i) {
                memset(queue->indirect_memory[i], 0, BOAROS_PAGE_SIZE);
                if (transport->ops.dma_map(transport->context, queue->indirect_physical[i], 0))
                    return VIRTIO_BLOCK_DRIVER_STATUS_DEVICE;
                ++queue->indirect_mapped;
            }
        }
    }

    kernel_wait_queue_init(&queue->slots);
    kernel_wait_queue_init(&queue->slots_low);
    kernel_wait_queue_init(&queue->descriptors);
    kernel_wait_queue_init(&queue->workspaces);
    for (unsigned i = 0; i < slot_count(queue); ++i) kernel_wait_queue_init(&request_at(queue, i)->done);
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

static enum virtio_block_status initialize_queues(struct virtio_block_device *disk)
{
    if (disk->queue_count > 1) {
        size_t bytes = (disk->queue_count - 1) * sizeof(*disk);
        unsigned order = 0;
        while (((size_t)BOAROS_PAGE_SIZE << order) < bytes) ++order;
        enum physical_page_status status = physical_page_allocate_order(disk->page_allocator, order,
                                                                        &disk->extra_queue_pages);
        if (status != PHYSICAL_PAGE_STATUS_OK) return VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY;
        disk->extra_queue_order = order;
        void *extra;
        if (physical_page_resolve(disk->page_allocator, disk->extra_queue_pages, &extra) != PHYSICAL_PAGE_STATUS_OK) {
            if (physical_page_release_order(disk->page_allocator, disk->extra_queue_pages, order)) __builtin_trap();
            disk->extra_queue_pages = 0;
            return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
        }
        disk->extra_queues = extra;
        memset(extra, 0, bytes);
    }
    for (unsigned i = 0; i < disk->queue_count; ++i) {
        struct virtio_block_device *queue = block_queue(disk, i);
        if (i) {
            kernel_raw_lock_init(&queue->metadata, KERNEL_RAW_RANK_OBJECT + 1);
            queue->disk = disk;
            queue->queue_index = i;
            queue->page_allocator = disk->page_allocator;
            queue->dma_address = disk->dma_address;
            queue->timeout_ticks = disk->timeout_ticks;
            queue->transport_version = disk->transport_version;
            queue->queue_allocation_order = disk->queue_allocation_order;
            queue->read_only = disk->read_only;
#if BOAROS_COST_DIAGNOSTICS
            queue->statistics_start = disk->statistics_start;
            queue->statistics_last = disk->statistics_last;
#endif
        }
        enum virtio_block_status status = initialize_queue(queue);
        if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) return status;
        if (disk->block.write_phase_bytes > queue->block.write_phase_bytes)
            disk->block.write_phase_bytes = queue->block.write_phase_bytes;
    }
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

enum virtio_block_status virtio_block_init(
    struct virtio_block_device *device,const struct virtio_transport *transport,
    struct physical_page_allocator *page_allocator,virtio_dma_address_fn dma_address,
    uint32_t timebase_frequency)
{
    struct virtio_block_device result={0};
    enum virtio_block_status status;
    uint64_t capacity_sectors;
    if (!device || device->state || !transport || !transport->context ||
        !transport->ops.read || !transport->ops.write || !transport->ops.ack_interrupt ||
        !page_allocator || !dma_address || !timebase_frequency)
        return VIRTIO_BLOCK_DRIVER_STATUS_INVALID;
    if (transport->version!=1 && transport->version!=2) return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;
    if (transport->dma_isolated && (!transport->ops.dma_map || !transport->ops.dma_unmap))
        return VIRTIO_BLOCK_DRIVER_STATUS_INVALID;
    kernel_raw_lock_init(&result.metadata,KERNEL_RAW_RANK_OBJECT);
    result.page_allocator=page_allocator;result.dma_address=dma_address;result.transport=*transport;
    result.transport_version=transport->version;
    result.queue_allocation_order=legacy_transport(&result) ?
        VIRTIO_LEGACY_QUEUE_ALLOCATION_ORDER : VIRTIO_QUEUE_ALLOCATION_ORDER;
    result.timeout_ticks=(uint64_t)timebase_frequency*BLOCK_TIMEOUT_SECONDS;
#if BOAROS_COST_DIAGNOSTICS
    result.statistics_start=time_now();result.statistics_last=result.statistics_start;
#endif
    status = negotiate_features(&result);
    if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK) {
        return init_failure(&result, status, 1, 0);
    }

    result.queue_count = 1;
    if (result.transport.features & VIRTIO_BLOCK_FEATURE_MQ) {
        uint32_t offered;
        if (virtio_transport_config_read(&result.transport, VIRTIO_BLOCK_CONFIG_NUM_QUEUES, 2, &offered) ||
            !offered)
            return init_failure(&result, VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED, 1, 0);
        unsigned limit = kernel_cpu_get_boot_count();
        if (limit > VIRTIO_BLOCK_MAX_QUEUES) limit = VIRTIO_BLOCK_MAX_QUEUES;
        result.queue_count = offered < limit ? offered : limit;
    }
    status = initialize_queues(&result);
    if (status != VIRTIO_BLOCK_DRIVER_STATUS_OK)
        return init_failure(&result, status, 1, 1);

    capacity_sectors = read_capacity(&result);
    if (capacity_sectors == 0U ||
        capacity_sectors > UINT64_MAX / VIRTIO_BLOCK_SECTOR_SIZE) {
        return init_failure(&result,
                            VIRTIO_BLOCK_DRIVER_STATUS_DEVICE,
                            1,
                            1);
    }

    if (virtio_transport_start(&result.transport) != VIRTIO_OK)
        return init_failure(&result, VIRTIO_BLOCK_DRIVER_STATUS_DEVICE, 1, 1);

    result.block.context = device;
    result.block.raw_io_local = !legacy_transport(&result);
    result.block.read = virtio_block_read;
    result.block.read_batch = virtio_block_read_batch;
    result.block.write = result.read_only != 0U ? 0 : virtio_block_write;
    result.block.write_batch = result.read_only != 0U ? 0 : virtio_block_write_batch;
    result.block.write_batch_prio = result.read_only != 0U ? 0 : virtio_block_write_batch_prio;
    result.block.write_phase = result.read_only != 0U ? 0 : virtio_block_write_phase;
    if (!result.read_only)
        result.block.raw_window_bytes = result.max_segment_size < VIRTIO_BLOCK_TRANSFER_BYTES ?
            result.max_segment_size : VIRTIO_BLOCK_TRANSFER_BYTES;
    if (!result.read_only && result.max_zero_sectors) result.block.zero = virtio_block_zero;
    result.block.flush = virtio_block_flush;
    result.block.flush_allows_reads = 1;
    result.block.capacity_bytes =
        capacity_sectors * VIRTIO_BLOCK_SECTOR_SIZE;
    result.block.logical_block_size = VIRTIO_BLOCK_SECTOR_SIZE;
    kernel_wait_queue_init(&result.admission);
    kernel_wait_queue_init(&result.idle);
    result.state = VIRTIO_BLOCK_STATE_LIVE;
    *device = result;
    device->block.context = device;
    for (unsigned i = 1; i < device->queue_count; ++i) block_queue(device, i)->disk = device;
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

#if BOAROS_COST_DIAGNOSTICS
static void print_capacity(const char *name,unsigned limit,const struct virtio_capacity_statistics *s)
{
    block_puts(name);block_hex(limit);
    queue_fault_scalar(" peak=",s->peak);
    queue_fault_scalar(" full-ticks=",s->full_ticks);
    queue_fault_scalar(" waits=",s->waits);
    queue_fault_scalar(" waiter-ticks=",s->wait_ticks);
}
#endif
/* With the disk lock held, merge request counts without double-counting
 * shared interrupts. The inflight peak is the largest observed on one ring. */
static void merge_queue_statistics(const struct virtio_block_device *device,
                                   struct virtio_block_statistics *statistics)
{
    for (unsigned i = 1; i < device->queue_count; ++i) {
        const struct virtio_block_statistics *queue = &device->extra_queues[i - 1].statistics;
        statistics->requests += queue->requests;
        statistics->direct_requests += queue->direct_requests;
        statistics->bounce_requests += queue->bounce_requests;
        statistics->sectors_read += queue->sectors_read;
        statistics->sectors_written += queue->sectors_written;
        statistics->timeouts += queue->timeouts;
        statistics->io_errors += queue->io_errors;
        statistics->flush_requests += queue->flush_requests;
        statistics->interrupts += queue->interrupts;
        statistics->sleeps += queue->sleeps;
        statistics->wakes += queue->wakes;
        statistics->queue_waits += queue->queue_waits;
        if (statistics->max_inflight < queue->max_inflight)
            statistics->max_inflight = queue->max_inflight;
    }
}
enum virtio_block_status virtio_block_destroy(
    struct virtio_block_device *device)
{
    kernel_assert_service_context();
    KERNEL_IRQ_SCOPE(irq);
    if (!device) return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    uint32_t state=__atomic_load_n(&device->state,__ATOMIC_RELAXED);
    if (state!=VIRTIO_BLOCK_STATE_LIVE && state!=VIRTIO_BLOCK_STATE_FAILED)
        return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
        if (device->state != VIRTIO_BLOCK_STATE_LIVE && device->state != VIRTIO_BLOCK_STATE_FAILED)
            return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
        LOCK_OTHER_RINGS(device);
        if (__atomic_load_n(&device->resetting,__ATOMIC_ACQUIRE))
            return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
        for (unsigned index = 0; index < device->queue_count; ++index) {
            struct virtio_block_device *queue = block_queue(device, index);
            if (queue->active || queue->single_read_first || queue->batch_claimed ||
                queue->free_slots != (1U << slot_count(queue)) - 1)
                return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
            struct kernel_wait_queue *queues[] = {&device->admission, &device->idle,
                &queue->slots, &queue->slots_low, &queue->descriptors, &queue->workspaces};
            for (unsigned i = 0; i < sizeof(queues)/sizeof(queues[0]); ++i) {
                KERNEL_IRQ_LOCK_SCOPE(wait_guard, &queues[i]->lock);
                if (queues[i]->head || queues[i]->borrows) return VIRTIO_BLOCK_DRIVER_STATUS_STATE;
            }
        }
        /* 停止新调用后才复位和释放；配置/IRQ注销仍在CPU0完成。 */
        __atomic_store_n(&device->state,VIRTIO_BLOCK_STATE_DESTROYED,__ATOMIC_RELAXED);
    }
    /* 普通计数保持可见；详细时间只由成本诊断构建累计和打印。 */
    struct virtio_block_statistics statistics;
    virtio_block_get_statistics(device, &statistics);
    block_puts("BoarOS: block final device=");
    block_hex((unsigned long)device->block.device_number);
    block_puts(" requests="); block_hex(statistics.requests);
    block_puts(" max-inflight="); block_hex(statistics.max_inflight);
#if BOAROS_COST_DIAGNOSTICS
    print_capacity(" slots=",slot_count(device),&statistics.slots);
    print_capacity(" descriptors=",device->queue_size,&statistics.descriptors);
    print_capacity(" workspaces=",slot_count(device),&statistics.workspaces);
    queue_fault_scalar(" low-reserve-waits=",statistics.priority_waits);
    queue_fault_scalar(" completion-or-capacity-waits=",statistics.completion_or_capacity_waits);
    block_puts(" inflight-ticks="); block_hex(statistics.inflight_ticks);
    block_puts(" busy-ticks="); block_hex(statistics.busy_ticks);
    block_puts(" total-ticks="); block_hex(statistics.total_ticks);
    block_puts(" wait-ticks="); block_hex(statistics.queue_wait_ticks);
    block_puts(" service-ticks="); block_hex(statistics.service_ticks);
#endif
    block_puts(" timeouts="); block_hex(statistics.timeouts);
    block_puts(" errors="); block_hex(statistics.io_errors);
    block_puts(" flushes="); block_hex(statistics.flush_requests);
    kernel_console_putc('\n');
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
        LOCK_OTHER_RINGS(device);
        device_reset(device);
    }
    if (device->irq_source) { device->transport.ops.unregister_irq(device->transport.context,device->irq_source,device); device->irq_source = 0; }
    for (unsigned i = 0; i < device->queue_count; ++i) {
        struct virtio_block_device *queue = block_queue(device, i);
        block_puts("VirtIO blk disk="); block_hex(device->block.device_number);
        block_puts(" queue="); block_hex(i);
        block_puts(" requests="); block_hex(queue->statistics.requests);
        block_puts(" interrupts="); block_hex(queue->statistics.interrupts);
        kernel_console_putc('\n');
    }
    unsigned queue_count = device->queue_count;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
        merge_queue_statistics(device, &device->statistics);
        device->queue_count = 1;
    }
    release_extra_queues(device, queue_count);
    release_queue_storage(device);

    KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
    device->block.context = 0;
    device->block.read = 0;
    device->block.read_batch = 0;
    device->block.write = 0;
    device->block.write_batch = 0;
    device->block.write_batch_prio = 0;
    device->block.write_phase = 0;
    device->block.write_phase_bytes = 0;
    device->block.raw_window_bytes = 0;
    device->block.zero = 0;
    device->block.flush = 0;
    device->block.cache_mode = KERNEL_BLOCK_CACHE_UNKNOWN;
    device->block.capacity_bytes = 0U;
    device->block.logical_block_size = 0U;
    device->queue_memory = 0;
    device->queue_physical_address = 0;
    device->queue = (struct virtio_split_queue){0};
    return VIRTIO_BLOCK_DRIVER_STATUS_OK;
}

void virtio_block_get_statistics(
    const struct virtio_block_device *device,
    struct virtio_block_statistics *statistics)
{
    if (!device || !statistics) return;
    uint32_t state=__atomic_load_n(&device->state,__ATOMIC_RELAXED);
    if (state != VIRTIO_BLOCK_STATE_LIVE && state != VIRTIO_BLOCK_STATE_FAILED &&
        state != VIRTIO_BLOCK_STATE_DESTROYED) return;

    KERNEL_IRQ_LOCK_SCOPE(guard,&((struct virtio_block_device *)device)->metadata);
    LOCK_OTHER_RINGS((struct virtio_block_device *)device);
    *statistics = device->statistics;
    merge_queue_statistics(device, statistics);
#if BOAROS_COST_DIAGNOSTICS
    uint64_t now = time_now();
    uint64_t elapsed = now - device->statistics_last;
    statistics->inflight_ticks += (uint64_t)device->queue.inflight * elapsed;
    if (device->queue.inflight) statistics->busy_ticks += elapsed;
    statistics->total_ticks = now - device->statistics_start;
    if (statistics->slots.used==slot_count(device))
        statistics->slots.full_ticks+=now-statistics->slots.full_since;
    if (statistics->descriptors.used==device->queue_size)
        statistics->descriptors.full_ticks+=now-statistics->descriptors.full_since;
    if (statistics->workspaces.used==slot_count(device))
        statistics->workspaces.full_ticks+=now-statistics->workspaces.full_since;
#endif
}
