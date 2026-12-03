#include <arch/aarch64/mmu.h>
#include <kernel/irq.h>
#include <kernel/mm_leaf.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <string.h>

enum {
    LEVEL1_SHIFT = 30,
    LEVEL2_SHIFT = 21,
    TABLE_BITS = 9,
    TABLE_ENTRIES = 1U << TABLE_BITS,
    PTE_BLOCK = 1U,
    PTE_TABLE_PAGE = 3U,
    PTE_NORMAL = 1U << 2,
    PTE_USER = 1U << 6,
    PTE_READ_ONLY = 1U << 7,
    PTE_INNER_SHAREABLE = 3U << 8,
    PTE_ACCESSED = 1U << 10,
    PTE_NOT_GLOBAL = 1U << 11,
};

#define PTE_PXN (UINT64_C(1) << 53)
#define PTE_UXN (UINT64_C(1) << 54)
#define PTE_PROT_NONE (UINT64_C(1) << 55)
#define PTE_NORMAL_DATA (PTE_NORMAL | PTE_INNER_SHAREABLE | PTE_PXN | PTE_UXN)
#define PTE_NORMAL_CODE (PTE_NORMAL | PTE_INNER_SHAREABLE | PTE_READ_ONLY | PTE_UXN)
#define PTE_NORMAL_RODATA (PTE_NORMAL_DATA | PTE_READ_ONLY)
#define PTE_DEVICE_DATA (PTE_PXN | PTE_UXN)
#define PTE_ADDRESS_MASK UINT64_C(0x0000fffffffff000)

_Static_assert(BOAROS_PAGE_SIZE == TABLE_ENTRIES * sizeof(uint64_t),
               "AArch64 needs 4 KiB translation tables");
_Static_assert(AARCH64_VA_BITS == LEVEL1_SHIFT + TABLE_BITS,
               "AArch64 uses three levels with 4 KiB translation tables");

extern unsigned char __kernel_start[], __kernel_text_end[], __kernel_rodata_end[];
extern unsigned char __kernel_end[];
static uint64_t kernel_root;

static uint64_t *table_address(uint64_t descriptor)
{
    return aarch64_direct_pointer(descriptor & PTE_ADDRESS_MASK);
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
                     uint64_t start, uint64_t end, uint64_t attributes)
{
    if (end <= start || end > AARCH64_USER_TOP || ((start | end) & BOAROS_PAGE_MASK))
        return 0;

    while (start < end) {
        uint64_t *table = table_address(root);
        unsigned shift = LEVEL1_SHIFT;
        uint64_t size;
        for (;;) {
            unsigned index = (start >> shift) & (TABLE_ENTRIES - 1U);
            size = UINT64_C(1) << shift;
            if (!(start & (size - 1U)) && end - start >= size && !table[index]) {
                table[index] = start | attributes | PTE_ACCESSED |
                    (shift == BOAROS_PAGE_SHIFT ? PTE_TABLE_PAGE : PTE_BLOCK);
                break;
            }
            if (shift == BOAROS_PAGE_SHIFT) return 0;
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

int aarch64_boot_mmu_enable(struct physical_page_allocator *allocator,
                            const struct dtb_boot_info *info, const uintptr_t *devices,
                            size_t device_count)
{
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
            if ((start < image && !map_range(allocator, root, start, image, PTE_NORMAL_DATA)) ||
                !map_range(allocator, root, image, text_end, PTE_NORMAL_CODE) ||
                (text_end < rodata_end &&
                 !map_range(allocator, root, text_end, rodata_end, PTE_NORMAL_RODATA)))
                return 0;
            start = rodata_end;
            mapped_image = 1;
        }
        if (start < end && !map_range(allocator, root, start, end, PTE_NORMAL_DATA)) return 0;
    }
    if (!mapped_image) return 0;
    for (size_t i = 0; i < device_count; i++)
        if (!map_range(allocator, root, devices[i], devices[i] + BOAROS_PAGE_SIZE, PTE_DEVICE_DATA))
            return 0;

    /* Execution and the stack are already high. Install the protected
     * kernel map and drop the temporary identity map before entering EL0. */
    __asm__ volatile("dsb ishst\n\tmsr ttbr1_el1, %0\n\tmsr ttbr0_el1, %1\n\tisb\n\t"
                     "tlbi vmalle1\n\tdsb ish\n\tisb"
                     :: "r"(root), "r"(empty_user_root) : "memory");
    uint64_t control;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
    control |= (1U << 19) | (1U << 12) | (1U << 2) | 1U; /* WXN, I, C, M */
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(control) : "memory");
    kernel_root = root;
    return 1;
}

int aarch64_user_space_create(struct physical_page_allocator *allocator,
                              struct arch_mmu_user_space *space)
{
    if (!kernel_root || !allocator || !space || space->root_address) return 0;
    uint64_t root = allocate_table(allocator);
    if (!root) return 0;
    *space = (struct arch_mmu_user_space){allocator, root};
    return 1;
}

uint64_t arch_mmu_current_context(void)
{
    uint64_t root;
    __asm__ volatile("mrs %0, ttbr0_el1" : "=r"(root));
    return root & PTE_ADDRESS_MASK;
}

enum arch_mmu_status arch_mmu_switch_context(uint64_t root)
{
    if (!root || (root & ~PTE_ADDRESS_MASK) || root == kernel_root) return ARCH_MMU_STATUS_INVALID;
    KERNEL_IRQ_SCOPE(irq);
    if (root != arch_mmu_current_context()) {
        /* Both user roots use ASID 0. Keep the global TTBR1 translations. */
        __asm__ volatile("dsb ishst\n\tmsr ttbr0_el1, %0\n\tisb\n\t"
                         "tlbi aside1, xzr\n\tdsb ish\n\tisb" :: "r"(root) : "memory");
    }
    return ARCH_MMU_STATUS_OK;
}

static void invalidate_user_page(uint64_t address)
{
    uint64_t operand = address >> BOAROS_PAGE_SHIFT;
    __asm__ volatile("dsb ishst\n\ttlbi vae1, %0\n\tdsb ish\n\tisb" :: "r"(operand) : "memory");
}

static int valid_user_permissions(uint32_t permissions)
{
    if (!permissions) return 1;
    return (permissions & ARCH_MMU_READ) &&
        !(permissions & ~(ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE | ARCH_MMU_USER)) &&
        (permissions & (ARCH_MMU_WRITE | ARCH_MMU_EXECUTE)) != (ARCH_MMU_WRITE | ARCH_MMU_EXECUTE);
}

static uint64_t user_leaf(uint64_t physical, uint32_t permissions)
{
    if (!permissions) return physical | PTE_PROT_NONE;
    uint64_t attributes = PTE_NORMAL | PTE_USER | PTE_INNER_SHAREABLE |
        PTE_ACCESSED | PTE_NOT_GLOBAL | PTE_TABLE_PAGE | PTE_PXN;
    if (!(permissions & ARCH_MMU_WRITE)) attributes |= PTE_READ_ONLY;
    if (!(permissions & ARCH_MMU_EXECUTE)) attributes |= PTE_UXN;
    return physical | attributes;
}

static enum arch_mmu_status user_address_status(const struct arch_mmu_user_space *space,
                                                uint64_t address)
{
    if (!space || address < BOAROS_PAGE_SIZE || address >= AARCH64_USER_TOP)
        return ARCH_MMU_STATUS_INVALID;
    return space->root_address ? ARCH_MMU_STATUS_OK : ARCH_MMU_STATUS_STATE;
}

enum arch_mmu_status arch_mmu_user_map_owned_page(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t physical, uint32_t permissions)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if ((address & BOAROS_PAGE_MASK) || (physical & ~PTE_ADDRESS_MASK) ||
        !valid_user_permissions(permissions)) return ARCH_MMU_STATUS_INVALID;
    uint32_t order;
    if (physical_page_allocation_order(space->allocator, physical, &order) || order)
        return ARCH_MMU_STATUS_INVALID;

    uint64_t *leaves = table_address(space->root_address);
    uint64_t *publish = NULL;
    uint64_t fresh[2];
    unsigned allocated = 0;
    for (unsigned shift = LEVEL1_SHIFT; shift > BOAROS_PAGE_SHIFT; shift -= TABLE_BITS) {
        uint64_t *entry = &leaves[(address >> shift) & (TABLE_ENTRIES - 1U)];
        uint64_t descriptor = *entry;
        if (!descriptor) {
            uint64_t table = allocate_table(space->allocator);
            if (!table) {
                status = ARCH_MMU_STATUS_NO_MEMORY;
                goto failure;
            }
            fresh[allocated++] = table;
            descriptor = table | PTE_TABLE_PAGE;
            if (publish) *entry = descriptor;
            else publish = entry;
        }
        leaves = table_address(descriptor);
    }
    unsigned slot = (address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U);
    if (leaves[slot]) {
        status = ARCH_MMU_STATUS_CONFLICT;
        goto failure;
    }
    {
        KERNEL_IRQ_SCOPE(irq);
        leaves[slot] = user_leaf(physical, permissions);
        if (publish) {
            __asm__ volatile("dsb ishst" ::: "memory");
            *publish = fresh[0] | PTE_TABLE_PAGE;
        }
        if (arch_mmu_current_context() == space->root_address) invalidate_user_page(address);
    }
    return ARCH_MMU_STATUS_OK;

failure:
    while (allocated) release_page(space->allocator, fresh[--allocated]);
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

static uint64_t *lookup_user_slot(const struct arch_mmu_user_space *space, uint64_t address)
{
    uint64_t *table = table_address(space->root_address);
    for (unsigned shift = LEVEL1_SHIFT; shift > BOAROS_PAGE_SHIFT; shift -= TABLE_BITS) {
        uint64_t entry = table[(address >> shift) & (TABLE_ENTRIES - 1U)];
        if (!entry) return NULL;
        table = table_address(entry);
    }
    return &table[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
}

enum arch_mmu_status arch_mmu_user_leaf_snapshot(const struct arch_mmu_user_space *space,
    uint64_t address, struct kernel_mm_leaf *leaf)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!leaf) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address);
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t entry = *slot;
    uint32_t permissions = 0;
    if (entry & PTE_TABLE_PAGE) {
        permissions = ARCH_MMU_USER | ARCH_MMU_READ;
        if (!(entry & PTE_READ_ONLY)) permissions |= ARCH_MMU_WRITE;
        if (!(entry & PTE_UXN)) permissions |= ARCH_MMU_EXECUTE;
    }
    *leaf = (struct kernel_mm_leaf){
        .virtual_address = address & ~BOAROS_PAGE_MASK,
        .physical_address = entry & PTE_ADDRESS_MASK,
        .cookie = entry,
        .permissions = permissions,
    };
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_protect_resident_page(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t permissions)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if ((address & BOAROS_PAGE_MASK) || !valid_user_permissions(permissions))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address);
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t previous = *slot;
    uint64_t replacement = user_leaf(previous & PTE_ADDRESS_MASK, permissions);
    if (previous == replacement) return ARCH_MMU_STATUS_OK;

    KERNEL_IRQ_SCOPE(irq);
    int active = arch_mmu_current_context() == space->root_address;
    if (active && (previous & PTE_TABLE_PAGE)) {
        /* Break a live descriptor before installing its replacement. */
        *slot = 0;
        invalidate_user_page(address);
    }
    *slot = replacement;
    if (active) __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status aarch64_user_page_unmap(struct arch_mmu_user_space *space, uint64_t address)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (address & BOAROS_PAGE_MASK) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address);
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t previous = *slot;
    {
        KERNEL_IRQ_SCOPE(irq);
        *slot = 0;
        if (arch_mmu_current_context() == space->root_address) invalidate_user_page(address);
    }
    release_page(space->allocator, previous);
    return ARCH_MMU_STATUS_OK;
}

static void destroy_user_table(struct physical_page_allocator *allocator, uint64_t physical,
                               unsigned shift)
{
    const uint64_t *entries = table_address(physical);
    for (unsigned i = 0; i < TABLE_ENTRIES; i++) {
        if (!entries[i]) continue;
        if (shift == BOAROS_PAGE_SHIFT) release_page(allocator, entries[i]);
        else destroy_user_table(allocator, entries[i], shift - TABLE_BITS);
    }
    release_page(allocator, physical);
}

enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *space)
{
    if (!space) return ARCH_MMU_STATUS_INVALID;
    if (!space->root_address || arch_mmu_current_context() == space->root_address)
        return ARCH_MMU_STATUS_STATE;
    destroy_user_table(space->allocator, space->root_address, LEVEL1_SHIFT);
    *space = (struct arch_mmu_user_space){0};
    return ARCH_MMU_STATUS_OK;
}

void aarch64_user_sync_code(void *alias, size_t size)
{
    if (!size) return;
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uintptr_t line_bytes = UINT64_C(4) << ((ctr >> 16) & 15);
    uintptr_t start = (uintptr_t)alias;
    for (uintptr_t at = start & ~(line_bytes - 1); at < start + size; at += line_bytes)
        __asm__ volatile("dc cvau, %0" :: "r"(at) : "memory");
    /* The user fetch uses a different virtual address than the kernel alias. */
    __asm__ volatile("dsb ish\n\tic iallu\n\tdsb ish\n\tisb" ::: "memory");
}
