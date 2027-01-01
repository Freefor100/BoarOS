#include <arch/aarch64/gcs.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/smp.h>
#include <arch/bus.h>
#include <kernel/irq.h>
#include <kernel/mm_leaf.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <string.h>

enum {
    LEVEL1_SHIFT = 30,
    LEVEL2_SHIFT = 21,
    TABLE_BITS = 9,
    TABLE_ENTRIES = 1U << TABLE_BITS,
    USER_LEAF_EDIT_BATCH = 16,
    USER_TLB_ADDRESS_LIMIT = 16,
    /* QEMU can turn a large range operation into a full emulated TLB flush. */
    USER_TLB_RANGE_LIMIT = 32,
    TLB_RANGE_GRANULE_SHIFT = 46,
    TLB_RANGE_NUM_SHIFT = 39,
    ASID_WORD_BITS = 64,
    ASID_WORDS = (1U << 16) / ASID_WORD_BITS,
    ASID_GROUPS = ASID_WORDS / ASID_WORD_BITS,
    PTE_VALID = 1U,
    PTE_BLOCK = PTE_VALID,
    PTE_TABLE_PAGE = 3U,
    PTE_NORMAL = 1U << 2,
    PTE_NORMAL_TAGGED = 2U << 2,
    PTE_ATTR_INDEX_MASK = 7U << 2,
    PTE_USER = 1U << 6,
    PTE_READ_ONLY = 1U << 7,
    PTE_INNER_SHAREABLE = 3U << 8,
    PTE_ACCESSED = 1U << 10,
    PTE_NOT_GLOBAL = 1U << 11,
};

#define PTE_GP (UINT64_C(1) << 50)
#define PTE_DBM (UINT64_C(1) << 51)
#define PTE_PXN (UINT64_C(1) << 53)
#define PTE_UXN (UINT64_C(1) << 54)
#define PTE_GCS (PTE_UXN | PTE_USER)
#define PTE_PROT_NONE (UINT64_C(1) << 55)
#define PTE_COW (UINT64_C(1) << 56)
#define PTE_FILE (UINT64_C(1) << 57)
#define PTE_NORMAL_DATA (PTE_NORMAL | PTE_INNER_SHAREABLE | PTE_PXN | PTE_UXN)
#define PTE_NORMAL_CODE (PTE_NORMAL | PTE_INNER_SHAREABLE | PTE_READ_ONLY | PTE_UXN)
#define PTE_NORMAL_RODATA (PTE_NORMAL_DATA | PTE_READ_ONLY)
#define PTE_DEVICE_DATA (PTE_PXN | PTE_UXN)
#define PTE_ADDRESS_MASK UINT64_C(0x0000fffffffff000)
#define TTBR_ASID_MASK (UINT64_C(0xffff) << AARCH64_ASID_SHIFT)
#define TTBR_CONTEXT_MASK (PTE_ADDRESS_MASK | TTBR_ASID_MASK)

enum {
    PIE_READ = 8,
    PIE_GUARDED = 9,
    PIE_READ_EXECUTE = 10,
    PIE_READ_WRITE = 12,
    PIE_READ_WRITE_EXECUTE = 14,
    PIE_USER_CODE = 0x5,
    PIE_USER_WRITABLE_CODE = 0x7,
    PIE_KERNEL_CODE = 0x8,
    PIE_USER_GCS_COW = 0x9,
    PIE_USER_GCS = 0xb,
    PIE_KERNEL_RODATA = 0xc,
    PIE_USER_RODATA = 0xd,
    PIE_KERNEL_DATA = 0xe,
    PIE_USER_DATA = 0xf,
    TCR2_PIE = 1U << 1,
};
#define PIE_PERMISSIONS(index, permissions) ((uint64_t)(permissions) << (4U * (index)))

/* Live page-table changes and tag retirement cover every CPU, including
 * CPUs caching this tag after switching to a different address space. */
#if BOAROS_MAX_CPUS > 1
#define AARCH64_TLBI_DOMAIN "is"
#define AARCH64_TLBI_RANGE "sys #0, c8, c2, #1, " /* RVAE1IS */
#else
#define AARCH64_TLBI_DOMAIN ""
#define AARCH64_TLBI_RANGE "sys #0, c8, c6, #1, " /* RVAE1 */
#endif

_Static_assert(BOAROS_PAGE_SIZE == TABLE_ENTRIES * sizeof(uint64_t),
               "AArch64 needs 4 KiB translation tables");
_Static_assert(AARCH64_VA_BITS == LEVEL1_SHIFT + TABLE_BITS,
               "AArch64 uses three levels with 4 KiB translation tables");
_Static_assert(ARCH_MMU_HUGE_SIZE == UINT64_C(1) << LEVEL2_SHIFT,
               "AArch64 user blocks occupy one middle-level entry");

extern unsigned char __kernel_start[], __kernel_text_end[], __kernel_rodata_end[];
extern unsigned char __kernel_end[];
static struct arch_mmu_page_table kernel_table;
static uint64_t managed_ram_attributes;
static uint64_t writable_permission_index;
unsigned aarch64_mte_ram_enabled;
static uint64_t idle_user_root;
static struct physical_page_allocator *kernel_window_allocator;
static struct kernel_raw_lock kernel_window_lock = {
    .rank = KERNEL_RAW_RANK_MM, .initialized = KERNEL_RAW_INITIALIZED,
};
static struct kernel_raw_lock asid_lock = {
    .rank = KERNEL_RAW_RANK_MM, .initialized = KERNEL_RAW_INITIALIZED,
};
/* First use takes the next unused tag. A two-level summary locates a
 * returned tag without scanning the bitmap while holding the lock. */
static uint64_t recycled_asids[ASID_WORDS], recycled_words[ASID_GROUPS];
#if BOAROS_MAX_CPUS > 1
/* A private ASID starts unused, then records one CPU (logical ID + 1).
 * The first different CPU makes it shared until the teardown broadcast.
 * Track raw TTBR0 switches too, including CPUs no longer running this MM. */
static uint8_t asid_cpu[1U << 16];
_Static_assert(BOAROS_MAX_CPUS < UINT8_MAX, "reserve the shared ASID marker");

static void note_asid_cpu(unsigned asid)
{
    uint8_t here = kernel_cpu_logical_id() + 1U;
    uint8_t seen = __atomic_load_n(&asid_cpu[asid], __ATOMIC_RELAXED);
    if (!seen && __atomic_compare_exchange_n(&asid_cpu[asid], &seen, here, false,
            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    if (seen != here && seen != UINT8_MAX)
        __atomic_store_n(&asid_cpu[asid], UINT8_MAX, __ATOMIC_RELAXED);
}
#endif
static uint32_t recycled_groups;
static unsigned next_asid = AARCH64_SHARED_ASID + 1, asid_limit;
static unsigned tlbi_range_available;
static unsigned gcs_available;

static unsigned local_asid_limit(void)
{
    uint64_t tcr;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    return (tcr & (UINT64_C(1) << 36)) ? 1U << 16 : 1U << 8;
}

static unsigned local_tlbi_range_available(void)
{
    uint64_t isar0;
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    return ((isar0 >> 56) & 15U) >= 2; /* ID_AA64ISAR0_EL1.TLB */
}

static int local_permission_indirection_available(void)
{
    uint64_t mmfr3;
    __asm__ volatile("mrs %0, S3_0_C0_C7_3" : "=r"(mmfr3)); /* ID_AA64MMFR3_EL1 */
    return (mmfr3 & 15U) && ((mmfr3 >> 8) & 15U); /* TCRX and S1PIE */
}

static void enable_permission_indirection(void)
{
    /* The index uses UXN, PXN, DBM and USER, from high to low. A zero
     * assignment denies access. EL1's own aliases must never access EL0 code
     * as executable, and EL0 cannot access any of the kernel indices. */
    const uint64_t user =
        PIE_PERMISSIONS(PIE_USER_CODE, PIE_READ_EXECUTE) |
        PIE_PERMISSIONS(PIE_USER_WRITABLE_CODE, PIE_READ_WRITE_EXECUTE) |
        PIE_PERMISSIONS(PIE_USER_GCS_COW, PIE_READ) |
        PIE_PERMISSIONS(PIE_USER_GCS, PIE_GUARDED) |
        PIE_PERMISSIONS(PIE_USER_RODATA, PIE_READ) |
        PIE_PERMISSIONS(PIE_USER_DATA, PIE_READ_WRITE);
    const uint64_t kernel =
        PIE_PERMISSIONS(PIE_USER_CODE, PIE_READ) |
        PIE_PERMISSIONS(PIE_USER_WRITABLE_CODE, PIE_READ_WRITE) |
        PIE_PERMISSIONS(PIE_KERNEL_CODE, PIE_READ_EXECUTE) |
        PIE_PERMISSIONS(PIE_KERNEL_RODATA, PIE_READ) |
        PIE_PERMISSIONS(PIE_USER_RODATA, PIE_READ) |
        PIE_PERMISSIONS(PIE_KERNEL_DATA, PIE_READ_WRITE) |
        PIE_PERMISSIONS(PIE_USER_DATA, PIE_READ_WRITE);
    /* Only the final translation tables contain the new indices. Flush
     * local translations obtained before switching permission schemes. */
    __asm__ volatile("msr S3_0_C10_C2_2, %0\n\tmsr S3_0_C10_C2_3, %1\n\t"
                     "msr S3_0_C2_C0_3, %2\n\tisb\n\ttlbi vmalle1\n\tdsb ish\n\tisb"
                     :: "r"(user), "r"(kernel), "r"((uint64_t)TCR2_PIE) : "memory");
}

static int reset_user_gcs(void)
{
    uint64_t pfr1;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    if (!((pfr1 >> 44) & 15U)) return 0;
    aarch64_gcs_set_user_pointer(0);
    aarch64_gcs_set_user_mode(AARCH64_GCSCRE0_NTR);
    return 1;
}

int aarch64_mmu_gcs_available(void)
{
    return __atomic_load_n(&gcs_available, __ATOMIC_RELAXED);
}

static uint64_t mte_kernel_control(uint64_t sctlr)
{
    /* The direct map supplies tag storage with checking disabled. User tag
     * access and checking are configured separately from kernel tag access. */
    return (sctlr & ~(UINT64_C(31) << 38)) | (UINT64_C(1) << 43); /* ATA */
}

void aarch64_mmu_check_secondary(void)
{
    if (local_asid_limit() != asid_limit) __builtin_trap();
    if (writable_permission_index) {
        if (!local_permission_indirection_available()) __builtin_trap();
        enable_permission_indirection();
        if (!reset_user_gcs()) __atomic_store_n(&gcs_available, 0, __ATOMIC_RELAXED);
    }
    if (aarch64_mte_storage_active() != aarch64_cpu_has_mte_storage()) __builtin_trap();
    if (aarch64_mte_storage_active()) {
        uint64_t sctlr;
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(mte_kernel_control(sctlr)) : "memory");
    }
    if (!local_tlbi_range_available())
        __atomic_store_n(&tlbi_range_available, 0, __ATOMIC_RELAXED);
}

static unsigned allocate_asid(void)
{
    KERNEL_RAW_SCOPE(guard, &asid_lock);
    if (!recycled_groups) return next_asid < asid_limit ? next_asid++ : AARCH64_SHARED_ASID;
    unsigned group = __builtin_ctz(recycled_groups);
    unsigned word_bit = __builtin_ctzll(recycled_words[group]);
    unsigned word = group * ASID_WORD_BITS + word_bit;
    unsigned bit = __builtin_ctzll(recycled_asids[word]);
    recycled_asids[word] &= ~(UINT64_C(1) << bit);
    if (!recycled_asids[word]) {
        recycled_words[group] &= ~(UINT64_C(1) << word_bit);
        if (!recycled_words[group]) recycled_groups &= ~(1U << group);
    }
    return word * ASID_WORD_BITS + bit;
}

static void recycle_asid(unsigned asid)
{
    unsigned word = asid / ASID_WORD_BITS;
    unsigned group = word / ASID_WORD_BITS;
    uint64_t bit = UINT64_C(1) << (asid % ASID_WORD_BITS);
    KERNEL_RAW_SCOPE(guard, &asid_lock);
    if (recycled_asids[word] & bit) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
    __atomic_store_n(&asid_cpu[asid], 0, __ATOMIC_RELAXED);
#endif
    recycled_asids[word] |= bit;
    recycled_words[group] |= UINT64_C(1) << (word % ASID_WORD_BITS);
    recycled_groups |= 1U << group;
}

static uint64_t *table_address(uint64_t descriptor)
{
    return aarch64_direct_pointer(descriptor & PTE_ADDRESS_MASK);
}

int arch_dma_image_address(uint64_t address, uint64_t size, uint64_t *physical)
{
    uint64_t end = (uintptr_t)__kernel_end;
    if (!physical || !size || address < (uintptr_t)__kernel_start || address >= end ||
        size > end - address) return 0;
    *physical = aarch64_direct_physical((void *)(uintptr_t)address);
    return 1;
}

static void release_page(struct physical_page_allocator *allocator, uint64_t address)
{
    if (physical_page_release(allocator, address & PTE_ADDRESS_MASK) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
}

static uint64_t allocate_table(struct physical_page_allocator *allocator)
{
    uint64_t physical;
    if (physical_page_allocate(allocator, &physical) != PHYSICAL_PAGE_STATUS_OK)
        return 0;
    memset(table_address(physical), 0, BOAROS_PAGE_SIZE);
    return physical;
}

static int map_range(struct physical_page_allocator *allocator, uint64_t root,
                     uint64_t start, uint64_t end, uint64_t attributes, unsigned largest_shift)
{
    if (end <= start || end > AARCH64_USER_TOP || ((start | end) & BOAROS_PAGE_MASK))
        return 0;

    if (!(attributes & PTE_READ_ONLY)) attributes |= writable_permission_index;
    while (start < end) {
        uint64_t *table = table_address(root);
        unsigned shift = LEVEL1_SHIFT;
        uint64_t size;
        for (;;) {
            unsigned index = (start >> shift) & (TABLE_ENTRIES - 1U);
            size = UINT64_C(1) << shift;
            if (shift == BOAROS_PAGE_SHIFT) {
                unsigned count = TABLE_ENTRIES - index;
                uint64_t pages = (end - start) >> BOAROS_PAGE_SHIFT;
                if (pages < count) count = pages;
                for (unsigned i = 0; i < count; i++) {
                    if (table[index + i]) return 0;
                    table[index + i] = (start + (uint64_t)i * BOAROS_PAGE_SIZE) |
                        attributes | PTE_ACCESSED | PTE_TABLE_PAGE;
                }
                size = (uint64_t)count * BOAROS_PAGE_SIZE;
                break;
            }
            if (shift <= largest_shift && !(start & (size - 1U)) &&
                end - start >= size && !table[index]) {
                table[index] = start | attributes | PTE_ACCESSED | PTE_BLOCK;
                break;
            }
            if (!table[index]) {
                uint64_t child = allocate_table(allocator);
                if (!child) return 0;
                table[index] = child | PTE_TABLE_PAGE;
            } else if ((table[index] & PTE_TABLE_PAGE) != PTE_TABLE_PAGE) {
                return 0;
            }
            table = table_address(table[index]);
            shift -= TABLE_BITS;
        }
        start += size;
    }
    return 1;
}

static int map_writable_ram(struct physical_page_allocator *allocator, uint64_t root,
                            uint64_t start, uint64_t end)
{
    /* Each managed frame can lose its direct alias independently. Keep its
     * leaf level fixed from boot so a live split cannot fault adjacent RAM. */
    for (unsigned i = 0; i < allocator->range_count && start < end; i++) {
        const struct physical_page_range *range = &allocator->ranges[i];
        if (range->end <= start) continue;
        if (range->base >= end) break;
        if (start < range->base) {
            if (!map_range(allocator, root, start, range->base, PTE_NORMAL_DATA, LEVEL1_SHIFT))
                return 0;
            start = range->base;
        }
        uint64_t limit = range->end < end ? range->end : end;
        if (!map_range(allocator, root, start, limit, managed_ram_attributes, BOAROS_PAGE_SHIFT))
            return 0;
        start = limit;
    }
    return start == end || map_range(allocator, root, start, end, PTE_NORMAL_DATA, LEVEL1_SHIFT);
}

static int map_device_registers(struct physical_page_allocator *allocator, uint64_t root,
                             const struct dtb_memory_range *range)
{
    return range->size && range->base < AARCH64_USER_TOP &&
        range->size <= AARCH64_USER_TOP - range->base &&
        map_range(allocator, root, range->base, range->base + range->size, PTE_DEVICE_DATA, LEVEL1_SHIFT);
}

int aarch64_boot_mmu_enable(struct physical_page_allocator *allocator,
                            const struct dtb_boot_info *info, const uintptr_t *devices,
                            size_t device_count)
{
    aarch64_mte_ram_enabled = aarch64_cpu_has_mte_storage();
    writable_permission_index = local_permission_indirection_available() ? PTE_DBM : 0;
    managed_ram_attributes = PTE_NORMAL_DATA | writable_permission_index;
    if (aarch64_mte_storage_active())
        managed_ram_attributes = (managed_ram_attributes & ~PTE_ATTR_INDEX_MASK) | PTE_NORMAL_TAGGED;
    uint64_t root = allocate_table(allocator);
    uint64_t empty_user_root = allocate_table(allocator);
    uint64_t image = aarch64_direct_physical(__kernel_start);
    uint64_t image_end = aarch64_direct_physical(__kernel_end);
    uint64_t text_end = aarch64_direct_physical(__kernel_text_end);
    uint64_t rodata_end = aarch64_direct_physical(__kernel_rodata_end);
    int mapped_image = 0;

    if (!root || !empty_user_root) return 0;
    for (unsigned i = 0; i < info->memory_count; i++) {
        uint64_t start = info->memories[i].base;
        uint64_t end = start + info->memories[i].size;
        if (start <= image && image_end <= end) {
            if ((start < image && !map_writable_ram(allocator, root, start, image)) ||
                !map_range(allocator, root, image, text_end, PTE_NORMAL_CODE, LEVEL1_SHIFT) ||
                (text_end < rodata_end &&
                 !map_range(allocator, root, text_end, rodata_end, PTE_NORMAL_RODATA, LEVEL1_SHIFT)))
                return 0;
            start = rodata_end;
            mapped_image = 1;
        }
        if (start < end && !map_writable_ram(allocator, root, start, end)) return 0;
    }
    if (!mapped_image) return 0;
    for (size_t i = 0; i < device_count; i++)
        if (!map_range(allocator, root, devices[i], devices[i] + BOAROS_PAGE_SIZE,
                       PTE_DEVICE_DATA, LEVEL1_SHIFT))
            return 0;
    if (!map_device_registers(allocator, root, &info->gic.distributor)) return 0;
    if (info->gic.version == 2 && !map_device_registers(allocator, root, &info->gic.cpu_interface)) return 0;
    for (unsigned i = 0; i < info->gic.redistributor_count; ++i)
        if (!map_device_registers(allocator, root, &info->gic.redistributors[i])) return 0;
    if (info->gic.its.size && info->gic.its_phandle == info->pci_msi_phandle &&
        !map_device_registers(allocator, root, &info->gic.its)) return 0;
    if (info->pci_iommu_phandle && !map_device_registers(allocator, root, &info->smmuv3)) return 0;
    if (info->pci_ecam.size &&
        (!map_range(allocator, root, info->pci_ecam.base,
                    info->pci_ecam.base + info->pci_ecam.size, PTE_DEVICE_DATA, LEVEL1_SHIFT) ||
         !map_range(allocator, root, info->pci_memory.base,
                    info->pci_memory.base + info->pci_memory.size, PTE_DEVICE_DATA, LEVEL1_SHIFT)))
        return 0;

    /* Several consecutive VirtIO transports may occupy one physical page. */
    uint64_t mapped_end = 0;
    for (unsigned i = 0; i < info->virtio_mmio_count; ++i) {
        const struct dtb_memory_range *range = &info->virtio_mmio[i];
        if (!range->size || range->base >= AARCH64_USER_TOP ||
            range->size > AARCH64_USER_TOP - range->base) return 0;
        uint64_t start = range->base & ~BOAROS_PAGE_MASK;
        uint64_t end = (range->base + range->size + BOAROS_PAGE_MASK) & ~BOAROS_PAGE_MASK;
        if (start < mapped_end) start = mapped_end;
        if (start < end) {
            if (!map_range(allocator, root, start, end, PTE_DEVICE_DATA, LEVEL1_SHIFT)) return 0;
            mapped_end = end;
        }
    }

    /* Execution and the stack are already high. Install the protected
     * kernel map and drop the temporary identity map before entering EL0. */
    __asm__ volatile("dsb ishst\n\tmsr ttbr1_el1, %0\n\tmsr ttbr0_el1, %1\n\tisb\n\t"
                     "tlbi vmalle1\n\tdsb ish\n\tisb"
                     :: "r"(root), "r"(empty_user_root) : "memory");
    if (writable_permission_index) {
        enable_permission_indirection();
        gcs_available = reset_user_gcs();
    }
    uint64_t control;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    /* Kernel writable mappings have PXN. User execute access comes from
     * each user descriptor, including a Linux mapping that requests W+X. */
    control &= ~(UINT64_C(1) << 19); /* WXN */
    control |= (1U << 12) | (1U << 2) | 1U; /* I, C, M */
    if (aarch64_mte_storage_active()) control = mte_kernel_control(control);
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(control) : "memory");
    idle_user_root = empty_user_root;
    asid_limit = local_asid_limit();
    __atomic_store_n(&tlbi_range_available, local_tlbi_range_available(), __ATOMIC_RELAXED);
    kernel_table = (struct arch_mmu_page_table){
        .allocator = allocator, .root_address = root, .state = ARCH_MMU_STATE_ACTIVE,
    };
    return 1;
}

const struct arch_mmu_page_table *aarch64_kernel_page_table(void)
{
    return kernel_table.state == ARCH_MMU_STATE_ACTIVE ? &kernel_table : NULL;
}

enum arch_mmu_status aarch64_kernel_stack_window_init(struct physical_page_allocator *allocator)
{
    const unsigned root_index = (AARCH64_KERNEL_STACK_WINDOW_BASE - AARCH64_DIRECT_BASE) >> LEVEL1_SHIFT;
    const unsigned tables = AARCH64_KERNEL_STACK_WINDOW_SIZE / ARCH_MMU_HUGE_SIZE;
    if (!allocator || allocator != kernel_table.allocator || kernel_window_allocator ||
        table_address(kernel_table.root_address)[root_index])
        return ARCH_MMU_STATUS_STATE;
    uint64_t directory = allocate_table(allocator);
    if (!directory) return ARCH_MMU_STATUS_NO_MEMORY;
    uint64_t *middle = table_address(directory);
    for (unsigned i = 0; i < tables; ++i) {
        uint64_t frames = allocate_table(allocator);
        if (!frames) {
            while (i) release_page(allocator, middle[--i]);
            release_page(allocator, directory);
            return ARCH_MMU_STATUS_NO_MEMORY;
        }
        middle[i] = frames | PTE_TABLE_PAGE;
    }
    __asm__ volatile("dsb ishst" ::: "memory");
    table_address(kernel_table.root_address)[root_index] = directory | PTE_TABLE_PAGE;
    __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    kernel_window_allocator = allocator;
    return ARCH_MMU_STATUS_OK;
}

int arch_mmu_kernel_window_active(void)
{
    return kernel_window_allocator != NULL;
}

static uint64_t *kernel_stack_leaf(uint64_t address)
{
    uint64_t offset = address - AARCH64_DIRECT_BASE;
    uint64_t middle = table_address(kernel_table.root_address)[offset >> LEVEL1_SHIFT];
    uint64_t table = table_address(middle)[(offset >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)];
    return &table_address(table)[(offset >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
}

static int kernel_stack_range_valid(struct physical_page_allocator *allocator,
                                    uint64_t address, unsigned count)
{
    uint64_t relative = address - AARCH64_KERNEL_STACK_WINDOW_BASE;
    return kernel_window_allocator && allocator == kernel_window_allocator &&
        count == KERNEL_STACK_PAGES && relative >= BOAROS_PAGE_SIZE &&
        relative <= AARCH64_KERNEL_STACK_WINDOW_SIZE - KERNEL_STACK_BYTES &&
        relative % AARCH64_KERNEL_STACK_SLOT_SIZE == BOAROS_PAGE_SIZE;
}

static void sync_kernel_translations(uint64_t address, unsigned count)
{
    __asm__ volatile("dsb ishst" ::: "memory");
    for (unsigned i = 0; i < count; ++i, address += BOAROS_PAGE_SIZE) {
        uint64_t operand = (address >> BOAROS_PAGE_SHIFT) & ((UINT64_C(1) << 44) - 1);
        __asm__ volatile("tlbi vaae1" AARCH64_TLBI_DOMAIN ", %0" :: "r"(operand) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

int arch_mmu_secret_page_supported(void)
{
    return kernel_table.state == ARCH_MMU_STATE_ACTIVE;
}

static enum arch_mmu_status set_secret_direct_page(struct physical_page_allocator *allocator,
                                                  uint64_t physical, int protect)
{
    if (!allocator || allocator != kernel_table.allocator || !arch_mmu_secret_page_supported())
        return ARCH_MMU_STATUS_STATE;
    if (physical >= AARCH64_USER_TOP || (physical & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;

    uint64_t entry = table_address(kernel_table.root_address)[physical >> LEVEL1_SHIFT];
    if ((entry & PTE_TABLE_PAGE) != PTE_TABLE_PAGE) return ARCH_MMU_STATUS_NOT_MAPPED;
    entry = table_address(entry)[(physical >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)];
    if ((entry & PTE_TABLE_PAGE) != PTE_TABLE_PAGE) return ARCH_MMU_STATUS_NOT_MAPPED;

    uint64_t *slot = &table_address(entry)[(physical >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
    const uint64_t direct = physical | managed_ram_attributes | PTE_ACCESSED | PTE_TABLE_PAGE;
    const uint64_t excluded = direct & ~PTE_VALID;
    uint64_t expected = protect ? direct : excluded;
    if (!__atomic_compare_exchange_n(slot, &expected, protect ? excluded : direct, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return ARCH_MMU_STATUS_CONFLICT;

    if (protect) {
        /* Fault publication must follow invalidation of every global alias. */
        sync_kernel_translations((uintptr_t)aarch64_direct_pointer(physical), 1);
    } else {
        /* The previous invalid descriptor could not be cached as a translation. */
        __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_secret_page_protect(struct physical_page_allocator *allocator,
                                                 uint64_t physical)
{
    return set_secret_direct_page(allocator, physical, 1);
}

enum arch_mmu_status arch_mmu_secret_page_restore(struct physical_page_allocator *allocator,
                                                 uint64_t physical)
{
    return set_secret_direct_page(allocator, physical, 0);
}

enum arch_mmu_status arch_mmu_kernel_window_map_pages(struct physical_page_allocator *allocator,
    uint64_t address, uint64_t physical, unsigned count)
{
    if (!kernel_stack_range_valid(allocator, address, count) ||
        (physical & ~PTE_ADDRESS_MASK) || !physical_page_owned_order(allocator, physical, KERNEL_STACK_ORDER))
        return ARCH_MMU_STATUS_INVALID;
    KERNEL_RAW_SCOPE(guard, &kernel_window_lock);
    uint64_t *slots[KERNEL_STACK_PAGES];
    for (unsigned i = 0; i < count; ++i) {
        slots[i] = kernel_stack_leaf(address + i * BOAROS_PAGE_SIZE);
        if (*slots[i]) return ARCH_MMU_STATUS_CONFLICT;
    }
    uint64_t attributes = PTE_NORMAL_DATA | writable_permission_index | PTE_ACCESSED | PTE_TABLE_PAGE;
    for (unsigned i = 0; i < count; ++i)
        *slots[i] = (physical + i * BOAROS_PAGE_SIZE) | attributes;
    sync_kernel_translations(address, count);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_kernel_window_unmap_pages(struct physical_page_allocator *allocator,
    uint64_t address, unsigned count)
{
    if (!kernel_stack_range_valid(allocator, address, count)) return ARCH_MMU_STATUS_INVALID;
    KERNEL_RAW_SCOPE(guard, &kernel_window_lock);
    uint64_t *slots[KERNEL_STACK_PAGES];
    for (unsigned i = 0; i < count; ++i) {
        slots[i] = kernel_stack_leaf(address + i * BOAROS_PAGE_SIZE);
        if (!*slots[i]) return ARCH_MMU_STATUS_NOT_MAPPED;
    }
    for (unsigned i = 0; i < count; ++i)
        *slots[i] = 0;
    sync_kernel_translations(address, count);
    return ARCH_MMU_STATUS_OK;
}

static int user_space_live(const struct arch_mmu_user_space *space)
{
    return space && space->state == ARCH_MMU_USER_SPACE_LIVE && space->root_address && space->allocator;
}

static int user_space_empty(const struct arch_mmu_user_space *space)
{
    return space && space->state == ARCH_MMU_USER_SPACE_EMPTY && !space->root_address && !space->allocator;
}

static enum arch_mmu_status init_user_space(struct arch_mmu_user_space *space,
                                           struct physical_page_allocator *allocator)
{
    if (!space || !allocator) return ARCH_MMU_STATUS_INVALID;
    if (allocator != kernel_table.allocator || !user_space_empty(space)) return ARCH_MMU_STATUS_STATE;
    uint64_t root = allocate_table(allocator);
    if (!root) return ARCH_MMU_STATUS_NO_MEMORY;
    *space = (struct arch_mmu_user_space){
        .allocator = allocator, .root_address = root, .table_pages = 1, .state = ARCH_MMU_USER_SPACE_LIVE,
        .asid = allocate_asid(),
    };
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_init(struct arch_mmu_user_space *space,
    struct physical_page_allocator *allocator, const struct arch_mmu_page_table *kernel)
{
    if (!kernel || kernel != &kernel_table || kernel->state != ARCH_MMU_STATE_ACTIVE)
        return ARCH_MMU_STATUS_INVALID;
    return init_user_space(space, allocator);
}

int aarch64_user_space_create(struct physical_page_allocator *allocator,
                              struct arch_mmu_user_space *space)
{
    return arch_mmu_user_space_init(space, allocator, aarch64_kernel_page_table()) == ARCH_MMU_STATUS_OK;
}

static uint64_t user_space_context(const struct arch_mmu_user_space *space)
{
    return space->root_address | ((uint64_t)space->asid << AARCH64_ASID_SHIFT);
}

enum arch_mmu_status arch_mmu_user_space_context(const struct arch_mmu_user_space *space, uint64_t *context)
{
    if (!space || !context) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(space)) return ARCH_MMU_STATUS_STATE;
    *context = user_space_context(space);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_move(struct arch_mmu_user_space *destination,
                                             struct arch_mmu_user_space *source)
{
    if (!destination || !source || destination == source) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_empty(destination) || !user_space_live(source)) return ARCH_MMU_STATUS_STATE;
    *destination = *source;
    *source = (struct arch_mmu_user_space){.state = ARCH_MMU_USER_SPACE_MOVED};
    return ARCH_MMU_STATUS_OK;
}

uint64_t arch_mmu_current_context(void)
{
    uint64_t context;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(context));
    return context & TTBR_CONTEXT_MASK;
}

enum arch_mmu_status arch_mmu_switch_context(uint64_t context)
{
    uint64_t root = context & PTE_ADDRESS_MASK;
    uint64_t asid = context >> AARCH64_ASID_SHIFT;
    if (!root || root == kernel_table.root_address || (context & ~TTBR_CONTEXT_MASK) ||
        asid >= asid_limit || ((root == idle_user_root) != (asid == 0)))
        return ARCH_MMU_STATUS_INVALID;
    KERNEL_IRQ_SCOPE(irq);
    if (context != arch_mmu_current_context()) {
#if BOAROS_MAX_CPUS > 1
        /* Complete the residency store before TTBR0 can select this root. */
        if (asid > AARCH64_SHARED_ASID) note_asid_cpu(asid);
#endif
        __asm__ volatile("dsb ishst\n\tmsr ttbr0_el1, %0\n\tisb" :: "r"(context) : "memory");
        if (asid == AARCH64_SHARED_ASID) {
            /* Only exhausted pools can reuse an ASID on this CPU without
             * retiring its former owner first. The empty root owns tag 0. */
            uint64_t tag = (uint64_t)AARCH64_SHARED_ASID << AARCH64_ASID_SHIFT;
            __asm__ volatile("tlbi aside1, %0\n\tdsb ish\n\tisb" :: "r"(tag) : "memory");
        }
    }
    return ARCH_MMU_STATUS_OK;
}

static int use_tlbi_range(uint64_t pages)
{
    return pages > USER_TLB_ADDRESS_LIMIT && pages <= USER_TLB_RANGE_LIMIT &&
        __atomic_load_n(&tlbi_range_available, __ATOMIC_RELAXED);
}

static inline void invalidate_address(uint64_t tag, uint64_t page)
{
    uint64_t operand = tag | page;
    __asm__ volatile("tlbi vae1" AARCH64_TLBI_DOMAIN ", %0" :: "r"(operand) : "memory");
}

static void invalidate_range(uint64_t tag, uint64_t page, uint64_t pages)
{
    /* TG=01 selects 4 KiB, SCALE=0 covers two pages per group, and
     * TTL=00 includes cached walks at any level. */
    uint64_t groups = pages / 2;
    uint64_t operand = tag | (UINT64_C(1) << TLB_RANGE_GRANULE_SHIFT) |
        ((groups - 1U) << TLB_RANGE_NUM_SHIFT) | page;
    __asm__ volatile(AARCH64_TLBI_RANGE "%0" :: "r"(operand) : "memory");
    if (pages & 1U) invalidate_address(tag, page + pages - 1U);
}

static void sync_translations(uint64_t tag, uint64_t address, uint64_t size)
{
    if (!size) return;
    if (size != UINT64_MAX && (address >= AARCH64_USER_TOP ||
        size > AARCH64_USER_TOP - address || ((address | size) & BOAROS_PAGE_MASK)))
        __builtin_trap();
    __asm__ volatile("dsb ishst" ::: "memory");
    uint64_t pages = size >> BOAROS_PAGE_SHIFT;
    uint64_t page = address >> BOAROS_PAGE_SHIFT;
    if (pages <= USER_TLB_ADDRESS_LIMIT) {
        for (uint64_t end = page + pages; page < end; ++page) invalidate_address(tag, page);
    } else if (use_tlbi_range(pages)) {
        invalidate_range(tag, page, pages);
    } else {
        __asm__ volatile("tlbi aside1" AARCH64_TLBI_DOMAIN ", %0" :: "r"(tag) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

void aarch64_user_sync_translations(const struct arch_mmu_user_space *space, uint64_t address, uint64_t size)
{
    sync_translations((uint64_t)space->asid << AARCH64_ASID_SHIFT, address, size);
}

void aarch64_user_note_protection_sync(struct arch_mmu_user_space *space, uint64_t size)
{
    uint64_t pages = size >> BOAROS_PAGE_SHIFT;
    if (pages <= USER_TLB_ADDRESS_LIMIT || use_tlbi_range(pages)) space->protect_address_flushes += pages;
    else ++space->protect_global_flushes;
}

void arch_mmu_flush_all(void)
{
    sync_translations(arch_mmu_current_context() & TTBR_ASID_MASK, 0, UINT64_MAX);
}

int arch_mmu_new_translation_needs_sync(void)
{
    /* Include the publication barrier even for invalid-to-valid updates. */
    return 1;
}

static void check_sync_targets(uint32_t targets)
{
    if (targets & ~((UINT32_C(1) << BOAROS_MAX_CPUS) - 1)) __builtin_trap();
}

void arch_mmu_sync_instruction_cpus(uint32_t targets)
{
    check_sync_targets(targets);
    arch_mmu_sync_instructions();
#if BOAROS_MAX_CPUS > 1
    aarch64_smp_sync_instruction_contexts(targets);
#endif
}

void arch_mmu_sync_user_space(const struct arch_mmu_user_space *space, uint32_t targets,
    uint64_t address, uint64_t size, int instructions)
{
    check_sync_targets(targets);
    aarch64_user_sync_translations(space, address, size);
    if (instructions) arch_mmu_sync_instruction_cpus(targets);
}

static uint64_t cache_type(void)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    return ctr;
}

static void clean_code_lines(const void *alias, size_t size, uint64_t ctr)
{
    if (ctr & (UINT64_C(1) << 28)) return; /* IDC */
    uintptr_t line_bytes = UINT64_C(4) << ((ctr >> 16) & 15);
    uintptr_t start = (uintptr_t)alias;
    for (uintptr_t at = start & ~(line_bytes - 1); at < start + size; at += line_bytes)
        __asm__ volatile("dc cvau, %0" :: "r"(at) : "memory");
}

static int valid_user_permissions(uint32_t permissions)
{
    if (!permissions) return 1;
    if (permissions & ARCH_MMU_GCS)
        return !(permissions & ~(ARCH_MMU_GCS | ARCH_MMU_GCS_ACCESS | ARCH_MMU_USER |
            ARCH_MMU_READ | ARCH_MMU_BTI | ARCH_MMU_MTE)) &&
            (!(permissions & ARCH_MMU_MTE) || aarch64_mte_storage_active()) &&
            (!(permissions & ARCH_MMU_GCS_ACCESS) || (permissions & ARCH_MMU_READ)) &&
            aarch64_mmu_gcs_available();
    const uint32_t accesses = ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE;
    return (permissions & (accesses | ARCH_MMU_MTE)) &&
        !(permissions & ~(accesses | ARCH_MMU_USER | ARCH_MMU_BTI | ARCH_MMU_MTE)) &&
        (!(permissions & ARCH_MMU_MTE) || aarch64_mte_storage_active());
}

static int valid_leaf_flags(int flags)
{
    return !(flags & ~(KERNEL_MM_LEAF_COW | KERNEL_MM_LEAF_FILE)) &&
        (!(flags & KERNEL_MM_LEAF_FILE) || (flags & KERNEL_MM_LEAF_COW));
}

static int supported_user_order(uint32_t order)
{
    return !order || order == ARCH_MMU_HUGE_ORDER;
}

static uint64_t user_leaf_size(uint32_t order)
{
    return (uint64_t)BOAROS_PAGE_SIZE << order;
}

static int middle_has_block(uint64_t entry)
{
    /* A protected block is invalid to hardware but still owns its frame. */
    return (entry & PTE_TABLE_PAGE) == PTE_BLOCK || (entry & PTE_PROT_NONE);
}

static int leaf_guarded(uint64_t entry)
{
    /* An ordinary user leaf always sets PXN. A control-stack leaf uses a
     * separate permission index and retains its type through PROT_NONE. */
    return (entry & (PTE_GCS | PTE_PXN)) == PTE_GCS;
}

static int same_leaf_type(uint64_t previous, uint32_t permissions)
{
    return !permissions || !!(permissions & ARCH_MMU_GCS) == leaf_guarded(previous);
}

static int valid_leaf_protection(uint64_t previous, uint32_t permissions)
{
    if (permissions & ARCH_MMU_GCS) return leaf_guarded(previous);
    return !(permissions & ARCH_MMU_EXECUTE) || !leaf_guarded(previous);
}

static uint64_t user_leaf(uint64_t physical, uint32_t permissions, int flags, uint32_t order)
{
    uint64_t entry = physical;
    uint64_t memory_type = permissions & ARCH_MMU_MTE ? PTE_NORMAL_TAGGED : PTE_NORMAL;
    if (flags & KERNEL_MM_LEAF_COW) entry |= PTE_COW;
    if (flags & KERNEL_MM_LEAF_FILE) entry |= PTE_FILE;
    if (permissions & ARCH_MMU_GCS) {
        entry |= PTE_GCS;
        if (!(permissions & ARCH_MMU_READ))
            return entry | PTE_PROT_NONE | (memory_type == PTE_NORMAL_TAGGED ? memory_type : 0);
        uint64_t permission = (permissions & ARCH_MMU_GCS_ACCESS) && !(flags & KERNEL_MM_LEAF_COW) ?
            PTE_DBM : PTE_READ_ONLY;
        if (permissions & ARCH_MMU_BTI) entry |= PTE_GP;
        return entry | memory_type | PTE_INNER_SHAREABLE | PTE_ACCESSED | PTE_NOT_GLOBAL |
            permission | (order ? PTE_BLOCK : PTE_TABLE_PAGE);
    }
    if (!(permissions & (ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE)))
        return entry | PTE_PROT_NONE | (memory_type == PTE_NORMAL_TAGGED ? memory_type : 0);
    uint64_t attributes = memory_type | PTE_USER | PTE_INNER_SHAREABLE | PTE_ACCESSED |
        PTE_NOT_GLOBAL | PTE_PXN | (order ? PTE_BLOCK : PTE_TABLE_PAGE);
    if (!(permissions & ARCH_MMU_WRITE) || (flags & KERNEL_MM_LEAF_COW)) attributes |= PTE_READ_ONLY;
    else attributes |= writable_permission_index;
    if (!(permissions & ARCH_MMU_EXECUTE)) attributes |= PTE_UXN;
    if (permissions & ARCH_MMU_BTI) attributes |= PTE_GP;
    return entry | attributes;
}

static int leaf_tagged(uint64_t entry)
{
    return (entry & PTE_ATTR_INDEX_MASK) == PTE_NORMAL_TAGGED;
}

static uint32_t preserve_leaf_type(uint64_t previous, uint32_t permissions)
{
    if (leaf_tagged(previous)) permissions |= ARCH_MMU_MTE;
    if (leaf_guarded(previous)) permissions |= ARCH_MMU_GCS;
    return permissions;
}

static uint32_t leaf_permissions(uint64_t entry)
{
    if (!(entry & PTE_VALID)) return 0;
    uint32_t permissions = ARCH_MMU_USER | ARCH_MMU_READ;
    /* Every present ordinary user leaf has PXN set. */
    if (!(entry & PTE_PXN)) {
        permissions |= ARCH_MMU_GCS;
        if (!(entry & PTE_READ_ONLY)) permissions |= ARCH_MMU_GCS_ACCESS;
    } else if (!(entry & PTE_READ_ONLY)) permissions |= ARCH_MMU_WRITE;
    if (!(entry & PTE_UXN)) permissions |= ARCH_MMU_EXECUTE;
    if (entry & PTE_GP) permissions |= ARCH_MMU_BTI;
    if (leaf_tagged(entry)) permissions |= ARCH_MMU_MTE;
    return permissions;
}

static int leaf_executable(uint64_t entry)
{
    return (entry & (PTE_VALID | PTE_UXN)) == PTE_VALID;
}

static void account_leaf_change(struct arch_mmu_user_space *space,
                                uint64_t previous, uint64_t replacement, uint32_t order)
{
    uint64_t changed = previous ^ replacement;
    unsigned count = 1U << order;
    if (changed & PTE_VALID) {
        if (replacement & PTE_VALID) space->leaf_pages += count;
        else space->leaf_pages -= count;
    }
    if (changed & PTE_PROT_NONE) {
        if (replacement & PTE_PROT_NONE) space->protected_pages += count;
        else space->protected_pages -= count;
    }
}

static void account_new_leaves(struct arch_mmu_user_space *space, uint64_t entry, unsigned count)
{
    if (entry & PTE_VALID) space->leaf_pages += count;
    else space->protected_pages += count;
    uint32_t resident = space->leaf_pages + space->protected_pages;
    if (resident > space->peak_resident_pages) space->peak_resident_pages = resident;
}

static enum arch_mmu_status user_address_status(const struct arch_mmu_user_space *space,
                                                uint64_t address)
{
    if (!space || address < BOAROS_PAGE_SIZE || address >= AARCH64_USER_TOP)
        return ARCH_MMU_STATUS_INVALID;
    return user_space_live(space) ? ARCH_MMU_STATUS_OK : ARCH_MMU_STATUS_STATE;
}

static enum arch_mmu_status install_prepared_leaf(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t entry, uint32_t order,
    struct kernel_mm_leaf_preparation *prepared)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!prepared || !supported_user_order(order) || (address & (user_leaf_size(order) - 1)))
        return ARCH_MMU_STATUS_INVALID;

    uint64_t *root = table_address(space->root_address);
    uint64_t *root_slot = &root[address >> LEVEL1_SHIFT];
    unsigned middle_index = (address >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U);
    unsigned leaf_index = (address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U);
    uint64_t middle_descriptor = *root_slot;
    uint64_t leaf_descriptor = middle_descriptor ? table_address(middle_descriptor)[middle_index] : 0;
    if (leaf_descriptor && (order || middle_has_block(leaf_descriptor))) return ARCH_MMU_STATUS_CONFLICT;
    unsigned missing = (middle_descriptor ? 0U : 1U) | (order || leaf_descriptor ? 0U : 2U);
    prepared->table_mask = missing;
    if (((missing & 1U) && prepared->tables[0] == KERNEL_MM_NO_PAGE) ||
        ((missing & 2U) && prepared->tables[1] == KERNEL_MM_NO_PAGE))
        return ARCH_MMU_STATUS_NEED_TABLES;

    uint64_t middle_address = (missing & 1U) ? prepared->tables[0] : middle_descriptor & PTE_ADDRESS_MASK;
    uint64_t leaf_address = (missing & 2U) ? prepared->tables[1] : leaf_descriptor & PTE_ADDRESS_MASK;
    uint64_t physical = entry & PTE_ADDRESS_MASK;
    if (middle_address == space->root_address ||
        (!order && (leaf_address == middle_address || leaf_address == space->root_address)) ||
        (entry && (physical == middle_address || (!order && physical == leaf_address) ||
         physical == space->root_address || !physical_page_owned_order(space->allocator, physical, order))) ||
        ((missing & 1U) && ((middle_address & ~PTE_ADDRESS_MASK) ||
          !physical_page_owned_order(space->allocator, middle_address, 0))) ||
        ((missing & 2U) && ((leaf_address & ~PTE_ADDRESS_MASK) ||
          !physical_page_owned_order(space->allocator, leaf_address, 0))))
        return ARCH_MMU_STATUS_INVALID;

    uint64_t *middle_slot = &table_address(middle_address)[middle_index];
    uint64_t *leaf_slot = order ? middle_slot : &table_address(leaf_address)[leaf_index];
    if (*leaf_slot) return ARCH_MMU_STATUS_CONFLICT;
    if (leaf_tagged(entry)) aarch64_physical_prepare_mte_tags(space->allocator, physical, order);
    if (leaf_executable(entry))
        arch_mmu_clean_user_code_alias(aarch64_direct_pointer(physical), user_leaf_size(order));
    /* Prepare each child before exposing its parent to the hardware walker. */
    *leaf_slot = entry;
    if (missing & 2U) {
        if (!(missing & 1U)) __asm__ volatile("dsb ishst" ::: "memory");
        *middle_slot = leaf_address | PTE_TABLE_PAGE;
        prepared->tables[1] = KERNEL_MM_NO_PAGE;
        space->table_pages++;
    }
    if (missing & 1U) {
        __asm__ volatile("dsb ishst" ::: "memory");
        *root_slot = middle_address | PTE_TABLE_PAGE;
        prepared->tables[0] = KERNEL_MM_NO_PAGE;
        space->table_pages++;
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_map_prepared_order(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags, uint32_t order,
    struct kernel_mm_leaf_preparation *prepared)
{
    if (!supported_user_order(order) || (physical & ~PTE_ADDRESS_MASK) ||
        (physical & (user_leaf_size(order) - 1)) || !valid_user_permissions(permissions) ||
        !valid_leaf_flags(flags)) return ARCH_MMU_STATUS_INVALID;
    uint64_t entry = user_leaf(physical, permissions, flags, order);
    enum arch_mmu_status status = install_prepared_leaf(space, address, entry, order, prepared);
    if (!status) account_new_leaves(space, entry, 1U << order);
    return status;
}

enum arch_mmu_status arch_mmu_user_map_prepared_page(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags,
    struct kernel_mm_leaf_preparation *prepared)
{
    return arch_mmu_user_map_prepared_order(space, address, physical, permissions, flags, 0, prepared);
}

enum arch_mmu_status arch_mmu_user_map_owned_page(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t physical, uint32_t permissions)
{
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    enum arch_mmu_status status = arch_mmu_user_map_prepared_page(space, address, physical,
        permissions, 0, &prepared);
    if (status == ARCH_MMU_STATUS_NEED_TABLES) {
        for (unsigned i = 0; i < 2; ++i) {
            if (!(prepared.table_mask & (1U << i))) continue;
            uint64_t table = allocate_table(space->allocator);
            if (!table) {
                status = ARCH_MMU_STATUS_NO_MEMORY;
                goto release;
            }
            prepared.tables[i] = table;
        }
        status = arch_mmu_user_map_prepared_page(space, address, physical, permissions, 0, &prepared);
    }
    if (!status) {
        KERNEL_IRQ_SCOPE(irq);
        if (arch_mmu_current_context() == user_space_context(space)) {
            arch_mmu_publish_new_entries(space, address, BOAROS_PAGE_SIZE);
            if (permissions & ARCH_MMU_EXECUTE) arch_mmu_sync_instruction_cpus(0);
        }
    }

release:
    for (unsigned i = 0; i < 2; ++i)
        if (prepared.tables[i] != KERNEL_MM_NO_PAGE) release_page(space->allocator, prepared.tables[i]);
    return status;
}

enum arch_mmu_status arch_mmu_user_map_zeroed_page(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t permissions)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    uint64_t page = allocate_table(space->allocator);
    if (!page) return ARCH_MMU_STATUS_NO_MEMORY;
    status = arch_mmu_user_map_owned_page(space, address, page, permissions);
    if (status) release_page(space->allocator, page);
    return status;
}

static uint64_t *lookup_middle_slot(const struct arch_mmu_user_space *space, uint64_t address)
{
    uint64_t first = table_address(space->root_address)[address >> LEVEL1_SHIFT];
    return first ? &table_address(first)[(address >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)] : NULL;
}

static uint64_t *lookup_user_leaf(const struct arch_mmu_user_space *space, uint64_t address,
                                 unsigned *missing, uint32_t *order)
{
    uint64_t *middle = lookup_middle_slot(space, address);
    uint64_t entry = middle ? *middle : 0;
    if (missing) *missing = entry ? 0U : middle ? 2U : 3U;
    if (!entry) return NULL;
    if (middle_has_block(entry)) {
        if (!order) return NULL;
        *order = ARCH_MMU_HUGE_ORDER;
        return middle;
    }
    if (order) *order = 0;
    return &table_address(entry)[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
}

static unsigned leaf_slots_remaining(uint64_t address)
{
    return TABLE_ENTRIES - ((address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U));
}

enum arch_mmu_status arch_mmu_user_empty_window(const struct arch_mmu_user_space *space,
    uint64_t address, unsigned count, unsigned *empty)
{
    if (!empty || !count || count > 32 || count > leaf_slots_remaining(address) ||
        (address & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    uint32_t order = 0;
    const uint64_t *slot = lookup_user_leaf(space, address, NULL, &order);
    unsigned mask = 0;
    if (!slot) mask = UINT32_MAX >> (32 - count);
    else if (!order) for (unsigned i = 0; i < count; ++i)
        if (!slot[i]) mask |= 1U << i;
    *empty = mask;
    return ARCH_MMU_STATUS_OK;
}

static unsigned map_owned_window(struct arch_mmu_user_space *space, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags, int required_slot)
{
    if (!pages) return 0;
    unsigned remaining = leaf_slots_remaining(address);
    if (user_address_status(space, address) || (address & BOAROS_PAGE_MASK) || !physical ||
        (remaining < 32 && (pages >> remaining)) ||
        !valid_user_permissions(permissions) || !valid_leaf_flags(flags)) __builtin_trap();

    uint64_t *slot = lookup_user_leaf(space, address, NULL, NULL);
    if (!slot || (required_slot >= 0 && slot[required_slot])) return 0;
    uint64_t attributes = user_leaf(0, permissions, flags, 0);
    unsigned installed = 0, count = 0;
    /* Publish the caller's initialized data before a walker can use it. */
    if (permissions & ARCH_MMU_EXECUTE) {
        uint64_t ctr = cache_type();
        const uint64_t *frames = physical;
        for (unsigned bits = pages; bits; bits &= bits - 1) {
            uint64_t frame = *frames++;
            if (slot[__builtin_ctz(bits)]) continue;
            if (frame & ~PTE_ADDRESS_MASK) __builtin_trap();
            clean_code_lines(aarch64_direct_pointer(frame), BOAROS_PAGE_SIZE, ctr);
        }
        __asm__ volatile("dsb ish" ::: "memory");
    } else {
        __asm__ volatile("dsb ishst" ::: "memory");
    }
    for (unsigned bits = pages; bits; bits &= bits - 1) {
        unsigned index = __builtin_ctz(bits);
        uint64_t frame = *physical++;
        if (slot[index]) continue;
        if (frame & ~PTE_ADDRESS_MASK) __builtin_trap();
        if (leaf_tagged(attributes)) aarch64_physical_prepare_mte_tags(space->allocator, frame, 0);
        __atomic_store_n(&slot[index], frame | attributes, __ATOMIC_RELAXED);
        installed |= 1U << index;
        ++count;
    }
    if (count) account_new_leaves(space, attributes, count);
    return installed;
}

unsigned arch_mmu_user_map_owned_window(struct arch_mmu_user_space *space, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags)
{
    return map_owned_window(space, address, pages, physical, permissions, flags, -1);
}

unsigned arch_mmu_user_map_required_window(struct arch_mmu_user_space *space, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags, unsigned required_slot)
{
    if (required_slot >= 32 || !(pages & (1U << required_slot))) __builtin_trap();
    return map_owned_window(space, address, pages, physical, permissions, flags, (int)required_slot);
}

enum arch_mmu_status arch_mmu_user_leaf_missing_order(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t order, unsigned *missing_tables)
{
    if (!supported_user_order(order) || !missing_tables || (address & (user_leaf_size(order) - 1)))
        return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    const uint64_t *middle = lookup_middle_slot(space, address);
    if (middle && *middle && (order || middle_has_block(*middle))) return ARCH_MMU_STATUS_CONFLICT;
    *missing_tables = (middle ? 0U : 1U) | (order || (middle && *middle) ? 0U : 2U);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_leaf_missing(struct arch_mmu_user_space *space,
    uint64_t address, unsigned *missing_tables)
{
    return arch_mmu_user_leaf_missing_order(space, address, 0, missing_tables);
}

enum arch_mmu_status arch_mmu_user_prepare_move(struct arch_mmu_user_space *space, uint64_t address,
    uint32_t order, struct kernel_mm_leaf_preparation *prepared)
{
    return install_prepared_leaf(space, address, 0, order, prepared);
}

enum arch_mmu_status arch_mmu_user_move_leaf(struct arch_mmu_user_space *space, uint64_t from,
    uint64_t to, uint32_t order)
{
    if (!supported_user_order(order) || from == to ||
        ((from | to) & (user_leaf_size(order) - 1)) || to < BOAROS_PAGE_SIZE ||
        to >= AARCH64_USER_TOP) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = user_address_status(space, from);
    if (status) return status;
    uint32_t found = 0;
    uint64_t *source = lookup_user_leaf(space, from, NULL, &found);
    if (!source || !*source) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (found != order) return ARCH_MMU_STATUS_INVALID;
    uint32_t target_order = 0;
    uint64_t *target = order ? lookup_middle_slot(space, to) :
        lookup_user_leaf(space, to, NULL, &target_order);
    if (!target) return ARCH_MMU_STATUS_NEED_TABLES;
    if (*target || (!order && target_order)) return ARCH_MMU_STATUS_CONFLICT;

    /* The caller owns both addresses and completes invalidation before
     * freeing the source tables. The physical reference follows the leaf. */
    uint64_t entry = __atomic_exchange_n(source, 0, __ATOMIC_ACQ_REL);
    __atomic_store_n(target, entry, __ATOMIC_RELEASE);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_leaf_probe_slot(const struct arch_mmu_user_space *space,
    uint64_t address, struct kernel_mm_leaf *leaf, unsigned *missing, uint64_t **slot)
{
    if (slot) *slot = NULL;
    if (missing) *missing = 0;
    if (!space || !leaf || address >= AARCH64_USER_TOP) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(space)) return ARCH_MMU_STATUS_STATE;
    /* The null page is in the user range but is never mapped. A lookup
     * must report an access fault, while mapping it remains invalid. */
    if (address < BOAROS_PAGE_SIZE) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint32_t order;
    uint64_t *entry_slot = lookup_user_leaf(space, address, missing, &order);
    if (!entry_slot || !*entry_slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t entry = *entry_slot;
    *leaf = (struct kernel_mm_leaf){
        .virtual_address = address & ~(user_leaf_size(order) - 1),
        .physical_address = entry & PTE_ADDRESS_MASK,
        .cookie = entry,
        .order = order,
        .permissions = leaf_permissions(entry),
        .cow = !!(entry & PTE_COW),
        .file_backed = !!(entry & PTE_FILE),
    };
    if (slot && !order) *slot = entry_slot;
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_leaf_probe(const struct arch_mmu_user_space *space,
    uint64_t address, struct kernel_mm_leaf *leaf, unsigned *missing)
{
    return arch_mmu_user_leaf_probe_slot(space, address, leaf, missing, NULL);
}

enum arch_mmu_status arch_mmu_user_leaf_snapshot(const struct arch_mmu_user_space *space,
    uint64_t address, struct kernel_mm_leaf *leaf)
{
    return arch_mmu_user_leaf_probe_slot(space, address, leaf, NULL, NULL);
}

enum arch_mmu_status arch_mmu_user_lookup(const struct arch_mmu_user_space *space,
    uint64_t address, struct arch_mmu_mapping *mapping)
{
    if (!mapping) return ARCH_MMU_STATUS_INVALID;
    struct kernel_mm_leaf leaf;
    enum arch_mmu_status status = arch_mmu_user_leaf_snapshot(space, address, &leaf);
    if (status) return status;
    if (!leaf.permissions) return ARCH_MMU_STATUS_NOT_MAPPED;
    *mapping = (struct arch_mmu_mapping){
        .physical_address = leaf.physical_address + (address - leaf.virtual_address),
        .permissions = leaf.permissions,
    };
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_populate(struct arch_mmu_user_space *space,
    uint64_t address, const void *source, size_t size)
{
    if (!user_space_live(space) || arch_mmu_current_context() == user_space_context(space))
        return ARCH_MMU_STATUS_STATE;
    if ((!source && size) || address > AARCH64_USER_TOP || size > AARCH64_USER_TOP - address)
        return ARCH_MMU_STATUS_INVALID;

    const unsigned char *bytes = source;
    int instructions = 0;
    while (size) {
        struct kernel_mm_leaf leaf;
        enum arch_mmu_status status = arch_mmu_user_leaf_snapshot(space, address, &leaf);
        if (status) return status;
        if (!leaf.permissions) return ARCH_MMU_STATUS_NOT_MAPPED;
        uint64_t offset = address - leaf.virtual_address;
        size_t chunk = kernel_mm_leaf_size(&leaf) - offset;
        if (chunk > size) chunk = size;
        void *alias = aarch64_direct_pointer(leaf.physical_address + offset);
        memcpy(alias, bytes, chunk);
        if (leaf.permissions & ARCH_MMU_EXECUTE) {
            arch_mmu_clean_user_code_alias(alias, chunk);
            instructions = 1;
        }
        bytes += chunk;
        address += chunk;
        size -= chunk;
    }
    if (instructions) arch_mmu_sync_instructions();
    return ARCH_MMU_STATUS_OK;
}

int arch_mmu_user_base_page(const struct arch_mmu_user_space *space,
    uint64_t address, uint32_t access, uint64_t *physical)
{
    if (user_address_status(space, address) || !physical || !access ||
        (access & ~(ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE))) return 0;
    const uint64_t *slot = lookup_user_leaf(space, address, NULL, NULL);
    if (!slot) return 0;
    uint64_t entry = *slot;
    if ((leaf_permissions(entry) & access) != access) return 0;
    *physical = entry & PTE_ADDRESS_MASK;
    return 1;
}

enum arch_mmu_status arch_mmu_user_owned_snapshot(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t *physical, int *cow)
{
    if (!physical || !cow || (address & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    struct kernel_mm_leaf leaf;
    enum arch_mmu_status status = arch_mmu_user_leaf_snapshot(space, address, &leaf);
    if (status) return status;
    if (address != leaf.virtual_address) return ARCH_MMU_STATUS_INVALID;
    *physical = leaf.physical_address;
    *cow = leaf.cow;
    return ARCH_MMU_STATUS_OK;
}

static uint64_t cow_descriptor(uint64_t entry)
{
    /* Only permissions change, including the indirect permission index. */
    return (entry & PTE_VALID) ? (entry & ~PTE_DBM) | PTE_COW | PTE_READ_ONLY : entry | PTE_COW;
}

enum arch_mmu_status arch_mmu_user_mark_cow_page(struct arch_mmu_user_space *space, uint64_t address)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (address & BOAROS_PAGE_MASK) return ARCH_MMU_STATUS_INVALID;
    uint32_t order;
    uint64_t *slot = lookup_user_leaf(space, address, NULL, &order);
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (address & (user_leaf_size(order) - 1)) return ARCH_MMU_STATUS_INVALID;
    if (!(*slot & PTE_COW)) __atomic_store_n(slot, cow_descriptor(*slot), __ATOMIC_RELEASE);
    return ARCH_MMU_STATUS_OK;
}

static bool replace_user_leaf(struct arch_mmu_user_space *space, uint64_t address,
                              uint64_t *slot, uint64_t replacement, uint32_t order)
{
    KERNEL_IRQ_SCOPE(irq);
    int active = arch_mmu_current_context() == user_space_context(space);
    uint64_t previous = *slot;
    int frame_changed = ((previous ^ replacement) & PTE_ADDRESS_MASK) != 0;
    if (leaf_executable(replacement) && (!leaf_executable(previous) || frame_changed))
        arch_mmu_clean_user_code_alias(aarch64_direct_pointer(replacement & PTE_ADDRESS_MASK),
            user_leaf_size(order));
    account_leaf_change(space, previous, replacement, order);
    if ((BOAROS_MAX_CPUS > 1 || active || space->asid != AARCH64_SHARED_ASID) &&
        (previous & replacement & PTE_VALID) && frame_changed) {
        /* An exclusive tag can retain old translations after the local CPU
         * has left this root, even in a uniprocessor build. */
        *slot = 0;
        aarch64_user_sync_translations(space, address, user_leaf_size(order));
        *slot = replacement;
        __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
        return true;
    }
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    if (active) arch_mmu_flush_space_address(space, address);
    return false;
}

static int protect_user_leaf(struct arch_mmu_user_space *space, uint64_t *slot,
                            uint32_t permissions, uint32_t order)
{
    uint64_t previous = *slot;
    if ((permissions & ARCH_MMU_WRITE) && leaf_guarded(previous))
        permissions = (permissions & ~ARCH_MMU_WRITE) | ARCH_MMU_READ | ARCH_MMU_GCS_ACCESS;
    permissions = preserve_leaf_type(previous, permissions);
    int flags = (previous & PTE_COW ? KERNEL_MM_LEAF_COW : 0) |
                (previous & PTE_FILE ? KERNEL_MM_LEAF_FILE : 0);
    uint64_t replacement = user_leaf(previous & PTE_ADDRESS_MASK, permissions, flags, order);
    if (previous == replacement) return 0;
    if (leaf_tagged(replacement) && !leaf_tagged(previous))
        aarch64_physical_prepare_mte_tags(space->allocator, previous & PTE_ADDRESS_MASK, order);
    int newly_executable = leaf_executable(replacement) && !leaf_executable(previous);
    if (newly_executable)
        arch_mmu_clean_user_code_alias(aarch64_direct_pointer(previous & PTE_ADDRESS_MASK), user_leaf_size(order));
    /* Normal and Normal-Tagged differ only in tag access. Other attributes
     * and the output frame stay compatible while the caller synchronizes. */
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    account_leaf_change(space, previous, replacement, order);
    return newly_executable;
}

enum arch_mmu_status arch_mmu_user_protect_resident_page(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t permissions)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if ((address & BOAROS_PAGE_MASK) || !valid_user_permissions(permissions))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_leaf(space, address, NULL, NULL);
    ++space->protect_visits;
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (!valid_leaf_protection(*slot, permissions)) return ARCH_MMU_STATUS_INVALID;
    KERNEL_IRQ_SCOPE(irq);
    if (protect_user_leaf(space, slot, permissions, 0)) arch_mmu_sync_instructions();
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_protect_owned_page(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t permissions)
{
    enum arch_mmu_status status = arch_mmu_user_protect_resident_page(space, address, permissions);
    return status == ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}

enum arch_mmu_status arch_mmu_user_cow_snapshot(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t *cookie, uint64_t *physical)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!cookie || !physical || (address & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    const uint64_t *slot = lookup_user_leaf(space, address, NULL, NULL);
    if (!slot || !(*slot & PTE_COW)) return ARCH_MMU_STATUS_NOT_MAPPED;
    *cookie = *slot;
    *physical = *slot & PTE_ADDRESS_MASK;
    return ARCH_MMU_STATUS_OK;
}

static enum arch_mmu_status cow_slot_status(const uint64_t *slot, uint64_t cookie)
{
    if (!slot || !(*slot & PTE_COW)) return ARCH_MMU_STATUS_NOT_MAPPED;
    return *slot == cookie ? ARCH_MMU_STATUS_OK : ARCH_MMU_STATUS_CONFLICT;
}

enum arch_mmu_status arch_mmu_user_cow_upgrade(struct arch_mmu_user_space *space,
    uint64_t *slot, uint64_t cookie, uint32_t permissions)
{
    if (!user_space_live(space) || !valid_user_permissions(permissions) || !same_leaf_type(cookie, permissions))
        return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = cow_slot_status(slot, cookie);
    if (status) return status;
    if (cookie & PTE_FILE) return ARCH_MMU_STATUS_CONFLICT;
    if (!leaf_tagged(cookie) && (permissions & ARCH_MMU_MTE))
        aarch64_physical_prepare_mte_tags(space->allocator, cookie & PTE_ADDRESS_MASK, 0);
    uint64_t replacement = user_leaf(cookie & PTE_ADDRESS_MASK, preserve_leaf_type(cookie, permissions), 0, 0);
    if (leaf_executable(replacement) && !leaf_executable(cookie))
        aarch64_user_sync_code(aarch64_direct_pointer(cookie & PTE_ADDRESS_MASK), BOAROS_PAGE_SIZE);
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    account_leaf_change(space, cookie, replacement, 0);
    return ARCH_MMU_STATUS_OK;
}

static bool replace_cow_slot(struct arch_mmu_user_space *space, uint64_t address,
    uint64_t *slot, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    uint32_t order, struct kernel_mm_retirement *retired, bool caller_releases_synchronized)
{
    permissions = preserve_leaf_type(cookie, permissions);
    if (aarch64_mte_storage_active()) {
        int copied = aarch64_physical_copy_mte_tags(space->allocator, replacement, cookie & PTE_ADDRESS_MASK, order);
        if (!copied && (permissions & ARCH_MMU_MTE))
            aarch64_physical_prepare_mte_tags(space->allocator, replacement, order);
    }
    bool synchronized = replace_user_leaf(space, address, slot,
        user_leaf(replacement, permissions, 0, order), order);
    if (!synchronized || !caller_releases_synchronized)
        kernel_mm_retirement_add_order(retired, cookie & PTE_ADDRESS_MASK, order, 0);
    return synchronized;
}

enum arch_mmu_status aarch64_user_cow_replace_fault(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *retired, bool *synchronized)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!retired || retired->count >= KERNEL_MM_RETIRE_CAPACITY || (address & BOAROS_PAGE_MASK) ||
        (replacement & ~PTE_ADDRESS_MASK) || replacement == (cookie & PTE_ADDRESS_MASK) ||
        !valid_user_permissions(permissions) || !same_leaf_type(cookie, permissions))
        return ARCH_MMU_STATUS_INVALID;
    status = cow_slot_status(slot, cookie);
    if (status) return status;
    bool completed;
    if (synchronized && !aarch64_mte_storage_active() &&
        (cookie & PTE_VALID) && !leaf_tagged(cookie) &&
        (permissions & ~ARCH_MMU_USER) == (ARCH_MMU_READ | ARCH_MMU_WRITE)) {
        /* The metadata guard pins the CPU and the base-page slot. On UP
         * the local invalidation suffices even for an inactive root. On
         * SMP break before sampling residency. A new CPU publishes its use
         * before switching TTBR0, so either we see its mark and broadcast
         * or its first walk can no longer observe the old descriptor. */
        uint64_t tag = (uint64_t)space->asid << AARCH64_ASID_SHIFT;
        uint64_t page = address >> BOAROS_PAGE_SHIFT;
        *slot = 0;
        __asm__ volatile("dsb ish" ::: "memory");
#if BOAROS_MAX_CPUS > 1
        if (space->asid > AARCH64_SHARED_ASID &&
            __atomic_load_n(&asid_cpu[space->asid], __ATOMIC_RELAXED) == kernel_cpu_logical_id() + 1U)
            __asm__ volatile("tlbi vae1, %0" :: "r"(tag | page) : "memory");
        else
#endif
            invalidate_address(tag, page);
        __asm__ volatile("dsb ish" ::: "memory");
        *slot = user_leaf(replacement, permissions, 0, 0);
        __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
        completed = true;
    } else {
        completed = replace_cow_slot(space, address, slot, cookie, replacement,
                                     permissions, 0, retired, synchronized != NULL);
    }
    if (synchronized) *synchronized = completed;
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_cow_replace_prepared_at(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *retired)
{
    return aarch64_user_cow_replace_fault(space, address, slot, cookie, replacement,
        permissions, retired, NULL);
}

enum arch_mmu_status arch_mmu_user_cow_commit_order(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    uint32_t order, struct kernel_mm_retirement *retired)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!retired || !supported_user_order(order) || (address & (user_leaf_size(order) - 1)) ||
        !valid_user_permissions(permissions) || !same_leaf_type(cookie, permissions))
        return ARCH_MMU_STATUS_INVALID;
    uint32_t found;
    uint64_t *slot = lookup_user_leaf(space, address, NULL, &found);
    status = cow_slot_status(slot, cookie);
    if (status) return status;
    if (found != order) return ARCH_MMU_STATUS_INVALID;
    uint64_t physical = cookie & PTE_ADDRESS_MASK;
    if (replacement == KERNEL_MM_NO_PAGE) {
        uint32_t references;
        if (physical_page_reference_count(space->allocator, physical, &references))
            return ARCH_MMU_STATUS_STATE;
        if (references != 1 || (cookie & PTE_FILE)) return ARCH_MMU_STATUS_CONFLICT;
        if (!leaf_tagged(cookie) && (permissions & ARCH_MMU_MTE))
            aarch64_physical_prepare_mte_tags(space->allocator, physical, order);
        uint64_t entry = user_leaf(physical, preserve_leaf_type(cookie, permissions), 0, order);
        replace_user_leaf(space, address, slot, entry, order);
        return ARCH_MMU_STATUS_OK;
    }
    if (replacement == physical || (replacement & ~PTE_ADDRESS_MASK) ||
        (replacement & (user_leaf_size(order) - 1)) ||
        retired->count >= KERNEL_MM_RETIRE_CAPACITY ||
        !physical_page_owned_order(space->allocator, replacement, order)) return ARCH_MMU_STATUS_INVALID;

    replace_cow_slot(space, address, slot, cookie, replacement, permissions, order, retired, false);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_cow_commit(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    struct kernel_mm_retirement *retired)
{
    return arch_mmu_user_cow_commit_order(space, address, cookie, replacement, permissions, 0, retired);
}

uint64_t arch_mmu_user_thp_base_entry(uint64_t physical, const struct kernel_mm_leaf *leaf)
{
    int flags = (leaf->cow ? KERNEL_MM_LEAF_COW : 0) | (leaf->file_backed ? KERNEL_MM_LEAF_FILE : 0);
    return user_leaf(physical, preserve_leaf_type(leaf->cookie, leaf->permissions), flags, 0);
}

void arch_mmu_user_thp_install_split(struct arch_mmu_user_space *space,
    const struct kernel_mm_leaf *leaf, uint64_t table)
{
    uint64_t *slot = lookup_middle_slot(space, leaf->virtual_address);
    if (leaf->order != ARCH_MMU_HUGE_ORDER || !slot || !(*slot & PTE_PROT_NONE) ||
        (*slot & PTE_ADDRESS_MASK) != leaf->physical_address) __builtin_trap();
    /* The caller already withdrew the block and completed invalidation. */
    __asm__ volatile("dsb ishst" ::: "memory");
    *slot = table | PTE_TABLE_PAGE;
    space->table_pages++;
    if (leaf->permissions) {
        space->protected_pages -= TABLE_ENTRIES;
        space->leaf_pages += TABLE_ENTRIES;
    }
}

/* Protected and software-owned pages can have a clear valid bit. Only
 * all-zero entries are holes. The caller bounds the scan to this table. */
static inline unsigned empty_prefix(const uint64_t *entries, unsigned count)
{
    unsigned i = 0;
    if (!count || entries[0]) return 0;
    for (; count - i >= 8; i += 8) {
        const uint64_t *p = entries + i;
        if (p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7]) break;
    }
    while (i < count && !entries[i]) ++i;
    return i;
}

static uint64_t table_limit(uint64_t address, unsigned shift, uint64_t end)
{
    uint64_t next = ((address >> shift) + 1U) << shift;
    return next < end ? next : end;
}

static enum arch_mmu_status next_owned_leaf(const struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t end, uint64_t *address, uint64_t **slot, uint32_t *order)
{
    if (!user_space_live(space) || !cursor || !address || *cursor > end || end > AARCH64_USER_TOP ||
        ((*cursor | end) & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    const uint64_t *root = table_address(space->root_address);
    for (uint64_t at = *cursor; at < end;) {
        uint64_t middle = root[at >> LEVEL1_SHIFT];
        if (!middle) {
            at = table_limit(at, LEVEL1_SHIFT, end);
            continue;
        }
        uint64_t *middle_slot = &table_address(middle)[(at >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)];
        uint64_t leaf = *middle_slot;
        uint64_t next = table_limit(at, LEVEL2_SHIFT, end);
        if (!leaf) {
            at = next;
            continue;
        }
        if (middle_has_block(leaf)) {
            *address = at & ~(ARCH_MMU_HUGE_SIZE - 1);
            *cursor = *address + ARCH_MMU_HUGE_SIZE;
            if (slot) *slot = middle_slot;
            if (order) *order = ARCH_MMU_HUGE_ORDER;
            return ARCH_MMU_STATUS_OK;
        }
        uint64_t *entry = &table_address(leaf)[(at >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
        unsigned holes = empty_prefix(entry, (unsigned)((next - at) >> BOAROS_PAGE_SHIFT));
        at += holes * BOAROS_PAGE_SIZE;
        if (at < next) {
            *address = at;
            *cursor = at + BOAROS_PAGE_SIZE;
            if (slot) *slot = entry + holes;
            if (order) *order = 0;
            return ARCH_MMU_STATUS_OK;
        }
    }
    *cursor = end;
    return ARCH_MMU_STATUS_NOT_MAPPED;
}

enum arch_mmu_status arch_mmu_user_next_owned(struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t end, uint64_t *address)
{
    return next_owned_leaf(space, cursor, end, address, NULL, NULL);
}

enum arch_mmu_status arch_mmu_user_next_owned_run(struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t end, uint64_t *address,
    struct kernel_mm_frame_batch *frames)
{
    uint64_t *slot;
    uint32_t order;
    enum arch_mmu_status status=next_owned_leaf(space,cursor,end,address,&slot,&order);
    if (status) return status;
    if (frames) kernel_mm_frame_append(frames, *slot & PTE_ADDRESS_MASK, *slot & PTE_FILE);
    if (order) return status;
    uint64_t limit=table_limit(*address,LEVEL2_SHIFT,end);
    while (*cursor<limit && *++slot) {
        if (frames) {
            if (frames->count == KERNEL_MM_FRAME_BATCH) break;
            kernel_mm_frame_append(frames, *slot & PTE_ADDRESS_MASK, *slot & PTE_FILE);
        }
        *cursor+=BOAROS_PAGE_SIZE;
    }
    return ARCH_MMU_STATUS_OK;
}


enum arch_mmu_status arch_mmu_user_protect_batch(struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t start, uint64_t end,
    uint32_t (*permissions)(void *, uint64_t), void *context)
{
    if (!cursor || *cursor < start || (start & BOAROS_PAGE_MASK) || !permissions)
        return ARCH_MMU_STATUS_INVALID;
    uint64_t address, *slot;
    uint32_t order;
    enum arch_mmu_status status = next_owned_leaf(space, cursor, end, &address, &slot, &order);
    if (status) return status;
    if (order) {
        if (address < start || *cursor > end) return ARCH_MMU_STATUS_INVALID;
        uint32_t access = permissions(context, address);
        if (!valid_user_permissions(access) || !valid_leaf_protection(*slot, access))
            return ARCH_MMU_STATUS_INVALID;
        ++space->protect_visits;
        if (protect_user_leaf(space, slot, access, order)) arch_mmu_sync_instructions();
        return ARCH_MMU_STATUS_OK;
    }
    uint64_t limit = table_limit(address, LEVEL2_SHIFT, address + USER_LEAF_EDIT_BATCH * BOAROS_PAGE_SIZE);
    if (limit > end) limit = end;
    int newly_executable = 0;
    for (; address < limit; address += BOAROS_PAGE_SIZE, ++slot) {
        ++space->protect_visits;
        if (!*slot) continue;
        uint32_t access = permissions(context, address);
        if (!valid_user_permissions(access) || !valid_leaf_protection(*slot, access)) {
            status = ARCH_MMU_STATUS_INVALID;
            break;
        }
        newly_executable |= protect_user_leaf(space, slot, access, 0);
    }
    if (newly_executable) arch_mmu_sync_instructions();
    *cursor = address;
    return status;
}

/* The child is unpublished. Populate each destination table in one walk. */
static uint64_t *fork_child_slot(struct arch_mmu_user_space *child, uint64_t address, uint32_t order)
{
    uint64_t *slot = &table_address(child->root_address)[address >> LEVEL1_SHIFT];
    unsigned leaf_shift = BOAROS_PAGE_SHIFT + order;
    for (unsigned shift = LEVEL2_SHIFT;; shift -= TABLE_BITS) {
        if (!*slot) {
            uint64_t table = allocate_table(child->allocator);
            if (!table) return NULL;
            *slot = table | PTE_TABLE_PAGE;
            child->table_pages++;
        }
        slot = &table_address(*slot)[(address >> shift) & (TABLE_ENTRIES - 1U)];
        if (shift == leaf_shift) return slot;
    }
}

/* The parent operation gate holds source descriptors stable. Pack
 * inherited base pages across holes in one table. Allocate the destination
 * before borrowing, then install every reference before any pinned-page
 * callback can fail. Child teardown owns all completed batches. */
static __attribute__((noinline)) enum arch_mmu_status fork_base_table(
    struct arch_mmu_user_space *child, const uint64_t *source, uint64_t base, unsigned limit,
    int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t),
    void *context, const uint64_t *policy_end)
{
    uint64_t *target = NULL;
    uint64_t until = policy ? 0 : UINT64_MAX;
    int action = ARCH_MMU_FORK_PRIVATE;
    for (unsigned index = 0; index < limit;) {
        uint64_t refs[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        uint16_t slots[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned count = 0, private = 0, present = 0;
        while (index < limit && count < PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
            unsigned slot = index++;
            uint64_t entry = source[slot];
            if (!entry) continue;
            uint64_t address = base + slot * BOAROS_PAGE_SIZE;
            if (address >= until) {
                action = policy(context, address);
                if (policy_end) until = *policy_end;
            }
            if (action == ARCH_MMU_FORK_SKIP) continue;
            if (action == ARCH_MMU_FORK_PRIVATE) private |= 1U << count;
            else if (action != ARCH_MMU_FORK_SHARED) return ARCH_MMU_STATUS_STATE;
            refs[count] = entry & PTE_ADDRESS_MASK;
            slots[count++] = slot;
            present += !!(entry & PTE_VALID);
        }
        if (!count) break;
        if (!target) {
            uint64_t *slot = fork_child_slot(child, base + slots[0] * BOAROS_PAGE_SIZE, 0);
            if (!slot) return ARCH_MMU_STATUS_NO_MEMORY;
            target = slot - slots[0];
        }
        physical_page_acquire_batch(child->allocator, refs, count);
        for (unsigned i = 0; i < count; i++) {
            uint64_t entry = source[slots[i]];
            target[slots[i]] = (private & (1U << i)) ? cow_descriptor(entry) : entry;
        }
        account_new_leaves(child, PTE_VALID, present);
        if (present != count) account_new_leaves(child, 0, count - present);
        if (copy_pinned) {
            for (unsigned i = 0; i < count; i++) {
                uint64_t entry = target[slots[i]];
                if (!(entry & PTE_COW)) continue;
                enum arch_mmu_status status = copy_pinned(context, base + slots[i] * BOAROS_PAGE_SIZE,
                    refs[i], entry);
                if (status) return status;
            }
        }
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_fork_prepare_span(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *context,
    const uint64_t *policy_end)
{
    if (!user_space_live(parent)) return ARCH_MMU_STATUS_STATE;
    enum arch_mmu_status status = init_user_space(child, parent->allocator);
    if (status) return status;

    uint64_t cursor = 0, address;
    uint64_t *source;
    uint32_t order;
    while (!(status = next_owned_leaf(parent, &cursor, AARCH64_USER_TOP, &address, &source, &order))) {
        if (!order) {
            cursor = table_limit(address, LEVEL2_SHIFT, AARCH64_USER_TOP);
            status = fork_base_table(child, source, address, (cursor - address) >> BOAROS_PAGE_SHIFT,
                policy, copy_pinned, context, policy_end);
            if (status) return status;
            continue;
        }
        int action = policy ? policy(context, address) : ARCH_MMU_FORK_PRIVATE;
        if (action == ARCH_MMU_FORK_SKIP) continue;
        uint64_t entry = *source;
        if (action == ARCH_MMU_FORK_PRIVATE) entry = cow_descriptor(entry);
        else if (action != ARCH_MMU_FORK_SHARED) return ARCH_MMU_STATUS_STATE;
        uint64_t *slot = fork_child_slot(child, address, order);
        if (!slot) return ARCH_MMU_STATUS_NO_MEMORY;
        if (physical_page_acquire_order(child->allocator, entry & PTE_ADDRESS_MASK, order))
            return ARCH_MMU_STATUS_STATE;
        *slot = entry;
        account_new_leaves(child, entry, 1U << order);
    }
    return status == ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}

enum arch_mmu_status arch_mmu_user_space_fork_prepare(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *context)
{
    return arch_mmu_user_space_fork_prepare_span(child, parent, policy, copy_pinned, context, NULL);
}

enum arch_mmu_status arch_mmu_user_space_fork_commit(struct arch_mmu_user_space *parent,
    struct arch_mmu_user_space *child, struct kernel_raw_rwlock *metadata,
    int (*policy)(void *, uint64_t), void *context, int *changed)
{
    if (!metadata || !changed || parent == child) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(parent) || !user_space_live(child) || parent->allocator != child->allocator)
        return ARCH_MMU_STATUS_STATE;

    /* A private inherited descriptor gained PTE_COW in prepare. A
     * separately copied pinned leaf no longer has it and a shared leaf
     * never gains it. Only the parent's exclusive operation gate holder
     * can change the table topology or replace these physical owners. */
    (void)policy;
    (void)context;
    uint64_t cursor = 0, address;
    uint64_t *source;
    uint32_t order;
    enum arch_mmu_status status;
    while (!(status = next_owned_leaf(child, &cursor, AARCH64_USER_TOP, &address, &source, &order))) {
        if (!order) cursor = table_limit(address, LEVEL2_SHIFT, AARCH64_USER_TOP);
        unsigned limit = order ? 1U : (cursor - address) >> BOAROS_PAGE_SHIFT;
        uint32_t found;
        uint64_t *target = lookup_user_leaf(parent, address, NULL, &found);
        if (!target || found != order) return ARCH_MMU_STATUS_STATE;
        for (unsigned i = 0; i < limit;) {
            while (i < limit && !(source[i] & PTE_COW)) ++i;
            if (i == limit) break;
            unsigned stop = i + USER_LEAF_EDIT_BATCH;
            if (stop > limit) stop = limit;
            KERNEL_RAW_WRITE_SCOPE(guard, metadata);
            for (; i < stop; ++i) {
                uint64_t entry = source[i];
                if (!(entry & PTE_COW)) continue;
                uint64_t old = target[i];
                if (!old || ((old ^ entry) & PTE_ADDRESS_MASK)) return ARCH_MMU_STATUS_STATE;
                if (old & PTE_COW) continue;
                __atomic_store_n(&target[i], cow_descriptor(old), __ATOMIC_RELEASE);
                *changed = 1;
            }
        }
    }
    return status == ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}

static int cuts_user_block(const struct arch_mmu_user_space *space, uint64_t address)
{
    if (!(address & (ARCH_MMU_HUGE_SIZE - 1))) return 0;
    const uint64_t *slot = lookup_middle_slot(space, address);
    return slot && middle_has_block(*slot);
}

enum arch_mmu_status arch_mmu_user_detach_range(struct arch_mmu_user_space *space,
    uint64_t start, uint64_t end, struct kernel_mm_detach_cursor *cursor,
    struct kernel_mm_retirement *retired, void (*before_detach)(void *, uint64_t, uint64_t), void *owner)
{
    if (!user_space_live(space) || !cursor || !retired || end < start ||
        end > AARCH64_USER_TOP || ((start | end) & BOAROS_PAGE_MASK))
        return ARCH_MMU_STATUS_INVALID;
    if (cursor->phase == 3 || start == end) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (!cursor->phase && (cuts_user_block(space, start) || cuts_user_block(space, end)))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t address = cursor->phase ? cursor->address : start;
    if (address < start || address > end || (address & BOAROS_PAGE_MASK))
        return ARCH_MMU_STATUS_INVALID;

    /* Reacquire the table addresses from the VA on every batch. Disjoint
     * mapping activity may change parent links before the caller resumes. */
    unsigned visits = 64;
    uint64_t *root = table_address(space->root_address);
    while (address < end && visits && retired->count <= KERNEL_MM_RETIRE_CAPACITY - 3) {
        uint64_t *root_slot = &root[address >> LEVEL1_SHIFT];
        uint64_t middle_end = table_limit(address, LEVEL1_SHIFT, end);
        if (!*root_slot) {
            address = middle_end;
            --visits;
            continue;
        }
        uint64_t *middle = table_address(*root_slot);
        uint64_t *middle_slot = &middle[(address >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)];
        uint64_t leaf_end = table_limit(address, LEVEL2_SHIFT, end);
        if (!*middle_slot) {
            address = leaf_end;
            --visits;
        } else if (middle_has_block(*middle_slot)) {
            if ((address & (ARCH_MMU_HUGE_SIZE - 1)) || leaf_end - address != ARCH_MMU_HUGE_SIZE)
                return ARCH_MMU_STATUS_INVALID;
            if (!cursor->file_only) {
                uint64_t entry = *middle_slot;
                uint64_t physical = entry & PTE_ADDRESS_MASK;
                if (before_detach) before_detach(owner, address, physical);
                account_leaf_change(space, entry, 0, ARCH_MMU_HUGE_ORDER);
                *middle_slot = 0;
                kernel_mm_retirement_add_order(retired, physical, ARCH_MMU_HUGE_ORDER, 0);
            }
            address = leaf_end;
            --visits;
        } else {
            uint64_t *leaves = table_address(*middle_slot);
            uint64_t *slot = &leaves[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
            while (address < leaf_end && visits && retired->count <= KERNEL_MM_RETIRE_CAPACITY - 3) {
                uint64_t entry = *slot;
                if (!entry) {
                    unsigned left = (unsigned)((leaf_end - address) >> BOAROS_PAGE_SHIFT);
                    unsigned holes = 1 + empty_prefix(slot + 1, (left < visits ? left : visits) - 1);
                    address += holes * BOAROS_PAGE_SIZE;
                    slot += holes;
                    visits -= holes;
                    continue;
                }
                if (!cursor->file_only || (entry & PTE_FILE)) {
                    uint64_t physical = entry & PTE_ADDRESS_MASK;
                    if (before_detach) before_detach(owner, address, physical);
                    account_leaf_change(space, entry, 0, 0);
                    *slot = 0;
                    kernel_mm_retirement_add(retired, physical, 0);
                }
                address += BOAROS_PAGE_SIZE;
                ++slot;
                --visits;
            }
            /* A surviving leaf table proves its parent is still needed. */
            if (address != leaf_end || empty_prefix(leaves, TABLE_ENTRIES) != TABLE_ENTRIES)
                continue;
            kernel_mm_retirement_add(retired, *middle_slot & PTE_ADDRESS_MASK, 1);
            space->table_pages--;
            *middle_slot = 0;
        }
        if (address == middle_end && empty_prefix(middle, TABLE_ENTRIES) == TABLE_ENTRIES) {
            kernel_mm_retirement_add(retired, *root_slot & PTE_ADDRESS_MASK, 1);
            space->table_pages--;
            *root_slot = 0;
        }
    }
    cursor->address = address;
    cursor->phase = address == end ? 3 : 1;
    return address == end ? ARCH_MMU_STATUS_NOT_MAPPED : ARCH_MMU_STATUS_OK;
}

static void destroy_user_table(struct physical_page_allocator *allocator, uint64_t physical,
                               unsigned shift)
{
    const uint64_t *entries = table_address(physical);
    for (unsigned i = 0; i < TABLE_ENTRIES; i++) {
        if (!entries[i]) continue;
        if (shift == LEVEL2_SHIFT && middle_has_block(entries[i])) {
            if (physical_page_release_order(allocator, entries[i] & PTE_ADDRESS_MASK, ARCH_MMU_HUGE_ORDER))
                __builtin_trap();
        } else if (shift == BOAROS_PAGE_SHIFT) release_page(allocator, entries[i]);
        else destroy_user_table(allocator, entries[i], shift - TABLE_BITS);
    }
    release_page(allocator, physical);
}

enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *space)
{
    if (!space) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(space) || arch_mmu_current_context() == user_space_context(space))
        return ARCH_MMU_STATUS_STATE;
    /* The callers have switched away, but any CPU can still cache this
     * tag. Finish invalidation before freeing the tables or reusing it. */
    arch_mmu_flush_space_all(space);
    destroy_user_table(space->allocator, space->root_address, LEVEL1_SHIFT);
    if (space->asid != AARCH64_SHARED_ASID) recycle_asid(space->asid);
    *space = (struct arch_mmu_user_space){.state = ARCH_MMU_USER_SPACE_DESTROYED};
    return ARCH_MMU_STATUS_OK;
}

void arch_mmu_clean_user_code_alias(const void *alias, size_t size)
{
    if (!size) return;
    clean_code_lines(alias, size, cache_type());
    __asm__ volatile("dsb ish" ::: "memory");
}

void arch_mmu_sync_instructions(void)
{
    /* The user fetch uses a different virtual address than the kernel alias. */
    if (cache_type() & (UINT64_C(1) << 29)) /* DIC */
        __asm__ volatile("dsb ish\n\tisb" ::: "memory");
    else
#if BOAROS_MAX_CPUS > 1
        __asm__ volatile("dsb ish\n\tic ialluis\n\tdsb ish\n\tisb" ::: "memory");
#else
        __asm__ volatile("dsb ish\n\tic iallu\n\tdsb ish\n\tisb" ::: "memory");
#endif
}

void aarch64_user_sync_code(void *alias, size_t size)
{
    if (!size) return;
    arch_mmu_clean_user_code_alias(alias, size);
    arch_mmu_sync_instructions();
}
