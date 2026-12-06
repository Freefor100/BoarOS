#include <arch/aarch64/mmu.h>
#include <arch/aarch64/smp.h>
#include <arch/timer.h>
#include <kernel/dtb.h>
#include <kernel/irq.h>
#include <kernel/pci.h>
#include <kernel/physical_page.h>
#include <platform/aarch64_its.h>
#include <platform/aarch64_virt.h>
#include <stdbool.h>
#include <string.h>

enum {
    ITS_CTLR = 0x0000, ITS_TYPER = 0x0008, ITS_CBASER = 0x0080,
    ITS_CWRITER = 0x0088, ITS_CREADR = 0x0090, ITS_BASER = 0x0100,
    ITS_TRANSLATER = 0x10040,
    ITS_MAPD = 0x08, ITS_MAPC = 0x09, ITS_MAPTI = 0x0a,
    ITS_INV = 0x0c, ITS_DISCARD = 0x0f, ITS_SYNC = 0x05,
    ITS_BASER_DEVICE = 1, ITS_BASER_COLLECTION = 4,
    RD_CTLR = 0, RD_TYPER = 8, RD_PROPBASER = 0x70, RD_PENDBASER = 0x78,
    RD_LPIS = 1, RD_RWP = 1U << 3,
    LPI_ID_BITS = 14, LPI_GROUP1 = 0x82, LPI_ENABLE = 1,
    PCI_REQUESTERS = 256, ITS_VECTORS = 64, ITT_SLOT_BYTES = 256, ITS_EVENT_BITS = 4,
    PENDING_ORDER = 4, ITT_ORDER = 2, COMMAND_BYTES = 32,
};

#define ITS_VALID (UINT64_C(1) << 63)
#define ITS_QUIESCENT (UINT32_C(1) << 31)
#define ITS_CACHEABLE (UINT64_C(7) << 59)
#define INNER_SHAREABLE (UINT64_C(1) << 10)
#define RD_CACHEABLE (UINT64_C(7) << 7)
#define RD_PENDING_ZERO (UINT64_C(1) << 62)
#define BASER_READ_ONLY (UINT64_C(7) << 56 | UINT64_C(31) << 48)

static struct its_state {
    struct physical_page_allocator *allocator;
    volatile uint8_t *registers;
    uint64_t physical, frequency;
    uint64_t command_page, device_page, collection_page, itt_pages, property_pages;
    uint64_t used_routes, used_tables;
    unsigned writer, next_cpu;
    unsigned device_baser, collection_baser;
    struct its_collection {
        volatile uint8_t *registers;
        uint64_t pending, target, interrupts;
    } collections[BOAROS_MAX_CPUS];
    struct its_device {
        uint16_t events;
        uint8_t table_slot, cpu;
    } devices[PCI_REQUESTERS];
    struct its_route {
        void (*handler)(void *);
        void *owner;
        uint64_t interrupts;
        uint16_t requester;
        uint8_t cpu, event;
    } __attribute__((aligned(64))) routes[ITS_VECTORS];
} its;

struct its_command { uint64_t word[4]; };
_Static_assert(sizeof(struct its_command) == COMMAND_BYTES, "ITS command queue stride");
_Static_assert((BOAROS_PAGE_SIZE << ITT_ORDER) == ITS_VECTORS * ITT_SLOT_BYTES, "ITS table capacity");
_Static_assert((1U << ITS_EVENT_BITS) * 16U <= ITT_SLOT_BYTES, "largest ITS translation entries");
_Static_assert(PCI_MSIX_MAX_VECTORS <= (1U << ITS_EVENT_BITS), "PCI events fit in ITS table");

static inline volatile uint64_t *reg64(volatile uint8_t *base, unsigned offset)
{
    return (volatile uint64_t *)(base + offset);
}

static inline volatile uint32_t *reg32(volatile uint8_t *base, unsigned offset)
{
    return (volatile uint32_t *)(base + offset);
}

static int wait_control(volatile uint32_t *control, uint32_t mask, uint32_t expected)
{
    uint64_t start = arch_time_read();
    do {
        if ((*control & mask) == expected) return 1;
    } while (arch_time_read() - start < its.frequency / 10);
    return 0;
}

static int allocate_table(uint64_t *physical, unsigned order, unsigned byte)
{
    if (physical_page_allocate_order_nosleep(its.allocator, order, physical)) return 0;
    memset(aarch64_direct_pointer(*physical), byte, BOAROS_PAGE_SIZE << order);
    return 1;
}

static void release_table(uint64_t *physical, unsigned order)
{
    if (*physical && physical_page_release_order(its.allocator, *physical, order)) __builtin_trap();
    *physical = 0;
}

static void release_tables(void)
{
    release_table(&its.property_pages, 1);
    release_table(&its.itt_pages, ITT_ORDER);
    release_table(&its.collection_page, 0);
    release_table(&its.device_page, 0);
    release_table(&its.command_page, 0);
}

static void send_commands(const struct its_command *commands, unsigned count)
{
    uint8_t *queue = aarch64_direct_pointer(its.command_page);
    for (unsigned i = 0; i < count; ++i) {
        memcpy(queue + its.writer, &commands[i], COMMAND_BYTES);
        its.writer = (its.writer + COMMAND_BYTES) % BOAROS_PAGE_SIZE;
    }
    /* The root service is the only producer. Each batch starts with an empty queue. */
    __asm__ volatile("dsb oshst" ::: "memory");
    *reg64(its.registers, ITS_CWRITER) = its.writer;
    uint64_t start = arch_time_read();
    do {
        uint64_t reader = *reg64(its.registers, ITS_CREADR);
        if (reader == its.writer) {
            __asm__ volatile("dsb osh" ::: "memory");
            return;
        }
        if (reader & 1U) break; /* Stalled. DMA ownership can no longer be withdrawn safely. */
    } while (arch_time_read() - start < its.frequency / 10);
    __builtin_trap();
}

static int start_its(void)
{
    if (its.command_page) return 1;
    uint64_t type = *reg64(its.registers, ITS_TYPER);
    if (!(type & 1) || ((type >> 8) & 31U) + 1U < LPI_ID_BITS ||
        ((type >> 13) & 31U) + 1U < 8) return 0;

    for (unsigned offset = ITS_BASER; offset < ITS_BASER + 8 * 8; offset += 8) {
        uint64_t baser = *reg64(its.registers, offset);
        unsigned kind = (baser >> 56) & 7U;
        unsigned entry = ((baser >> 48) & 31U) + 1U;
        if (kind == ITS_BASER_DEVICE && entry * PCI_REQUESTERS <= BOAROS_PAGE_SIZE)
            its.device_baser = offset;
        if (kind == ITS_BASER_COLLECTION && entry * BOAROS_MAX_CPUS <= BOAROS_PAGE_SIZE)
            its.collection_baser = offset;
    }
    if (!its.device_baser || !its.collection_baser) return 0;
    volatile uint32_t *control = reg32(its.registers, ITS_CTLR);
    if ((*control & 1U) || !wait_control(control, ITS_QUIESCENT, ITS_QUIESCENT)) return 0;

    if (!allocate_table(&its.command_page, 0, 0) || !allocate_table(&its.device_page, 0, 0) ||
        !allocate_table(&its.collection_page, 0, 0) || !allocate_table(&its.itt_pages, ITT_ORDER, 0) ||
        !allocate_table(&its.property_pages, 1, LPI_GROUP1)) {
        release_tables();
        return 0;
    }

    uint64_t attributes = ITS_VALID | ITS_CACHEABLE | INNER_SHAREABLE;
    volatile uint64_t *commands = reg64(its.registers, ITS_CBASER);
    volatile uint64_t *devices = reg64(its.registers, its.device_baser);
    volatile uint64_t *collections = reg64(its.registers, its.collection_baser);
    uint64_t device_value = (*devices & BASER_READ_ONLY) | attributes | its.device_page;
    uint64_t collection_value = (*collections & BASER_READ_ONLY) | attributes | its.collection_page;
    *commands = attributes | its.command_page;
    *devices = device_value;
    *collections = collection_value;
    if (*commands != (attributes | its.command_page) || *devices != device_value ||
        *collections != collection_value) {
        *commands = 0;
        *devices = 0;
        *collections = 0;
        release_tables();
        return 0;
    }
    *reg64(its.registers, ITS_CWRITER) = 0;
    its.writer = 0;
    __asm__ volatile("dsb oshst" ::: "memory");
    *control = 1;
    if (!wait_control(control, 1, 1)) __builtin_trap();
    return 1;
}

static int start_collection(unsigned cpu)
{
    struct its_collection *collection = &its.collections[cpu];
    if (collection->pending) return 1;
    volatile uint8_t *rd = (volatile uint8_t *)aarch64_virt_redistributor(cpu);
    if (!rd) return 0;
    uint64_t typer = *reg64(rd, RD_TYPER);
    if (!(typer & RD_LPIS) || (*reg32(rd, RD_CTLR) & RD_LPIS) ||
        !allocate_table(&collection->pending, PENDING_ORDER, 0)) return 0;

    uint64_t properties = its.property_pages | INNER_SHAREABLE | RD_CACHEABLE | (LPI_ID_BITS - 1);
    uint64_t pending = collection->pending | INNER_SHAREABLE | RD_CACHEABLE;
    *reg64(rd, RD_PROPBASER) = properties;
    *reg64(rd, RD_PENDBASER) = pending | RD_PENDING_ZERO;
    if (*reg64(rd, RD_PROPBASER) != properties ||
        (*reg64(rd, RD_PENDBASER) & ~RD_PENDING_ZERO) != pending) {
        *reg64(rd, RD_PROPBASER) = 0;
        *reg64(rd, RD_PENDBASER) = 0;
        release_table(&collection->pending, PENDING_ORDER);
        return 0;
    }

    collection->registers = rd;
    collection->target = *reg64(its.registers, ITS_TYPER) & (1U << 19) ?
        aarch64_direct_physical((const void *)rd) : ((typer >> 8) & 0xffffU) << 16;
    __asm__ volatile("dsb oshst" ::: "memory");
    *reg32(rd, RD_CTLR) |= RD_LPIS;
    if (!wait_control(reg32(rd, RD_CTLR), RD_LPIS | RD_RWP, RD_LPIS)) __builtin_trap();
    const struct its_command commands[] = {
        {{ITS_MAPC, 0, ITS_VALID | collection->target | cpu}},
        {{ITS_SYNC, 0, collection->target}},
    };
    send_commands(commands, sizeof(commands) / sizeof(commands[0]));
    return 1;
}

int aarch64_its_configure(const struct dtb_boot_info *info, struct physical_page_allocator *allocator)
{
    if (!info->gic.its.size || info->gic.its_phandle != info->pci_msi_phandle) return 0;
    its.allocator = allocator;
    its.physical = info->gic.its.base;
    its.registers = aarch64_direct_pointer(its.physical);
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(its.frequency));
    its.next_cpu = kernel_cpu_get_boot_count() > 1 ? 1 : 0;
    return 1;
}

uint64_t aarch64_its_msi_address(void)
{
    return its.registers ? its.physical + ITS_TRANSLATER : 0;
}

uint32_t aarch64_its_map(void *context, uint16_t requester, unsigned event, int requested_cpu,
    void (*handler)(void *), void *owner, uint64_t *address, uint32_t *data)
{
    (void)context;
    if (!its.registers || requester >= PCI_REQUESTERS || event >= PCI_MSIX_MAX_VECTORS ||
        !handler || !owner || its.used_routes == UINT64_MAX) return 0;
    if (requested_cpu != PCI_MSIX_CPU_AUTO && (unsigned)requested_cpu >= kernel_cpu_get_boot_count()) return 0;
    struct its_device *device = &its.devices[requester];
    if (device->events & (1U << event)) return 0;

    bool new_device = !device->events;
    unsigned cpu = requested_cpu != PCI_MSIX_CPU_AUTO ? (unsigned)requested_cpu :
        new_device ? its.next_cpu : device->cpu;
    if (!start_its() || !start_collection(cpu)) return 0;
    if (new_device) {
        device->table_slot = __builtin_ctzll(~its.used_tables);
        device->cpu = cpu;
        its.used_tables |= UINT64_C(1) << device->table_slot;
        if (requested_cpu == PCI_MSIX_CPU_AUTO) its.next_cpu = (cpu + 1) % kernel_cpu_get_boot_count();
    }
    unsigned slot = __builtin_ctzll(~its.used_routes);
    struct its_route *route = &its.routes[slot];
    route->owner = owner;
    route->interrupts = 0;
    route->requester = requester;
    route->cpu = cpu;
    route->event = event;
    __atomic_store_n(&route->handler, handler, __ATOMIC_RELEASE);

    uint8_t *properties = aarch64_direct_pointer(its.property_pages);
    properties[slot] = LPI_GROUP1 | LPI_ENABLE;
    uint64_t request_id = (uint64_t)requester << 32;
    uint64_t table = its.itt_pages + device->table_slot * ITT_SLOT_BYTES;
    uint64_t target = its.collections[cpu].target;
    uint64_t irq = AARCH64_LPI_FIRST + slot;
    const struct its_command commands[] = {
        {{request_id | ITS_MAPD, ITS_EVENT_BITS - 1, ITS_VALID | table}},
        {{request_id | ITS_MAPTI, (irq << 32) | event, cpu}},
        {{request_id | ITS_INV, event}},
        {{ITS_SYNC, 0, target}},
    };
    unsigned first = new_device ? 0 : 1;
    send_commands(commands + first, sizeof(commands) / sizeof(commands[0]) - first);
    its.used_routes |= UINT64_C(1) << slot;
    device->events |= 1U << event;
    *address = aarch64_its_msi_address();
    *data = event;
    return (uint32_t)irq;
}

static void log_route(const struct its_route *route)
{
    static const char hex[] = "0123456789abcdef";
    char line[] = "AArch64 ITS BDF 0x0000 event=0 CPU 0 interrupts=0x0000000000000000\n";
    for (unsigned i = 0; i < 4; ++i)
        line[sizeof("AArch64 ITS BDF 0x000") - 1 - i] = hex[(route->requester >> (i * 4)) & 15U];
    line[sizeof("AArch64 ITS BDF 0x0000 event=") - 1] = '0' + route->event;
    line[sizeof("AArch64 ITS BDF 0x0000 event=0 CPU ") - 1] = '0' + route->cpu;
    for (unsigned i = 0; i < 16; ++i)
        line[sizeof(line) - 3 - i] = hex[(route->interrupts >> (i * 4)) & 15U];
    aarch64_virt_puts(line);
}

void aarch64_its_unmap(void *context, uint32_t irq, void *owner)
{
    (void)context;
    unsigned slot = irq - AARCH64_LPI_FIRST;
    if (slot >= ITS_VECTORS || !(its.used_routes & (UINT64_C(1) << slot))) __builtin_trap();
    struct its_route *route = &its.routes[slot];
    if (route->owner != owner) __builtin_trap();
    KERNEL_IRQ_SCOPE(irq_guard);
    uint64_t request_id = (uint64_t)route->requester << 32;
    struct its_device *device = &its.devices[route->requester];
    device->events &= ~(1U << route->event);
    uint64_t target = its.collections[route->cpu].target;
    uint8_t *properties = aarch64_direct_pointer(its.property_pages);
    properties[slot] = LPI_GROUP1;
    const struct its_command commands[] = {
        {{request_id | ITS_INV, route->event}},
        {{request_id | ITS_DISCARD, route->event}},
        {{ITS_SYNC, 0, target}},
        {{request_id | ITS_MAPD}},
    };
    send_commands(commands, sizeof(commands) / sizeof(commands[0]) - !!device->events);
    __atomic_store_n(&route->handler, NULL, __ATOMIC_RELEASE);
#if BOAROS_MAX_CPUS > 1
    /* Any already-acknowledged interrupt on the target returns before its SGI. */
    aarch64_smp_sync_instruction_contexts(1U << route->cpu);
#endif
    if (route->interrupts) {
        its.collections[route->cpu].interrupts += route->interrupts;
        log_route(route);
    }
    route->owner = NULL;
    its.used_routes &= ~(UINT64_C(1) << slot);
    if (!device->events) its.used_tables &= ~(UINT64_C(1) << device->table_slot);
}

int aarch64_its_handle(uint32_t irq)
{
    unsigned slot = irq - AARCH64_LPI_FIRST;
    if (slot >= ITS_VECTORS) return 0;
    struct its_route *route = &its.routes[slot];
    void (*handler)(void *) = __atomic_load_n(&route->handler, __ATOMIC_ACQUIRE);
    if (!handler) return 0;
#if BOAROS_MAX_CPUS > 1
    unsigned cpu = kernel_cpu_current()->logical_id;
#else
    unsigned cpu = 0;
#endif
    if (cpu != route->cpu) __builtin_trap();
    route->interrupts++;
    handler(route->owner);
    return 1;
}

uint64_t aarch64_its_interrupts(unsigned cpu)
{
    return its.collections[cpu].interrupts;
}

int aarch64_its_stop(void)
{
    if (its.used_routes || its.used_tables) return 0;
    if (!its.command_page) return 1;
    volatile uint32_t *control = reg32(its.registers, ITS_CTLR);
    *control = 0;
    if (!wait_control(control, ITS_QUIESCENT, ITS_QUIESCENT)) return 0;
    for (unsigned cpu = 0; cpu < BOAROS_MAX_CPUS; ++cpu) {
        struct its_collection *collection = &its.collections[cpu];
        if (!collection->pending) continue;
        volatile uint8_t *rd = collection->registers;
        *reg32(rd, RD_CTLR) &= ~RD_LPIS;
        if (!wait_control(reg32(rd, RD_CTLR), RD_LPIS | RD_RWP, 0)) return 0;
        *reg64(rd, RD_PROPBASER) = 0;
        *reg64(rd, RD_PENDBASER) = 0;
        release_table(&collection->pending, PENDING_ORDER);
    }
    *reg64(its.registers, ITS_CBASER) = 0;
    *reg64(its.registers, its.device_baser) = 0;
    *reg64(its.registers, its.collection_baser) = 0;
    release_tables();
    return 1;
}
