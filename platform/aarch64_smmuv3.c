#include <arch/aarch64/mmu.h>
#include <arch/timer.h>
#include <kernel/dtb.h>
#include <kernel/errno.h>
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <platform/aarch64_pci.h>
#include <platform/aarch64_smmuv3.h>
#include <platform/aarch64_virt.h>
#include <string.h>

enum {
    IDR0 = 0x0, IDR1 = 0x4, IDR5 = 0x14,
    CR0 = 0x20, CR0ACK = 0x24, CR1 = 0x28, CR2 = 0x2c, GBPA = 0x44,
    IRQ_CTRL = 0x50, IRQ_CTRLACK = 0x54, GERROR = 0x60, GERRORN = 0x64,
    STRTAB_BASE = 0x80, STRTAB_BASE_CFG = 0x88, CMDQ_BASE = 0x90,
    CMDQ_PROD = 0x98, CMDQ_CONS = 0x9c, EVTQ_BASE = 0xa0,
    EVTQ_PROD = 0x100a8, EVTQ_CONS = 0x100ac,
    CR0_SMMUEN = 1U, CR0_EVTQEN = 1U << 2, CR0_CMDQEN = 1U << 3,
    IDR0_S2P = 1U, IDR0_TTF_AARCH64 = 2U << 2,
    IDR0_TTENDIAN_SHIFT = 21, IDR0_TTENDIAN_LE = 2,
    IDR1_PRESET = 3U << 29, IDR5_GRAN4K = 1U << 4, IDR5_OAS_40 = 2U,
    GBPA_UPDATE = 1U << 31, GBPA_ABORT = 1U << 20,
    CMD_CFGI_STE = 3, CMD_CFGI_ALL = 4, CFGI_ALL_RANGE = 31,
    CMD_TLBI_S12_VMALL = 0x28, CMD_TLBI_NSNH_ALL = 0x30, CMD_SYNC = 0x46,
    CMDQ_ORDER = 2, EVTQ_MAX_ORDER = 7,
    STREAM_BITS = 8, STREAM_TABLE_ORDER = 2,
    LEVEL1_SHIFT = 30, TABLE_INDEX_BITS = 9, TABLE_ENTRIES = 1U << TABLE_INDEX_BITS,
    IO_ADDRESS_BITS = 39,
    S2_T0SZ = 64 - IO_ADDRESS_BITS,
    S2_SL0_LEVEL1 = 1U << 6,
    S2_WALK_WB = (1U << 8) | (1U << 10),
    S2_WALK_ISH = 3U << 12,
    S2_PS_40_BITS = 2U << 16,
    DESC_VALID = 1U, DESC_TABLE_OR_PAGE = 3U,
    S2_MEM_DEVICE = 1U << 2, S2_MEM_WB = 15U << 2,
    S2_READ = 1U << 6, S2_WRITE = 1U << 7, S2_INNER_SHAREABLE = 3U << 8, S2_AF = 1U << 10,
};

#define DESC_ADDRESS UINT64_C(0x000000fffffff000)
#define S2_NO_EXECUTE (UINT64_C(3) << 53)
#define STE_STAGE2 UINT64_C(0xd) /* V=1, Config=0b110 */
#define STE_S2_CONFIG ((UINT64_C(1) << 58) | /* S2R: record faults */ \
    (UINT64_C(1) << 51) | /* S2AA64 */ \
    ((uint64_t)(S2_PS_40_BITS | S2_WALK_ISH | S2_WALK_WB | S2_SL0_LEVEL1 | S2_T0SZ) << 32))
#define CR1_COHERENT_TABLES_AND_QUEUES ((3U << 10) | (1U << 8) | (1U << 6) | (3U << 4) | (1U << 2) | 1U)
#define S2_DMA_RAM (S2_MEM_WB | S2_INNER_SHAREABLE | S2_READ | S2_WRITE)

struct stream_entry { uint64_t words[8]; };
struct smmu_command { uint64_t operation, argument; };
struct smmu_domain { uint64_t root; unsigned vmid; };

_Static_assert((1U << STREAM_BITS) == AARCH64_PCI_ROOT_BUS_FUNCTIONS,
               "stream table covers the PCI root bus");
_Static_assert((BOAROS_PAGE_SIZE << STREAM_TABLE_ORDER) == ((1U << STREAM_BITS) * sizeof(struct stream_entry)),
               "the linear stream table is naturally aligned");

static struct {
    volatile uint8_t *registers;
    struct physical_page_allocator *allocator;
    uint64_t stream_table, translation_root, command_queue, event_queue;
    uint64_t doorbell;
    struct smmu_domain domains[AARCH64_PCI_ROOT_BUS_FUNCTIONS];
    struct dtb_memory_range memories[DTB_MAX_MEMORY_RANGES];
    uint32_t timeout_ticks;
    unsigned producer, memory_count, next_vmid, failed;
} smmu;
static struct kernel_raw_lock mapping_lock = {.rank = KERNEL_RAW_RANK_MM, .initialized = KERNEL_RAW_INITIALIZED};

static uint32_t read32(unsigned offset)
{
    return *(volatile uint32_t *)(smmu.registers + offset);
}

static void write32(unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(smmu.registers + offset) = value;
}

static void write64(unsigned offset, uint64_t value)
{
    *(volatile uint64_t *)(smmu.registers + offset) = value;
}

static int wait_register(unsigned reg, uint32_t mask, uint32_t expected)
{
    uint64_t deadline = arch_time_read() + smmu.timeout_ticks;
    do {
        if ((read32(reg) & mask) == expected) return 1;
    } while ((int64_t)(arch_time_read() - deadline) < 0);
    return 0;
}

static uint64_t allocate_table(unsigned order)
{
    uint64_t table = 0;
    if (physical_page_allocate_order_nosleep(smmu.allocator, order, &table)) return 0;
    memset(aarch64_direct_pointer(table), 0, BOAROS_PAGE_SIZE << order);
    return table;
}

static void release_table(uint64_t table, unsigned order)
{
    if (table && physical_page_release_order(smmu.allocator, table, order)) __builtin_trap();
}

static void release_translation_table(uint64_t physical, unsigned shift)
{
    if (!physical) return;
    const uint64_t *table = aarch64_direct_pointer(physical);
    if (shift > BOAROS_PAGE_SHIFT) {
        for (unsigned i = 0; i < TABLE_ENTRIES; ++i)
            if ((table[i] & 3U) == DESC_TABLE_OR_PAGE)
                release_translation_table(table[i] & DESC_ADDRESS, shift - TABLE_INDEX_BITS);
    }
    release_table(physical, 0);
}

static int map_aperture(uint64_t root, uint64_t start, uint64_t size, uint64_t permissions)
{
    const uint64_t limit = UINT64_C(1) << IO_ADDRESS_BITS;
    if (!size || ((start | size) & BOAROS_PAGE_MASK) || start >= limit || size > limit - start)
        return 0;
    const uint64_t end = start + size;
    while (start < end) {
        uint64_t *table = aarch64_direct_pointer(root);
        unsigned shift = LEVEL1_SHIFT;
        for (;;) {
            unsigned index = (start >> shift) & (TABLE_ENTRIES - 1U);
            uint64_t block = UINT64_C(1) << shift;
            if (!(start & (block - 1)) && end - start >= block && !table[index]) {
                table[index] = start | permissions | S2_NO_EXECUTE | S2_AF |
                    (shift == BOAROS_PAGE_SHIFT ? DESC_TABLE_OR_PAGE : DESC_VALID);
                start += block;
                break;
            }
            if (shift == BOAROS_PAGE_SHIFT) return 0;
            if (!table[index]) {
                uint64_t child = allocate_table(0);
                if (!child) return 0;
                table[index] = child | DESC_TABLE_OR_PAGE;
            }
            if ((table[index] & 3U) != DESC_TABLE_OR_PAGE) return 0;
            table = aarch64_direct_pointer(table[index] & DESC_ADDRESS);
            shift -= TABLE_INDEX_BITS;
        }
    }
    return 1;
}

static void enqueue(struct smmu_command command)
{
    struct smmu_command *commands = aarch64_direct_pointer(smmu.command_queue);
    commands[smmu.producer & ((1U << CMDQ_ORDER) - 1)] = command;
    smmu.producer = (smmu.producer + 1) & ((2U << CMDQ_ORDER) - 1);
}

static int sync_commands(void)
{
    enqueue((struct smmu_command){CMD_SYNC, 0});
    __asm__ volatile("dsb oshst" ::: "memory");
    write32(CMDQ_PROD, smmu.producer);
    if (wait_register(CMDQ_CONS, UINT32_MAX, smmu.producer)) return 1;

    /* A failed invalidation cannot leave a device using pages the driver
     * is about to free. GBPA.ABORT was installed before enabling DMA. */
    write32(CR0, 0);
    if (!wait_register(CR0ACK, UINT32_MAX, 0)) __builtin_trap();
    smmu.failed = 1;
    aarch64_virt_puts("AArch64 SMMUv3 command timeout, DMA disabled\n");
    return 0;
}

int aarch64_smmuv3_attach(void *unused, uint16_t bdf, int isolated)
{
    (void)unused;
    if (bdf >= AARCH64_PCI_ROOT_BUS_FUNCTIONS) return -KERNEL_EINVAL;
    KERNEL_RAW_SCOPE(guard, &mapping_lock);
    if (smmu.failed) return -KERNEL_EIO;
    struct smmu_domain *domain = &smmu.domains[bdf];
    if (domain->root) return (domain->vmid != 0) == !!isolated ? 0 : -KERNEL_EINVAL;
    uint64_t root = smmu.translation_root;
    if (isolated) {
        /* Zero is the shared VMID. Use values that fit even an 8-bit SMMU. */
        if (smmu.next_vmid == UINT8_MAX) return -KERNEL_ENOSPC;
        root = allocate_table(0);
        if (!root) return -KERNEL_ENOMEM;
        if (smmu.doorbell && !map_aperture(root, smmu.doorbell, BOAROS_PAGE_SIZE, S2_MEM_DEVICE | S2_WRITE)) {
            release_translation_table(root, LEVEL1_SHIFT);
            return -KERNEL_ENOMEM;
        }
    }
    domain->root = root;
    domain->vmid = isolated ? ++smmu.next_vmid : 0;
    struct stream_entry *streams = aarch64_direct_pointer(smmu.stream_table);
    streams[bdf].words[2] = STE_S2_CONFIG | domain->vmid;
    streams[bdf].words[3] = root;
    __asm__ volatile("dsb oshst" ::: "memory");
    streams[bdf].words[0] = STE_STAGE2;
    enqueue((struct smmu_command){CMD_CFGI_STE | ((uint64_t)bdf << 32), 1});
    return sync_commands() ? 0 : -KERNEL_EIO;
}

static uint64_t *leaf(uint64_t root, uint64_t address, int create)
{
    uint64_t *table = aarch64_direct_pointer(root);
    for (unsigned shift = LEVEL1_SHIFT; shift > BOAROS_PAGE_SHIFT; shift -= TABLE_INDEX_BITS) {
        unsigned index = (address >> shift) & (TABLE_ENTRIES - 1U);
        if (!table[index] && create) {
            uint64_t child = allocate_table(0);
            if (!child) return NULL;
            table[index] = child | DESC_TABLE_OR_PAGE;
        }
        if ((table[index] & 3U) != DESC_TABLE_OR_PAGE) return NULL;
        table = aarch64_direct_pointer(table[index] & DESC_ADDRESS);
    }
    return &table[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
}

static uint64_t allocation_end(uint64_t physical, unsigned order)
{
    if (order >= IO_ADDRESS_BITS - BOAROS_PAGE_SHIFT) return 0;
    uint64_t bytes = (uint64_t)BOAROS_PAGE_SIZE << order;
    if (physical & (bytes - 1)) return 0;
    for (unsigned i = 0; i < smmu.memory_count; ++i) {
        const struct dtb_memory_range *range = &smmu.memories[i];
        if (physical >= range->base && bytes <= range->size && physical - range->base <= range->size - bytes)
            return physical + bytes;
    }
    return 0;
}

static unsigned leaf_span(uint64_t address, uint64_t end)
{
    unsigned index = (address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U);
    unsigned available = TABLE_ENTRIES - index;
    uint64_t remaining = (end - address) >> BOAROS_PAGE_SHIFT;
    return remaining < available ? (unsigned)remaining : available;
}

static void clear_pages(uint64_t root, uint64_t physical, uint64_t end)
{
    while (physical < end) {
        uint64_t *entries = leaf(root, physical, 0);
        if (!entries) __builtin_trap();
        unsigned pages = leaf_span(physical, end);
        for (unsigned i = 0; i < pages; i++, physical += BOAROS_PAGE_SIZE) {
            if ((entries[i] & (DESC_ADDRESS | 3U)) != (physical | DESC_TABLE_OR_PAGE)) __builtin_trap();
            entries[i] = 0;
        }
    }
}

static int invalidate(unsigned vmid)
{
    enqueue((struct smmu_command){CMD_TLBI_S12_VMALL | ((uint64_t)vmid << 32), 0});
    return sync_commands();
}

int aarch64_smmuv3_map(void *unused, uint16_t bdf, uint64_t physical, unsigned order)
{
    (void)unused;
    if (bdf >= AARCH64_PCI_ROOT_BUS_FUNCTIONS) return -KERNEL_EINVAL;
    KERNEL_RAW_SCOPE(guard, &mapping_lock);
    if (smmu.failed) return -KERNEL_EIO;
    const struct smmu_domain *domain = &smmu.domains[bdf];
    uint64_t end = allocation_end(physical, order);
    if (!domain->root || !end) return -KERNEL_EINVAL;
    if (!domain->vmid) return 0;

    /* Prepare every table before publishing any leaf. On allocation
     * failure the device has no access to the caller's allocation. */
    for (uint64_t page = physical; page < end;) {
        uint64_t *entries = leaf(domain->root, page, 1);
        if (!entries) return -KERNEL_ENOMEM;
        unsigned pages = leaf_span(page, end);
        for (unsigned i = 0; i < pages; i++)
            if (entries[i]) return -KERNEL_EBUSY;
        page += (uint64_t)pages * BOAROS_PAGE_SIZE;
    }
    /* Contiguous pages in the same leaf table share the upper-level walk. */
    for (uint64_t page = physical; page < end;) {
        uint64_t *entries = leaf(domain->root, page, 0);
        unsigned pages = leaf_span(page, end);
        for (unsigned i = 0; i < pages; i++, page += BOAROS_PAGE_SIZE)
            entries[i] = page | S2_DMA_RAM | S2_NO_EXECUTE | S2_AF | DESC_TABLE_OR_PAGE;
    }
    if (invalidate(domain->vmid)) return 0;
    clear_pages(domain->root, physical, end);
    return -KERNEL_EIO;
}

void aarch64_smmuv3_unmap(void *unused, uint16_t bdf, uint64_t physical, unsigned order)
{
    (void)unused;
    if (bdf >= AARCH64_PCI_ROOT_BUS_FUNCTIONS) __builtin_trap();
    KERNEL_RAW_SCOPE(guard, &mapping_lock);
    const struct smmu_domain *domain = &smmu.domains[bdf];
    if (!domain->vmid) return;
    uint64_t end = allocation_end(physical, order);
    if (!end || !domain->root) __builtin_trap();
    clear_pages(domain->root, physical, end);
    if (!smmu.failed) (void)invalidate(domain->vmid);
}

int aarch64_smmuv3_stop(void)
{
    if (!smmu.registers) return 1;
    write32(CR0, 0);
    if (!wait_register(CR0ACK, UINT32_MAX, 0)) return 0;

    int had_fault = smmu.failed || (read32(GERROR) ^ read32(GERRORN)) || read32(EVTQ_PROD) != read32(EVTQ_CONS);
    write64(STRTAB_BASE, 0);
    write64(CMDQ_BASE, 0);
    write64(EVTQ_BASE, 0);
    release_translation_table(smmu.translation_root, LEVEL1_SHIFT);
    for (unsigned i = 0; i < AARCH64_PCI_ROOT_BUS_FUNCTIONS; ++i)
        if (smmu.domains[i].vmid) release_translation_table(smmu.domains[i].root, LEVEL1_SHIFT);
    release_table(smmu.stream_table, STREAM_TABLE_ORDER);
    release_table(smmu.command_queue, 0);
    release_table(smmu.event_queue, 0);
    if (smmu.stream_table)
        aarch64_virt_puts(had_fault ? "AArch64 SMMUv3 reported a DMA fault\n" :
                                     "AArch64 SMMUv3 translation tables reclaimed\n");
    memset(&smmu, 0, sizeof(smmu));
    return 1;
}

int aarch64_smmuv3_start(const struct dtb_boot_info *info, struct physical_page_allocator *allocator,
                         uint64_t doorbell, uint32_t frequency)
{
    if (!info->pci_iommu_phandle) return 1;
    smmu.registers = aarch64_direct_pointer(info->smmuv3.base);
    smmu.allocator = allocator;
    smmu.doorbell = doorbell & ~BOAROS_PAGE_MASK;
    smmu.memory_count = info->memory_count;
    memcpy(smmu.memories, info->memories, smmu.memory_count * sizeof(smmu.memories[0]));
    smmu.timeout_ticks = frequency / 10U;
    uint32_t idr0 = read32(IDR0), idr1 = read32(IDR1), idr5 = read32(IDR5);
    unsigned event_order = (idr1 >> 16) & 31U;
    unsigned endian = (idr0 >> IDR0_TTENDIAN_SHIFT) & 3U;
    if (!(idr0 & IDR0_S2P) || !(idr0 & IDR0_TTF_AARCH64) || (endian && endian != IDR0_TTENDIAN_LE) ||
        (idr1 & IDR1_PRESET) || (idr1 & 63U) < STREAM_BITS ||
        ((idr1 >> 21) & 31U) < CMDQ_ORDER ||
        !(idr5 & IDR5_GRAN4K) || (idr5 & 7U) < IDR5_OAS_40)
        goto unsupported;
    if (event_order > EVTQ_MAX_ORDER) event_order = EVTQ_MAX_ORDER;

    /* A disabled unit must abort DMA during setup and after shutdown. */
    if (!wait_register(GBPA, GBPA_UPDATE, 0)) goto fail;
    write32(GBPA, GBPA_UPDATE | GBPA_ABORT);
    if (!wait_register(GBPA, GBPA_UPDATE | GBPA_ABORT, GBPA_ABORT)) goto fail;
    write32(CR0, 0);
    write32(IRQ_CTRL, 0);
    if (!wait_register(CR0ACK, UINT32_MAX, 0) || !wait_register(IRQ_CTRLACK, UINT32_MAX, 0))
        goto fail;

    smmu.stream_table = allocate_table(STREAM_TABLE_ORDER);
    smmu.translation_root = allocate_table(0);
    smmu.command_queue = allocate_table(0);
    smmu.event_queue = allocate_table(0);
    if (!smmu.stream_table || !smmu.translation_root || !smmu.command_queue || !smmu.event_queue)
        goto fail;
    for (unsigned i = 0; i < info->memory_count; ++i) {
        const struct dtb_memory_range *range = &info->memories[i];
        if (!map_aperture(smmu.translation_root, range->base, range->size, S2_DMA_RAM))
            goto fail;
    }
    if (smmu.doorbell && !map_aperture(smmu.translation_root, smmu.doorbell, BOAROS_PAGE_SIZE, S2_MEM_DEVICE | S2_WRITE))
        goto fail;

    /* Initially all streams abort. Drivers attach before setting bus master. */
    write32(CR1, CR1_COHERENT_TABLES_AND_QUEUES);
    write32(CR2, 0);
    write64(STRTAB_BASE, smmu.stream_table);
    write32(STRTAB_BASE_CFG, STREAM_BITS);
    write64(CMDQ_BASE, smmu.command_queue | CMDQ_ORDER);
    write32(CMDQ_PROD, 0);
    write32(CMDQ_CONS, 0);
    write64(EVTQ_BASE, smmu.event_queue | event_order);
    write32(EVTQ_PROD, 0);
    write32(EVTQ_CONS, 0);
    write32(CR0, CR0_CMDQEN | CR0_EVTQEN);
    if (!wait_register(CR0ACK, UINT32_MAX, CR0_CMDQEN | CR0_EVTQEN)) goto fail;
    enqueue((struct smmu_command){CMD_CFGI_ALL, CFGI_ALL_RANGE});
    enqueue((struct smmu_command){CMD_TLBI_NSNH_ALL, 0});
    if (!sync_commands()) goto fail;
    write32(CR0, CR0_CMDQEN | CR0_EVTQEN | CR0_SMMUEN);
    if (!wait_register(CR0ACK, UINT32_MAX, CR0_CMDQEN | CR0_EVTQEN | CR0_SMMUEN)) goto fail;
    aarch64_virt_puts("AArch64 SMMUv3 stage-2 PCI DMA translation enabled\n");
    return 1;
fail:
    (void)aarch64_smmuv3_stop();
    aarch64_virt_puts("AArch64 SMMUv3 setup failed\n");
    return 0;
unsupported:
    memset(&smmu, 0, sizeof(smmu));
    aarch64_virt_puts("AArch64 SMMUv3 capabilities unavailable\n");
    return 0;
}
