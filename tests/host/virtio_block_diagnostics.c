#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "virtio_mmio_block_native.c"

static uint32_t registers[128];
#define MODEL_POOL_PAGES (VIRTIO_BLOCK_BATCH_POOL_PAGES + VIRTIO_BLOCK_INDIRECT_POOL_PAGES)
static void *queue_allocation, *workspace_allocation[MODEL_POOL_PAGES];
static unsigned release_batch_slot;
static unsigned fail_workspace;
static size_t allocation_size;
static unsigned allocations;
static unsigned releases;
static uint64_t clock_value;
static uint64_t complete_at;
#define caller (*kernel_io_context_current())
static _Thread_local struct kernel_cpu block_cpu = {.initialized=KERNEL_CPU_INITIALIZED};
void *allocator_host_cpu_get(void) { return &block_cpu; }
static unsigned wake_paused, wake_release;
static char diagnostic[8192];
static size_t diagnostic_length;
static enum fault_kind {
    NORMAL, DEVICE_IO, DEVICE_UNSUPPORTED, USED_OVERFLOW, INVALID_ID,
    MISALIGNED_ID, ZERO_LENGTH, FREE_SLOT, DUPLICATE_SLOT, INVALID_STATUS,
    NO_COMPLETION, MANUAL_COMPLETION, BATCH_READ, SG_BATCH
} fault;
static int injected, final_statistics;
static unsigned batch_mode, batch_popped, batch_pushed;
static int batch_is_write;
static struct virtio_block_device *wait_irq_device;
static unsigned advance_irq_deadline;
static unsigned char batch_output[96][8192] __attribute__((aligned(4096)));
static unsigned char sg_disk[1048576];
static unsigned notifications, first_notify_heads, sg_max_segments, park_calls;
static unsigned sg_fail_sector;
static void (*at_scheduler_park)(struct kernel_wait_queue *);
static unsigned sg_max_bytes, ack_calls;
static unsigned indirect_heads, fragment_dma;
static uint32_t sg_used_length = UINT32_MAX;
static unsigned char sg_read_status;
static uint32_t (*underlying_ack)(void *);
static void (*after_snapshot)(void);
static unsigned completion_snapshots;
static struct kernel_wait_queue *late_wait_queue;
static struct kernel_wait_node late_waiter;
static unsigned late_wakes;
static enum kernel_block_status publish_for_test(struct virtio_block_device *device,
    struct block_request *request,uint32_t type,uint64_t sector,uint64_t address,uint32_t size,int bounce)
{
    KERNEL_RAW_SCOPE(guard,&device->metadata);
    return publish_request_locked(device,request,type,sector,address,size,bounce);
}
static void collect_for_test(struct virtio_block_device *device)
{
    KERNEL_RAW_SCOPE(guard,&device->metadata);
    collect_used_locked(device);
}
uint16_t __real_virtio_split_completion_index(const struct virtio_split_queue *);
uint16_t __wrap_virtio_split_completion_index(const struct virtio_split_queue *queue)
{
    uint16_t end = __real_virtio_split_completion_index(queue);
    completion_snapshots++;
    if (after_snapshot) {
        void (*hook)(void) = after_snapshot;
        after_snapshot = NULL;
        hook();
    }
    return end;
}
static unsigned phase_hold, phase_held_head, phase_later_completed;
static unsigned char *phase_held_status;
static struct wire_descriptor *held_table;
static unsigned held_table_bytes;
static unsigned char held_descriptors[64 * 16];
static void (*underlying_write)(void *, enum virtio_register, uint32_t);
static void sg_device_step(void);
static uint32_t observed_ack(void *context)
{ ack_calls++; return underlying_ack(context); }

static void observed_write(void *context, enum virtio_register reg, uint32_t value)
{
    underlying_write(context, reg, value);
    if (reg == VIRTIO_REG_QUEUE_NOTIFY) {
        notifications++;
        if (fault == SG_BATCH) sg_device_step();
    }
}

/* Independent wire records, from the VirtIO split-ring ABI. */
struct wire_descriptor {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
} __attribute__((packed));
struct wire_completion { uint32_t id, length; };

static void *physical_pointer(uint64_t address, size_t size)
{
    if (address >= UINT64_C(0x84000000)) {
        uint64_t offset = address - UINT64_C(0x84000000);
        unsigned within = offset % 8192;
        assert(fragment_dma && within < 4096 && size <= 4096 - within);
        offset = offset / 8192 * 4096 + within;
        assert(offset < sizeof(batch_output) && size <= sizeof(batch_output) - offset);
        return (unsigned char *)batch_output + offset;
    }
    if (address >= UINT64_C(0x83000000)) {
        uint64_t offset = address - UINT64_C(0x83000000);
        unsigned i = offset / 4096, within = offset % 4096;
        assert(i < MODEL_POOL_PAGES && workspace_allocation[i] && size <= 4096 - within);
        return (unsigned char *)workspace_allocation[i] + within;
    }
    if (address >= UINT64_C(0x82000000)) {
        uint64_t offset = address - UINT64_C(0x82000000);
        assert(offset <= sizeof(batch_output) && size <= sizeof(batch_output) - offset);
        return (unsigned char *)batch_output + offset;
    }
    assert(address >= UINT64_C(0x81000000));
    uint64_t offset = address - UINT64_C(0x81000000);
    assert(offset <= allocation_size && size <= allocation_size - offset);
    return (unsigned char *)queue_allocation + offset;
}

static uint64_t register_address(unsigned low)
{
    return registers[low / 4] | ((uint64_t)registers[(low + 4) / 4] << 32);
}

/* Decode each wire chain without using the driver's request layout. Complete
 * in reverse order, and publish used before delivering any simulated IRQ. */
static void sg_device_step(void)
{
    unsigned size = registers[0x38 / 4];
    uint64_t base = registers[1] == 1 ? (uint64_t)registers[0x40 / 4] << 12 : register_address(0x80);
    struct wire_descriptor *ring = physical_pointer(base, size * 16);
    uint16_t *available = physical_pointer(registers[1] == 1 ? base + size * 16 : register_address(0x90), 4 + size * 2);
    uint16_t *used = physical_pointer(registers[1] == 1 ? base + 4096 : register_address(0xa0), 4 + size * 8);
    struct wire_completion *done = (void *)(used + 2);
    unsigned count = (uint16_t)(available[1] - batch_popped), first = batch_popped;
    assert((count || phase_held_status) && count <= 8);
    if (notifications == 1) first_notify_heads = count;
    batch_popped += count;
    for (unsigned n = count; n; n--) {
        unsigned head = available[2 + (first + n - 1) % size], start = head, segments = 0;
        assert(head < size);
        struct wire_descriptor *d = ring;
        unsigned chain_size = size;
        if (ring[head].flags == 4) {
            assert((registers[0x10 / 4] & (1U << 28)) && !ring[head].next);
            assert(!(ring[head].length % 16) && !(ring[head].address % 16));
            chain_size = ring[head].length / 16;
            assert(chain_size >= 3 && chain_size <= size);
            d = physical_pointer(ring[head].address, ring[head].length);
            start = 0;
            indirect_heads++;
        }
        unsigned at = start;
        assert(d[start].flags == 1 && d[start].length == 16);
        unsigned char *header = physical_pointer(d[start].address, 16);
        uint32_t type; uint64_t sector;
        memcpy(&type, header, 4); memcpy(&sector, header + 8, 8);
        assert(type == 0 || type == 1 || type == 4);
        if (phase_hold && sector>=32) phase_later_completed=1;
        uint64_t offset = sector * 512;
        unsigned bytes = 0;
        int error = sector == sg_fail_sector;
        uint32_t reported = type == 0 ? sg_used_length : UINT32_MAX;
        unsigned writable = 0;
        if (reported != UINT32_MAX)
            for (unsigned part = start;; part = d[part].next) {
                if (d[part].flags & 2) writable += d[part].length;
                if (!(d[part].flags & 1)) break;
            }
        while (d[at].flags & 1) {
            at = d[at].next;
            assert(at < chain_size);
            if (!(d[at].flags & 1)) break;
            assert(d[at].flags == (type == 0 ? 3 : 1));
            assert(d[at].length && !(d[at].length % 512));
            if (registers[0x108 / 4]) assert(d[at].length <= registers[0x108 / 4]);
            if (registers[0x10c / 4]) assert(segments < registers[0x10c / 4]);
            assert(offset + d[at].length <= sizeof(sg_disk));
            unsigned char *buffer = physical_pointer(d[at].address, d[at].length);
            if (!error && (reported == UINT32_MAX || reported >= writable)) {
                if (type == 0) memcpy(buffer, sg_disk + offset, d[at].length);
                else memcpy(sg_disk + offset, buffer, d[at].length);
            }
            offset += d[at].length; bytes += d[at].length; segments++;
            assert(segments + 2 <= chain_size);
        }
        assert(d[at].flags == 2 && d[at].length == 1);
        if (segments > sg_max_segments) sg_max_segments = segments;
        if (bytes>sg_max_bytes) sg_max_bytes=bytes;
        if (phase_hold && !sector) {
            phase_held_head=head;
            phase_held_status=physical_pointer(d[at].address,1);
            if (d != ring) {
                held_table = d;
                held_table_bytes = chain_size * sizeof(*d);
                memcpy(held_descriptors, d, held_table_bytes);
            }
            continue;
        }
        *(unsigned char *)physical_pointer(d[at].address, 1) =
            reported != UINT32_MAX ? sg_read_status : error ? 1 : 0;
        done[batch_pushed++ % size] = (struct wire_completion){head,
            reported != UINT32_MAX ? reported : error || type != 0 ? 1 : bytes + 1};
        if (reported != UINT32_MAX) sg_used_length = UINT32_MAX;
    }
    if (phase_hold == 1 && phase_later_completed && phase_held_status) {
        if (held_table) {
            assert(!memcmp(held_descriptors, held_table, held_table_bytes));
            held_table = NULL;
        }
        *phase_held_status=0;
        done[batch_pushed++ % size]=(struct wire_completion){phase_held_head,1};
        phase_held_status=NULL;
    }
    used[1] = (uint16_t)batch_pushed;
    registers[0x60 / 4] = 1;
}

static void read_batch_device(void)
{
    if (!queue_allocation || !(registers[0x70 / 4] & 4)) return;
    unsigned queue_size = registers[0x38 / 4];
    uint64_t descriptors_at = registers[4 / 4] == 1 ? (uint64_t)registers[0x40 / 4] << 12 : register_address(0x80);
    if (!descriptors_at) return;
    uint64_t available_at = registers[4 / 4] == 1 ? descriptors_at + queue_size * 16 : register_address(0x90);
    uint64_t used_at = registers[4 / 4] == 1 ? descriptors_at + 4096 : register_address(0xa0);
    uint16_t *available = physical_pointer(available_at, 4 + queue_size * 2);
    unsigned count = (uint16_t)(available[1] - batch_popped);
    if (!count || (!batch_popped && count < 8)) return;
    assert(count <= 8);
    struct wire_descriptor *descriptors = physical_pointer(descriptors_at, queue_size * 16);
    uint16_t *used = physical_pointer(used_at, 4 + queue_size * 8);
    struct wire_completion *completions = (void *)(used + 2);
    unsigned first = batch_popped; batch_popped += count;
    for (unsigned n = count; n > 0; n--) {
        unsigned head = available[2 + (first + n - 1) % queue_size];
        const unsigned char *header = physical_pointer(descriptors[head].address, 16);
        uint32_t type; uint64_t sector;
        memcpy(&type, header, 4); memcpy(&sector, header + 8, 8);
        assert(type == (batch_is_write ? 1U : 0U));
        unsigned data = descriptors[head].next, tail = descriptors[data].next;
        assert(descriptors[data].flags == (batch_is_write ? 1 : 3) && descriptors[tail].flags == 2);
        unsigned index = (unsigned)(sector / 8);
        assert(index < 8);
        /* 一个错误不能使仍被设备持有的另一span提前回收。 */
        if ((batch_mode == 2 || batch_mode == 3) && index == 7) continue;
        int error = ((batch_mode == 1 || batch_mode == 3) && index == 3) ||
            (batch_mode == 6 && index == 3 && sector % 8 == 1);
        if (!error) {
            unsigned char *out = physical_pointer(descriptors[data].address, descriptors[data].length);
            for (unsigned i = 0; i < descriptors[data].length; i++) {
                unsigned char expected = (unsigned char)((sector * 512 + i) * 7 + 3);
                if (batch_is_write) assert(out[i] == expected);
                else out[i] = expected;
            }
        }
        *(unsigned char *)physical_pointer(descriptors[tail].address, 1) = error ? 1 : 0;
        completions[batch_pushed++ % queue_size] = (struct wire_completion){head, error || batch_is_write ? 1 : descriptors[data].length + 1};
    }
    used[1] = (uint16_t)batch_pushed;
    registers[0x60 / 4] = 1;
}

uint64_t host_block_time(void)
{
    clock_value += 1;
    if (fault == BATCH_READ) { read_batch_device(); return clock_value; }
    if (!queue_allocation || injected || fault >= NO_COMPLETION || clock_value < complete_at) return clock_value;
    unsigned queue_size = registers[0x38 / 4];
    uint64_t descriptor_address, available_address, used_address;
    if (registers[4 / 4] == 1) {
        descriptor_address = (uint64_t)registers[0x40 / 4] << 12;
        available_address = descriptor_address + queue_size * 16;
        used_address = descriptor_address + 4096;
    } else {
        descriptor_address = register_address(0x80);
        available_address = register_address(0x90);
        used_address = register_address(0xa0);
    }
    if (descriptor_address == 0) return clock_value;
    uint16_t *available = physical_pointer(available_address, 6);
    if (available[1] == 0) return clock_value;
    assert(available[1] == 1);
    struct wire_descriptor *descriptors = physical_pointer(descriptor_address,
                                                           queue_size * 16);
    unsigned head = available[2];
    unsigned status_descriptor = head;
    unsigned writable = 0, descriptor = head;
    for (;;) {
        if (descriptors[descriptor].flags & 2) writable += descriptors[descriptor].length;
        if (!(descriptors[descriptor].flags & 1)) break;
        descriptor = descriptors[descriptor].next;
    }
    while (descriptors[status_descriptor].flags & 1)
        status_descriptor = descriptors[status_descriptor].next;
    unsigned char *status = physical_pointer(descriptors[status_descriptor].address, 1);
    *status = fault == DEVICE_IO ? 1 : fault == DEVICE_UNSUPPORTED ? 2 :
        fault == INVALID_STATUS ? 7 : 0;
    uint16_t *used = physical_pointer(used_address, 4 + queue_size * 8);
    struct wire_completion *completion = (void *)(used + 2);
    completion[0] = (struct wire_completion){
        fault == INVALID_ID ? UINT32_MAX : fault == MISALIGNED_ID ? 1 :
        fault == FREE_SLOT ? 3 : head,
        fault == ZERO_LENGTH ? 0 : writable
    };
    if (fault == DUPLICATE_SLOT) completion[1] = completion[0];
    used[1] = fault == USED_OVERFLOW ? 9 : fault == DUPLICATE_SLOT ? 2 : 1;
    registers[0x60 / 4] = 1;
    injected = 1;
    return clock_value;
}

void virt_uart_putc(char character)
{
    if (final_statistics) return; /* 销毁统计不属于reset前的故障快照。 */
    /* Every queue-fault scalar must be captured before reset changes MMIO. */
    assert(registers[0x70 / 4] != 0);
    assert(diagnostic_length + 1 < sizeof(diagnostic));
    diagnostic[diagnostic_length++] = character;
    diagnostic[diagnostic_length] = 0;
}
void virt_uart_puts(const char *text)
{
    while (*text) virt_uart_putc(*text++);
}
void virt_uart_put_hex(unsigned long value)
{
    char text[2 + sizeof(value) * 2 + 1];
    snprintf(text, sizeof(text), "0x%lx", value);
    virt_uart_puts(text);
}
void kernel_console_putc(char c) { virt_uart_putc(c); }
int kernel_scheduler_can_sleep(void) { return 1; }
int riscv_plic_in_interrupt(void) { return 0; }
int riscv_plic_register(uint32_t source, void (*handler)(void *), void *owner)
{ (void)source; (void)handler; (void)owner; return 1; }
void riscv_plic_unregister(uint32_t source, void *owner)
{ (void)source; (void)owner; }
static struct kernel_wait_queue *watched_queues[3];
static unsigned watched_wakes[3];
enum kernel_scheduler_status kernel_wait_node_bind(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, const struct kernel_wait_token *token)
{
    assert(queue && node->task == token->task && token->generation && !node->queue);
    node->queue = queue;
    return KERNEL_SCHEDULER_STATUS_OK;
}
void kernel_wait_queue_init(struct kernel_wait_queue *queue)
{ memset(queue, 0, sizeof(*queue));kernel_raw_lock_init(&queue->lock,KERNEL_RAW_RANK_WAIT_QUEUE); }
enum kernel_scheduler_status kernel_wait_queue_wake_all(struct kernel_wait_queue *queue)
{
    int watched = 0;
    for (unsigned i = 0; i < 3; i++) if (queue == watched_queues[i]) {
        watched_wakes[i]++; watched = 1;
    }
    if (watched) return KERNEL_SCHEDULER_STATUS_OK;
    if (queue==late_wait_queue) {
        assert(queue->head==&late_waiter && queue->tail==&late_waiter && late_waiter.queue==queue);
        queue->head=queue->tail=NULL; late_waiter.queue=NULL; late_wakes++;
        __atomic_store_n(&queue->registrations,0,__ATOMIC_RELEASE);
    } else assert(queue->head == NULL);
    return KERNEL_SCHEDULER_STATUS_OK;
}
int kernel_wait_notification_prepare(struct kernel_wait_queue *queue,
    struct kernel_wait_notification *notification, uint64_t event)
{
    assert(!event && kernel_wait_queue_registrations(queue));
    notification->queue = queue;
    notification->direct = queue == late_wait_queue && late_waiter.generation;
    if (notification->direct)
        notification->token = (struct kernel_wait_token){late_waiter.task, late_waiter.generation};
    return 1;
}
void kernel_wait_notification_wake(struct kernel_wait_notification *notification)
{
    if (notification->direct) {
        assert(!block_cpu.raw_locks && !arch_interrupt_is_enabled());
        assert(notification->token.task == late_waiter.task &&
            notification->token.generation == late_waiter.generation);
        __atomic_store_n(&wake_paused,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&wake_release,__ATOMIC_ACQUIRE)) {}
    }
    assert(!kernel_wait_queue_wake_all(notification->queue));
}
enum kernel_scheduler_status kernel_scheduler_block_current(struct kernel_wait_queue *queue,
    uint64_t deadline, int interruptible, enum kernel_wait_wake_reason *reason)
{
    (void)queue; (void)interruptible;
    assert(!block_cpu.raw_locks && !block_cpu.preempt_depth);
    park_calls++;
    if (at_scheduler_park) {
        at_scheduler_park(queue);
        *reason = KERNEL_WAIT_WOKEN;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (advance_irq_deadline) {
#if BOAROS_VIRTIO_ICOUNT
        assert(wait_irq_device && !deadline && complete_at > clock_value);
        clock_value = complete_at - 1;
        host_block_time();
        *reason = KERNEL_WAIT_WOKEN;
        block_irq(wait_irq_device);
        return KERNEL_SCHEDULER_STATUS_OK;
#endif
        assert(wait_irq_device && deadline > clock_value);
        uint64_t next = fault == NO_COMPLETION || complete_at >= deadline ? deadline : complete_at;
        clock_value = next - 1;
        host_block_time();
        *reason = next == deadline ? KERNEL_WAIT_TIMEOUT : KERNEL_WAIT_WOKEN;
        if (*reason == KERNEL_WAIT_WOKEN) block_irq(wait_irq_device);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (fault == SG_BATCH && wait_irq_device && !release_batch_slot)
        assert(wait_irq_device->queue.inflight && "no submitted DMA can free capacity");
    if (wait_irq_device) {
        if (release_batch_slot) {
            wait_irq_device->batch_claimed &= ~(1U << (release_batch_slot - 1));
            release_batch_slot = 0;
        } else block_irq(wait_irq_device);
        *reason = KERNEL_WAIT_WOKEN;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    abort();
}
enum physical_page_status physical_page_allocate_order(struct physical_page_allocator *allocator,
                                                       uint32_t order, uint64_t *physical)
{
    (void)allocator;
    if (!order) {
        unsigned i;
        for (i = 0; i < MODEL_POOL_PAGES; i++) if (!workspace_allocation[i]) break;
        assert(i < MODEL_POOL_PAGES);
        if (fail_workspace && i >= fail_workspace - 1) return PHYSICAL_PAGE_STATUS_EMPTY;
        workspace_allocation[i] = calloc(1, 4096);
        assert(workspace_allocation[i]);
        *physical = UINT64_C(0x83000000) + i * 4096; allocations++;
        return PHYSICAL_PAGE_STATUS_OK;
    }
    assert(queue_allocation == NULL);
    allocation_size = 4096U << order;
    queue_allocation = calloc(1, allocation_size);
    assert(queue_allocation != NULL);
    *physical = UINT64_C(0x81000000);
    ++allocations;
    return PHYSICAL_PAGE_STATUS_OK;
}
enum physical_page_status physical_page_resolve(const struct physical_page_allocator *allocator,
                                                uint64_t physical, void **pointer)
{
    (void)allocator;
    if (physical >= UINT64_C(0x83000000)) {
        unsigned i = (physical - UINT64_C(0x83000000)) / 4096;
        assert(i < MODEL_POOL_PAGES && workspace_allocation[i]);
        *pointer = workspace_allocation[i]; return PHYSICAL_PAGE_STATUS_OK;
    }
    assert(physical == UINT64_C(0x81000000));
    *pointer = queue_allocation;
    return PHYSICAL_PAGE_STATUS_OK;
}
enum physical_page_status physical_page_release_order(struct physical_page_allocator *allocator,
                                                      uint64_t physical, uint32_t order)
{
    (void)allocator;
    if (physical >= UINT64_C(0x83000000)) {
        unsigned i = (physical - UINT64_C(0x83000000)) / 4096;
        assert(!order && i < MODEL_POOL_PAGES && workspace_allocation[i]);
        assert(!(registers[0x70 / 4] & 4U));
        free(workspace_allocation[i]); workspace_allocation[i] = NULL; releases++;
        return PHYSICAL_PAGE_STATUS_OK;
    }
    assert(registers[0x70 / 4] == 0);
    assert(physical == UINT64_C(0x81000000));
    assert(allocation_size == (4096U << order));
    free(queue_allocation);
    queue_allocation = NULL;
    ++releases;
    return PHYSICAL_PAGE_STATUS_OK;
}
static int dma_address(const void *pointer, uint64_t size, uint64_t *physical)
{
    if (fault == BATCH_READ || fault == SG_BATCH) {
        uintptr_t offset = (uintptr_t)pointer - (uintptr_t)batch_output;
        assert(offset < sizeof(batch_output) && size <= sizeof(batch_output) - offset);
        if (fragment_dma) {
            unsigned within = offset % 4096;
            if (size > 4096 - within) return 0;
            *physical = UINT64_C(0x84000000) + offset / 4096 * 8192 + within;
            return 1;
        }
        *physical = UINT64_C(0x82000000) + offset; return 1;
    }
    assert(pointer != NULL && size == 512);
    *physical = UINT64_C(0x82000000);
    return 1;
}
static uint64_t field(const char *name)
{
    const char *at = strstr(diagnostic, name);
    assert(at != NULL);
    return strtoull(at + strlen(name), NULL, 0);
}

#ifdef HOST_ALTERNATE_TRANSPORT
static unsigned alternate_accesses;
static unsigned transport_offset(enum virtio_register reg)
{
    static const unsigned offsets[]={0x70,0x14,0x10,0x24,0x20,0x30,0x34,0x38,
        0x44,0x28,0x3c,0x40,0x50,0x80,0x84,0x90,0x94,0xa0,0xa4,0xfc,0x100,0x104};
    assert((unsigned)reg<sizeof(offsets)/sizeof(offsets[0]));
    return offsets[reg];
}
static uint32_t alternate_read(void *context,enum virtio_register reg)
{
    assert(context==&alternate_accesses);alternate_accesses++;
    return registers[transport_offset(reg)/4];
}
static void alternate_write(void *context,enum virtio_register reg,uint32_t value)
{
    assert(context==&alternate_accesses);alternate_accesses++;
    registers[transport_offset(reg)/4]=value;
}
static uint32_t alternate_ack(void *context)
{
    assert(context==&alternate_accesses);alternate_accesses++;
    uint32_t pending=registers[0x60/4];registers[0x60/4]=0;
    return pending;
}
static uint32_t alternate_config(void *context,uint32_t offset,unsigned width)
{ assert(context==&alternate_accesses && width==4 && offset<16);alternate_accesses++;return registers[(0x100+offset)/4]; }
static const struct virtio_transport_ops alternate_ops={
    .read=alternate_read,.write=alternate_write,.config_read=alternate_config,.ack_interrupt=alternate_ack};
#endif
static enum riscv_virtio_mmio_block_status initialize_model(
    struct riscv_virtio_mmio_block *device,volatile void *mmio,uint64_t size,
    struct physical_page_allocator *allocator,riscv_virtio_dma_address_fn dma,uint32_t frequency)
{
    enum riscv_virtio_mmio_block_status result;
#ifdef HOST_ALTERNATE_TRANSPORT
    (void)mmio;(void)size;
    struct virtio_transport transport={.context=&alternate_accesses,
        .ops=alternate_ops,.version=registers[1],.config_size=16};
    result = virtio_block_init(device,&transport,allocator,dma,frequency);
#else
    result = riscv_virtio_mmio_block_init(device,mmio,size,allocator,dma,frequency);
#endif
    if (result == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK) {
        underlying_write = device->transport.ops.write;
        device->transport.ops.write = observed_write;
        underlying_ack = device->transport.ops.ack_interrupt;
        device->transport.ops.ack_interrupt = observed_ack;
    }
    return result;
}

static enum riscv_virtio_mmio_block_status destroy_model(struct riscv_virtio_mmio_block *device)
{
    final_statistics = 1;
    enum riscv_virtio_mmio_block_status result = riscv_virtio_mmio_block_destroy(device);
    final_statistics = 0;
    return result;
}
static struct virtio_block_device *terminal_wait_device;
static void terminal_waiter(void)
{
    late_wait_queue = &request_at(terminal_wait_device, 0)->done;
    late_waiter = (struct kernel_wait_node){.queue = late_wait_queue};
    late_wait_queue->head = late_wait_queue->tail = &late_waiter;
    __atomic_store_n(&late_wait_queue->registrations,1,__ATOMIC_RELEASE);
}

static void run_case(unsigned version, enum fault_kind kind)
{
    static const char *reasons[] = {
        NULL, NULL, NULL, "used-overflow", "used-element", "used-element",
        "used-element", "slot-state", "slot-state", "device-status", "timeout"
    };
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    unsigned char buffer[512];
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976;
    registers[1] = version;
    registers[2] = 2;
    registers[0x10 / 4] = 1;
    registers[0x34 / 4] = 32;
    registers[0x100 / 4] = 16;
    clock_value = 0;
    injected = 0;
    fault = kind;
    diagnostic[0] = 0;
    diagnostic_length = 0;
    assert(initialize_model(&device, registers, sizeof(registers),
        &allocator, dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    /* A diagnostic may print opaque owner/completion values, never follow them.
     * The free slot cannot participate in reset or the caller's real I/O owner. */
    request_at(&device, 7)->owner = (struct kernel_io_context *)(uintptr_t)1;
    request_at(&device, 7)->completion = (struct kernel_wait_queue *)(uintptr_t)3;
    if (kind == DUPLICATE_SLOT) {
        terminal_wait_device = &device; after_snapshot = terminal_waiter; late_wakes = 0;
    }
    enum kernel_block_status result = device.block.read(device.block.context, 0,
                                                       buffer, sizeof(buffer));
    if (kind == DUPLICATE_SLOT) {
        assert(late_wakes == 1 && !late_waiter.queue);
        terminal_wait_device = NULL; late_wait_queue = NULL;
    }
    /* A second completion fails the device after the first valid completion;
     * it must not rewrite an already-complete request's actual result. */
    assert(result == (kind == NORMAL || kind == DUPLICATE_SLOT ? KERNEL_BLOCK_STATUS_OK :
        kind == DEVICE_UNSUPPORTED ? KERNEL_BLOCK_STATUS_UNSUPPORTED :
        kind == NO_COMPLETION ? KERNEL_BLOCK_STATUS_TIMEOUT : KERNEL_BLOCK_STATUS_IO));
    assert(device.active == 0 && device.queue.inflight == 0);
    assert(request_at(&device, 0)->state == 0 && request_at(&device, 0)->owner == NULL);
    if (kind <= DEVICE_UNSUPPORTED || (version == 2 && kind == ZERO_LENGTH)) {
        assert(diagnostic[0] == 0);
        assert(device_live(&device));
    } else {
        assert(strstr(diagnostic, reasons[kind]) != NULL);
        #ifdef HOST_ALTERNATE_TRANSPORT
        assert(field("transport_context=") == (uintptr_t)&alternate_accesses);
#else
        assert(field("transport_context=") == (uintptr_t)registers);
#endif
        assert(field("queue=") == (uintptr_t)queue_allocation);
        assert(field("transport=") == version);
        assert(field("avail=") == 1);
        assert(field("used=") == (kind == NO_COMPLETION ? 0 : kind == USED_OVERFLOW ? 9 : kind == DUPLICATE_SLOT ? 2 : 1));
        assert(field("observed_count=") == (kind == NO_COMPLETION ? 0 : kind == USED_OVERFLOW ? 9 : kind == DUPLICATE_SLOT ? 2 : 1));
        assert(field("consumed=") == (kind == NO_COMPLETION || kind == USED_OVERFLOW ? 0 : kind == DUPLICATE_SLOT ? 2 : 1));
        assert(field("published=") == (kind == DUPLICATE_SLOT ? 0 : 1));
        assert(field("complete=") == (kind == DUPLICATE_SLOT ? 1 : 0));
        /* Queue ownership ends at a valid used item, even if block status is
         * then invalid; the pending business owner is still reset/completed. */
        assert(field("inflight=") == (kind == DUPLICATE_SLOT || kind == INVALID_STATUS ? 0 : 1));
        assert(field("active=") == 1);
        assert(field("device_status=") == (version == 1 ? 7 : 15));
        assert(field("interrupt=") == (kind == NO_COMPLETION ? 0 : 1));
        if (kind != USED_OVERFLOW && kind != NO_COMPLETION) {
            assert(field("item_index=") == (kind == DUPLICATE_SLOT ? 1 : 0));
            assert(field("id=") == (kind == INVALID_ID ? UINT32_MAX :
                kind == MISALIGNED_ID ? 1 : kind == FREE_SLOT ? 3 : 0));
            assert(field("length=") == (kind == ZERO_LENGTH ? 0 : 513));
        }
        if (kind == NO_COMPLETION) {
            assert(device.statistics.timeouts == 1);
            assert(strstr(diagnostic, "item_index=") == NULL);
        }
        assert(field("owner=") == (uintptr_t)&caller);
        assert(strstr(diagnostic, "owner=0x1 completion=0x3") != NULL);
        assert(registers[0x70 / 4] == 0);
        assert(device.state == VIRTIO_BLOCK_STATE_FAILED);
        size_t logged = diagnostic_length;
        assert(device.block.read(device.block.context, 0, buffer, sizeof(buffer)) == KERNEL_BLOCK_STATUS_IO);
        assert(diagnostic_length == logged && device.statistics.requests == 1);
    }
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(allocations == releases);
    printf("PASS block-diagnostics transport=%u case=%u\n", version, kind);
}

/* Device-side pop/push accounting is independent of guest last_used_index.
 * Reuse eight owner slots across a complete 16-bit index wrap, with reversed
 * completions and repeated IRQs. No metadata corruption or special workload. */
static void queue_reuse_case(unsigned version)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976;
    registers[1] = version;
    registers[2] = 2;
    registers[0x10 / 4] = 1;
    registers[0x34 / 4] = 32;
    registers[0x100 / 4] = 16;
    clock_value = 0;
    fault = MANUAL_COMPLETION;
    diagnostic_length = 0;
    diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers),
        &allocator, dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    uint64_t descriptor_address = version == 1
        ? (uint64_t)registers[0x40 / 4] << 12 : register_address(0x80);
    uint64_t available_address = version == 1
        ? descriptor_address + registers[0x38 / 4] * 16 : register_address(0x90);
    uint64_t used_address = version == 1
        ? descriptor_address + 4096 : register_address(0xa0);
    struct wire_descriptor *descriptors = physical_pointer(descriptor_address, 32 * 16);
    uint16_t *available = physical_pointer(available_address, 4 + 32 * 2);
    uint16_t *used = physical_pointer(used_address, 4 + 32 * 8);
    struct wire_completion *completion = (void *)(used + 2);
    uint16_t popped = 0, pushed = 0;
    unsigned inuse = 0, live_heads = 0;
    for (unsigned round = 0; round < 8193; round++) {
        struct block_request *requests[8];
        unsigned heads[8];
        assert(begin_call(&device, 0));
        for (unsigned i = 0; i < 8; i++) {
            requests[i] = reserve_request(&device);
            assert(requests[i]);
            assert(publish_for_test(&device, requests[i], VIRTIO_BLOCK_REQUEST_IN,
                i, UINT64_C(0x82000000) + i * 512, 512, 0) == KERNEL_BLOCK_STATUS_OK);
        }
        assert((uint16_t)(available[1] - popped) == 8);
        for (unsigned i = 0; i < 8; i++) {
            unsigned head = available[2 + popped++ % 32];
            assert(head < 32 && !(live_heads & (1U << head)));
            heads[i] = head;
            live_heads |= 1U << head;
            assert(++inuse <= 8);
        }
        for (unsigned i = 8; i > 0; i--) {
            unsigned head = heads[i - 1];
            assert(live_heads & (1U << head));
            unsigned tail = descriptors[descriptors[head].next].next;
            *(unsigned char *)physical_pointer(descriptors[tail].address, 1) = 0;
            completion[pushed++ % 32] = (struct wire_completion){head, 513};
            live_heads &= ~(1U << head);
            inuse--;
        }
        used[1] = pushed;
        block_irq(&device);
        block_irq(&device);
        assert(device.queue.inflight == 0 && !inuse && !live_heads);
        for (unsigned i = 0; i < 8; i++) {
            assert(wait_request(&device, requests[i]) == KERNEL_BLOCK_STATUS_OK);
            release_request(&device, requests[i]);
        }
        end_call(&device, 0);
    }
    assert(!diagnostic_length && device.statistics.requests == 65544);
    assert(device.statistics.max_inflight == 8 && !device.active);
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(allocations == releases);
    printf("PASS block queue reuse transport=%u: 65544 requests, reversed completions, index wrap\n", version);
}

/* Advance device time independently of the caller. A late FLUSH must keep its
 * original DMA request and report its eventual result, without reissuing it. */
static void slow_completion_case(unsigned version, unsigned type,
                                 uint64_t completion_time, enum fault_kind kind, int irq)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    unsigned char buffer[512] = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976;
    registers[1] = version;
    registers[2] = 2;
    registers[0x10 / 4] = 1 | (1 << 9);
    registers[0x34 / 4] = 32;
    registers[0x100 / 4] = 16;
    clock_value = 0;
    complete_at = completion_time;
    injected = 0;
    fault = kind;
    diagnostic_length = 0;
    diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers),
        &allocator, dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    if (irq) {
        device.irq_source = 1; wait_irq_device = &device; advance_irq_deadline = 1;
    }
    enum kernel_block_status status = type == 4 ? device.block.flush(device.block.context) :
        type == 1 ? device.block.write(device.block.context, 0, buffer, sizeof(buffer)) :
                    device.block.read(device.block.context, 0, buffer, sizeof(buffer));
    if (irq) {
        device.irq_source = 0; wait_irq_device = NULL; advance_irq_deadline = 0;
    }
    if (kind == NO_COMPLETION) {
        assert(status == KERNEL_BLOCK_STATUS_TIMEOUT && device.statistics.timeouts == 1);
        assert(!device_live(&device) && !device.active && !device.queue.inflight && !device.queue.claimed);
        assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
        printf("PASS block IRQ deadline transport=%u: reset ends DMA before releasing the request\n", version);
        return;
    }
    assert(status == (kind == DEVICE_IO ? KERNEL_BLOCK_STATUS_IO :
        kind == DEVICE_UNSUPPORTED ? KERNEL_BLOCK_STATUS_UNSUPPORTED : KERNEL_BLOCK_STATUS_OK));
    assert(clock_value >= completion_time && !device.statistics.timeouts);
    if (completion_time > device.timeout_ticks
#if BOAROS_VIRTIO_ICOUNT
        && !irq
#endif
    ) {
        assert(type == VIRTIO_BLOCK_REQUEST_FLUSH);
        assert(strstr(diagnostic, "FLUSH still pending") != NULL);
        assert(strstr(diagnostic, "resetting device") == NULL);
    } else assert(!diagnostic_length);
    /* The model also rejects an available index other than one at completion. */
    assert(device.queue.next_available == 1 && injected);
    assert(device_live(&device) && !device.active && !device.queue.inflight);
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(allocations == releases);
    complete_at = 0;
    printf("PASS block slow completion transport=%u type=%u: %llu ticks, result=%u, one request, no reset\n",
        version, type, (unsigned long long)completion_time, status);
}

struct read_observation {
    struct virtio_block_device *device;
    unsigned mode;
    uint32_t completed;
};
static void observe_read(void *context, unsigned index, const struct block_read_span *span)
{
    struct read_observation *observation = context;
    assert(index < 8 && !(observation->completed & (UINT32_C(1) << index)));
    observation->completed |= UINT32_C(1) << index;
    assert(observation->device->active == 1);
    if ((observation->mode == 2 || observation->mode == 3) && index != 7) {
        assert(observation->device->queue.inflight == 1 && device_live(observation->device));
        assert(clock_value < 30000); /* 尾请求仍由设备持有，前缀已可用。 */
    }
    if (span->status == KERNEL_BLOCK_STATUS_OK) {
        assert(span->completed == span->size);
        for (size_t i = 0; i < span->size; i++)
            assert(((unsigned char *)span->buffer)[i] == (unsigned char)((span->offset + i) * 7 + 3));
    }
}
static void read_batch_case(unsigned version, unsigned mode)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 32; registers[0x100 / 4] = 1024;
    clock_value = 0; fault = BATCH_READ; batch_mode = mode; batch_popped = batch_pushed = 0;
    diagnostic_length = 0; diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    memset(batch_output, 0xa5, sizeof(batch_output));
    struct block_read_span spans[8];
    for (unsigned i = 0; i < 8; i++) spans[i] = (struct block_read_span){
        .offset = (uint64_t)i * 4096 + (mode >= 4 ? 7 : 0), .buffer = batch_output[i],
        .size = mode == 4 ? 496 : mode >= 5 ? 1200 : 512};
    struct read_observation observation = {&device, mode, 0};
    const struct block_read_completion completion = {observe_read, &observation};
    enum kernel_block_status result = kernel_block_read_batch(&device.block, spans, 8, &completion);
    if (mode == 0) assert(!observation.completed); /* 整批同时排空，返回结果即可。 */
    if (mode == 2 || mode == 3) assert(observation.completed == 127); /* 只通知尾DMA之前的七项。 */
    printf("block read wire transport=%u mode=%u popped=%u max-inflight=%llu result=%u\n",
        version, mode, batch_popped, (unsigned long long)device.statistics.max_inflight, result); fflush(stdout);
    assert(device.statistics.max_inflight == 8 && !device.queue.inflight && !device.active);
    assert(result == (mode == 1 || mode == 3 || mode == 6 ? KERNEL_BLOCK_STATUS_IO : mode == 2 ? KERNEL_BLOCK_STATUS_TIMEOUT : KERNEL_BLOCK_STATUS_OK));
    for (unsigned i = 0; i < 8; i++) {
        enum kernel_block_status expected = (mode == 2 || mode == 3) && i == 7 ? KERNEL_BLOCK_STATUS_TIMEOUT :
            (mode == 1 || mode == 3 || mode == 6) && i == 3 ? KERNEL_BLOCK_STATUS_IO : KERNEL_BLOCK_STATUS_OK;
        size_t prefix = expected == KERNEL_BLOCK_STATUS_OK ? spans[i].size : mode == 6 && i == 3 ? 505 : 0;
        assert(spans[i].status == expected && spans[i].completed == prefix);
        for (unsigned j = 0; j < sizeof(batch_output[i]); j++)
            assert(batch_output[i][j] == (j < prefix ? (unsigned char)((spans[i].offset+j)*7+3) : 0xa5));
        assert(request_at(&device, i)->state == 0 && !request_at(&device, i)->owner);
    }
    if (mode == 2 || mode == 3) assert(device.statistics.timeouts == 1 && clock_value >= 30000);
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
}

/* DMA may publish all replies before the CPU enters its wait registration.
 * The ring and delayed IRQ are independent of guest request state. */
static void completed_before_park_case(unsigned version, int writing)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 32; registers[0x100 / 4] = 1024;
    clock_value = 0; fault = BATCH_READ; batch_mode = 0;
    batch_popped = batch_pushed = 0; batch_is_write = writing;
    diagnostic_length = 0; diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source = 1; wait_irq_device = &device;
    struct block_read_span reads[8];
    struct kernel_block_span writes[8];
    for (unsigned i = 0; i < 8; i++) {
        for (unsigned j = 0; j < 512; j++)
            batch_output[i][j] = writing ? (unsigned char)((i * 4096 + j) * 7 + 3) : 0xa5;
        reads[i] = (struct block_read_span){i * 4096, batch_output[i], 512, 0, 0};
        writes[i] = (struct kernel_block_span){i * 4096, batch_output[i], 512};
    }
    enum kernel_block_status result = writing ? kernel_block_write_batch(&device.block, writes, 8) :
        kernel_block_read_batch(&device.block, reads, 8, NULL);
    assert(result == KERNEL_BLOCK_STATUS_OK && batch_pushed == 8);
    /* A completed device operation must not wait for its timeout to be harvested. */
    assert(clock_value < device.timeout_ticks && !device.statistics.timeouts);
    assert(!device.active && !device.queue.inflight);
    for (unsigned i = 0; i < 8; i++) {
        if (!writing) assert(reads[i].status == KERNEL_BLOCK_STATUS_OK && reads[i].completed == 512);
        for (unsigned j = 0; j < 512; j++)
            assert(batch_output[i][j] == (unsigned char)((i * 4096 + j) * 7 + 3));
    }
    device.irq_source = 0; wait_irq_device = NULL; batch_is_write = 0;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS block DMA-before-park transport=%u write=%d: completion and owner drained before deadline\n", version, writing);
}

static void sg_batch_case(unsigned version, unsigned queue_size, int writing, int sparse, int failing)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1 | (1 << 9); registers[0x34 / 4] = queue_size; registers[0x100 / 4] = 128;
    fault = SG_BATCH; batch_popped = batch_pushed = 0; clock_value = 0;
    notifications = first_notify_heads = sg_max_segments = park_calls = 0;
    sg_fail_sector = failing ? 0 : UINT32_MAX;
    diagnostic_length = 0; diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source = 1; wait_irq_device = &device;
    struct block_read_span reads[8]; struct kernel_block_span writes[8];
    for (unsigned j = 0; j < sizeof(sg_disk); j++) sg_disk[j] = (unsigned char)(j * 7 + j / 512 + 3);
    for (unsigned i = 0; i < 8; i++) {
        unsigned order = sparse == 2 ? (i % 2 ? 8 - (i + 1) / 2 : i / 2) : i;
        unsigned offset = order * (sparse == 1 ? 4096 : 512);
        memset(batch_output[i], 0xa5, 4096);
        if (writing) for (unsigned j = 0; j < 512; j++) batch_output[i][j] = (unsigned char)(i + j * 13);
        reads[i] = (struct block_read_span){offset, batch_output[i], 512, 0, 0};
        writes[i] = (struct kernel_block_span){offset, batch_output[i], 512};
    }
    enum kernel_block_status result = writing ? kernel_block_write_batch_prio(&device.block, writes, 8,
        writing == 2 ? KERNEL_BLOCK_PRIO_LOW : KERNEL_BLOCK_PRIO_NORMAL) :
        kernel_block_read_batch(&device.block, reads, 8, NULL);
    assert(result == (failing ? KERNEL_BLOCK_STATUS_IO : KERNEL_BLOCK_STATUS_OK));
    if (queue_size == 32) {
        assert(notifications == 1);
        assert(first_notify_heads == (sparse == 1 ? 8U : 1U));
        assert(device.statistics.requests == (sparse == 1 ? 8U : 1U));
        assert(sg_max_segments == (sparse == 1 ? 1U : 8U));
    } else {
        assert(sg_max_segments == queue_size - 2);
        if (sparse != 2) assert(device.statistics.requests == (queue_size == 4 ? 4U : 2U));
        else assert(device.statistics.requests >= 8U / (queue_size - 2) && device.statistics.requests <= 8);
    }
    assert(!park_calls && !device.statistics.sleeps && !device.statistics.timeouts);
    for (unsigned i = 0; i < 8; i++) {
        if (!writing) assert(reads[i].status == (failing ? KERNEL_BLOCK_STATUS_IO : KERNEL_BLOCK_STATUS_OK) &&
            reads[i].completed == (failing ? 0U : 512U));
        for (unsigned j = 0; j < 512; j++) {
            unsigned order = sparse == 2 ? (i % 2 ? 8 - (i + 1) / 2 : i / 2) : i;
            unsigned offset = order * (sparse == 1 ? 4096 : 512) + j;
            if (!failing) assert(writing ? sg_disk[offset] == (unsigned char)(i + j * 13) :
                batch_output[i][j] == (unsigned char)(offset * 7 + offset / 512 + 3));
            assert(batch_output[i][512 + j] == 0xa5);
        }
    }
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !diagnostic_length);
    device.irq_source = 0; wait_irq_device = NULL;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS block SG transport=%u queue=%u write=%d sparse=%d error=%d: payload, descriptors, notifications and no park\n",
        version, queue_size, writing, sparse, failing);
}

/* Gaps between the mapped pages make every 4 KiB buffer a distinct DMA
 * extent; the other 4 KiB in each slot is a canary, never a bounce area. */
static void sg_128k_case(unsigned version, unsigned queue_size, int writing,
                         unsigned size_max, unsigned seg_max)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1 | (1 << 9) | (size_max ? 2 : 0) | (seg_max ? 4 : 0);
    registers[0x34 / 4] = queue_size; registers[0x100 / 4] = sizeof(sg_disk) / 512;
    registers[0x108 / 4] = size_max; registers[0x10c / 4] = seg_max;
    fault = SG_BATCH; batch_popped = batch_pushed = 0; clock_value = 0;
    notifications = first_notify_heads = sg_max_segments = park_calls = 0;
    sg_fail_sector = UINT32_MAX; diagnostic_length = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source = 1; wait_irq_device = &device;
    struct block_read_span reads[32]; struct kernel_block_span writes[32];
    for (unsigned j = 0; j < sizeof(sg_disk); j++) sg_disk[j] = (unsigned char)(j * 7 + j / 512 + 3);
    for (unsigned i = 0; i < 32; i++) {
        memset(batch_output[i], 0xa5, sizeof(batch_output[i]));
        if (writing) for (unsigned j = 0; j < 4096; j++) batch_output[i][j] = (unsigned char)(i + j * 13);
        reads[i] = (struct block_read_span){i * 4096, batch_output[i], 4096, 0, 0};
        writes[i] = (struct kernel_block_span){i * 4096, batch_output[i], 4096};
    }
    enum kernel_block_status result = writing ? kernel_block_write_batch(&device.block, writes, 32) :
        kernel_block_read_batch(&device.block, reads, 32, NULL);
    if (result != KERNEL_BLOCK_STATUS_OK) {
        fprintf(stderr, "128 KiB SG rejected transport=%u queue=%u status=%u submitted=%llu\n",
            version, queue_size, result, (unsigned long long)device.statistics.requests);
    }
    assert(result == KERNEL_BLOCK_STATUS_OK);
    if (queue_size == 64 && !size_max && !seg_max)
        assert(notifications == 1 && first_notify_heads == 1 && device.statistics.requests == 1 && sg_max_segments == 32);
    if (seg_max) assert(sg_max_segments <= seg_max);
    if (queue_size < 64) assert(sg_max_segments <= queue_size - 2);
    for (unsigned i = 0; i < 32; i++) {
        if (!writing) assert(reads[i].completed == 4096 && reads[i].status == KERNEL_BLOCK_STATUS_OK);
        for (unsigned j = 0; j < 4096; j++) {
            unsigned offset = i * 4096 + j;
            assert(writing ? sg_disk[offset] == (unsigned char)(i + j * 13) :
                batch_output[i][j] == (unsigned char)(offset * 7 + offset / 512 + 3));
            assert(batch_output[i][4096 + j] == 0xa5);
        }
    }
    if (size_max) {
        uint64_t before = device.statistics.requests;
        enum kernel_block_status scalar = writing ? kernel_block_write_at(&device.block, 0, batch_output[0], 4096) :
            kernel_block_read_at(&device.block, 0, batch_output[0], 4096);
        assert(scalar == KERNEL_BLOCK_STATUS_OK && device.statistics.requests == before + 4096 / size_max);
    }
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !diagnostic_length);
    assert(!park_calls && !device.statistics.bounce_requests);
    device.irq_source = 0; wait_irq_device = NULL;
    printf("PASS 128 KiB discrete SG transport=%u queue=%u write=%d size_max=%u seg_max=%u: requests=%llu notifications=%u max-segments=%u\n",
        version, queue_size, writing, size_max, seg_max, (unsigned long long)device.statistics.requests, notifications, sg_max_segments);
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
}

struct phase_entry { struct kernel_block_span span; struct phase_entry *next; };
static struct virtio_block_device *fail_during_phase;
static int phase_next(const void *context, const void **cursor, struct kernel_block_span *span)
{
    assert(!block_cpu.raw_locks);
    if (phase_hold == 2 && phase_held_status) {
        /* Complete the held DMA at the actual unlocked refill boundary,
         * after the batch owner has scanned the previous completion set. */
        phase_hold = 1;
        phase_later_completed = 1;
        sg_device_step();
        block_irq(wait_irq_device);
    }
    if (fail_during_phase && fail_during_phase->active) {
        KERNEL_IRQ_LOCK_SCOPE(guard, &fail_during_phase->metadata);
        fail_device(fail_during_phase, KERNEL_BLOCK_STATUS_IO);
        fail_during_phase = NULL;
    }
    (void)context;
    const struct phase_entry *entry=*cursor;
    if (!entry) return 0;
    *span=entry->span; *cursor=entry->next; return 1;
}
static void write_phase_case(unsigned version, int failing, int indirect)
{
    struct riscv_virtio_mmio_block device={0}; struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1U | (indirect ? 1U << 28 : 0);
    registers[0x34/4]=32; registers[0x100/4]=sizeof(sg_disk)/512;
    fault=SG_BATCH; batch_popped=batch_pushed=clock_value=0;
    notifications=first_notify_heads=sg_max_segments=park_calls=0;
    sg_fail_sector=failing?64:UINT32_MAX; diagnostic_length=0;
    phase_hold=1; phase_later_completed=0; phase_held_status=NULL;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source=1; wait_irq_device=&device;
    struct phase_entry entries[80];
    memset(sg_disk,0,sizeof(sg_disk));
    for (unsigned i=0;i<80;i++) {
        memset(batch_output[i],(unsigned char)(i+3),512);
        entries[i]=(struct phase_entry){{i*1024,batch_output[i],512},i==79?NULL:&entries[i+1]};
    }
    /* A malformed final range must prevent publication of the valid prefix. */
    entries[79].span.offset=sizeof(sg_disk);
    assert(kernel_block_write_phase(&device.block,phase_next,0,entries)==KERNEL_BLOCK_STATUS_OUT_OF_RANGE && !device.statistics.requests);
    entries[79].span.offset=79*1024;
    enum kernel_block_status result=kernel_block_write_phase(&device.block,phase_next,0,entries);
    assert(result==(failing?KERNEL_BLOCK_STATUS_IO:KERNEL_BLOCK_STATUS_OK));
    assert(phase_later_completed && !phase_held_status);
    assert(first_notify_heads==8 && device.statistics.max_inflight==8);
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !device.batch_claimed);
    if (!failing) for (unsigned i=0;i<80;i++) for (unsigned j=0;j<512;j++)
        assert(sg_disk[i*1024+j]==(unsigned char)(i+3));
    else assert(device.statistics.requests<80);
    if (!failing) {
        phase_hold = 2;
        phase_later_completed = 0;
        entries[31].next = NULL;
        assert(kernel_block_write_phase(&device.block,phase_next,0,entries)==KERNEL_BLOCK_STATUS_OK);
        assert(phase_hold == 1 && !phase_held_status && !device.queue.inflight);
        fail_during_phase = &device;
        assert(kernel_block_write_phase(&device.block,phase_next,0,entries)==KERNEL_BLOCK_STATUS_IO);
        assert(!fail_during_phase && !device.active && !device.queue.claimed && !device.batch_claimed);
    }
    phase_hold=0; device.irq_source=0; wait_irq_device=NULL;
    printf("PASS journal phase transport=%u indirect=%d error=%d: 80 spans, later requests complete while first DMA held, error drains owners\n",
        version,indirect,failing);
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
}
static void large_phase_case(unsigned version)
{
    struct riscv_virtio_mmio_block device={0}; struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1;
    registers[0x34/4]=32; registers[0x100/4]=sizeof(sg_disk)/512;
    fault=SG_BATCH; batch_popped=batch_pushed=clock_value=0;
    notifications=first_notify_heads=sg_max_segments=sg_max_bytes=park_calls=0;
    sg_fail_sector=UINT32_MAX; diagnostic_length=0;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source=1; wait_irq_device=&device;
    unsigned char *bytes=(void *)batch_output;
    for (unsigned i=0;i<512*1024;i++) bytes[i]=(unsigned char)(i*13+i/512);
    struct phase_entry entry={{0,bytes,512*1024},NULL};
    assert(kernel_block_write_phase(&device.block,phase_next,0,&entry)==KERNEL_BLOCK_STATUS_OK);
    assert(sg_max_bytes==128*1024 && device.statistics.requests==4 && first_notify_heads==4);
    assert(device.statistics.max_inflight==4 && !memcmp(bytes,sg_disk,512*1024));
    device.statistics.max_inflight=0;
    struct kernel_block_span public_span={0,bytes,512*1024};
    assert(kernel_block_write_batch(&device.block,&public_span,1)==KERNEL_BLOCK_STATUS_OK);
    assert(device.statistics.requests==8 && sg_max_bytes==128*1024 && device.statistics.max_inflight==1);
    unsigned before=ack_calls;
    for (unsigned i=0;i<32;i++) collect_for_test(&device);
    assert(ack_calls==before);
    block_irq(&device);
    assert(ack_calls==before+1); /* A real IRQ is acknowledged even with no used entry. */
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !device.batch_claimed);
    device.irq_source=0; wait_irq_device=NULL;
    printf("PASS large journal phase transport=%u: one 512KiB phase owner, four concurrent128KiB requests; single public span retains its request, quiet poll and IRQ ack\n",version);
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
}

static void indirect_phase_case(unsigned version, unsigned mode)
{
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1U | (1U << 28);
    registers[0x34/4]=64;
    registers[0x100/4]=sizeof(sg_disk)/512;
    if (mode == 2) {
        registers[0x10/4] |= 6;
        registers[0x108/4] = 4096;
        registers[0x10c/4] = 13;
    }
    fault=SG_BATCH; batch_popped=batch_pushed=clock_value=0;
    notifications=first_notify_heads=sg_max_segments=sg_max_bytes=park_calls=indirect_heads=0;
    sg_fail_sector=UINT32_MAX; diagnostic_length=0;
    int unordered = mode >= 3;
    fragment_dma = mode == 1 || unordered;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(device.transport.features & (UINT64_C(1) << 28));
    device.irq_source=1; wait_irq_device=&device;

    unsigned char *bytes=(void *)batch_output;
    unsigned count = mode == 1 ? 1 : mode == 3 ? 32 : mode == 4 ? 67 : 128;
    unsigned payload = unordered ? count * 4096 : 512 * 1024;
    for (unsigned i=0;i<payload;i++) bytes[i]=(unsigned char)(i*13+i/512);
    memset(sg_disk,0,sizeof(sg_disk));
    struct phase_entry entries[128];
    unsigned step = payload / count;
    for (unsigned i = 0; i < count; i++) {
        unsigned disk_page = i;
        if (unordered) {
            unsigned first = i / 32 * 32;
            unsigned window = count - first < 32 ? count - first : 32;
            disk_page = first + ((i - first) * 7) % window;
        }
        entries[i]=(struct phase_entry){{disk_page * step, bytes + disk_page * step, step},
            i + 1 == count ? NULL : &entries[i + 1]};
    }
    assert(kernel_block_write_phase(&device.block,phase_next,0,entries)==KERNEL_BLOCK_STATUS_OK);
    unsigned expected_segments = mode == 3 ? count : mode == 2 ? 13 : mode == 0 ? 1 : 62;
    unsigned expected_bytes = mode == 0 ? 512 * 1024 : expected_segments * 4096;
    unsigned expected_requests = (payload + expected_bytes - 1) / expected_bytes;
    if (indirect_heads != expected_requests || sg_max_segments != expected_segments || sg_max_bytes != expected_bytes)
        fprintf(stderr,"indirect phase transport=%u mode=%u: got %u requests with up to %u bytes/%u segments\n",
            version,mode,indirect_heads,sg_max_bytes,sg_max_segments);
    assert(sg_max_segments == expected_segments && sg_max_bytes == expected_bytes);
    assert(indirect_heads == expected_requests && device.statistics.requests == expected_requests);
    assert(device.statistics.max_inflight == (expected_requests <= 8 ? expected_requests : 8));
    assert(!memcmp(bytes,sg_disk,payload));
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !device.batch_claimed);
    fragment_dma=0; device.irq_source=0; wait_irq_device=NULL;
    printf("PASS indirect journal phase transport=%u mode=%u: %u bytes of payload, %u requests, maximum %u bytes/%u segments\n",
        version,mode,payload,expected_requests,expected_bytes,expected_segments);
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
}

static void indirect_phase_reset_case(void)
{
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=2; registers[2]=2;
    registers[0x10/4]=1U | (1U << 28);
    registers[0x34/4]=64;
    registers[0x100/4]=sizeof(sg_disk)/512;
    fault=SG_BATCH; batch_popped=batch_pushed=clock_value=0;
    notifications=indirect_heads=0;
    sg_fail_sector=UINT32_MAX; diagnostic_length=0;
    fail_workspace = VIRTIO_BLOCK_BATCH_POOL_PAGES + VIRTIO_BLOCK_INDIRECT_POOL_PAGES;
    unsigned before = releases;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(device.transport.features & (UINT64_C(1) << 28));
    assert(!device.block.write_phase_bytes && !device.max_indirect_segments && releases==before+1);
    struct phase_entry fallback = {{0, batch_output, 512 * 1024}, NULL};
    assert(kernel_block_write_phase(&device.block,phase_next,0,&fallback)==KERNEL_BLOCK_STATUS_OK);
    assert(!indirect_heads && device.statistics.requests==4);
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    device=(struct riscv_virtio_mmio_block){0};
    fail_workspace = 0;
    registers[0x44/4] = 0; /* The register-array model does not clear QueueReady on reset. */
    batch_popped=batch_pushed=0;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    phase_hold = 3;
    device.timeout_ticks = 10;
    struct phase_entry entry = {{0, batch_output[0], sizeof(batch_output[0])}, NULL};
    before = releases;
    assert(kernel_block_write_phase(&device.block,phase_next,0,&entry)==KERNEL_BLOCK_STATUS_TIMEOUT);
    assert(indirect_heads==1 && device.statistics.timeouts==1 && !registers[0x70/4] && releases==before);
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !device.batch_claimed);
    assert(held_table && !memcmp(held_descriptors, held_table, held_table_bytes));
    held_table=NULL; phase_held_status=NULL; phase_hold=0;
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    puts("PASS indirect journal phase allocation fallback and pending-DMA timeout: confirmed reset before releasing published tables");
}

static void indirect_batch_case(unsigned version, int writing, int fragmented)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1U | (1U << 28) | (writing ? 0 : 1U << 5);
    registers[0x34 / 4] = 64; registers[0x100 / 4] = sizeof(sg_disk) / 512;
    fault = SG_BATCH; batch_popped = batch_pushed = clock_value = 0;
    notifications = sg_max_segments = sg_max_bytes = indirect_heads = 0;
    sg_fail_sector = UINT32_MAX; diagnostic_length = 0;
    fragment_dma = fragmented;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);

    const unsigned window = 256 * 1024;
    unsigned char *first = (void *)batch_output;
    unsigned char *second = first + window + 4096;
    memset(first, 0xa5, 2 * window + 4096);
    memset(sg_disk, 0, 2 * window);
    for (unsigned i = 0; i < 2 * window; i++) {
        unsigned char value = (unsigned char)(i * 13 + i / 512);
        if (writing) (i < window ? first : second)[i % window] = value;
        else sg_disk[i] = value;
    }
    struct kernel_block_span writes[] = {{0, first, window}, {window, second, window}};
    struct block_read_span reads[] = {{0, first, window, 0, 0}, {window, second, window, 0, 0}};
    if (version == 2 && !writing && !fragmented) {
        sg_used_length = 2 * window; /* The used length omits the status byte. */
        sg_read_status = 0;
        assert(kernel_block_read_batch(&device.block, reads, 2, NULL) == KERNEL_BLOCK_STATUS_IO);
        assert(reads[0].status == KERNEL_BLOCK_STATUS_IO && !reads[0].completed &&
            reads[1].status == KERNEL_BLOCK_STATUS_IO && !reads[1].completed);
        assert(!device.queue.claimed && registers[0x70 / 4] == 15);
        notifications = sg_max_segments = sg_max_bytes = indirect_heads = 0;
    }
    unsigned requests_before = device.statistics.requests;
    enum kernel_block_status result = writing ?
        kernel_block_write_batch_prio(&device.block, writes, 2, KERNEL_BLOCK_PRIO_LOW) :
        kernel_block_read_batch(&device.block, reads, 2, NULL);
    assert(result == KERNEL_BLOCK_STATUS_OK);
    assert(sg_max_segments == (fragmented ? 62U : 2U));
    assert(sg_max_bytes == (fragmented ? 62 * 4096 : 2 * window));
    /* Each fragmented span retains its completed prefix while both first
     * requests are in flight. The two 8 KiB suffixes are disk-disjoint. */
    assert(indirect_heads == (fragmented ? 4U : 1U));
    assert(device.statistics.requests - requests_before == indirect_heads);
    assert(!device.statistics.bounce_requests);
    assert(!memcmp(first, sg_disk, window) && !memcmp(second, sg_disk + window, window));
    for (unsigned i = 0; i < 4096; i++) assert(first[window + i] == 0xa5);
    if (!writing)
        for (unsigned i = 0; i < 2; i++)
            assert(reads[i].status == KERNEL_BLOCK_STATUS_OK && reads[i].completed == window);
    if (version == 2 && !writing && !fragmented) {
        struct block_read_span shuffled[] = {
            {0, first, window / 2, 0, 0},
            {window, second, window, 0, 0},
            {window / 2, first + window / 2, window / 2, 0, 0},
        };
        requests_before = device.statistics.requests;
        memset(first, 0, window);
        memset(second, 0, window);
        assert(kernel_block_read_batch(&device.block, shuffled, 3, NULL) == KERNEL_BLOCK_STATUS_OK);
        assert(device.statistics.requests == requests_before + 1);
        for (unsigned i = 0; i < 3; i++)
            assert(shuffled[i].status == KERNEL_BLOCK_STATUS_OK &&
                shuffled[i].completed == shuffled[i].size);
        assert(!memcmp(first, sg_disk, window) && !memcmp(second, sg_disk + window, window));
        puts("PASS shuffled disjoint reads coalesce by disk offset and retain caller completion slots");
    }
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !device.batch_claimed);
    fragment_dma = 0;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS ordinary indirect batch transport=%u write=%d fragmented=%d: %u requests, largest %u bytes/%u segments\n",
        version, writing, fragmented, indirect_heads, sg_max_bytes, sg_max_segments);
}
static void late_harvest_case(unsigned version)
{
    struct riscv_virtio_mmio_block device={0}; struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1; registers[0x34/4]=32; registers[0x100/4]=sizeof(sg_disk)/512;
    fault=MANUAL_COMPLETION; batch_popped=batch_pushed=clock_value=0;
    notifications=first_notify_heads=sg_max_segments=0; sg_fail_sector=UINT32_MAX;
    diagnostic_length=0; late_wakes=0;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(begin_call(&device,0));
    struct kernel_wait_queue done; kernel_wait_queue_init(&done);
    struct block_request *requests[8];
    for (unsigned i=0;i<8;i++) {
        requests[i]=reserve_request(&device); assert(requests[i]);
        requests[i]->completion=&done;
    }
    {
        KERNEL_RAW_SCOPE(guard,&device.metadata);
        for (unsigned i=0;i<8;i++) {
            struct virtio_descriptor span = {.address=UINT64_C(0x82000000)+i*512,.length=512};
            assert(publish_segments(&device,requests[i],VIRTIO_BLOCK_REQUEST_OUT,i,&span,1,0)==KERNEL_BLOCK_STATUS_OK);
        }
        assert(!device.queue.available->index && device.queue.next_available==8);
        assert(virtio_split_notify(&device.queue,&device.transport,0)==VIRTIO_OK);
        assert(device.queue.available->index==8);
    }
    late_waiter=(struct kernel_wait_node){.queue=&done};
    late_wait_queue=&done;
    done.head=done.tail=&late_waiter;
    __atomic_store_n(&done.registrations,1,__ATOMIC_RELEASE);
    assert(device.queue.used->index==device.queue.last_used);
    /* The first snapshot sees an empty ring. The next sees all eight. */
    after_snapshot=sg_device_step;
    completion_snapshots=0;
    block_irq(&device);
    assert(!after_snapshot && completion_snapshots==2);
    assert(late_wakes==1 && !late_waiter.queue && !done.head);
    assert(!device.queue.inflight && device.statistics.wakes==1);
    late_wait_queue=NULL;
    for (unsigned i=0;i<8;i++) {
        assert(wait_request(&device,requests[i])==KERNEL_BLOCK_STATUS_OK);
        release_request(&device,requests[i]);
    }
    end_call(&device,0);
    assert(!device.active && !device.queue.claimed);
    printf("PASS ring batch transport=%u: one publication, eight late completions in one snapshot and one wake\n",version);
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
}
static void notification_conditions_case(unsigned version)
{
    struct riscv_virtio_mmio_block device={0}; struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1; registers[0x34/4]=32; registers[0x100/4]=sizeof(sg_disk)/512;
    fault=MANUAL_COMPLETION; batch_popped=batch_pushed=clock_value=0;
    sg_fail_sector=UINT32_MAX;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    struct block_request *requests[8];
    for (unsigned i=0;i<8;i++) {
        assert(begin_call(&device,BLOCK_CALL_WRITE)); requests[i]=reserve_request(&device); assert(requests[i]);
        assert(!publish_for_test(&device,requests[i],VIRTIO_BLOCK_REQUEST_OUT,i,
            UINT64_C(0x82000000)+i*512,512,0));
    }
    watched_queues[0]=&device.slots; watched_queues[1]=&device.idle; watched_queues[2]=&device.descriptors;
    struct kernel_wait_node sentinels[3]={0};
    memset(watched_wakes,0,sizeof(watched_wakes));
    for (unsigned i=0;i<3;i++) {
        watched_queues[i]->head=watched_queues[i]->tail=&sentinels[i];
        watched_queues[i]->registrations=1;
    }
    device.barrier_waiters=1;
    sg_device_step(); collect_for_test(&device);
    printf("block notification harvest: slots=%u idle=%u descriptors=%u\n",
        watched_wakes[0],watched_wakes[1],watched_wakes[2]);
    assert(!watched_wakes[0] && !watched_wakes[1] && watched_wakes[2]==1);
    for (unsigned i=0;i<8;i++) {
        assert(!wait_request(&device,requests[i])); release_request(&device,requests[i]);
        assert(watched_wakes[0]==i+1 && !watched_wakes[1]);
        end_call(&device,BLOCK_CALL_WRITE);
        assert(watched_wakes[1]==(i==7));
    }
    device.barrier_waiters=0;
    for (unsigned i=0;i<3;i++) {
        watched_queues[i]->registrations=0;
        watched_queues[i]->head=watched_queues[i]->tail=NULL; watched_queues[i]=NULL;
    }
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    printf("PASS block notification conditions transport=%u: descriptor, request and flush progress separated\n",version);
}

static void read_during_flush_case(unsigned version)
{
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1U | (1U<<9); registers[0x34/4]=32;
    registers[0x100/4]=sizeof(sg_disk)/512;
    fault=MANUAL_COMPLETION; batch_popped=batch_pushed=clock_value=0;
    notifications=0; sg_fail_sector=UINT32_MAX;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,
        dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(begin_call(&device,BLOCK_CALL_WRITE));
    assert(!admission_available(&device,BLOCK_CALL_FLUSH));
    end_call(&device,BLOCK_CALL_WRITE);
    assert(begin_call(&device,BLOCK_CALL_READ));
    struct block_request *older_read=reserve_request(&device);
    uint64_t physical;
    assert(older_read && dma_address(batch_output[0],512,&physical));
    assert(!publish_for_test(&device,older_read,VIRTIO_BLOCK_REQUEST_IN,0,physical,512,0));
    assert(begin_call(&device,BLOCK_CALL_FLUSH));
    assert(older_read->state==2 && device.active==2);
    sg_device_step();
    assert(!wait_request(&device,older_read));
    release_request(&device,older_read);
    end_call(&device,BLOCK_CALL_READ);
    assert(!admission_available(&device,BLOCK_CALL_READ));
    struct block_request *flush=reserve_request(&device);
    assert(flush && !publish_for_test(&device,flush,VIRTIO_BLOCK_REQUEST_FLUSH,0,0,0,0));
    assert(admission_available(&device,BLOCK_CALL_READ));
    assert(!admission_available(&device,BLOCK_CALL_WRITE));

    /* Give the read command the next completion while the first entry
     * in the device's available ring still owns its flush descriptors. */
    phase_hold=3;
    memset(sg_disk+512,0x7b,512);
    fault=SG_BATCH;
    assert(kernel_block_read_at(&device.block,512,batch_output[0],512)==KERNEL_BLOCK_STATUS_OK);
    assert(batch_output[0][511]==0x7b && flush->state==2 && phase_held_status);
    *phase_held_status=0;
    unsigned slot=device.queue.used->index % device.queue.size;
    device.queue.used->ring[slot]=(struct virtio_used_element){phase_held_head,1};
    device.queue.used->index++;
    assert(!wait_request(&device,flush));
    release_request(&device,flush);
    end_call(&device,BLOCK_CALL_FLUSH);
    phase_hold=0; phase_held_status=NULL;
    assert(!device.active && !device.queue.claimed);
    assert(admission_available(&device,BLOCK_CALL_WRITE));
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    printf("PASS independent read while the flush retains its descriptors transport=%u\n",version);
}
/* Inspect the real split-ring publication before the test device consumes it.
 * Callers can be advanced explicitly, in the opposite order to their rank,
 * rather than making the test depend on host thread scheduling. */
static void assert_published_sector(struct virtio_block_device *device,
    uint16_t before,uint64_t expected)
{
    assert((uint16_t)(device->queue.available->index - before)==1);
    unsigned head=device->queue.available->ring[before % device->queue.size];
    unsigned size=registers[0x38/4];
    uint64_t address=registers[1]==1 ? (uint64_t)registers[0x40/4]<<12 : register_address(0x80);
    struct wire_descriptor *table=physical_pointer(address,size*sizeof(*table));
    assert(head<size && table[head].length==16 && table[head].flags==1);
    const unsigned char *header=physical_pointer(table[head].address,16);
    uint64_t sector;
    memcpy(&sector,header+8,sizeof(sector));
    assert(sector==expected);
}

static struct block_request *advance_single_read(struct virtio_block_device *device,
    struct virtio_single_read *winner,struct virtio_single_read *loser,
    const struct virtio_descriptor *segment,uint64_t sector)
{
    KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
    uint16_t before=device->queue.available->index;
    unsigned notifies=notifications;
    if (loser) {
        assert(!try_single_read(device,loser,sector+900,segment));
        assert(device->queue.available->index==before && notifications==notifies);
    }
    caller.block_read_ioprio=winner->ioprio;
    struct block_request *request=try_single_read(device,winner,sector,segment);
    caller.block_read_ioprio=0;
    assert(request && notifications==notifies+1);
    assert_published_sector(device,before,sector);
    return request;
}

static void complete_single_read(struct virtio_block_device *device,struct block_request *request)
{
    sg_device_step();
    collect_for_test(device);
    assert(wait_request(device,request)==KERNEL_BLOCK_STATUS_OK);
    release_request(device,request);
    end_call(device,BLOCK_CALL_READ);
}

static void ordinary_capacity_wait_ends(struct kernel_wait_queue *queue)
{
    struct virtio_block_device *device=wait_irq_device;
    KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
    assert(queue==&device->descriptors && queue->registrations==1);
    queue->head=queue->tail=NULL;
    queue->registrations=0;
    at_scheduler_park=NULL;
}

static void reset_while_waiting(struct kernel_wait_queue *queue)
{
    struct virtio_block_device *device=wait_irq_device;
    KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(device));
    assert(device->active==2 && device->single_read_first);
    assert(queue==&device->single_read_first->ready && device->single_read_first==device->single_read_last);
    assert(device->single_read_ranks);
    fail_device(device,KERNEL_BLOCK_STATUS_IO);
    at_scheduler_park=NULL;
}

static void single_read_priority_case(unsigned version)
{
    enum { RT2=0x2002, RT2_HINT=0x200a, BE4=0x4004, IDLE=0x6000 };
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=version; registers[2]=2;
    registers[0x10/4]=1; registers[0x34/4]=8; registers[0x100/4]=sizeof(sg_disk)/512;
    fault=SG_BATCH; batch_popped=batch_pushed=clock_value=0;
    notifications=park_calls=0; sg_fail_sector=UINT32_MAX;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,
        dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(device.queue.size==8 && slot_count(&device)>=2);
    device.irq_source=1;
    const struct virtio_descriptor segment={.address=UINT64_C(0x82000000),
        .length=512,.flags=VIRTQ_DESC_NEXT|VIRTQ_DESC_WRITE};

    /* Idle ordinary reads: one notification, zero queue registrations or parks. */
    assert(!read_direct_segments(&device,0,&segment,1));
    assert(notifications==1 && !park_calls && !device.single_read_epoch &&
        !device.single_read_ranks && !device.single_read_first);
    fault=MANUAL_COMPLETION;

    struct virtio_single_read waiters[5];
    struct block_request *held[2];
    for (unsigned i=0;i<2;i++) {
        assert(begin_call(&device,BLOCK_CALL_READ));
        held[i]=reserve_request(&device);
        assert(held[i] && !publish_for_test(&device,held[i],VIRTIO_BLOCK_REQUEST_IN,
            i+1,segment.address,segment.length,0));
    }
    const uint16_t prios[]={0,RT2,RT2_HINT,IDLE,BE4};
    for (unsigned i=0;i<5;i++) assert(begin_call(&device,BLOCK_CALL_READ));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        for (unsigned i=0;i<5;i++) enqueue_single_read(&device,&waiters[i],prios[i]);
        uint16_t before=device.queue.available->index;
        assert(!try_single_read(&device,&waiters[1],100,&segment));
        assert(device.queue.available->index==before && free_descriptors(&device)==2);
    }

    /* Capacity opened by a real device completion; only the selected
     * ranked owner may claim it. Older untagged and later same-rank requests
     * deliberately run first and must leave the avail index untouched. */
    sg_device_step(); collect_for_test(&device);
    for (unsigned i=0;i<2;i++) {
        assert(!wait_request(&device,held[i])); release_request(&device,held[i]);
        end_call(&device,BLOCK_CALL_READ);
    }
    const unsigned order[]={1,2,0,4,3}, rejects[]={2,0,4,3,3};
    for (unsigned i=0;i<5;i++) {
        struct block_request *r=advance_single_read(&device,&waiters[order[i]],
            i<4 ? &waiters[rejects[i]] : NULL,&segment,10+order[i]);
        complete_single_read(&device,r);
    }

    /* Tag ranking is bounded by real publications, not scheduler wakes. */
    assert(begin_call(&device,BLOCK_CALL_READ));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        enqueue_single_read(&device,&waiters[0],0);
    }
    for (unsigned i=0;i<SINGLE_READ_MAX_BYPASS;i++) {
        assert(begin_call(&device,BLOCK_CALL_READ));
        {
            KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
            enqueue_single_read(&device,&waiters[1],RT2);
        }
        complete_single_read(&device,advance_single_read(&device,&waiters[1],&waiters[0],&segment,20+i));
    }
    assert(begin_call(&device,BLOCK_CALL_READ));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        enqueue_single_read(&device,&waiters[1],RT2);
    }
    complete_single_read(&device,advance_single_read(&device,&waiters[0],&waiters[1],&segment,35));
    complete_single_read(&device,advance_single_read(&device,&waiters[1],NULL,&segment,36));

    /* Protect a real ordinary submitter's final three descriptors. */
    assert(begin_call(&device,BLOCK_CALL_READ));
    held[0]=reserve_request(&device);
    assert(held[0] && !publish_for_test(&device,held[0],VIRTIO_BLOCK_REQUEST_IN,40,
        segment.address,segment.length,0));
    assert(begin_call(&device,BLOCK_CALL_READ));
    assert(begin_call(&device,BLOCK_CALL_READ));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        enqueue_single_read(&device,&waiters[0],RT2);
        struct kernel_wait_node sentinel={0};
        device.descriptors.head=device.descriptors.tail=&sentinel;
        device.descriptors.registrations=1;
        uint16_t before=device.queue.available->index;
        assert(!try_single_read(&device,&waiters[0],41,&segment));
        assert(device.queue.available->index==before && free_descriptors(&device)==5);
        device.descriptors.head=device.descriptors.tail=NULL;
        device.descriptors.registrations=0;
    }
    held[1]=reserve_request(&device);
    assert(held[1] && !publish_for_test(&device,held[1],VIRTIO_BLOCK_REQUEST_IN,42,
        segment.address,segment.length,0));
    sg_device_step(); collect_for_test(&device);
    for (unsigned i=0;i<2;i++) {
        assert(!wait_request(&device,held[i])); release_request(&device,held[i]);
        end_call(&device,BLOCK_CALL_READ);
    }
    complete_single_read(&device,advance_single_read(&device,&waiters[0],NULL,&segment,41));

    /* If an old descriptor waiter departs without a release/IRQ, the
     * selected new waiter must be woken as soon as the floor is withdrawn. */
    assert(begin_call(&device,BLOCK_CALL_READ));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        enqueue_single_read(&device,&waiters[0],RT2);
        struct kernel_wait_node sentinel={0};
        device.descriptors.head=device.descriptors.tail=&sentinel;
        device.descriptors.registrations=1;
        waiters[0].ready.head=waiters[0].ready.tail=&sentinel;
        waiters[0].ready.registrations=1;
        watched_queues[0]=&waiters[0].ready;
        watched_wakes[0]=0;
        wait_irq_device=&device;
        at_scheduler_park=ordinary_capacity_wait_ends;
        uint16_t before=device.queue.available->index;
        wait_for_progress(&device,&device.descriptors,0,NULL,0,NULL,NULL,&guard);
        assert(!at_scheduler_park && watched_wakes[0]==1 && device.queue.available->index==before);
        watched_queues[0]=NULL;
        waiters[0].ready.head=waiters[0].ready.tail=NULL;
        waiters[0].ready.registrations=0;
    }
    complete_single_read(&device,advance_single_read(&device,&waiters[0],NULL,&segment,43));

    /* Now drive the actual wait/return path, with synchronous transport reset
     * at the mocked park (the pending read must own neither slot nor DMA). */
    assert(begin_call(&device,BLOCK_CALL_READ));
    held[0]=reserve_request(&device);
    assert(held[0] && !publish_for_test(&device,held[0],VIRTIO_BLOCK_REQUEST_IN,50,
        segment.address,segment.length,0));
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,block_metadata(&device));
        /* Use the real slot allocator to remove spare slots before the next call. */
        for (unsigned i=1;i<slot_count(&device);i++) {
            held[1]=try_reserve_request(&device,KERNEL_BLOCK_PRIO_HIGH);
            assert(held[1]);
        }
    }
    wait_irq_device=&device;
    park_calls=0;
    at_scheduler_park=reset_while_waiting;
    caller.block_read_ioprio=RT2;
    assert(read_direct_segments(&device,51*512,&segment,1)==KERNEL_BLOCK_STATUS_IO);
    caller.block_read_ioprio=0;
    assert(!at_scheduler_park && park_calls==1 && !device.single_read_first &&
        !device.single_read_last && !device.single_read_ranks && device.active==1);
    assert(wait_request(&device,held[0])==KERNEL_BLOCK_STATUS_IO);
    release_request(&device,held[0]);
    for (unsigned i=0;i<slot_count(&device);i++)
        if (request_at(&device,i)->state) release_request(&device,request_at(&device,i));
    end_call(&device,BLOCK_CALL_READ);
    device.irq_source=0; wait_irq_device=NULL;
    assert(!device.active && destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    printf("PASS VirtIO single-segment read priority transport=%u: wire order, equal-priority FIFO, %u bypass bound, ordinary capacity and reset\n",
        version,SINGLE_READ_MAX_BYPASS);
}

static void bad_segment_limits_case(unsigned version)
{
    for (unsigned kind = 0; kind < 2; kind++) {
        struct riscv_virtio_mmio_block device = {0};
        struct physical_page_allocator allocator = {0};
        memset(registers, 0, sizeof(registers));
        registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
        registers[0x10 / 4] = 1 | 2 | 4; registers[0x34 / 4] = 64;
        registers[0x108 / 4] = kind ? 4096 : 511;
        registers[0x10c / 4] = kind ? 0 : 32;
        unsigned before = allocations;
        assert(initialize_model(&device, registers, sizeof(registers), &allocator,
            dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_UNSUPPORTED);
        assert(allocations == before && allocations == releases && !registers[0x70 / 4] && !device.state);
    }
    printf("PASS invalid segment limits transport=%u: reject before allocating DMA\n", version);
}

static void inline_read_case(unsigned version,unsigned indirect)
{
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976;registers[1]=version;registers[2]=2;
    registers[0x10/4]=1U|(indirect ? 1U<<28 : 0U);
    registers[0x34/4]=64;registers[0x100/4]=128;
    fault=SG_BATCH;batch_popped=batch_pushed=clock_value=0;
    indirect_heads=0;sg_fail_sector=UINT32_MAX;
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,
        dma_address,1000)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    struct block_read_span reads[4];
    for (unsigned i=0;i<4;i++) {
        memset(sg_disk+i*4096,41+i,4096);
        reads[i]=(struct block_read_span){i*4096,batch_output[i],4096,0,0};
    }
    device.batch_claimed=255;
    assert(kernel_block_read_batch(&device.block,reads,4,NULL)==KERNEL_BLOCK_STATUS_OK);
    assert(device.statistics.requests==1 && indirect_heads==indirect);
    for (unsigned i=0;i<4;i++)
        assert(!reads[i].status && reads[i].completed==4096 &&
            !memcmp(reads[i].buffer,sg_disk+i*4096,4096));
    sg_fail_sector=0;
    assert(kernel_block_read_batch(&device.block,reads,4,NULL)==KERNEL_BLOCK_STATUS_IO);
    for (unsigned i=0;i<4;i++) assert(reads[i].status==KERNEL_BLOCK_STATUS_IO && !reads[i].completed);
    assert(device.batch_claimed==255 && !device.active && !device.queue.inflight && !device.queue.claimed);
    sg_fail_sector=UINT32_MAX;
    struct block_read_span consecutive[8];
    for (unsigned i=0;i<8;i++) consecutive[i]=(struct block_read_span){i*512,batch_output[0]+i*512,512,0,0};
    uint64_t before=device.statistics.requests;
    assert(kernel_block_read_batch(&device.block,consecutive,8,NULL)==KERNEL_BLOCK_STATUS_OK &&
        device.statistics.requests==before+1 && device.batch_claimed==255);
    for (unsigned i=0;i<8;i++) assert(!consecutive[i].status && consecutive[i].completed==512);
    assert(!memcmp(batch_output[0],sg_disk,4096));
    device.batch_claimed=0;
    assert(destroy_model(&device)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    printf("PASS adjacent read spans transport=%u indirect=%u: one request, full batch pool, error and owner return\n",
        version,indirect);
}

static void workspace_pool_case(unsigned version)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 64; registers[0x100 / 4] = 128;
    fault = SG_BATCH; batch_popped = batch_pushed = 0; clock_value = 0;
    notifications = first_notify_heads = sg_max_segments = park_calls = 0; sg_fail_sector = UINT32_MAX;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    struct block_read_span reads[2]; struct kernel_block_span writes[2];
    for (unsigned i = 0; i < 2; i++) {
        reads[i] = (struct block_read_span){i * 4096, batch_output[i], 4096, 0, 0};
        writes[i] = (struct kernel_block_span){i * 4096, batch_output[i], 4096};
    }
    unsigned before = allocations;
    fail_workspace = 1;
    assert(kernel_block_read_batch(&device.block, reads, 2, NULL) == KERNEL_BLOCK_STATUS_OK);
    for (unsigned i = 0; i < 2; i++) assert(reads[i].completed == 4096 && reads[i].status == KERNEL_BLOCK_STATUS_OK);
    assert(kernel_block_write_batch(&device.block, writes, 2) == KERNEL_BLOCK_STATUS_OK);
    assert(!device.active && !device.queue.inflight && !device.batch_claimed && allocations == before);
    for (unsigned i = 0; i < VIRTIO_BLOCK_BATCH_POOL_PAGES; i++) memset(device.batch_memory[i], 0xa7, 4096);
    device.batch_claimed = 255;
    device.irq_source=1;wait_irq_device=&device;release_batch_slot=0;
    unsigned parks=park_calls;
    memset(batch_output[0],0xa6,4096);
    assert(kernel_block_read_batch(&device.block,reads,1,NULL)==KERNEL_BLOCK_STATUS_OK &&
        reads[0].completed==4096 && reads[0].status==KERNEL_BLOCK_STATUS_OK);
    assert(device.batch_claimed==255 && allocations==before && park_calls==parks);
    assert(!memcmp(batch_output[0],sg_disk,4096));
    uint64_t requests = device.statistics.requests;
    assert(kernel_block_read_batch(&device.block,reads,2,NULL)==KERNEL_BLOCK_STATUS_OK);
    assert(device.statistics.requests==requests+1 && device.batch_claimed==255 && park_calls==parks);
    for (unsigned i=0;i<2;i++) {
        assert(reads[i].completed==4096 && reads[i].status==KERNEL_BLOCK_STATUS_OK);
        assert(!memcmp(batch_output[i],sg_disk+i*4096,4096));
    }
    sg_fail_sector=0;
    assert(kernel_block_read_batch(&device.block,reads,1,NULL)==KERNEL_BLOCK_STATUS_IO &&
        !reads[0].completed && reads[0].status==KERNEL_BLOCK_STATUS_IO);
    assert(device.batch_claimed==255 && !device.active && !device.queue.inflight && !device.queue.claimed);
    assert(kernel_block_read_batch(&device.block,reads,2,NULL)==KERNEL_BLOCK_STATUS_IO);
    for (unsigned i=0;i<2;i++) assert(!reads[i].completed && reads[i].status==KERNEL_BLOCK_STATUS_IO);
    assert(device.batch_claimed==255 && !device.active && !device.queue.inflight && !device.queue.claimed);
    sg_fail_sector=UINT32_MAX;
    if (version==2) {
        sg_used_length=4096; /* Modern completion does not cover its status byte. */
        assert(kernel_block_read_batch(&device.block,reads,1,NULL)==KERNEL_BLOCK_STATUS_IO &&
            !reads[0].completed && reads[0].status==KERNEL_BLOCK_STATUS_IO);
        assert(!device.active && !device.queue.inflight && !device.queue.claimed && device.batch_claimed==255);
    }
    for (unsigned i=0;i<VIRTIO_BLOCK_BATCH_POOL_PAGES*4096;i++)
        assert(((unsigned char *)device.batch_memory[i/4096])[i%4096]==0xa7);
    release_batch_slot = 8;
    reads[1].offset=2*4096; /* Nonadjacent disk ranges still use the batch pool. */
    assert(kernel_block_read_batch(&device.block, reads, 2, NULL) == KERNEL_BLOCK_STATUS_OK);
    assert(park_calls == 1 && !release_batch_slot && device.batch_claimed == 127);
    for (unsigned i = 0; i < 7 * VIRTIO_BLOCK_BATCH_WORKSPACE_BYTES; i++)
        assert(((unsigned char *)device.batch_memory[i / 4096])[i % 4096] == 0xa7);
    device.batch_claimed = 0; device.irq_source = 0; wait_irq_device = NULL;
    assert(kernel_block_read_batch(&device.block, reads, 1, NULL) == KERNEL_BLOCK_STATUS_OK && reads[0].completed == 4096);
    assert(allocations == before && !caller.allocation_depth);
    fail_workspace = 0;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS reserved batch workspace transport=%u: allocation denied, multi-span pool waits, independent one-DMA success/error bypass the full pool, owners intact\n", version);
    for (unsigned failure = 1; failure <= 3; failure += 2) {
        device = (struct riscv_virtio_mmio_block){0};
        memset(registers, 0, sizeof(registers));
        registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
        registers[0x10 / 4] = 1; registers[0x34 / 4] = 64; registers[0x100 / 4] = 128;
        fail_workspace = failure;
        assert(initialize_model(&device, registers, sizeof(registers), &allocator,
            dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_NO_MEMORY);
        assert(!device.state && allocations == releases && !queue_allocation);
    }
    fail_workspace = 0;
}

static void scalar_dma_before_irq_case(unsigned version)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 32; registers[0x100 / 4] = 128;
    fault = SG_BATCH; batch_popped = batch_pushed = 0; clock_value = 0;
    notifications = first_notify_heads = sg_max_segments = park_calls = 0; sg_fail_sector = UINT32_MAX;
    diagnostic_length = 0; diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    device.irq_source = 1; wait_irq_device = &device;
    assert(kernel_block_read_at(&device.block, 0, batch_output[0], 512) == KERNEL_BLOCK_STATUS_OK);
    assert(!park_calls && !device.statistics.sleeps && !device.queue.inflight);
    struct virtio_block_statistics statistics;
    uint64_t before = clock_value;
    virtio_block_get_statistics(&device, &statistics);
    assert(clock_value == before && !statistics.inflight_ticks && !statistics.busy_ticks &&
        !statistics.total_ticks && !statistics.queue_wait_ticks && !statistics.service_ticks);
    device.irq_source = 0; wait_irq_device = NULL;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS block scalar DMA-before-IRQ transport=%u: zero sleep\n", version);
}

static void fragmented_descriptors_case(unsigned version)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 32; registers[0x100 / 4] = 128;
    fault = MANUAL_COMPLETION; clock_value = 0; diagnostic_length = 0; diagnostic[0] = 0;
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    assert(begin_call(&device, 0));
    struct block_request *first = reserve_request(&device), *held = reserve_request(&device);
    assert(publish_for_test(&device, first, 0, 0, UINT64_C(0x82000200), 512, 0) == KERNEL_BLOCK_STATUS_OK);
    assert(publish_for_test(&device, held, 0, 0, UINT64_C(0x82000400), 512, 0) == KERNEL_BLOCK_STATUS_OK);
    unsigned first_head = device.queue.available->ring[0], held_head = device.queue.available->ring[1];
    struct virtio_descriptor saved[3]; unsigned at = held_head;
    for (unsigned i = 0; i < 3; i++) { saved[i] = device.queue.descriptors[at]; at = saved[i].next; }
    wire_request(&device, first)->status = 0;
    device.queue.used->ring[0] = (struct virtio_used_element){first_head, 513}; device.queue.used->index = 1;
    assert(wait_request(&device, first) == KERNEL_BLOCK_STATUS_OK); release_request(&device, first);
    fault = SG_BATCH; batch_popped = 2; batch_pushed = 1;
    notifications = first_notify_heads = sg_max_segments = park_calls = 0; sg_fail_sector = UINT32_MAX;
    device.irq_source = 1; wait_irq_device = &device;
    struct block_read_span reads[8];
    for (unsigned i = 0; i < 8; i++) reads[i] = (struct block_read_span){i * 512, batch_output[i], 512, 0, 0};
    assert(kernel_block_read_batch(&device.block, reads, 8, NULL) == KERNEL_BLOCK_STATUS_OK);
    assert(notifications == 1 && sg_max_segments == 8 && device.queue.inflight == 1);
    at = held_head;
    for (unsigned i = 0; i < 3; i++) { assert(!memcmp(&saved[i], &device.queue.descriptors[at], sizeof(saved[i]))); at = saved[i].next; }
    wire_request(&device, held)->status = 0;
    device.queue.used->ring[2] = (struct virtio_used_element){held_head, 513}; device.queue.used->index = 3;
    assert(wait_request(&device, held) == KERNEL_BLOCK_STATUS_OK); release_request(&device, held); end_call(&device, 0);
    assert(!park_calls && !device.queue.claimed && !device.queue.inflight && !device.active);
    device.irq_source = 0; wait_irq_device = NULL;
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS block fragmented descriptor ownership transport=%u: SG skips a live chain\n", version);
}

static void short_read_case(unsigned version, unsigned mode, unsigned length_kind)
{
    struct riscv_virtio_mmio_block device = {0};
    struct physical_page_allocator allocator = {0};
    memset(registers, 0, sizeof(registers));
    registers[0] = 0x74726976; registers[1] = version; registers[2] = 2;
    registers[0x10 / 4] = 1; registers[0x34 / 4] = 64;
    registers[0x100 / 4] = sizeof(sg_disk) / 512;
    fault = SG_BATCH; batch_popped = batch_pushed = 0; clock_value = 0;
    notifications = 0; diagnostic_length = 0; diagnostic[0] = 0;
    sg_fail_sector = UINT32_MAX;
    memset(batch_output, 0xa5, sizeof(batch_output));
    for (unsigned i = 0; i < sizeof(sg_disk); i++) sg_disk[i] = (unsigned char)(i * 7 + i / 512 + 3);
    assert(initialize_model(&device, registers, sizeof(registers), &allocator,
        dma_address, 1000) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    unsigned bytes = mode == 2 ? 1024 : 512;
    unsigned lengths[] = {0, 1, bytes, bytes + 1, bytes + 2};
    unsigned length = lengths[length_kind];
    sg_used_length = length;
    /* A short modern completion does not cover this status byte. It cannot
     * turn an ordinary failed request into a terminal invalid-status fault. */
    sg_read_status = version == 2 && length_kind != 1 && length < bytes + 1 ? 7 : 0;
    struct block_read_span spans[2] = {{0, batch_output[0], 512, 0, 0},
        {512, batch_output[1], 512, 0, 0}};
    enum kernel_block_status status = mode == 2
        ? kernel_block_read_batch(&device.block, spans, 2, NULL)
        : device.block.read(device.block.context, mode == 1 ? 1 : 0,
            batch_output[0], mode == 1 ? 511 : 512);
    int malformed = length > bytes + 1 || (!length && version == 1);
    int short_modern = version == 2 && length < bytes + 1;
    if (status != (malformed || short_modern ? KERNEL_BLOCK_STATUS_IO : KERNEL_BLOCK_STATUS_OK))
        fprintf(stderr, "read completion transport=%u mode=%u used=%u status=%u buffer[0]=%u\n",
            version, mode, length, status, batch_output[0][0]);
    assert(status == (malformed || short_modern ? KERNEL_BLOCK_STATUS_IO : KERNEL_BLOCK_STATUS_OK));
    if (short_modern) {
        for (unsigned i = 0; i < 512; i++) assert(batch_output[0][i] == 0xa5);
        if (mode == 2) assert(!spans[0].completed && !spans[1].completed);
        assert(!diagnostic_length && device_live(&device));
    }
    assert(!device.active && !device.queue.inflight && !device.queue.claimed);
    if (!malformed) {
        /* A short request frees its own owner; the device still accepts an
         * unrelated valid read and its real payload. */
        assert(device.block.read(device.block.context, 0, batch_output[0], 512) == KERNEL_BLOCK_STATUS_OK);
        assert(!memcmp(batch_output[0], sg_disk, 512));
    } else assert(!device_live(&device) && diagnostic_length);
    assert(destroy_model(&device) == RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations == releases);
    printf("PASS read completion transport=%u mode=%u bytes=%u used=%u\n", version, mode, bytes, length);
}

static void *paused_irq_actor(void *argument)
{
    KERNEL_IRQ_SCOPE(irq);
    block_cpu.logical_id=0;
    block_irq(argument);
    return NULL;
}
static void cross_cpu_notification_case(unsigned version)
{
    struct riscv_virtio_mmio_block device={0};
    struct physical_page_allocator allocator={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976;registers[1]=version;registers[2]=2;
    registers[0x10/4]=1|(1<<9);registers[0x34/4]=32;registers[0x100/4]=128;
    fault=SG_BATCH;batch_popped=batch_pushed=0;clock_value=0;sg_fail_sector=UINT32_MAX;
    diagnostic_length=notifications=0;sg_used_length=UINT32_MAX;
    for (unsigned i=0;i<1024;i++) sg_disk[i]=(unsigned char)(i*7+i/512+3);
    assert(initialize_model(&device,registers,sizeof(registers),&allocator,dma_address,1000)==0);
    device.irq_source=1;block_cpu.logical_id=1;
    assert(begin_call(&device,0));
    struct block_request *request=reserve_request(&device);assert(request);
    assert(!publish_for_test(&device,request,0,0,UINT64_C(0x82000000),512,0));
    late_wait_queue=&request->done;
    late_waiter=(struct kernel_wait_node){.queue=late_wait_queue,
        .task=(struct kernel_task *)&device,.generation=1};
    late_wait_queue->head=late_wait_queue->tail=&late_waiter;late_wakes=0;
    __atomic_store_n(&late_wait_queue->registrations,1,__ATOMIC_RELEASE);
    wake_paused=wake_release=0;
    pthread_t irq;
    assert(!pthread_create(&irq,NULL,paused_irq_actor,&device));
    while (!__atomic_load_n(&wake_paused,__ATOMIC_ACQUIRE)) {}
    struct block_request *independent=reserve_request(&device);
    assert(independent && independent!=request);
    assert(!publish_for_test(&device,independent,0,1,UINT64_C(0x82000200),512,0));
    assert(wait_request(&device,independent)==KERNEL_BLOCK_STATUS_OK);
    release_request(&device,independent);
    __atomic_store_n(&wake_release,1,__ATOMIC_RELEASE);
    assert(!pthread_join(irq,NULL));
    assert(wait_request(&device,request)==KERNEL_BLOCK_STATUS_OK);
    release_request(&device,request);end_call(&device,0);
    assert(!memcmp(batch_output[0],sg_disk,1024) && late_wakes==1);
    assert(!device.active && !device.queue.inflight && !device.queue.claimed && !request->state);
    late_wait_queue=NULL;device.irq_source=0;block_cpu.logical_id=0;
    assert(destroy_model(&device)==0 && allocations==releases);
    printf("PASS cross-CPU completion transport=%u: independent I/O completes while the original notification is paused\n",version);
}

static void partition_sector_overlap(void)
{
    struct batch_transfer parts[3] = {
        {.offset=511, .remaining=1}, {.offset=512, .remaining=1}, {.offset=513, .remaining=1}
    };
    uint32_t dependencies[3];
    batch_sector_dependencies(parts, 3, dependencies);
    assert(!dependencies[1] && dependencies[2] == (UINT32_C(1) << 1));
    parts[0].offset++;
    parts[1].offset++;
    parts[2].offset++;
    batch_sector_dependencies(parts, 3, dependencies);
    assert(dependencies[1] == 1 && dependencies[2] == 3);
    uint32_t pending = UINT32_C(1) << 1;
    assert(!(dependencies[1] & pending) && (dependencies[2] & pending));
}

static struct virtio_used_ring shared_used[4];

static uint32_t shared_ack(void *context)
{
    (void)context;
    ack_calls++;
    return 1;
}

/* Publish a third completion after the first queue snapshot. The next
 * interrupt must find it even though the previous interrupt skipped it. */
static void complete_late_ring(void)
{
    shared_used[2].index = 1;
}

static void shared_irq_case(void)
{
    static struct virtio_block_device devices[4];
    static unsigned char storage[4][VIRTIO_REQUEST_HEADER_OFFSET+REQUEST_STRIDE]
        __attribute__((aligned(64)));
    struct virtio_block_device *disk = devices;
    kernel_raw_lock_init(&disk->metadata,KERNEL_RAW_RANK_OBJECT);
    disk->state=VIRTIO_BLOCK_STATE_LIVE;
    disk->transport.ops.ack_interrupt=shared_ack;
    disk->queue_count=4;
    disk->extra_queues=&devices[1];
    for (unsigned i=0; i<4; ++i) {
        struct virtio_block_device *d=&devices[i];
        if (i) d->disk=disk;
        d->queue_index=i;
        d->queue_memory=storage[i];
        d->queue_size=d->queue.size=8;
        d->queue.index_mask=7;
        d->queue.used=&shared_used[i];
        struct block_request *r=request_at(d,0);
        r->completion=&r->done;
        r->state=2;
        r->wire.header.type=VIRTIO_BLOCK_REQUEST_OUT;
        d->queue.inflight=1;
        d->queue.claimed=1;
        d->queue.owners[0].token=r;
        d->queue.owners[0].mask=1;
        d->queue.owners[0].max_length=1;
        shared_used[i].ring[0].length=1;
    }
    unsigned acks=ack_calls, snapshots=completion_snapshots;
    shared_used[1].index=shared_used[3].index=1;
    after_snapshot=complete_late_ring;
    block_irq(disk);
    assert(ack_calls==acks+1 && completion_snapshots==snapshots+2);
    assert(devices[0].queue.inflight && !devices[1].queue.inflight &&
        devices[2].queue.inflight && !devices[3].queue.inflight);
    block_irq(disk);
    block_irq(disk);
    assert(!devices[2].queue.inflight && completion_snapshots==snapshots+3);
    shared_used[0].index=1;
    block_irq(disk);
    assert(ack_calls==acks+4 && completion_snapshots==snapshots+4);
    for (unsigned i=0; i<4; ++i)
        assert(request_at(&devices[i],0)->state==3 && !devices[i].queue.claimed);
    puts("PASS shared IRQ: sparse, late, duplicate and last completions");
}

static void independent_ring_case(void)
{
    struct physical_page_allocator allocator={0};
    struct virtio_block_device disk={0}, other={0};
    static unsigned char storage[VIRTIO_REQUEST_HEADER_OFFSET+REQUEST_STRIDE]
        __attribute__((aligned(64)));
    struct virtio_available_ring avail={0};
    struct virtio_used_ring used={0};
    memset(registers,0,sizeof(registers));
    registers[0]=0x74726976; registers[1]=2; registers[2]=2;
    registers[0x10/4]=1; registers[0x34/4]=32; registers[0x100/4]=16;
    assert(initialize_model(&disk,registers,sizeof(registers),&allocator,dma_address,1000)
        ==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK);
    disk.extra_queues=&other;
    disk.queue_count=2;
    disk.separate_rings=other.separate_rings=true;
    other.disk=&disk;
    other.queue_index=1;
    other.transport_version=2;
    other.queue_memory=storage;
    other.queue.size=other.queue_size=4;
    other.queue.available=&avail;
    other.queue.used=&used;
    other.free_slots=1;
    kernel_wait_queue_init(&request_at(&other,0)->done);
    kernel_raw_lock_init(&other.metadata,KERNEL_RAW_RANK_OBJECT+1);
    assert(block_metadata(&disk)!=block_metadata(&other));
    assert(begin_call(&other,BLOCK_CALL_WRITE));
    assert(disk.active_writers==1 && !admission_available(&disk,BLOCK_CALL_FLUSH));
    end_call(&other,BLOCK_CALL_WRITE);
    assert(admission_available(&disk,BLOCK_CALL_FLUSH));
    assert(begin_call(&other,BLOCK_CALL_READ));
    assert(!disk.active && other.active==1);
    assert(virtio_block_destroy(&disk)==VIRTIO_BLOCK_DRIVER_STATUS_STATE);
    assert(begin_call(&disk,BLOCK_CALL_READ));
    struct block_request *a,*b;
    {
        BLOCK_SCOPE(primary,&disk);
        a=try_reserve_request(&disk,KERNEL_BLOCK_PRIO_HIGH);
        BLOCK_SCOPE(secondary,&other);
        b=try_reserve_request(&other,KERNEL_BLOCK_PRIO_HIGH);
        assert(a && b);
        a->state=b->state=2;
        disk.queue.inflight=other.queue.inflight=1;
    }
    {
        BLOCK_SCOPE(secondary,&other);
        fail_device(&other,KERNEL_BLOCK_STATUS_IO);
        assert(kernel_raw_lock_owned(&other.metadata) && !kernel_raw_lock_owned(&disk.metadata));
        assert(!disk.resetting && !device_live(&disk) && !registers[0x70/4]);
        assert(!disk.queue.inflight && !other.queue.inflight);
        assert(a->state==3 && b->state==3);
        assert(finish_request(&other,b)==KERNEL_BLOCK_STATUS_IO);
        release_request_locked(&other,b);
        end_call_locked(&other,BLOCK_CALL_READ);
    }
    assert(wait_request(&disk,a)==KERNEL_BLOCK_STATUS_IO);
    release_request(&disk,a);
    end_call(&disk,BLOCK_CALL_READ);
    assert(!disk.active && !other.active);
    disk.extra_queues=NULL;
    disk.queue_count=1;
    disk.separate_rings=false;
    assert(destroy_model(&disk)==RISCV_VIRTIO_MMIO_BLOCK_STATUS_OK && allocations==releases);
    puts("PASS independent rings: read admission, write barrier, busy destroy and secondary reset");
}

int main(int argc, char **argv)
{
    partition_sector_overlap();
    if (argc==1 || (argc==2 && !strcmp(argv[1],"shared-irq"))) {
        shared_irq_case();
        independent_ring_case();
        if (argc==2) return 0;
    }
    if (argc==2 && !strcmp(argv[1],"cross-cpu")) {
        cross_cpu_notification_case(1);cross_cpu_notification_case(2);return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "short-read")) {
        short_read_case(2, 0, 1);
        for (unsigned version = 1; version <= 2; version++)
            for (unsigned mode = 0; mode < 3; mode++)
                for (unsigned length = 0; length < 5; length++) short_read_case(version, mode, length);
        return 0;
    }
    if (argc==2 && !strcmp(argv[1],"notifications")) {
        notification_conditions_case(1); notification_conditions_case(2); return 0;
    }
    if (argc==2 && !strcmp(argv[1],"late-harvest")) {
        late_harvest_case(1); late_harvest_case(2); return 0;
    }
    if (argc==2 && !strcmp(argv[1],"large-phase")) {
        large_phase_case(1); large_phase_case(2); return 0;
    }
    if (argc==2 && !strcmp(argv[1],"indirect-batch")) {
        for (unsigned version = 1; version <= 2; version++)
            for (int writing = 0; writing <= 1; writing++)
                for (int fragmented = 0; fragmented <= 1; fragmented++)
                    indirect_batch_case(version, writing, fragmented);
        return 0;
    }
    if (argc==2 && !strcmp(argv[1],"indirect-phase")) {
        for (unsigned version=1;version<=2;version++) {
            for (unsigned mode=0;mode<5;mode++) indirect_phase_case(version,mode);
            write_phase_case(version,0,1);
            write_phase_case(version,1,1);
        }
        indirect_phase_reset_case();
        return 0;
    }
    if (argc==2 && !strcmp(argv[1],"write-phase")) {
        for (unsigned version=1;version<=2;version++)
            for (int failing=0;failing<=1;failing++) write_phase_case(version,failing,0);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "sg-128k")) {
        for (unsigned version = 1; version <= 2; version++) for (int writing = 0; writing <= 1; writing++) {
            inline_read_case(version,writing);
            bad_segment_limits_case(version);
            workspace_pool_case(version);
            sg_128k_case(version, 64, writing, 0, 0);
            sg_128k_case(version, 32, writing, 0, 0);
            sg_128k_case(version, 64, writing, 1024, 3);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "low-progress")) {
        for (unsigned version=1;version<=2;version++) {
            sg_batch_case(version,4,2,0,0);
            sg_batch_case(version,8,2,0,0);
        }
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "sg") || !strcmp(argv[1], "sg-batch"))) {
        for (unsigned version = 1; version <= 2; version++) {
            if (!strcmp(argv[1], "sg")) scalar_dma_before_irq_case(version);
            fragmented_descriptors_case(version);
            for (int writing = 0; writing <= 1; writing++) {
                sg_batch_case(version, 32, writing, 0, 0);
                sg_batch_case(version, 32, writing, 2, 0);
                sg_batch_case(version, 32, writing, 1, 0);
                sg_batch_case(version, 32, writing, 0, 1);
                sg_batch_case(version, 4, writing, 0, 0);
                sg_batch_case(version, 4, writing, 2, 0);
                sg_batch_case(version, 8, writing, 0, 0);
            }
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "pre-park")) {
        for (unsigned version = 1; version <= 2; version++)
            for (int writing = 0; writing <= 1; writing++) completed_before_park_case(version, writing);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "read-batch")) {
        for (unsigned version = 1; version <= 2; version++)
            for (unsigned mode = 0; mode < 7; mode++) read_batch_case(version, mode);
        return 0;
    }
#if BOAROS_VIRTIO_ICOUNT
    if (argc == 2 && !strcmp(argv[1], "icount")) {
        for (unsigned version = 1; version <= 2; version++)
            for (enum fault_kind kind = NORMAL; kind <= DEVICE_UNSUPPORTED; kind++) {
                slow_completion_case(version, VIRTIO_BLOCK_REQUEST_IN, 95000, kind, 1);
                slow_completion_case(version, VIRTIO_BLOCK_REQUEST_OUT, 95000, kind, 1);
                slow_completion_case(version, VIRTIO_BLOCK_REQUEST_FLUSH, 95000, kind, 1);
            }
        return 0;
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "flush-late")) {
        for (unsigned version = 1; version <= 2; version++)
            for (enum fault_kind kind = NORMAL; kind <= DEVICE_UNSUPPORTED; kind++)
                slow_completion_case(version, 4, 95000, kind, 0);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "single-read-priority")) {
        for (unsigned version=1; version<=2; version++) single_read_priority_case(version);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "flush-read")) {
        for (unsigned version=1; version<=2; version++) read_during_flush_case(version);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "slow")) {
        for (unsigned version = 1; version <= 2; version++) {
            slow_completion_case(version, 0, 2500, NORMAL, 0);
            slow_completion_case(version, 1, 2500, NORMAL, 0);
            slow_completion_case(version, 4, 2500, NORMAL, 0);
        }
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "reuse")) {
        queue_reuse_case(1);
        queue_reuse_case(2);
        return 0;
    }
    if (argc == 2) {
        run_case(2, (enum fault_kind)strtoul(argv[1], NULL, 0));
        return 0;
    }
    for (unsigned version = 1; version <= 2; ++version) {
        for (unsigned mode = 0; mode < 3; mode++)
            for (unsigned length = 0; length < 5; length++) short_read_case(version, mode, length);
        sg_batch_case(version,4,2,0,0);
        sg_batch_case(version,8,2,0,0);
        late_harvest_case(version); notification_conditions_case(version); single_read_priority_case(version);
        cross_cpu_notification_case(version);
        large_phase_case(version);
        for (int writing = 0; writing <= 1; writing++)
            for (int fragmented = 0; fragmented <= 1; fragmented++)
                indirect_batch_case(version, writing, fragmented);
        for (unsigned mode=0;mode<5;mode++) indirect_phase_case(version,mode);
        if (version == 2) indirect_phase_reset_case();
        write_phase_case(version,0,1);
        write_phase_case(version,1,1);
        write_phase_case(version,0,0);
        write_phase_case(version,1,0);
        bad_segment_limits_case(version);
        inline_read_case(version,0);
        inline_read_case(version,1);
        workspace_pool_case(version);
        for (int writing = 0; writing <= 1; writing++) {
            sg_128k_case(version, 64, writing, 0, 0);
            sg_128k_case(version, 32, writing, 0, 0);
            sg_128k_case(version, 64, writing, 1024, 3);
        }
        scalar_dma_before_irq_case(version);
        fragmented_descriptors_case(version);
        for (int writing = 0; writing <= 1; writing++) {
            sg_batch_case(version, 32, writing, 0, 0);
            sg_batch_case(version, 32, writing, 1, 0);
            sg_batch_case(version, 32, writing, 0, 1);
            sg_batch_case(version, 4, writing, 0, 0);
            sg_batch_case(version, 8, writing, 0, 0);
        }
        slow_completion_case(version, 0, 2500, NORMAL, 0);
        slow_completion_case(version, 1, 2500, NORMAL, 0);
        slow_completion_case(version, 4, 2500, NORMAL, 0);
        for (enum fault_kind kind = NORMAL; kind <= DEVICE_UNSUPPORTED; kind++)
            slow_completion_case(version, 4, 95000, kind, 0);
        slow_completion_case(version, 0, 0, NO_COMPLETION, 1);
        slow_completion_case(version, 4, 95000, NORMAL, 1);
        read_during_flush_case(version);
        queue_reuse_case(version);
        completed_before_park_case(version, 0);
        completed_before_park_case(version, 1);
        for (unsigned mode = 0; mode < 7; mode++) read_batch_case(version, mode);
        for (unsigned kind = NORMAL; kind <= NO_COMPLETION; ++kind) {
            run_case(version, (enum fault_kind)kind);
        }
    }
    return 0;
}

#include "wait_boundary.h"
HOST_WAIT_BOUNDARY(, kernel_scheduler_block_current)
