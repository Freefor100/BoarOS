#include <arch/aarch64/mmu.h>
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
#define PTE_COW (UINT64_C(1) << 56)
#define PTE_FILE (UINT64_C(1) << 57)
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
    if (!kernel_root || !user_space_empty(space)) return ARCH_MMU_STATUS_STATE;
    uint64_t root = allocate_table(allocator);
    if (!root) return ARCH_MMU_STATUS_NO_MEMORY;
    *space = (struct arch_mmu_user_space){
        .allocator = allocator, .root_address = root, .state = ARCH_MMU_USER_SPACE_LIVE,
    };
    return ARCH_MMU_STATUS_OK;
}

int aarch64_user_space_create(struct physical_page_allocator *allocator,
                              struct arch_mmu_user_space *space)
{
    return init_user_space(space, allocator) == ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_context(const struct arch_mmu_user_space *space, uint64_t *root)
{
    if (!space || !root) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(space)) return ARCH_MMU_STATUS_STATE;
    *root = space->root_address;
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

void aarch64_user_sync_translations(uint64_t address, uint64_t size)
{
    if (!size) return;
    if (size != UINT64_MAX && (address >= AARCH64_USER_TOP ||
        size > AARCH64_USER_TOP - address || ((address | size) & BOAROS_PAGE_MASK)))
        __builtin_trap();
    __asm__ volatile("dsb ishst" ::: "memory");
    if (size > 16 * BOAROS_PAGE_SIZE) {
        __asm__ volatile("tlbi aside1, xzr" ::: "memory");
    } else {
        for (uint64_t end = address + size; address < end; address += BOAROS_PAGE_SIZE) {
            uint64_t operand = address >> BOAROS_PAGE_SHIFT;
            __asm__ volatile("tlbi vae1, %0" :: "r"(operand) : "memory");
        }
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
}

static int valid_user_permissions(uint32_t permissions)
{
    if (!permissions) return 1;
    return (permissions & ARCH_MMU_READ) &&
        !(permissions & ~(ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE | ARCH_MMU_USER)) &&
        (permissions & (ARCH_MMU_WRITE | ARCH_MMU_EXECUTE)) != (ARCH_MMU_WRITE | ARCH_MMU_EXECUTE);
}

static int valid_leaf_flags(int flags)
{
    return !(flags & ~(KERNEL_MM_LEAF_COW | KERNEL_MM_LEAF_FILE)) &&
        (!(flags & KERNEL_MM_LEAF_FILE) || (flags & KERNEL_MM_LEAF_COW));
}

static uint64_t user_leaf(uint64_t physical, uint32_t permissions, int flags)
{
    uint64_t entry = physical;
    if (flags & KERNEL_MM_LEAF_COW) entry |= PTE_COW;
    if (flags & KERNEL_MM_LEAF_FILE) entry |= PTE_FILE;
    if (!permissions) return entry | PTE_PROT_NONE;
    uint64_t attributes = PTE_NORMAL | PTE_USER | PTE_INNER_SHAREABLE | PTE_ACCESSED |
        PTE_NOT_GLOBAL | PTE_TABLE_PAGE | PTE_PXN;
    if (!(permissions & ARCH_MMU_WRITE) || (flags & KERNEL_MM_LEAF_COW)) attributes |= PTE_READ_ONLY;
    if (!(permissions & ARCH_MMU_EXECUTE)) attributes |= PTE_UXN;
    return entry | attributes;
}

static uint32_t leaf_permissions(uint64_t entry)
{
    if (!(entry & PTE_TABLE_PAGE)) return 0;
    uint32_t permissions = ARCH_MMU_USER | ARCH_MMU_READ;
    if (!(entry & PTE_READ_ONLY)) permissions |= ARCH_MMU_WRITE;
    if (!(entry & PTE_UXN)) permissions |= ARCH_MMU_EXECUTE;
    return permissions;
}

static void account_leaf_change(struct arch_mmu_user_space *space,
                                uint64_t previous, uint64_t replacement)
{
    uint64_t changed = previous ^ replacement;
    if (!(changed & (PTE_TABLE_PAGE | PTE_PROT_NONE))) return;
    if (changed & PTE_TABLE_PAGE) {
        if (replacement & PTE_TABLE_PAGE) ++space->leaf_pages;
        else --space->leaf_pages;
    }
    if (changed & PTE_PROT_NONE) {
        if (replacement & PTE_PROT_NONE) ++space->protected_pages;
        else --space->protected_pages;
    }
    if (!previous) {
        uint32_t resident = space->leaf_pages + space->protected_pages;
        if (resident > space->peak_resident_pages) space->peak_resident_pages = resident;
    }
}

static void account_new_leaves(struct arch_mmu_user_space *space, uint32_t permissions, unsigned count)
{
    if (permissions) space->leaf_pages += count;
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
    uint64_t address, uint64_t entry,
    struct kernel_mm_leaf_preparation *prepared)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!prepared || (address & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;

    uint64_t *root = table_address(space->root_address);
    uint64_t *root_slot = &root[address >> LEVEL1_SHIFT];
    unsigned middle_index = (address >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U);
    unsigned leaf_index = (address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U);
    uint64_t middle_descriptor = *root_slot;
    uint64_t leaf_descriptor = middle_descriptor ? table_address(middle_descriptor)[middle_index] : 0;
    unsigned missing = (middle_descriptor ? 0U : 1U) | (leaf_descriptor ? 0U : 2U);
    prepared->table_mask = missing;
    if (((missing & 1U) && prepared->tables[0] == KERNEL_MM_NO_PAGE) ||
        ((missing & 2U) && prepared->tables[1] == KERNEL_MM_NO_PAGE))
        return ARCH_MMU_STATUS_NEED_TABLES;

    uint64_t middle_address = (missing & 1U) ? prepared->tables[0] : middle_descriptor & PTE_ADDRESS_MASK;
    uint64_t leaf_address = (missing & 2U) ? prepared->tables[1] : leaf_descriptor & PTE_ADDRESS_MASK;
    uint64_t physical = entry & PTE_ADDRESS_MASK;
    if (middle_address == leaf_address || middle_address == space->root_address ||
        leaf_address == space->root_address ||
        (entry && (physical == middle_address || physical == leaf_address ||
         physical == space->root_address || !physical_page_owned_order(space->allocator, physical, 0))) ||
        ((missing & 1U) && ((middle_address & ~PTE_ADDRESS_MASK) ||
          !physical_page_owned_order(space->allocator, middle_address, 0))) ||
        ((missing & 2U) && ((leaf_address & ~PTE_ADDRESS_MASK) ||
          !physical_page_owned_order(space->allocator, leaf_address, 0))))
        return ARCH_MMU_STATUS_INVALID;

    uint64_t *leaf_slot = &table_address(leaf_address)[leaf_index];
    if (*leaf_slot) return ARCH_MMU_STATUS_CONFLICT;
    /* Prepare each child before exposing its parent to the hardware walker. */
    *leaf_slot = entry;
    if (missing & 2U) {
        if (!(missing & 1U)) __asm__ volatile("dsb ishst" ::: "memory");
        table_address(middle_address)[middle_index] = leaf_address | PTE_TABLE_PAGE;
        prepared->tables[1] = KERNEL_MM_NO_PAGE;
    }
    if (missing & 1U) {
        __asm__ volatile("dsb ishst" ::: "memory");
        *root_slot = middle_address | PTE_TABLE_PAGE;
        prepared->tables[0] = KERNEL_MM_NO_PAGE;
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_map_prepared_page(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags,
    struct kernel_mm_leaf_preparation *prepared)
{
    if ((physical & ~PTE_ADDRESS_MASK) || !valid_user_permissions(permissions) ||
        !valid_leaf_flags(flags)) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = install_prepared_leaf(space, address,
        user_leaf(physical, permissions, flags), prepared);
    if (!status) account_new_leaves(space, permissions, 1);
    return status;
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
        if (arch_mmu_current_context() == space->root_address)
            aarch64_user_sync_translations(address, BOAROS_PAGE_SIZE);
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

static uint64_t *lookup_user_slot(const struct arch_mmu_user_space *space, uint64_t address,
                                  unsigned *missing)
{
    uint64_t first = table_address(space->root_address)[address >> LEVEL1_SHIFT];
    uint64_t second = first ? table_address(first)[(address >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)] : 0;
    if (missing) *missing = (first ? 0U : 1U) | (second ? 0U : 2U);
    return second ? &table_address(second)[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)] : NULL;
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
    const uint64_t *slot = lookup_user_slot(space, address, NULL);
    unsigned mask = 0;
    if (!slot) mask = UINT32_MAX >> (32 - count);
    else for (unsigned i = 0; i < count; ++i)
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

    uint64_t *slot = lookup_user_slot(space, address, NULL);
    if (!slot || (required_slot >= 0 && slot[required_slot])) return 0;
    uint64_t attributes = user_leaf(0, permissions, flags);
    unsigned installed = 0, count = 0;
    /* Publish the caller's initialized data before a walker can use it. */
    __asm__ volatile("dsb ishst" ::: "memory");
    for (unsigned bits = pages; bits; bits &= bits - 1) {
        unsigned index = __builtin_ctz(bits);
        uint64_t frame = *physical++;
        if (slot[index]) continue;
        if (frame & ~PTE_ADDRESS_MASK) __builtin_trap();
        __atomic_store_n(&slot[index], frame | attributes, __ATOMIC_RELAXED);
        installed |= 1U << index;
        ++count;
    }
    if (count) account_new_leaves(space, permissions, count);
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
    if (order || !missing_tables || (address & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    lookup_user_slot(space, address, missing_tables);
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
    if (order) return ARCH_MMU_STATUS_INVALID;
    return install_prepared_leaf(space, address, 0, prepared);
}

enum arch_mmu_status arch_mmu_user_move_leaf(struct arch_mmu_user_space *space, uint64_t from,
    uint64_t to, uint32_t order)
{
    if (order || from == to || ((from | to) & BOAROS_PAGE_MASK) || to < BOAROS_PAGE_SIZE ||
        to >= AARCH64_USER_TOP) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = user_address_status(space, from);
    if (status) return status;
    uint64_t *source = lookup_user_slot(space, from, NULL);
    if (!source || !*source) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t *target = lookup_user_slot(space, to, NULL);
    if (!target) return ARCH_MMU_STATUS_NEED_TABLES;
    if (*target) return ARCH_MMU_STATUS_CONFLICT;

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
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!leaf) return ARCH_MMU_STATUS_INVALID;
    uint64_t *entry_slot = lookup_user_slot(space, address, missing);
    if (!entry_slot || !*entry_slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t entry = *entry_slot;
    *leaf = (struct kernel_mm_leaf){
        .virtual_address = address & ~BOAROS_PAGE_MASK,
        .physical_address = entry & PTE_ADDRESS_MASK,
        .cookie = entry,
        .permissions = leaf_permissions(entry),
        .cow = !!(entry & PTE_COW),
        .file_backed = !!(entry & PTE_FILE),
    };
    if (slot) *slot = entry_slot;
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
        .physical_address = leaf.physical_address + (address & BOAROS_PAGE_MASK),
        .permissions = leaf.permissions,
    };
    return ARCH_MMU_STATUS_OK;
}

int arch_mmu_user_base_page(const struct arch_mmu_user_space *space,
    uint64_t address, uint32_t access, uint64_t *physical)
{
    if (user_address_status(space, address) || !physical || !access ||
        (access & ~(ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE))) return 0;
    const uint64_t *slot = lookup_user_slot(space, address, NULL);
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
    *physical = leaf.physical_address;
    *cow = leaf.cow;
    return ARCH_MMU_STATUS_OK;
}

static uint64_t cow_descriptor(uint64_t entry)
{
    /* Changing AP alone preserves the output address and memory attributes. */
    return (entry & PTE_TABLE_PAGE) ? entry | PTE_COW | PTE_READ_ONLY : entry | PTE_COW;
}

enum arch_mmu_status arch_mmu_user_mark_cow_page(struct arch_mmu_user_space *space, uint64_t address)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (address & BOAROS_PAGE_MASK) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address, NULL);
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (!(*slot & PTE_COW)) __atomic_store_n(slot, cow_descriptor(*slot), __ATOMIC_RELEASE);
    return ARCH_MMU_STATUS_OK;
}

static void replace_user_leaf(struct arch_mmu_user_space *space, uint64_t address,
                              uint64_t *slot, uint64_t replacement)
{
    KERNEL_IRQ_SCOPE(irq);
    int active = arch_mmu_current_context() == space->root_address;
    uint64_t previous = *slot;
    account_leaf_change(space, previous, replacement);
    if (active && (previous & PTE_TABLE_PAGE) && ((previous ^ replacement) & PTE_ADDRESS_MASK)) {
        /* Break a live descriptor before installing its replacement. */
        *slot = 0;
        aarch64_user_sync_translations(address, BOAROS_PAGE_SIZE);
        *slot = replacement;
        __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
    } else {
        __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
        if (active) aarch64_user_sync_translations(address, BOAROS_PAGE_SIZE);
    }
}

static int protect_user_leaf(struct arch_mmu_user_space *space, uint64_t *slot, uint32_t permissions)
{
    uint64_t previous = *slot;
    int flags = (previous & PTE_COW ? KERNEL_MM_LEAF_COW : 0) |
                (previous & PTE_FILE ? KERNEL_MM_LEAF_FILE : 0);
    uint64_t replacement = user_leaf(previous & PTE_ADDRESS_MASK, permissions, flags);
    if (previous == replacement) return 0;
    /* The frame and memory type stay fixed, including across PROT_NONE. */
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    account_leaf_change(space, previous, replacement);
    return 1;
}

enum arch_mmu_status arch_mmu_user_protect_resident_page(struct arch_mmu_user_space *space,
    uint64_t address, uint32_t permissions)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if ((address & BOAROS_PAGE_MASK) || !valid_user_permissions(permissions))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address, NULL);
    ++space->protect_visits;
    if (!slot || !*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    KERNEL_IRQ_SCOPE(irq);
    if (protect_user_leaf(space, slot, permissions) && arch_mmu_current_context() == space->root_address)
        aarch64_user_sync_translations(address, BOAROS_PAGE_SIZE);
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
    const uint64_t *slot = lookup_user_slot(space, address, NULL);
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
    if (!user_space_live(space) || !valid_user_permissions(permissions)) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = cow_slot_status(slot, cookie);
    if (status) return status;
    if (cookie & PTE_FILE) return ARCH_MMU_STATUS_CONFLICT;
    uint64_t replacement = user_leaf(cookie & PTE_ADDRESS_MASK, permissions, 0);
    __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    account_leaf_change(space, cookie, replacement);
    return ARCH_MMU_STATUS_OK;
}

static void replace_cow_slot(struct arch_mmu_user_space *space, uint64_t address,
    uint64_t *slot, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    struct kernel_mm_retirement *retired)
{
    replace_user_leaf(space, address, slot, user_leaf(replacement, permissions, 0));
    kernel_mm_retirement_add(retired, cookie & PTE_ADDRESS_MASK, 0);
}

enum arch_mmu_status arch_mmu_user_cow_replace_prepared_at(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *retired)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!retired || retired->count >= KERNEL_MM_RETIRE_CAPACITY || (address & BOAROS_PAGE_MASK) ||
        (replacement & ~PTE_ADDRESS_MASK) || replacement == (cookie & PTE_ADDRESS_MASK) ||
        !valid_user_permissions(permissions)) return ARCH_MMU_STATUS_INVALID;
    status = cow_slot_status(slot, cookie);
    if (status) return status;
    replace_cow_slot(space, address, slot, cookie, replacement, permissions, retired);
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_cow_commit(struct arch_mmu_user_space *space,
    uint64_t address, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    struct kernel_mm_retirement *retired)
{
    enum arch_mmu_status status = user_address_status(space, address);
    if (status) return status;
    if (!retired || (address & BOAROS_PAGE_MASK) || !valid_user_permissions(permissions))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot = lookup_user_slot(space, address, NULL);
    status = cow_slot_status(slot, cookie);
    if (status) return status;
    uint64_t physical = cookie & PTE_ADDRESS_MASK;
    if (replacement == KERNEL_MM_NO_PAGE) {
        uint32_t references;
        if (physical_page_reference_count(space->allocator, physical, &references))
            return ARCH_MMU_STATUS_STATE;
        if (references != 1 || (cookie & PTE_FILE)) return ARCH_MMU_STATUS_CONFLICT;
        replace_user_leaf(space, address, slot, user_leaf(physical, permissions, 0));
        return ARCH_MMU_STATUS_OK;
    }
    if (replacement == physical || (replacement & ~PTE_ADDRESS_MASK) ||
        retired->count >= KERNEL_MM_RETIRE_CAPACITY ||
        !physical_page_owned_order(space->allocator, replacement, 0)) return ARCH_MMU_STATUS_INVALID;

    replace_cow_slot(space, address, slot, cookie, replacement, permissions, retired);
    return ARCH_MMU_STATUS_OK;
}

static int user_table_empty(const uint64_t *entries)
{
    for (unsigned i = 0; i < TABLE_ENTRIES; ++i)
        if (entries[i]) return 0;
    return 1;
}

static uint64_t table_limit(uint64_t address, unsigned shift, uint64_t end)
{
    uint64_t next = ((address >> shift) + 1U) << shift;
    return next < end ? next : end;
}

static enum arch_mmu_status next_owned_leaf(const struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t end, uint64_t *address, uint64_t **slot)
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
        uint64_t leaf = table_address(middle)[(at >> LEVEL2_SHIFT) & (TABLE_ENTRIES - 1U)];
        uint64_t next = table_limit(at, LEVEL2_SHIFT, end);
        if (!leaf) {
            at = next;
            continue;
        }
        uint64_t *entry = &table_address(leaf)[(at >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
        for (; at < next; at += BOAROS_PAGE_SIZE, ++entry) {
            if (!*entry) continue;
            *address = at;
            *cursor = at + BOAROS_PAGE_SIZE;
            if (slot) *slot = entry;
            return ARCH_MMU_STATUS_OK;
        }
    }
    *cursor = end;
    return ARCH_MMU_STATUS_NOT_MAPPED;
}

enum arch_mmu_status arch_mmu_user_next_owned(struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t end, uint64_t *address)
{
    return next_owned_leaf(space, cursor, end, address, NULL);
}

enum arch_mmu_status arch_mmu_user_protect_batch(struct arch_mmu_user_space *space,
    uint64_t *cursor, uint64_t start, uint64_t end,
    uint32_t (*permissions)(void *, uint64_t), void *context)
{
    if (!cursor || *cursor < start || (start & BOAROS_PAGE_MASK) || !permissions)
        return ARCH_MMU_STATUS_INVALID;
    uint64_t address, *slot;
    enum arch_mmu_status status = next_owned_leaf(space, cursor, end, &address, &slot);
    if (status) return status;
    uint64_t limit = table_limit(address, LEVEL2_SHIFT, address + USER_LEAF_EDIT_BATCH * BOAROS_PAGE_SIZE);
    if (limit > end) limit = end;
    for (; address < limit; address += BOAROS_PAGE_SIZE, ++slot) {
        ++space->protect_visits;
        if (!*slot) continue;
        uint32_t access = permissions(context, address);
        if (!valid_user_permissions(access)) {
            *cursor = address;
            return ARCH_MMU_STATUS_INVALID;
        }
        protect_user_leaf(space, slot, access);
    }
    *cursor = address;
    return ARCH_MMU_STATUS_OK;
}

/* The child is unpublished. Populate each destination table in one walk. */
static uint64_t *fork_child_slot(struct arch_mmu_user_space *child, uint64_t address)
{
    uint64_t *slot = &table_address(child->root_address)[address >> LEVEL1_SHIFT];
    for (unsigned shift = LEVEL2_SHIFT;; shift -= TABLE_BITS) {
        if (!*slot) {
            uint64_t table = allocate_table(child->allocator);
            if (!table) return NULL;
            *slot = table | PTE_TABLE_PAGE;
        }
        slot = &table_address(*slot)[(address >> shift) & (TABLE_ENTRIES - 1U)];
        if (shift == BOAROS_PAGE_SHIFT) return slot;
    }
}

enum arch_mmu_status arch_mmu_user_space_fork_prepare(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *context)
{
    if (!user_space_live(parent)) return ARCH_MMU_STATUS_STATE;
    enum arch_mmu_status status = init_user_space(child, parent->allocator);
    if (status) return status;

    uint64_t cursor = 0, address;
    uint64_t *source;
    while (!(status = next_owned_leaf(parent, &cursor, AARCH64_USER_TOP, &address, &source))) {
        uint64_t end = table_limit(address, LEVEL2_SHIFT, AARCH64_USER_TOP);
        uint64_t *target = NULL;
        for (unsigned i = 0; address < end; address += BOAROS_PAGE_SIZE, ++i) {
            uint64_t entry = source[i];
            if (!entry) continue;
            int action = policy ? policy(context, address) : ARCH_MMU_FORK_PRIVATE;
            if (action == ARCH_MMU_FORK_SKIP) continue;
            if (action == ARCH_MMU_FORK_PRIVATE) entry = cow_descriptor(entry);
            else if (action != ARCH_MMU_FORK_SHARED) return ARCH_MMU_STATUS_STATE;

            if (!target) {
                uint64_t *slot = fork_child_slot(child, address);
                if (!slot) return ARCH_MMU_STATUS_NO_MEMORY;
                target = slot - i;
            }
            uint64_t physical = entry & PTE_ADDRESS_MASK;
            if (physical_page_acquire(child->allocator, physical)) return ARCH_MMU_STATUS_STATE;
            target[i] = entry;
            account_leaf_change(child, 0, entry);
            if (copy_pinned && (entry & PTE_COW)) {
                status = copy_pinned(context, address, physical, entry);
                if (status) return status;
            }
        }
        cursor = end;
    }
    return status == ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}

enum arch_mmu_status arch_mmu_user_space_fork_commit(struct arch_mmu_user_space *parent,
    struct arch_mmu_user_space *child, struct kernel_raw_rwlock *metadata,
    int (*policy)(void *, uint64_t), void *context, int *changed)
{
    if (!metadata || !changed || parent == child) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(parent) || !user_space_live(child) || parent->allocator != child->allocator)
        return ARCH_MMU_STATUS_STATE;

    uint64_t cursor = 0, address;
    uint64_t *source;
    enum arch_mmu_status status;
    while (!(status = next_owned_leaf(child, &cursor, AARCH64_USER_TOP, &address, &source))) {
        uint64_t end = table_limit(address, LEVEL2_SHIFT, address + USER_LEAF_EDIT_BATCH * BOAROS_PAGE_SIZE);
        uint64_t *target = NULL;
        KERNEL_RAW_WRITE_SCOPE(guard, metadata);
        for (unsigned i = 0; address < end; address += BOAROS_PAGE_SIZE, ++i) {
            uint64_t entry = source[i];
            if (!entry || (policy && policy(context, address) != ARCH_MMU_FORK_PRIVATE)) continue;
            if (!target) {
                uint64_t *slot = lookup_user_slot(parent, address, NULL);
                if (!slot) return ARCH_MMU_STATUS_STATE;
                target = slot - i;
            }
            if (!target[i]) return ARCH_MMU_STATUS_STATE;
            if ((target[i] & PTE_ADDRESS_MASK) != (entry & PTE_ADDRESS_MASK)) {
                /* An eager copy of a pinned page already has its own frame. */
                if (entry & PTE_COW) return ARCH_MMU_STATUS_STATE;
                continue;
            }
            if (!(target[i] & PTE_COW)) {
                __atomic_store_n(&target[i], cow_descriptor(target[i]), __ATOMIC_RELEASE);
                *changed = 1;
            }
        }
        cursor = end;
    }
    return status == ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}

enum arch_mmu_status arch_mmu_user_detach_range(struct arch_mmu_user_space *space,
    uint64_t start, uint64_t end, struct kernel_mm_detach_cursor *cursor,
    struct kernel_mm_retirement *retired, void (*before_detach)(void *, uint64_t, uint64_t), void *owner)
{
    if (!user_space_live(space) || !cursor || !retired || end < start ||
        end > AARCH64_USER_TOP || ((start | end) & BOAROS_PAGE_MASK))
        return ARCH_MMU_STATUS_INVALID;
    if (cursor->phase == 3 || start == end) return ARCH_MMU_STATUS_NOT_MAPPED;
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
        } else {
            uint64_t *leaves = table_address(*middle_slot);
            uint64_t *slot = &leaves[(address >> BOAROS_PAGE_SHIFT) & (TABLE_ENTRIES - 1U)];
            while (address < leaf_end && visits && retired->count <= KERNEL_MM_RETIRE_CAPACITY - 3) {
                uint64_t entry = *slot;
                if (entry && (!cursor->file_only || (entry & PTE_FILE))) {
                    uint64_t physical = entry & PTE_ADDRESS_MASK;
                    if (before_detach) before_detach(owner, address, physical);
                    account_leaf_change(space, entry, 0);
                    *slot = 0;
                    kernel_mm_retirement_add(retired, physical, 0);
                }
                address += BOAROS_PAGE_SIZE;
                ++slot;
                --visits;
            }
            if (address == leaf_end && user_table_empty(leaves)) {
                kernel_mm_retirement_add(retired, *middle_slot & PTE_ADDRESS_MASK, 1);
                *middle_slot = 0;
            }
        }
        if (address == middle_end && user_table_empty(middle)) {
            kernel_mm_retirement_add(retired, *root_slot & PTE_ADDRESS_MASK, 1);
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
        if (shift == BOAROS_PAGE_SHIFT) release_page(allocator, entries[i]);
        else destroy_user_table(allocator, entries[i], shift - TABLE_BITS);
    }
    release_page(allocator, physical);
}

enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *space)
{
    if (!space) return ARCH_MMU_STATUS_INVALID;
    if (!user_space_live(space) || arch_mmu_current_context() == space->root_address)
        return ARCH_MMU_STATUS_STATE;
    destroy_user_table(space->allocator, space->root_address, LEVEL1_SHIFT);
    *space = (struct arch_mmu_user_space){.state = ARCH_MMU_USER_SPACE_DESTROYED};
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
