#include <stdbool.h>
#include <arch/mmu.h>
#include <arch/context.h>
#include <arch/task.h>
#include <arch/loongarch/smp.h>
#include <platform/loongarch_virt.h>
#include <kernel/irq.h>
#include <string.h>
#define ENTRIES (BOAROS_PAGE_SIZE/8)
#define PTE_VALID UINT64_C(1)
#define PTE_DIRTY UINT64_C(2)
#define PTE_GLOBAL (UINT64_C(1)<<6)
#define PTE_HUGE (UINT64_C(1)<<6)
#define PTE_HUGE_GLOBAL (UINT64_C(1)<<12)
#define HUGE_ORDER 11U
#define HUGE_SIZE (UINT64_C(1)<<25)
#define PTE_PRESENT (UINT64_C(1)<<7)
#define PTE_WRITE (UINT64_C(1)<<8)
#define PTE_COW (UINT64_C(1)<<9)
#define PTE_NONE (UINT64_C(1)<<10)
#define PTE_FILE (UINT64_C(1)<<11) /* Software provenance below the physical frame number. */
#define PTE_NR (UINT64_C(1)<<61)
#define PTE_NX (UINT64_C(1)<<62)
#define PTE_ADDRESS UINT64_C(0x0000ffffffffc000)
extern void la_tlb_refill(void);
extern uint64_t la_paged_kernel_root[ENTRIES];
static unsigned direct_map_active;
void arch_mmu_sync_instructions(void) { __asm__ volatile("ibar 0" ::: "memory"); }
void arch_mmu_flush_address(uint64_t address)
{ __asm__ volatile("invtlb 0x5, $zero, %0" :: "r"(address) : "memory"); }
static void flush_kernel_address(uint64_t address)
{ __asm__ volatile("invtlb 0x6, $zero, %0" :: "r"(address) : "memory"); }
static void resident_peak(struct arch_mmu_user_space *space)
{
    uint64_t pages = (uint64_t)space->leaf_pages + space->protected_pages;
    if (space->peak_resident_pages < pages) space->peak_resident_pages = pages;
}

static void flush_all(void) { __asm__ volatile("invtlb 0, $zero, $zero" ::: "memory"); }
static void flush_user(void) { __asm__ volatile("invtlb 0x3, $zero, $zero" ::: "memory"); }
void arch_mmu_flush_all(void) { flush_all(); }
void la_mmu_flush_range(uint64_t address, uint64_t size)
{
    if (address >= ARCH_MMU_USER_LIMIT) {
        if (size == BOAROS_PAGE_SIZE) flush_kernel_address(address);
        else flush_all();
        return;
    }
    if (!size || size > 16 * BOAROS_PAGE_SIZE || size > ARCH_MMU_USER_LIMIT - address) {
        flush_user();
        return;
    }
    /* A LoongArch translation covers an even/odd pair of base pages. */
    uint64_t end = address + size;
    for (address &= ~(2 * BOAROS_PAGE_SIZE - 1); address < end;
         address += 2 * BOAROS_PAGE_SIZE)
        arch_mmu_flush_address(address);
}
void arch_mmu_sync_user(uint32_t targets, uint64_t address, uint64_t size,
    int instructions)
{
#if BOAROS_MAX_CPUS > 1
    la_smp_sync_user(targets,address,size,instructions);
#else
    if (targets & ~UINT32_C(1)) la_virt_fatal("unsupported MM CPU target");
    la_mmu_flush_range(address, size);
    if (instructions) arch_mmu_sync_instructions();
#endif
}
uint64_t arch_mmu_current_context(void)
{ uint64_t v; __asm__ volatile("csrrd %0, 0x19" : "=r"(v)); return v; }
enum arch_mmu_status arch_mmu_switch_context(uint64_t root)
{
    if (root & BOAROS_PAGE_MASK || root > PTE_ADDRESS) return ARCH_MMU_STATUS_INVALID;
    if (root == arch_mmu_current_context()) return ARCH_MMU_STATUS_OK;
    /* PGDH is shared. Keep the global kernel RAM/MMIO translations when a
     * process changes its low-half page-table root. */
    __asm__ volatile("dbar 0\ncsrwr %0, 0x19\ninvtlb 0x3, $zero, $zero"
        : "+r"(root) :: "memory");
    return ARCH_MMU_STATUS_OK;
}
void la_mmu_initialize(void)
{
    /* 16 KiB 页、每级 11 位索引：页内/叶/中间/根位移为 14/25/36。 */
    uint64_t low=LA_PWCL, high=LA_PWCH, page=14;
    uint64_t entry=(uintptr_t)la_tlb_refill-LA_DIRECT_BASE;
    __asm__ volatile("csrwr %0, 0x1c\ncsrwr %1, 0x1d\ncsrwr %2, 0x88\ncsrwr %3, 0x1e"
        : "+r"(low), "+r"(high), "+r"(entry), "+r"(page) :: "memory");
    arch_mmu_switch_context(0);
}

static inline uint64_t *boot_direct_table(uint64_t physical)
{ return (void *)(uintptr_t)(LA_BOOT_CACHED_BASE + physical); }

static enum arch_mmu_status boot_allocate_table(
    struct physical_page_allocator *allocator, uint64_t *physical)
{
    enum physical_page_status status = physical_page_allocate(allocator, physical);
    if (status == PHYSICAL_PAGE_STATUS_EMPTY) return ARCH_MMU_STATUS_NO_MEMORY;
    if (status || !*physical) return ARCH_MMU_STATUS_STATE;
    memset(boot_direct_table(*physical), 0, BOAROS_PAGE_SIZE);
    return ARCH_MMU_STATUS_OK;
}

static enum arch_mmu_status boot_paged_map(struct physical_page_allocator *allocator,
    uint64_t window, uint64_t first, uint64_t end, uint64_t attrs)
{
    while (first < end) {
        uint64_t va = window + first;
        uint64_t *root = &la_paged_kernel_root[(va >> 36U) & (ENTRIES - 1U)];
        if (!*root) {
            enum arch_mmu_status status = boot_allocate_table(allocator, root);
            if (status) return status;
        }
        uint64_t *directory = boot_direct_table(*root);
        uint64_t *parent = &directory[(va >> 25U) & (ENTRIES - 1U)];
        if (!*parent && !(first & (HUGE_SIZE - 1U)) && end - first >= HUGE_SIZE) {
            *parent = first | (attrs & ~PTE_GLOBAL) | PTE_HUGE | PTE_HUGE_GLOBAL;
            first += HUGE_SIZE;
            continue;
        }
        if (*parent & PTE_HUGE) return ARCH_MMU_STATUS_CONFLICT;
        if (!*parent) {
            enum arch_mmu_status status = boot_allocate_table(allocator, parent);
            if (status) return status;
        }
        uint64_t *leaves = boot_direct_table(*parent);
        unsigned slot = (va >> BOAROS_PAGE_SHIFT) & (ENTRIES - 1U);
        do {
            if (leaves[slot]) return ARCH_MMU_STATUS_CONFLICT;
            leaves[slot++] = first | attrs;
            first += BOAROS_PAGE_SIZE;
        } while (slot < ENTRIES && first < end);
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status la_mmu_direct_map_initialize(
    struct physical_page_allocator *allocator, const struct boot_memory_layout *layout)
{
    /* Fixed virt apertures used by the interrupt controller, RTC, GED, UART
     * and PCI host. Only cached RAM uses the RAM window. */
    static const uint64_t devices[][2] = {
        {0x10000000, 0x10100000}, {0x1fe00000, 0x1fe04000},
        {0x20000000, 0x28000000}, {0x40000000, 0x80000000},
    };
    const uint64_t writable = PTE_PRESENT | PTE_VALID | PTE_DIRTY | PTE_WRITE | PTE_NX | PTE_GLOBAL;
    for (unsigned i = 0; i < layout->usable_count; i++) {
        const struct dtb_memory_range *range = &layout->usable[i];
        if ((range->base | range->size) & BOAROS_PAGE_MASK ||
            range->base >= LA_DIRECT_SIZE || range->size > LA_DIRECT_SIZE - range->base)
            return ARCH_MMU_STATUS_INVALID;
        uint64_t end = range->base + range->size;
        for (unsigned j = 0; j < sizeof(devices) / sizeof(devices[0]); j++)
            if (range->base < devices[j][1] && devices[j][0] < end)
                return ARCH_MMU_STATUS_CONFLICT;
        /* The BSP is already executing in the shared low 32 MiB leaf. */
        uint64_t first = range->base < LA_BOOT_DIRECT_LIMIT ? LA_BOOT_DIRECT_LIMIT : range->base;
        enum arch_mmu_status status = boot_paged_map(allocator, LA_DIRECT_BASE, first, end,
                                                    writable | 0x10);
        if (status) return status;
    }
    for (unsigned i = 0; i < sizeof(devices) / sizeof(devices[0]); i++) {
        enum arch_mmu_status status = boot_paged_map(allocator, LA_UNCACHED_BASE,
            devices[i][0], devices[i][1], writable);
        if (status) return status;
    }
    __asm__ volatile("dbar 0" ::: "memory");
    flush_all();
    la_virt_use_kernel_mapping();
    __asm__ volatile("csrwr $zero, 0x180\n\t"
                     "csrwr $zero, 0x181\n\t"
                     "csrwr $zero, 0x182\n\t"
                     "csrwr $zero, 0x183" ::: "memory");
    flush_all();
    __atomic_store_n(&direct_map_active, 1, __ATOMIC_RELEASE);
    return ARCH_MMU_STATUS_OK;
}

int arch_mmu_secret_page_supported(void)
{ return __atomic_load_n(&direct_map_active, __ATOMIC_ACQUIRE) != 0; }

#define DIRECT_PAGE_ATTRS (PTE_PRESENT | PTE_VALID | PTE_DIRTY | PTE_WRITE | PTE_GLOBAL | 0x10)
/* Two software-only bits in each of the first six leaves hold the live
 * exclusion count. The following leaf distinguishes a split from a boot table. */
#define DIRECT_COUNT_BITS (PTE_COW | PTE_FILE)
#define DIRECT_SPLIT_SLOT 6U
#define DIRECT_SPLIT_TAG PTE_FILE
_Static_assert(ENTRIES < (1U << (2U * DIRECT_SPLIT_SLOT)), "direct-map exclusion count");
static struct kernel_raw_lock secret_direct_map_lock = {
    .rank = KERNEL_RAW_RANK_MM, .initialized = KERNEL_RAW_INITIALIZED,
};
/* LDDIR consumes the physical directory address, leaving no software marker
 * in a published non-leaf. Track incomplete demotions with the lock instead. */
static unsigned direct_splits_pending;

static unsigned direct_excluded_count(const uint64_t *leaves)
{
    unsigned count = 0;
    for (unsigned i = 0; i < DIRECT_SPLIT_SLOT; i++) {
        uint64_t bits = leaves[i];
        unsigned digits = (bits & PTE_COW ? 1U : 0U) | (bits & PTE_FILE ? 2U : 0U);
        count |= digits << (i * 2U);
    }
    return count;
}

static void direct_set_excluded_count(uint64_t *leaves, unsigned count)
{
    for (unsigned i = 0; i < DIRECT_SPLIT_SLOT; i++, count >>= 2U) {
        uint64_t bits = (count & 1U ? PTE_COW : 0U) | (count & 2U ? PTE_FILE : 0U);
        uint64_t old = leaves[i];
        if ((old & DIRECT_COUNT_BITS) != bits)
            __atomic_store_n(&leaves[i], (old & ~DIRECT_COUNT_BITS) | bits, __ATOMIC_RELAXED);
    }
}

static void direct_map_sync(uint64_t address, uint64_t size)
{
    __asm__ volatile("dbar 0" ::: "memory");
#if BOAROS_MAX_CPUS > 1
    la_smp_sync_kernel(address, size);
#else
    la_mmu_flush_range(address, size);
#endif
}

static enum arch_mmu_status change_secret_direct_leaf(
    struct physical_page_allocator *allocator, uint64_t physical, int protect)
{
    if (!arch_mmu_secret_page_supported()) return ARCH_MMU_STATUS_STATE;
    if (!allocator || (physical & BOAROS_PAGE_MASK) || physical >= LA_DIRECT_SIZE)
        return ARCH_MMU_STATUS_INVALID;
    uint64_t va = LA_DIRECT_BASE + physical;
    uint64_t root = la_paged_kernel_root[(va >> 36U) & (ENTRIES - 1U)];
    if (!root) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t *parent = (uint64_t *)la_virt_page_access(root) + ((va >> 25U) & (ENTRIES - 1U));
    unsigned index = (va >> BOAROS_PAGE_SHIFT) & (ENTRIES - 1U);
    uint64_t candidate = 0, retired = 0;
    enum arch_mmu_status status = ARCH_MMU_STATUS_OK;

    for (;;) {
        int prepare = 0, changed_levels = 0, full_fence = 0;
        uint64_t original = 0;
        uintptr_t irq = arch_interrupt_save();
        {
            KERNEL_RAW_SCOPE(guard, &secret_direct_map_lock);
            uint64_t entry = *parent;
            if (!entry) status = ARCH_MMU_STATUS_NOT_MAPPED;
            else if (entry & PTE_HUGE) {
                uint64_t base = physical & ~(HUGE_SIZE - 1U);
                if (!protect || (entry & ~PTE_NX) !=
                    (base | DIRECT_PAGE_ATTRS | PTE_HUGE | PTE_HUGE_GLOBAL))
                    status = ARCH_MMU_STATUS_CONFLICT;
                else if (!candidate) {
                    original = (entry & ~(PTE_HUGE | PTE_HUGE_GLOBAL)) | PTE_GLOBAL;
                    prepare = 1;
                } else {
                    ++direct_splits_pending;
                    changed_levels = 1;
                    __atomic_store_n(parent, candidate, __ATOMIC_RELEASE);
                    candidate = 0;
                }
            } else {
                uint64_t *leaves = la_virt_page_access(entry);
                uint64_t *slot = &leaves[index];
                int split = (leaves[DIRECT_SPLIT_SLOT] & DIRECT_SPLIT_TAG) != 0;
                uint64_t software = split && index < DIRECT_SPLIT_SLOT ? DIRECT_COUNT_BITS :
                    split && index == DIRECT_SPLIT_SLOT ? DIRECT_SPLIT_TAG : 0;
                uint64_t bits = *slot;
                uint64_t expected = physical | DIRECT_PAGE_ATTRS;
                if (!protect)
                    expected = (expected & ~(PTE_PRESENT | PTE_VALID)) | PTE_NONE;
                uint64_t mask = ~(PTE_NX | software);
                if ((bits & mask) != (expected & mask)) status = ARCH_MMU_STATUS_CONFLICT;
                else if (!split) {
                    __atomic_store_n(slot,bits ^ (PTE_PRESENT | PTE_VALID | PTE_NONE),__ATOMIC_RELEASE);
                } else {
                    unsigned count = direct_excluded_count(leaves);
                    if (!protect && count == 1) {
                        uint64_t base = physical & ~(HUGE_SIZE - 1U);
                        ++direct_splits_pending;
                        changed_levels = 1;
                        retired = entry;
                        __atomic_store_n(parent,base | DIRECT_PAGE_ATTRS | PTE_HUGE |
                            PTE_HUGE_GLOBAL | (bits & PTE_NX),__ATOMIC_RELEASE);
                    } else {
                        uint64_t change = (PTE_PRESENT | PTE_VALID | PTE_NONE) & ~software;
                        __atomic_store_n(slot,bits ^ change,__ATOMIC_RELEASE);
                        direct_set_excluded_count(leaves,protect ? count + 1 : count - 1);
                    }
                }
            }
            full_fence = direct_splits_pending != 0;
        }
        if (!status && !prepare) {
            direct_map_sync(va, full_fence ? UINT64_MAX : BOAROS_PAGE_SIZE);
            if (changed_levels) {
                KERNEL_RAW_SCOPE(guard, &secret_direct_map_lock);
                --direct_splits_pending;
            }
        }
        arch_interrupt_restore(irq);
        if (!prepare) break;

        /* Prepare outside the lock, then compete for the still-large leaf. */
        enum physical_page_status page_status = physical_page_allocate(allocator, &candidate);
        if (page_status == PHYSICAL_PAGE_STATUS_EMPTY) return ARCH_MMU_STATUS_NO_MEMORY;
        if (page_status) return ARCH_MMU_STATUS_STATE;
        uint64_t *leaves = la_virt_page_access(candidate);
        for (unsigned i = 0; i < ENTRIES; i++)
            leaves[i] = original + (uint64_t)i * BOAROS_PAGE_SIZE;
        leaves[index] ^= PTE_PRESENT | PTE_VALID | PTE_NONE;
        leaves[DIRECT_SPLIT_SLOT] |= DIRECT_SPLIT_TAG;
        direct_set_excluded_count(leaves,1);
    }
    if (candidate && physical_page_release(allocator,candidate)) __builtin_trap();
    if (retired && physical_page_release(allocator,retired)) __builtin_trap();
    return status;
}

enum arch_mmu_status arch_mmu_secret_page_protect(
    struct physical_page_allocator *allocator, uint64_t physical)
{ return change_secret_direct_leaf(allocator, physical, 1); }

enum arch_mmu_status arch_mmu_secret_page_restore(
    struct physical_page_allocator *allocator, uint64_t physical)
{ return change_secret_direct_leaf(allocator, physical, 0); }

static struct arch_mmu_user_space kernel_window;
int arch_mmu_kernel_window_active(void) { return kernel_window.root_address!=0; }
static __attribute__((always_inline)) inline uint64_t *table(
    const struct arch_mmu_user_space *s, uint64_t address)
{
    if (!address || (address&BOAROS_PAGE_MASK)) la_virt_fatal("page table owner");
    /* The parent entry holds the table owner. For the virt allocator, the
     * bound access callback is just the fixed direct-map translation. */
    if (s->allocator->access == la_virt_page_access)
        return la_virt_direct_page(address);
    void *p;
    if (physical_page_map_owned(s->allocator,address,&p)!=PHYSICAL_PAGE_STATUS_OK)
        la_virt_fatal("page table owner");
    return p;
}
static int live(const struct arch_mmu_user_space *s)
{ return s && s->state==ARCH_MMU_USER_SPACE_LIVE && s->allocator && s->root_entries && s->table_pages; }
static enum arch_mmu_status allocate_table(struct arch_mmu_user_space *s,
    uint64_t *address, uint64_t **entries)
{
    if (physical_page_allocate(s->allocator,address)!=PHYSICAL_PAGE_STATUS_OK) return ARCH_MMU_STATUS_NO_MEMORY;
    uint64_t *words = table(s, *address);
    memset(words, 0, BOAROS_PAGE_SIZE);
    if (entries) *entries = words;
    s->table_pages++;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status la_mmu_kernel_window_initialize(struct physical_page_allocator *a)
{
    if(!a)return ARCH_MMU_STATUS_INVALID;
    if(kernel_window.root_address)return ARCH_MMU_STATUS_STATE;
    struct arch_mmu_user_space candidate = {
        .allocator = a, .state = ARCH_MMU_USER_SPACE_LIVE, .table_pages = 1,
        .root_address = (uintptr_t)la_paged_kernel_root - LA_DIRECT_BASE,
        .root_entries = la_paged_kernel_root,
    };
    uint64_t middle=0;
    uint64_t *middle_entries;
    enum arch_mmu_status status=allocate_table(&candidate,&middle,&middle_entries);
    if(status==ARCH_MMU_STATUS_OK) {
        for(uint64_t offset=0;offset<ARCH_KERNEL_STACK_WINDOW_SIZE;offset+=UINT64_C(1)<<25) {
            uint64_t child;
            status=allocate_table(&candidate,&child,NULL);
            if(status!=ARCH_MMU_STATUS_OK)break;
            middle_entries[((ARCH_KERNEL_STACK_WINDOW_BASE+offset)>>25)&(ENTRIES-1)]=child;
        }
    }
    if(status!=ARCH_MMU_STATUS_OK) {
        if(middle) {
            uint64_t *entries=table(&candidate,middle);
            for(unsigned i=0;i<ENTRIES;i++)if(entries[i])
                (void)physical_page_release(a,entries[i]);
            (void)physical_page_release(a,middle);
        }
        return status;
    }
    /* 骨架属于永久 boot owner；叶只借用任务栈页，不转移物理页引用。 */
    candidate.root_entries[(ARCH_KERNEL_STACK_WINDOW_BASE>>36)&(ENTRIES-1)] = middle;
    kernel_window=candidate;
    __asm__ volatile("dbar 0" ::: "memory");
    flush_all();return ARCH_MMU_STATUS_OK;
}
static enum arch_mmu_status kernel_slot(struct physical_page_allocator *a,uint64_t v,uint64_t **slot)
{
    if(!kernel_window.root_address || a!=kernel_window.allocator)return ARCH_MMU_STATUS_STATE;
    if(v<ARCH_KERNEL_STACK_WINDOW_BASE || v-ARCH_KERNEL_STACK_WINDOW_BASE>=ARCH_KERNEL_STACK_WINDOW_SIZE ||
       (v&BOAROS_PAGE_MASK) || (v-ARCH_KERNEL_STACK_WINDOW_BASE)%ARCH_KERNEL_STACK_SLOT_SIZE<BOAROS_PAGE_SIZE)
        return ARCH_MMU_STATUS_INVALID;
    uint64_t root=kernel_window.root_entries[(v>>36)&(ENTRIES-1)];
    uint64_t leaf=table(&kernel_window,root)[(v>>25)&(ENTRIES-1)];
    *slot=&table(&kernel_window,leaf)[(v>>14)&(ENTRIES-1)];return ARCH_MMU_STATUS_OK;
}
#if BOAROS_MAX_CPUS > 1
void la_mmu_secondary_initialize(void)
{
    la_mmu_initialize();
    uint64_t root=kernel_window.root_address;
    if(!root)la_virt_fatal("secondary kernel page tables");
    __asm__ volatile("csrwr %0,0x1a" : "+r"(root) :: "memory");
    flush_all();
}
#endif
enum arch_mmu_status arch_mmu_kernel_window_map(struct physical_page_allocator *a,uint64_t v,uint64_t p)
{
    uint64_t *slot;void *bytes;
    enum arch_mmu_status status=kernel_slot(a,v,&slot);
    if(status!=ARCH_MMU_STATUS_OK)return status;
    if((p&BOAROS_PAGE_MASK) || p>PTE_ADDRESS || physical_page_map_owned(a,p,&bytes)!=PHYSICAL_PAGE_STATUS_OK)return ARCH_MMU_STATUS_INVALID;
    if(*slot)return ARCH_MMU_STATUS_CONFLICT;
    *slot=p|PTE_PRESENT|PTE_VALID|PTE_DIRTY|PTE_WRITE|PTE_NX|0x10;
    __asm__ volatile("dbar 0":::"memory");
#if BOAROS_MAX_CPUS > 1
    la_smp_sync_kernel(v,BOAROS_PAGE_SIZE);
#else
    arch_mmu_flush_address(v);
#endif
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_kernel_window_unmap(struct physical_page_allocator *a,uint64_t v)
{
    uint64_t *slot;
    enum arch_mmu_status status=kernel_slot(a,v,&slot);
    if(status!=ARCH_MMU_STATUS_OK)return status;
    *slot=0;
    __asm__ volatile("dbar 0":::"memory");
#if BOAROS_MAX_CPUS > 1
    la_smp_sync_kernel(v,BOAROS_PAGE_SIZE);
#else
    arch_mmu_flush_address(v);
#endif
    return ARCH_MMU_STATUS_OK;
}
static uint64_t encode(uint64_t physical, uint32_t permissions, int flags)
{
    uint64_t pte=physical|PTE_PRESENT|0x1c;
    int cow = (flags & KERNEL_MM_LEAF_COW) != 0;
    /* PROT_NONE 只撤硬件权限，不能丢掉后续恢复 RW 所需的 COW owner。 */
    if (cow) pte|=PTE_COW;
    if (flags & KERNEL_MM_LEAF_FILE) pte |= PTE_FILE;
    if (!permissions) return pte|PTE_NONE;
    pte|=PTE_VALID;
    /* Linux LA 对非 NONE 用户页使用可读 PTE；冷页仍按请求 VMA 权限 fault。 */
    if (!(permissions&ARCH_MMU_EXECUTE)) pte|=PTE_NX;
    if (permissions&ARCH_MMU_WRITE) pte|=PTE_WRITE;
    if (!cow && (permissions&ARCH_MMU_WRITE)) pte|=PTE_DIRTY;
    return pte;
}
static unsigned pte_flags(uint64_t pte)
{
    return ((pte & PTE_COW) ? KERNEL_MM_LEAF_COW : 0) |
        ((pte & PTE_FILE) ? KERNEL_MM_LEAF_FILE : 0);
}
static int supported_order(uint32_t order) { return !order || order == HUGE_ORDER; }
static uint64_t leaf_size(uint32_t order) { return (uint64_t)BOAROS_PAGE_SIZE << order; }
static int directory_entry(uint64_t entry)
{ return entry && !(entry & ~PTE_ADDRESS); }
static uint32_t leaf_permissions(uint64_t entry)
{
    if (entry & PTE_NONE) return 0;
    uint32_t permissions = ARCH_MMU_USER;
    if (!(entry & PTE_NR)) permissions |= ARCH_MMU_READ;
    if ((entry & PTE_DIRTY) && !(entry & PTE_COW)) permissions |= ARCH_MMU_WRITE;
    if (!(entry & PTE_NX)) permissions |= ARCH_MMU_EXECUTE;
    return permissions;
}
static enum arch_mmu_status walk_order(struct arch_mmu_user_space *s, uint64_t v,
    uint32_t order, int create, uint64_t **slot)
{
    if (!live(s) || v >= ARCH_MMU_USER_LIMIT || !supported_order(order))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *current = s->root_entries;
    unsigned stop = order ? 1 : 0;
    for (unsigned level = 2; level > stop; level--) {
        unsigned index = (v >> (14 + level * 11)) & (ENTRIES - 1);
        if (!current[index]) {
            if (!create) return ARCH_MMU_STATUS_NOT_MAPPED;
            uint64_t physical;
            enum arch_mmu_status status = allocate_table(s, &physical, NULL);
            if (status) return status;
            __atomic_store_n(&current[index], physical, __ATOMIC_RELEASE);
        }
        if (!directory_entry(current[index]))
            return level == 1 && (current[index] & PTE_HUGE) ?
                ARCH_MMU_STATUS_CONFLICT : ARCH_MMU_STATUS_STATE;
        current = table(s, current[index]);
    }
    *slot = &current[(v >> (14 + stop * 11)) & (ENTRIES - 1)];
    if (order && **slot && !(**slot & PTE_HUGE)) return ARCH_MMU_STATUS_CONFLICT;
    return ARCH_MMU_STATUS_OK;
}
static enum arch_mmu_status walk(struct arch_mmu_user_space *s, uint64_t v,
    int create, uint64_t **slot)
{ return walk_order(s, v, 0, create, slot); }
static enum arch_mmu_status walk_leaf(const struct arch_mmu_user_space *s,
    uint64_t v, uint64_t **slot, uint32_t *order)
{
    if (!live(s) || v >= ARCH_MMU_USER_LIMIT) return ARCH_MMU_STATUS_INVALID;
    uint64_t *current = s->root_entries;
    for (unsigned level = 2;; level--) {
        uint64_t *entry = &current[(v >> (14 + level * 11)) & (ENTRIES - 1)];
        if (!*entry) { *slot=entry;*order=level*HUGE_ORDER;return ARCH_MMU_STATUS_NOT_MAPPED; }
        if (!level || (level == 1 && (*entry & PTE_HUGE))) {
            uint32_t found_order = level ? HUGE_ORDER : 0;
            if (!(*entry & PTE_PRESENT) || (!level && (*entry & PTE_HUGE)) ||
                ((*entry & PTE_ADDRESS) & (leaf_size(found_order) - 1)))
                return ARCH_MMU_STATUS_STATE;
            *slot = entry; *order = found_order; return ARCH_MMU_STATUS_OK;
        }
        if (!directory_entry(*entry)) return ARCH_MMU_STATUS_STATE;
        current = table(s, *entry);
    }
}
static inline uint64_t *walk_base_slot(const struct arch_mmu_user_space *s, uint64_t address)
{
    if (__builtin_expect(!s, 0)) return NULL;
    if (__builtin_expect(((s->state != ARCH_MMU_USER_SPACE_LIVE) |
                          (address >= ARCH_MMU_USER_LIMIT) |
                          (s->root_entries == NULL) |
                          (s->allocator == NULL) |
                          (s->table_pages == 0U)) != 0, 0))
        return NULL;
    if (__builtin_expect(s->allocator->access == la_virt_page_access, 1)) {
        uint64_t e2 = s->root_entries[(address >> 36U) & (ENTRIES - 1U)];
        if (__builtin_expect(((e2 == 0U) | ((e2 & ~PTE_ADDRESS) != 0U)) != 0, 0)) return NULL;
        uint64_t *l1 = la_virt_direct_page(e2);
        uint64_t e1 = l1[(address >> 25U) & (ENTRIES - 1U)];
        if (__builtin_expect(((e1 == 0U) | ((e1 & ~PTE_ADDRESS) != 0U)) != 0, 0)) return NULL;
        uint64_t *l0 = la_virt_direct_page(e1);
        return &l0[(address >> 14U) & (ENTRIES - 1U)];
    }
    uint64_t *slot;
    uint32_t order;
    if (walk_leaf(s, address, &slot, &order) || order) return NULL;
    return slot;
}
int arch_mmu_user_base_page(const struct arch_mmu_user_space *s,uint64_t address,
    uint32_t access,uint64_t *physical)
{
    uint64_t *slot = walk_base_slot(s, address);
    if (__builtin_expect(!slot, 0)) return 0;
    uint64_t entry = *slot;
    uint64_t required = PTE_PRESENT | ((access & ARCH_MMU_WRITE) ? PTE_DIRTY : 0U);
    uint64_t rejected = PTE_HUGE | PTE_NONE |
        ((access & ARCH_MMU_READ) ? PTE_NR : 0U) |
        ((access & ARCH_MMU_WRITE) ? PTE_COW : 0U) |
        ((access & ARCH_MMU_EXECUTE) ? PTE_NX : 0U);
    if (__builtin_expect((((entry & (required | rejected)) != required) |
                          ((access & ~(ARCH_MMU_USER | ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE)) != 0U)) != 0, 0))
        return 0;
    *physical = entry & PTE_ADDRESS;
    return 1;
}

unsigned la_mmu_accessible_base_pages(const struct arch_mmu_user_space *s, uint64_t first,
    unsigned count, uint32_t access, uint64_t *physical)
{
    uint64_t required = PTE_PRESENT | PTE_VALID;
    uint64_t rejected = PTE_NONE | PTE_HUGE;
    if (access == ARCH_MMU_WRITE) {
        required |= PTE_DIRTY | PTE_WRITE;
        rejected |= PTE_COW | PTE_FILE;
    } else rejected |= PTE_NR;
    unsigned ready = 0;
    while (ready < count) {
        uint64_t address = first + (uint64_t)ready * BOAROS_PAGE_SIZE;
        uint64_t *slot = walk_base_slot(s, address);
        if (!slot) break;
        unsigned end = ready + ENTRIES - ((address >> BOAROS_PAGE_SHIFT) & (ENTRIES - 1));
        if (end > count) end = count;
        for (; ready < end; ready++, slot++) {
            uint64_t entry = *slot;
            if ((entry & (required | rejected)) != required) return ready;
            physical[ready] = entry & PTE_ADDRESS;
        }
    }
    return ready;
}
enum arch_mmu_status arch_mmu_user_leaf_probe_slot(const struct arch_mmu_user_space *s,
    uint64_t v, struct kernel_mm_leaf *out, unsigned *missing_tables, uint64_t **base_slot)
{
    if (base_slot) *base_slot = NULL;
    if (!out) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot; uint32_t order;
    enum arch_mmu_status status = walk_leaf(s, v, &slot, &order);
    if (missing_tables) {
        if (status==ARCH_MMU_STATUS_NOT_MAPPED)
            *missing_tables=order==2*HUGE_ORDER ? 3 : order==HUGE_ORDER ? 2 : 0;
        else if (status==ARCH_MMU_STATUS_OK) *missing_tables=0;
    }
    if (base_slot && (status == ARCH_MMU_STATUS_OK || status == ARCH_MMU_STATUS_NOT_MAPPED)
        && !order) *base_slot = slot;
    if (status) return status;
    uint64_t entry = *slot;
    *out = (struct kernel_mm_leaf){
        .virtual_address = v & ~(leaf_size(order) - 1),
        .physical_address = entry & PTE_ADDRESS, .cookie = entry,
        .permissions = leaf_permissions(entry), .order = order,
        .cow = !!(entry & PTE_COW), .file_backed = !!(entry & PTE_FILE)};
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_leaf_probe(const struct arch_mmu_user_space *s,
    uint64_t v, struct kernel_mm_leaf *out, unsigned *missing_tables)
{ return arch_mmu_user_leaf_probe_slot(s,v,out,missing_tables,NULL); }

enum arch_mmu_status arch_mmu_user_leaf_snapshot(const struct arch_mmu_user_space *s,
    uint64_t v, struct kernel_mm_leaf *out)
{ return arch_mmu_user_leaf_probe(s,v,out,NULL); }

enum arch_mmu_status arch_mmu_user_empty_window(const struct arch_mmu_user_space *s,
    uint64_t address, unsigned count, unsigned *empty)
{
    const uint64_t span=UINT64_C(1)<<25;
    if (!empty || !count || count>32 || (address&BOAROS_PAGE_MASK) ||
        count>(span-(address&(span-1)))/BOAROS_PAGE_SIZE) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot;
    uint32_t order;
    enum arch_mmu_status status=walk_leaf(s,address,&slot,&order);
    if (status && status!=ARCH_MMU_STATUS_NOT_MAPPED) return status;
    unsigned mask=0;
    if (order) mask=status ? UINT32_MAX>>(32-count) : 0;
    else for (unsigned i=0;i<count;i++) if (!slot[i]) mask|=1U<<i;
    *empty=mask;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_leaf_missing_order(struct arch_mmu_user_space *s,
    uint64_t v, uint32_t order, unsigned *mask)
{
    if (!live(s) || !mask || !supported_order(order) ||
        (v & (leaf_size(order) - 1)) || v < BOAROS_PAGE_SIZE ||
        v >= ARCH_MMU_USER_LIMIT) return ARCH_MMU_STATUS_INVALID;
    uint64_t middle = s->root_entries[(v >> 36) & (ENTRIES - 1)];
    if (!middle) { *mask = order ? 1 : 3; return ARCH_MMU_STATUS_OK; }
    if (!directory_entry(middle)) return ARCH_MMU_STATUS_STATE;
    uint64_t leaf = table(s, middle)[(v >> 25) & (ENTRIES - 1)];
    if (order) {
        if (leaf) return ARCH_MMU_STATUS_CONFLICT;
        *mask = 0;
    } else {
        if (leaf && !directory_entry(leaf)) return ARCH_MMU_STATUS_CONFLICT;
        *mask = leaf ? 0 : 2;
    }
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_leaf_missing(struct arch_mmu_user_space *s,
    uint64_t v, unsigned *mask)
{ return arch_mmu_user_leaf_missing_order(s, v, 0, mask); }
static enum arch_mmu_status install_prepared_leaf(struct arch_mmu_user_space *s,
    uint64_t v, uint64_t entry, uint32_t order, struct kernel_mm_leaf_preparation *prepared)
{
    if (!live(s) || !prepared || !supported_order(order) ||
        (v & (leaf_size(order) - 1)) || v < BOAROS_PAGE_SIZE ||
        v >= ARCH_MMU_USER_LIMIT) return ARCH_MMU_STATUS_INVALID;
    uint64_t *root = s->root_entries;
    unsigned r = (v >> 36) & (ENTRIES - 1), m = (v >> 25) & (ENTRIES - 1);
    uint64_t middle_address=root[r];
    if (middle_address && !directory_entry(middle_address)) return ARCH_MMU_STATUS_STATE;
    unsigned missing=middle_address ? 0 : 1;
    if (!middle_address) middle_address=prepared->tables[0];
    if (middle_address == KERNEL_MM_NO_PAGE) {
        prepared->table_mask=order ? 1 : 3;
        return ARCH_MMU_STATUS_NEED_TABLES;
    }
    if (!middle_address) return ARCH_MMU_STATUS_INVALID;
    if ((missing & 1) && !physical_page_owned_order(s->allocator, middle_address, 0))
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *middle = table(s, middle_address), *slot;
    uint64_t leaf_address = 0;
    if (order) slot = &middle[m];
    else {
        leaf_address=middle[m];
        if (leaf_address && !directory_entry(leaf_address)) return ARCH_MMU_STATUS_CONFLICT;
        if (!leaf_address) { missing|=2;leaf_address=prepared->tables[1]; }
        if (leaf_address == KERNEL_MM_NO_PAGE) {
            prepared->table_mask=missing;
            return ARCH_MMU_STATUS_NEED_TABLES;
        }
        if (!leaf_address || leaf_address == middle_address)
            return ARCH_MMU_STATUS_INVALID;
        if ((missing & 2) && !physical_page_owned_order(s->allocator, leaf_address, 0))
            return ARCH_MMU_STATUS_INVALID;
        slot = &table(s, leaf_address)[(v >> 14) & (ENTRIES - 1)];
    }
    if (*slot) return ARCH_MMU_STATUS_CONFLICT;
    unsigned extra = ((missing & 1) != 0) + ((missing & 2) != 0);
    if (s->table_pages > UINT32_MAX - extra) return ARCH_MMU_STATUS_STATE;
    __atomic_store_n(slot, entry, __ATOMIC_RELEASE);
    if (missing & 2) {
        __atomic_store_n(&middle[m], leaf_address, __ATOMIC_RELEASE);
        prepared->tables[1] = KERNEL_MM_NO_PAGE;
    }
    if (missing & 1) {
        __atomic_store_n(&root[r], middle_address, __ATOMIC_RELEASE);
        prepared->tables[0] = KERNEL_MM_NO_PAGE;
    }
    s->table_pages += extra;
    prepared->table_mask=missing;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_prepare_move(struct arch_mmu_user_space *s,
    uint64_t v, uint32_t order, struct kernel_mm_leaf_preparation *prepared)
{ return install_prepared_leaf(s, v, 0, order, prepared); }
enum arch_mmu_status arch_mmu_user_map_prepared_order(struct arch_mmu_user_space *s,
    uint64_t v, uint64_t physical, uint32_t permissions, int flags, uint32_t order,
    struct kernel_mm_leaf_preparation *prepared)
{
    if (!live(s) || !supported_order(order) || (permissions & ~7U) || !physical ||
        physical > PTE_ADDRESS || (physical & (leaf_size(order) - 1)) ||
        ((flags & KERNEL_MM_LEAF_FILE) && !(flags & KERNEL_MM_LEAF_COW)))
        return ARCH_MMU_STATUS_INVALID;
    int cow = (flags & KERNEL_MM_LEAF_COW) != 0;
    uint32_t pages = 1U << order;
    if (!physical_page_owned_order(s->allocator, physical, order))
        return ARCH_MMU_STATUS_INVALID;
    if ((permissions ? s->leaf_pages : s->protected_pages) > UINT32_MAX - pages ||
        (cow && s->cow_pages > UINT32_MAX - pages)) return ARCH_MMU_STATUS_STATE;
    enum arch_mmu_status status = install_prepared_leaf(s, v,
        encode(physical, permissions, flags) | (order ? PTE_HUGE : 0), order, prepared);
    if (status) return status;
    if (permissions) s->leaf_pages += pages; else s->protected_pages += pages;
    if (cow) s->cow_pages += pages;
    resident_peak(s);
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_map_prepared_page(struct arch_mmu_user_space *s,
    uint64_t v, uint64_t p, uint32_t permissions, int flags, struct kernel_mm_leaf_preparation *prepared)
{ return arch_mmu_user_map_prepared_order(s, v, p, permissions, flags, 0, prepared); }
enum arch_mmu_status arch_mmu_user_install_anon_slot(struct arch_mmu_user_space *s,
    uint64_t *slot, uint64_t physical, uint32_t permissions)
{
    if (*slot) return ARCH_MMU_STATUS_CONFLICT;
    if (!physical || (physical & ~PTE_ADDRESS) || !(permissions & ARCH_MMU_WRITE) ||
        (permissions & ~7U) || s->leaf_pages == UINT32_MAX) return ARCH_MMU_STATUS_STATE;
    __atomic_store_n(slot, encode(physical, permissions, 0), __ATOMIC_RELEASE);
    s->leaf_pages++;
    resident_peak(s);
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_move_leaf(struct arch_mmu_user_space *s,
    uint64_t from, uint64_t to, uint32_t order)
{
    uint64_t *source, *target;
    if (((from | to) & BOAROS_PAGE_MASK) || from == to) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status=walk_order(s,from,order,0,&source);
    if (status) return status;
    status=walk_order(s,to,order,0,&target);
    if (status) return status;
    if (*target) return ARCH_MMU_STATUS_CONFLICT;
    if (!(*source & PTE_PRESENT)) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t entry = __atomic_exchange_n(source, 0, __ATOMIC_ACQ_REL);
    __atomic_store_n(target, entry, __ATOMIC_RELEASE);
    return ARCH_MMU_STATUS_OK;
}

uint64_t arch_mmu_user_thp_base_entry(uint64_t physical,const struct kernel_mm_leaf *leaf)
{
    return encode(physical,leaf->permissions&7U,leaf->cow ? KERNEL_MM_LEAF_COW : 0);
}

void arch_mmu_user_thp_install_split(struct arch_mmu_user_space *s,
    const struct kernel_mm_leaf *leaf,uint64_t table_address)
{
    uint64_t *slot;
    uint32_t order;
    if (walk_leaf(s,leaf->virtual_address,&slot,&order) || order!=HUGE_ORDER ||
        !(*slot&PTE_NONE) || (*slot&PTE_ADDRESS)!=leaf->physical_address)
        __builtin_trap();
    __atomic_store_n(slot,table_address,__ATOMIC_RELEASE);
    s->table_pages++;
    if (leaf->permissions) { s->protected_pages-=1U<<order;s->leaf_pages+=1U<<order; }
    resident_peak(s);
}
enum arch_mmu_status arch_mmu_user_cow_snapshot(struct arch_mmu_user_space *s,
    uint64_t v, uint64_t *cookie, uint64_t *physical)
{
    if (!cookie || !physical || (v & BOAROS_PAGE_MASK) || v < BOAROS_PAGE_SIZE)
        return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot;
    enum arch_mmu_status status = walk(s, v, 0, &slot);
    if (status != ARCH_MMU_STATUS_OK) return status;
    if (!(*slot & PTE_COW)) return ARCH_MMU_STATUS_NOT_MAPPED;
    *cookie = *slot; *physical = *slot & PTE_ADDRESS;
    return ARCH_MMU_STATUS_OK;
}
static enum arch_mmu_status store_cow_leaf(struct arch_mmu_user_space *s, uint64_t *slot,
    uint64_t old, uint64_t target, uint32_t permissions, uint32_t order)
{
    uint32_t pages = 1U << order;
    if ((old & PTE_NONE) && permissions) {
        if (s->protected_pages < pages || s->leaf_pages > UINT32_MAX-pages) return ARCH_MMU_STATUS_STATE;
        s->protected_pages -= pages;
        s->leaf_pages += pages;
    }
    if (!(old & PTE_NONE) && !permissions) {
        if (s->leaf_pages < pages || s->protected_pages > UINT32_MAX-pages) return ARCH_MMU_STATUS_STATE;
        s->leaf_pages -= pages;
        s->protected_pages += pages;
    }
    __atomic_store_n(slot, encode(target, permissions, 0) | (order ? PTE_HUGE : 0), __ATOMIC_RELEASE);
    s->cow_pages -= pages;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_cow_upgrade(struct arch_mmu_user_space *s,
    uint64_t *slot, uint64_t cookie, uint32_t permissions)
{
    if (!slot || (permissions & ~7U)) return ARCH_MMU_STATUS_INVALID;
    uint64_t actual = *slot;
    if (actual != cookie) return ARCH_MMU_STATUS_CONFLICT;
    if (!(actual & PTE_COW)) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (!s->cow_pages) return ARCH_MMU_STATUS_STATE;
    enum arch_mmu_status status = store_cow_leaf(s, slot, actual, actual & PTE_ADDRESS, permissions, 0);
    if (!status) s->cow_in_place++;
    return status;
}
enum arch_mmu_status arch_mmu_user_cow_replace_prepared(struct arch_mmu_user_space *s,
    uint64_t *slot, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    struct kernel_mm_retirement *batch)
{
    if (*slot != cookie) return ARCH_MMU_STATUS_CONFLICT;
    enum arch_mmu_status status = store_cow_leaf(s, slot, cookie, replacement, permissions, 0);
    if (status) return status;
    s->cow_copies++;
    kernel_mm_retirement_add(batch, cookie & PTE_ADDRESS, 0);
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_cow_commit_order(struct arch_mmu_user_space *s, uint64_t v,
    uint64_t cookie, uint64_t replacement, uint32_t permissions, uint32_t order,
    struct kernel_mm_retirement *batch)
{
    if (!batch || batch->count >= KERNEL_MM_RETIRE_CAPACITY || !supported_order(order) ||
        (v & (leaf_size(order) - 1)) || (permissions & ~7U) ||
        (replacement != KERNEL_MM_NO_PAGE && (!replacement ||
        (replacement & (leaf_size(order) - 1)) || replacement > PTE_ADDRESS))) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot; uint32_t actual_order;
    enum arch_mmu_status status = walk_leaf(s, v, &slot, &actual_order);
    if (status) return status;
    uint64_t actual = *slot, physical = actual & PTE_ADDRESS;
    if (actual_order != order) return ARCH_MMU_STATUS_INVALID;
    if (actual != cookie) return ARCH_MMU_STATUS_CONFLICT;
    if (!(actual & PTE_COW)) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint32_t pages = 1U << order;
    if (s->cow_pages < pages) return ARCH_MMU_STATUS_STATE;
    if (replacement == KERNEL_MM_NO_PAGE) {
        uint32_t references;
        if (physical_page_reference_count(s->allocator, physical, &references)) return ARCH_MMU_STATUS_STATE;
        if (references != 1) return ARCH_MMU_STATUS_CONFLICT;
    } else if (!physical_page_owned_order(s->allocator, replacement, order)) {
        return ARCH_MMU_STATUS_INVALID;
    }
    uint64_t target = replacement == KERNEL_MM_NO_PAGE ? physical : replacement;
    status = store_cow_leaf(s, slot, actual, target, permissions, order);
    if (status) return status;
    if (replacement != KERNEL_MM_NO_PAGE) {
        s->cow_copies++; kernel_mm_retirement_add_order(batch, physical, order, 0);
    } else s->cow_in_place++;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_cow_commit(struct arch_mmu_user_space *s, uint64_t v,
    uint64_t cookie, uint64_t replacement, uint32_t permissions, struct kernel_mm_retirement *batch)
{ return arch_mmu_user_cow_commit_order(s, v, cookie, replacement, permissions, 0, batch); }
/* Skip empty entries in groups without reading past the queried interval. */
static inline unsigned next_entry(const uint64_t *table, unsigned i, unsigned end)
{
    if (i==end || table[i]) return i;
    for (++i;end-i>=8;i+=8) {
        const uint64_t *p=table+i;
        if (p[0]|p[1]|p[2]|p[3]|p[4]|p[5]|p[6]|p[7]) break;
    }
    while (i<end && !table[i]) i++;
    return i;
}

static enum arch_mmu_status next_owned_leaf(struct arch_mmu_user_space *s,
    uint64_t *cursor, uint64_t end, uint64_t *address, uint64_t **slot, unsigned *remaining)
{
    if (!live(s) || !cursor || !address || *cursor > end || end > ARCH_MMU_USER_LIMIT ||
        ((*cursor | end) & BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    if (*cursor == end) return ARCH_MMU_STATUS_NOT_MAPPED;
    unsigned first_r = *cursor >> 36, first_m = (*cursor >> 25) & (ENTRIES - 1);
    unsigned first_l = (*cursor >> 14) & (ENTRIES - 1);
    uint64_t *root = s->root_entries;
    unsigned last_r=(end-1)>>36, last_m=((end-1)>>25)&(ENTRIES-1);
    unsigned last_l=((end-1)>>14)&(ENTRIES-1);
    for (unsigned r=next_entry(root,first_r,last_r+1);r<=last_r;r=next_entry(root,r+1,last_r+1)) {
        if (!directory_entry(root[r])) return ARCH_MMU_STATUS_STATE;
        uint64_t *middle = table(s, root[r]);
        unsigned mend=r==last_r?last_m+1:ENTRIES;
        for (unsigned m=next_entry(middle,r==first_r?first_m:0,mend);
             m<mend;m=next_entry(middle,m+1,mend)) {
            if (middle[m] & PTE_HUGE) {
                if (!(middle[m] & PTE_PRESENT) || ((middle[m] & PTE_ADDRESS) & (HUGE_SIZE-1)))
                    return ARCH_MMU_STATUS_STATE;
                *address = ((uint64_t)r << 36) | ((uint64_t)m << 25);
                *cursor = *address + HUGE_SIZE;
                if (slot) { *slot = &middle[m]; *remaining = 0; }
                return ARCH_MMU_STATUS_OK;
            }
            if (!directory_entry(middle[m])) return ARCH_MMU_STATUS_STATE;
            uint64_t *leaves = table(s, middle[m]);
            unsigned lend=r==last_r && m==last_m ? last_l+1:ENTRIES;
            unsigned l=next_entry(leaves,r==first_r && m==first_m?first_l:0,lend);
            if (l<lend) {
                if (!(leaves[l] & PTE_PRESENT) || (leaves[l] & PTE_HUGE)) return ARCH_MMU_STATUS_STATE;
                *address = ((uint64_t)r << 36) | ((uint64_t)m << 25) | ((uint64_t)l << 14);
                *cursor = *address + BOAROS_PAGE_SIZE;
                if (slot) {
                    *slot = &leaves[l];
                    *remaining = lend-l;
                }
                return ARCH_MMU_STATUS_OK;
            }
        }
    }
    *cursor = end; return ARCH_MMU_STATUS_NOT_MAPPED;
}
enum arch_mmu_status arch_mmu_user_next_owned(struct arch_mmu_user_space *s,
    uint64_t *cursor, uint64_t end, uint64_t *address)
{ return next_owned_leaf(s, cursor, end, address, NULL, NULL); }

enum arch_mmu_status arch_mmu_user_next_owned_run(struct arch_mmu_user_space *s,
    uint64_t *cursor, uint64_t end, uint64_t *address,
    struct kernel_mm_frame_batch *frames)
{
    uint64_t *slot;
    unsigned remaining;
    enum arch_mmu_status status=next_owned_leaf(s,cursor,end,address,&slot,&remaining);
    if (status) return status;
    if (frames) {
        unsigned room = KERNEL_MM_FRAME_BATCH - frames->count;
        if (remaining > room) remaining = room;
        kernel_mm_frame_append(frames, *slot & PTE_ADDRESS, *slot & PTE_FILE);
    }
    for (unsigned i=1;i<remaining && slot[i];++i) {
        if (!(slot[i] & PTE_PRESENT) || (slot[i] & PTE_HUGE)) return ARCH_MMU_STATUS_STATE;
        if (frames) kernel_mm_frame_append(frames, slot[i] & PTE_ADDRESS, slot[i] & PTE_FILE);
        *cursor+=BOAROS_PAGE_SIZE;
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_owned_snapshot(struct arch_mmu_user_space *s,
    uint64_t v,uint64_t *physical,int *cow)
{
    if (!live(s) || !physical || !cow || (v&BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot;
    enum arch_mmu_status status=walk(s,v,0,&slot);
    if (status) return status;
    if (!(*slot&PTE_PRESENT)) return ARCH_MMU_STATUS_NOT_MAPPED;
    *physical=*slot&PTE_ADDRESS;*cow=!!(*slot&PTE_COW);
    return ARCH_MMU_STATUS_OK;
}

static enum arch_mmu_status mark_cow_leaf(struct arch_mmu_user_space *s,
    uint64_t *slot, uint32_t order)
{
    if (*slot & PTE_COW) return ARCH_MMU_STATUS_OK;
    uint32_t pages = 1U << order;
    if (s->cow_pages > UINT32_MAX-pages) return ARCH_MMU_STATUS_STATE;
    __atomic_store_n(slot, (*slot | PTE_COW) & ~PTE_DIRTY, __ATOMIC_RELEASE);
    s->cow_pages += pages; return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_mark_cow_page(struct arch_mmu_user_space *s, uint64_t v)
{
    uint64_t *slot; uint32_t order;
    enum arch_mmu_status status = walk_leaf(s, v, &slot, &order);
    if (status) return status;
    if (v & (leaf_size(order)-1)) return ARCH_MMU_STATUS_INVALID;
    return mark_cow_leaf(s, slot, order);
}

/* The exclusive operation gate stabilizes parent slots, and prepare has
 * completed all private child copies. A shared leaf cannot require a new
 * COW bit, and a pinned private copy no longer has it. Walk each pair of
 * leaf tables once, taking metadata only to publish up to 16 changes. */
/* A 16 KiB table has 2048 slots. Skip empty runs without a branch
 * or an address calculation per virtual page. */
static inline unsigned next_slot_before(const uint64_t *table, unsigned i, unsigned limit)
{
    while (i + 8 <= limit) {
        const uint64_t *p = table + i;
        if (p[0] | p[1] | p[2] | p[3] | p[4] | p[5] | p[6] | p[7]) break;
        i += 8;
    }
    while (i < limit && !table[i]) ++i;
    return i;
}

static inline unsigned next_slot(const uint64_t *table, unsigned i)
{ return next_slot_before(table, i, ENTRIES); }

static enum arch_mmu_status fork_commit_table(struct arch_mmu_user_space *parent,
    uint64_t *source, const uint64_t *copy, struct kernel_raw_rwlock *metadata,
    int *changed)
{
    enum { WINDOW = 16 };
    for (unsigned first = 0; first < ENTRIES; first += WINDOW) {
        if (!copy[first]) {
            first = next_slot(copy, first) & ~(WINDOW - 1U);
            if (first == ENTRIES) break;
        }
        unsigned pending = 0, count = 0;
        for (unsigned i = 0; i < WINDOW; ++i) {
            uint64_t entry = copy[first+i];
            if (!(entry & PTE_COW)) continue;
            uint64_t old = source[first+i];
            if (((entry ^ old) & PTE_ADDRESS) || !(old & PTE_PRESENT) || (old & PTE_HUGE))
                return ARCH_MMU_STATUS_STATE;
            if (old & PTE_COW) continue;
            pending |= 1U << i;
            ++count;
        }
        if (!pending) continue;
        struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
        if (metadata) kernel_raw_rwlock_write_acquire(metadata, &guard);
        if (parent->cow_pages > UINT32_MAX - count) return ARCH_MMU_STATUS_STATE;
        __atomic_thread_fence(__ATOMIC_RELEASE);
        if (count == WINDOW) {
#pragma GCC unroll 4
            for (unsigned i = 0; i < WINDOW; ++i)
                __atomic_store_n(&source[first+i], copy[first+i], __ATOMIC_RELAXED);
        } else {
            for (unsigned i = first; pending; ++i, pending >>= 1)
                if (pending & 1U) __atomic_store_n(&source[i], copy[i], __ATOMIC_RELAXED);
        }
        parent->cow_pages += count;
        *changed = 1;
    }
    return ARCH_MMU_STATUS_OK;
}

enum arch_mmu_status arch_mmu_user_space_fork_commit(
    struct arch_mmu_user_space *parent, struct arch_mmu_user_space *child,
    struct kernel_raw_rwlock *metadata, int (*policy)(void *, uint64_t), void *context,
    int *changed)
{
    (void)policy;
    (void)context;
    if (!child->cow_pages) return ARCH_MMU_STATUS_OK;
    for (unsigned r = 0; r < ENTRIES; ++r) {
        if (!child->root_entries[r]) {
            r = next_slot(child->root_entries, r);
            if (r == ENTRIES) break;
        }
        if (!directory_entry(parent->root_entries[r]) || !directory_entry(child->root_entries[r]))
            return ARCH_MMU_STATUS_STATE;
        uint64_t *source = table(parent, parent->root_entries[r]);
        const uint64_t *copy = table(child, child->root_entries[r]);
        for (unsigned m = 0; m < ENTRIES; ++m) {
            if (!copy[m]) {
                m = next_slot(copy, m);
                if (m == ENTRIES) break;
            }
            uint64_t entry = copy[m];
            if (directory_entry(entry)) {
                if (!directory_entry(source[m])) return ARCH_MMU_STATUS_STATE;
                enum arch_mmu_status status = fork_commit_table(parent, table(parent, source[m]),
                    table(child, entry), metadata, changed);
                if (status) return status;
                continue;
            }
            if (!(entry & PTE_COW)) continue;
            if (((entry ^ source[m]) & PTE_ADDRESS) ||
                (source[m] & (PTE_PRESENT | PTE_HUGE)) != (PTE_PRESENT | PTE_HUGE))
                return ARCH_MMU_STATUS_STATE;
            if (source[m] & PTE_COW) continue;
            struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release))) = {0};
            if (metadata) kernel_raw_rwlock_write_acquire(metadata, &guard);
            enum arch_mmu_status status = mark_cow_leaf(parent, &source[m], HUGE_ORDER);
            if (status) return status;
            *changed = 1;
        }
    }
    return ARCH_MMU_STATUS_OK;
}

static unsigned map_owned_window(struct arch_mmu_user_space *s, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags, int required_slot)
{
    if (!pages) return 0;
    int cow = (flags & KERNEL_MM_LEAF_COW) != 0;
    unsigned slots = (ARCH_MMU_HUGE_SIZE - (address & (ARCH_MMU_HUGE_SIZE-1))) / BOAROS_PAGE_SIZE;
    if ((address & BOAROS_PAGE_MASK) || address < BOAROS_PAGE_SIZE ||
        (slots < 32 && (pages >> slots)) || (permissions & ~7U) ||
        ((flags & KERNEL_MM_LEAF_FILE) && !cow))
        __builtin_trap();
    uint64_t *slot;
    uint32_t order;
    enum arch_mmu_status result = walk_leaf(s, address, &slot, &order);
    if (result && result != ARCH_MMU_STATUS_NOT_MAPPED) __builtin_trap();
    if (order || (required_slot >= 0 && slot[required_slot])) return 0;
    uint64_t attributes = encode(0, permissions, flags);
    uint32_t *owned = permissions ? &s->leaf_pages : &s->protected_pages;
    uint32_t available = UINT32_MAX - *owned;
    if (cow && available > UINT32_MAX - s->cow_pages)
        available = UINT32_MAX - s->cow_pages;
    /* The prepared pages must be visible before any table entry is usable. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    unsigned installed = 0, count = 0;
    for (unsigned index = 0; pages; pages >>= 1, index++) {
        if (!(pages & 1)) continue;
        uint64_t p = *physical++;
        if (slot[index]) continue;
        if ((p & BOAROS_PAGE_MASK) || !p || p > PTE_ADDRESS || count == available)
            __builtin_trap();
        __atomic_store_n(&slot[index], p | attributes, __ATOMIC_RELAXED);
        installed |= 1U << index;
        count++;
    }
    *owned += count;
    if (cow) s->cow_pages += count;
    resident_peak(s);
    return installed;
}

unsigned arch_mmu_user_map_owned_window(struct arch_mmu_user_space *s, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags)
{
    return map_owned_window(s, address, pages, physical, permissions, flags, -1);
}

unsigned arch_mmu_user_map_required_window(struct arch_mmu_user_space *s, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags, unsigned required_slot)
{
    if (required_slot >= 32 || !(pages & (1U << required_slot))) __builtin_trap();
    return map_owned_window(s, address, pages, physical, permissions, flags, (int)required_slot);
}

enum arch_mmu_status arch_mmu_user_space_init(struct arch_mmu_user_space *s,
    struct physical_page_allocator *a, const struct arch_mmu_page_table *kernel)
{
    if (!s || !a || !kernel || kernel->allocator!=a || kernel->state!=ARCH_MMU_STATE_ACTIVE)
        return ARCH_MMU_STATUS_INVALID;
    if (s->state!=ARCH_MMU_USER_SPACE_EMPTY || s->allocator || s->root_address || s->root_entries)
        return ARCH_MMU_STATUS_STATE;
    struct arch_mmu_user_space candidate={.allocator=a,.state=ARCH_MMU_USER_SPACE_LIVE};
    enum arch_mmu_status status=allocate_table(&candidate,&candidate.root_address,&candidate.root_entries);
    if (status==ARCH_MMU_STATUS_OK) *s=candidate;
    return status;
}
static enum arch_mmu_status map_owned_order(struct arch_mmu_user_space *s,uint64_t v,uint64_t p,uint32_t permissions,int cow,uint32_t order)
{
    if (!live(s) || !supported_order(order) || ((v|p)&(leaf_size(order)-1)) ||
        v>=ARCH_MMU_USER_LIMIT || !p || p>PTE_ADDRESS || (permissions&~7U)) return ARCH_MMU_STATUS_INVALID;
    uint32_t actual, pages=1U<<order;
    if (physical_page_allocation_order(s->allocator,p,&actual) || actual!=order)
        return ARCH_MMU_STATUS_INVALID;
    if ((permissions?s->leaf_pages:s->protected_pages)>UINT32_MAX-pages ||
        (cow && s->cow_pages>UINT32_MAX-pages)) return ARCH_MMU_STATUS_STATE;
    uint64_t *slot;
    enum arch_mmu_status status=walk_order(s,v,order,1,&slot);
    if (status!=ARCH_MMU_STATUS_OK) return status;
    if (*slot) return ARCH_MMU_STATUS_CONFLICT;
    *slot=encode(p,permissions,cow)|(order?PTE_HUGE:0);
    if (!permissions) s->protected_pages+=pages; else s->leaf_pages+=pages;
    resident_peak(s);
    if (cow) s->cow_pages+=pages;
    arch_mmu_flush_address(v); if (permissions&4) arch_mmu_sync_instructions();
    return ARCH_MMU_STATUS_OK;
}
static enum arch_mmu_status map_owned(struct arch_mmu_user_space *s,uint64_t v,uint64_t p,uint32_t permissions,int cow)
{ return map_owned_order(s,v,p,permissions,cow,0); }
enum arch_mmu_status arch_mmu_user_map_owned_page(struct arch_mmu_user_space *s,uint64_t v,uint64_t p,uint32_t perms)
{ return map_owned(s,v,p,perms,0); }
enum arch_mmu_status arch_mmu_user_map_cow_page(struct arch_mmu_user_space *s,uint64_t v,uint64_t p,uint32_t perms)
{ return map_owned(s,v,p,perms,1); }
enum arch_mmu_status arch_mmu_user_discard_owned_page(struct arch_mmu_user_space *s,uint64_t p)
{
    if (!live(s)) return ARCH_MMU_STATUS_STATE;
    if (physical_page_release(s->allocator,p)!=PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("discard page");
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_map_zeroed_page(struct arch_mmu_user_space *s,uint64_t v,uint32_t perms)
{
    if (!live(s)) return ARCH_MMU_STATUS_STATE;
    uint64_t p;
    if (physical_page_allocate(s->allocator,&p)!=PHYSICAL_PAGE_STATUS_OK) return ARCH_MMU_STATUS_NO_MEMORY;
    memset(table(s,p),0,BOAROS_PAGE_SIZE);
    enum arch_mmu_status status=map_owned(s,v,p,perms,0);
    if (status!=ARCH_MMU_STATUS_OK) arch_mmu_user_discard_owned_page(s,p);
    return status;
}
enum arch_mmu_status arch_mmu_user_lookup(const struct arch_mmu_user_space *s,uint64_t v,struct arch_mmu_mapping *out)
{
    if (!out) return ARCH_MMU_STATUS_INVALID;
    struct kernel_mm_leaf leaf;
    enum arch_mmu_status status = arch_mmu_user_leaf_snapshot(s, v, &leaf);
    if (status) return status;
    if (!leaf.permissions) return ARCH_MMU_STATUS_NOT_MAPPED;
    *out = (struct arch_mmu_mapping){leaf.physical_address + v - leaf.virtual_address, leaf.permissions};
    return ARCH_MMU_STATUS_OK;
}
/* Only the two range edges can cut a naturally aligned large leaf. Validate
 * both before modifying any PTE, including bounded detach's resumed calls. */
static enum arch_mmu_status whole_leaf_range(struct arch_mmu_user_space *s, uint64_t start, uint64_t end)
{
    if (!live(s) || start > end || end > ARCH_MMU_USER_LIMIT || ((start|end)&BOAROS_PAGE_MASK))
        return ARCH_MMU_STATUS_INVALID;
    if (start == end) return ARCH_MMU_STATUS_OK;
    uint64_t edges[2] = {start, end-1};
    for (unsigned i=0; i<2; i++) {
        struct kernel_mm_leaf leaf;
        enum arch_mmu_status status = arch_mmu_user_leaf_snapshot(s, edges[i], &leaf);
        if (status == ARCH_MMU_STATUS_NOT_MAPPED) continue;
        if (status) return status;
        if (leaf.order && (leaf.virtual_address < start || leaf.virtual_address + leaf_size(leaf.order) > end))
            return ARCH_MMU_STATUS_INVALID;
    }
    return ARCH_MMU_STATUS_OK;
}
static int table_empty(uint64_t *p)
{ return next_slot(p, 0) == ENTRIES; }
enum arch_mmu_status arch_mmu_user_detach_range(
    struct arch_mmu_user_space *s, uint64_t start, uint64_t end,
    struct kernel_mm_detach_cursor *cursor, struct kernel_mm_retirement *batch,
    void (*before_detach)(void *,uint64_t,uint64_t), void *owner)
{
    if (!s || s->state != ARCH_MMU_USER_SPACE_LIVE || !cursor || !batch || start>end ||
        end>ARCH_MMU_USER_LIMIT || ((start|end)&BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    const uint64_t leaf_span=UINT64_C(1)<<25, middle_span=UINT64_C(1)<<36;
    if (cursor->phase==3 || start==end) return ARCH_MMU_STATUS_NOT_MAPPED;
    if (!cursor->phase) {
        enum arch_mmu_status checked = whole_leaf_range(s, start, end);
        if (checked) return checked;
        cursor->address=start; cursor->phase=1;
    }
    /* MM metadata protection keeps these table pages owned for this call;
     * detached pages are not released until after the caller drops it. */
    uint64_t *root=s->root_entries, *middle=0, *leaves=0;
    uint64_t middle_physical=0, leaf_physical=0;
    unsigned visits=0, holes=0;
    /* Empty slots need no owner callback or retirement records. Bound
     * their scan separately from the number of leaves actually detached. */
    enum { MAX_EMPTY_LEAVES = 64 };
    while (visits<16 && holes<MAX_EMPTY_LEAVES && batch->count<=KERNEL_MM_RETIRE_CAPACITY-3) {
        if (cursor->phase==2) {
            unsigned r=cursor->middle_address>>36;
            /* The previous batch borrowed only a VA position. A disjoint
             * modifier may have retired or replaced the current parent. */
            if (!root[r]) { cursor->phase=1; continue; }
            if (!directory_entry(root[r])) return ARCH_MMU_STATUS_STATE;
            if (middle_physical!=root[r]) {
                middle_physical=root[r]; middle=table(s,middle_physical);
            }
            visits++;
            /* The final empty check shares qualification with parent
             * removal; a saved empty prefix cannot authorize retirement. */
            if (table_empty(middle)) {
                kernel_mm_retirement_add(batch,root[r],1);
                __atomic_store_n(&root[r],0,__ATOMIC_RELEASE);
                s->table_pages--;
            }
            cursor->phase=1;
            continue;
        }
        if (cursor->address>=end) { cursor->phase=3; return ARCH_MMU_STATUS_NOT_MAPPED; }
        uint64_t address=cursor->address;
        unsigned r=address>>36, m=(address>>25)&(ENTRIES-1);
        unsigned l=(address>>BOAROS_PAGE_SHIFT)&(ENTRIES-1);
        if (!root[r]) {
            cursor->address=(address & ~(middle_span-1))+middle_span;
            visits++; continue;
        }

        if (!directory_entry(root[r])) return ARCH_MMU_STATUS_STATE;
        if (middle_physical!=root[r]) {
            middle_physical=root[r]; middle=table(s,middle_physical);
        }
        if (!middle[m]) {
            cursor->address=(address & ~(leaf_span-1))+leaf_span;
            visits++;
        } else if (middle[m] & PTE_HUGE) {
            uint64_t old = middle[m], physical = old & PTE_ADDRESS;
            unsigned pages = 1U << HUGE_ORDER;
            if ((address & (HUGE_SIZE-1)) || end-address<HUGE_SIZE ||
                !(old & PTE_PRESENT) || (physical & (HUGE_SIZE-1)) ||
                ((old & PTE_NONE) ? s->protected_pages : s->leaf_pages) < pages ||
                ((old & PTE_COW) && s->cow_pages < pages)) return ARCH_MMU_STATUS_STATE;
            if (cursor->file_only) {
                cursor->address += HUGE_SIZE;
                visits++;
                continue;
            }
            if (before_detach) before_detach(owner, address, physical);
            __atomic_store_n(&middle[m], 0, __ATOMIC_RELEASE);
            kernel_mm_retirement_add_order(batch, physical, HUGE_ORDER, 0);
            if (old & PTE_NONE) s->protected_pages -= pages; else s->leaf_pages -= pages;
            if (old & PTE_COW) s->cow_pages -= pages;
            cursor->address += HUGE_SIZE;
            visits++;
        } else {
            if (!directory_entry(middle[m])) return ARCH_MMU_STATUS_STATE;
            if (leaf_physical!=middle[m]) {
                leaf_physical=middle[m]; leaves=table(s,leaf_physical);
            }
            uint64_t old=leaves[l];
            if (old && (!cursor->file_only || (old & PTE_FILE))) {
                visits++;
                if (!(old&PTE_PRESENT) || (!(old&PTE_NONE) && !s->leaf_pages) || s->table_pages<3 ||
                    ((old&PTE_NONE) && !s->protected_pages) || ((old&PTE_COW) && !s->cow_pages)) return ARCH_MMU_STATUS_STATE;
                uint64_t physical=old & PTE_ADDRESS;
#if BOAROS_LOCK_DEBUG
                void *owned;
                if (physical_page_map_owned(s->allocator,physical,&owned)!=PHYSICAL_PAGE_STATUS_OK)
                    return ARCH_MMU_STATUS_STATE;
#endif
                /* resident必须在身份仍属于这个PTE时解绑；释放仍由MM在raw外完成。 */
                if (before_detach) before_detach(owner,address,physical);
                __atomic_store_n(&leaves[l],0,__ATOMIC_RELEASE);
                kernel_mm_retirement_add(batch,physical,0);
                if (old&PTE_NONE) s->protected_pages--; else s->leaf_pages--;
                if (old&PTE_COW) s->cow_pages--;
                ++l;
            } else {
                /* Reuse the current table until the next populated slot.
                 * The range and the per-lock hole budget both bound the scan. */
                unsigned limit = l + MAX_EMPTY_LEAVES - holes;
                if (limit > ENTRIES) limit = ENTRIES;
                uint64_t pages = (end - address) >> BOAROS_PAGE_SHIFT;
                if (pages < limit - l) limit = l + (unsigned)pages;
                unsigned next = next_slot_before(leaves, l + 1, limit);
                holes += next - l;
                l = next;
            }
            cursor->address=(address & ~(leaf_span-1)) + ((uint64_t)l << BOAROS_PAGE_SHIFT);
            if (l<ENTRIES && (cursor->address<end || leaves[l])) continue;
            if (table_empty(leaves)) {
                kernel_mm_retirement_add(batch,middle[m],1);
                __atomic_store_n(&middle[m],0,__ATOMIC_RELEASE);
                s->table_pages--;
            } else continue; /* The retained leaf table proves its parent is live. */
        }
        if ((cursor->address>>36)!=r || cursor->address>=end) {
            cursor->middle_address=(uint64_t)r<<36;
            cursor->phase=2;
        }
    }
    return ARCH_MMU_STATUS_OK;
}

/* Switching away from a PGDL root invalidates all non-global translations.
 * After its final owner and active CPUs are gone, no walk can see these
 * leaves. Batch the references without invalidating the current context. */
static void destroy_leaves(struct arch_mmu_user_space *s, const uint64_t *p)
{
    uint64_t refs[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
    unsigned n = 0;
    for (unsigned i = 0; i < ENTRIES; ++i) {
        if (!p[i]) {
            i = next_slot(p, i);
            if (i == ENTRIES) break;
        }
        uint64_t leaf = p[i];
        if (!(leaf & PTE_PRESENT) || (leaf & PTE_HUGE)) la_virt_fatal("invalid leaf");
        if (leaf & PTE_NONE) s->protected_pages--; else s->leaf_pages--;
        if (leaf & PTE_COW) s->cow_pages--;
        refs[n++] = leaf & PTE_ADDRESS;
        if (n == PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
            physical_page_release_batch(s->allocator, refs, n);
            n = 0;
        }
    }
    if (n) physical_page_release_batch(s->allocator, refs, n);
}

static void unmap_tree(struct arch_mmu_user_space *s,uint64_t root,unsigned level,
    uint64_t base,uint64_t start,uint64_t end,bool destroying)
{
    uint64_t *p=table(s,root), span=UINT64_C(1)<<(14+level*11);
    if (destroying && !level) {
        destroy_leaves(s, p);
        return;
    }
    for (unsigned i=0;i<ENTRIES;i++) {
        if (!p[i]) {
            i = next_slot(p, i);
            if (i == ENTRIES) break;
        }
        uint64_t address=base+i*span;
        if (address>=end || address+span<=start) continue;
        if (level && !(level == 1 && (p[i] & PTE_HUGE))) {
            if (!directory_entry(p[i])) la_virt_fatal("invalid directory");
            unmap_tree(s,p[i],level-1,address,start,end,destroying);
            if (destroying || table_empty(table(s,p[i]))) {
                uint64_t child=p[i]; p[i]=0;
                if (!destroying) flush_all(); /* 非叶翻译也结束后才能复用空表页。 */
                if (physical_page_release(s->allocator,child)!=PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("table release");
                s->table_pages--;
            }
        } else {
            uint64_t leaf=p[i]; p[i]=0;
            uint32_t order = level ? HUGE_ORDER : 0, pages = 1U << order;
            if (!(leaf & PTE_PRESENT) || (!level && (leaf & PTE_HUGE))) la_virt_fatal("invalid leaf");
            /* 先失效翻译再归还页，避免旧 TLB 指向已复用物理 owner。 */
            if (!destroying) arch_mmu_flush_address(address);
            if (physical_page_release_order(s->allocator,leaf&PTE_ADDRESS,order)) la_virt_fatal("leaf release");
            if (leaf&PTE_NONE) s->protected_pages-=pages; else s->leaf_pages-=pages;
            if (leaf&PTE_COW) s->cow_pages-=pages;
        }
    }
}
enum arch_mmu_status arch_mmu_user_unmap_owned_range(struct arch_mmu_user_space *s,uint64_t start,uint64_t end)
{
    if (!live(s) || start>end || end>ARCH_MMU_USER_LIMIT || ((start|end)&BOAROS_PAGE_MASK)) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = whole_leaf_range(s, start, end);
    if (status) return status;
    unmap_tree(s,s->root_address,2,0,start,end,false); return ARCH_MMU_STATUS_OK;
}
static enum arch_mmu_status protect_leaf(struct arch_mmu_user_space *s,
    uint64_t *slot, uint32_t perms, unsigned order)
{
    uint64_t old = *slot;
    if (!(old & PTE_PRESENT) || !!(old & PTE_HUGE) != !!order) return ARCH_MMU_STATUS_STATE;
    uint64_t replacement = encode(old & PTE_ADDRESS, perms, pte_flags(old)) | (order ? PTE_HUGE : 0);
    if (replacement != old) __atomic_store_n(slot, replacement, __ATOMIC_RELEASE);
    uint32_t pages = 1U << order;
    if ((old & PTE_NONE) && perms) { s->protected_pages -= pages; s->leaf_pages += pages; }
    if (!(old & PTE_NONE) && !perms) { s->leaf_pages -= pages; s->protected_pages += pages; }
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_protect_resident_page(struct arch_mmu_user_space *s,uint64_t v,uint32_t perms)
{
    if (!live(s) || (v&BOAROS_PAGE_MASK) || (perms&~7U)) return ARCH_MMU_STATUS_INVALID;
    uint64_t *slot;
    enum arch_mmu_status status=walk(s,v,0,&slot);
    s->protect_visits++;
    if (status!=ARCH_MMU_STATUS_OK) return status;
    if (!*slot) return ARCH_MMU_STATUS_NOT_MAPPED;
    return protect_leaf(s, slot, perms, 0);
}

enum arch_mmu_status arch_mmu_user_protect_batch(struct arch_mmu_user_space *s,
    uint64_t *cursor, uint64_t begin, uint64_t end,
    uint32_t (*permissions)(void *, uint64_t), void *context)
{
    uint64_t address, *entries;
    unsigned count;
    enum arch_mmu_status status = next_owned_leaf(s, cursor, end, &address, &entries, &count);
    if (status) return status;
    if (!count) {
        if (address < begin || *cursor > end) return ARCH_MMU_STATUS_INVALID;
        s->protect_visits++;
        return protect_leaf(s, entries, permissions(context, address), HUGE_ORDER);
    }
    if (count > 16) count = 16;
    s->protect_visits += count;
    for (unsigned i = 0; i < count; i++, address += BOAROS_PAGE_SIZE) {
        if (!entries[i]) continue;
        status = protect_leaf(s, &entries[i], permissions(context, address), 0);
        if (status) return status;
    }
    *cursor = address;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_protect_owned_page(struct arch_mmu_user_space *s,uint64_t v,uint32_t perms)
{
    enum arch_mmu_status status=arch_mmu_user_protect_resident_page(s,v,perms);
    return status==ARCH_MMU_STATUS_NOT_MAPPED ? ARCH_MMU_STATUS_OK : status;
}
enum arch_mmu_status arch_mmu_user_protect_owned_range(struct arch_mmu_user_space *s,uint64_t start,uint64_t end,uint32_t perms)
{
    if (perms & ~7U) return ARCH_MMU_STATUS_INVALID;
    enum arch_mmu_status status = whole_leaf_range(s, start, end);
    if (status) return status;
    uint64_t cursor = start, address;
    while ((status = arch_mmu_user_next_owned(s, &cursor, end, &address)) == ARCH_MMU_STATUS_OK) {
        uint64_t *slot; uint32_t order;
        status = walk_leaf(s, address, &slot, &order);
        if (status) return status;
        status = protect_leaf(s, slot, perms, order);
        if (status) return status;
        s->protect_visits++;
    }
    if (status != ARCH_MMU_STATUS_NOT_MAPPED) return status;
    if (start<end) {
        if (end-start==BOAROS_PAGE_SIZE) { arch_mmu_flush_address(start); s->protect_address_flushes++; }
        else { flush_all(); s->protect_global_flushes++; }
        if (perms&ARCH_MMU_EXECUTE) arch_mmu_sync_instructions();
    }
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_populate(struct arch_mmu_user_space *s,uint64_t v,const void *bytes,size_t size)
{
    if (!live(s) || arch_mmu_current_context()==s->root_address || (!bytes&&size) || v>=ARCH_MMU_USER_LIMIT || size>ARCH_MMU_USER_LIMIT-v) return ARCH_MMU_STATUS_INVALID;
    const unsigned char *data=bytes;
    while (size) {
        struct kernel_mm_leaf leaf;
        enum arch_mmu_status status=arch_mmu_user_leaf_snapshot(s,v,&leaf);
        if (status!=ARCH_MMU_STATUS_OK) return status;
        if (!leaf.permissions) return ARCH_MMU_STATUS_NOT_MAPPED;
        size_t offset=v-leaf.virtual_address, chunk=leaf_size(leaf.order)-offset;
        if (chunk>size) chunk=size;
        memcpy((unsigned char *)table(s,leaf.physical_address)+offset,data,chunk);
        data+=chunk; v+=chunk; size-=chunk;
    }
    arch_mmu_sync_instructions(); return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_context(const struct arch_mmu_user_space *s,uint64_t *root)
{
#if BOAROS_MAX_CPUS > 1
    /* MM owner固定root寿命；切换不读取并行PTE编辑维护的表页计数。 */
    if (!s || s->state!=ARCH_MMU_USER_SPACE_LIVE || !s->allocator ||
        !s->root_address || !root) return ARCH_MMU_STATUS_INVALID;
#else
    if (!live(s)||!root) return ARCH_MMU_STATUS_INVALID;
#endif
    *root=s->root_address;
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_move(struct arch_mmu_user_space *to,struct arch_mmu_user_space *from)
{
    if (!to || to==from || !live(from)) return ARCH_MMU_STATUS_INVALID;
    if (to->state!=ARCH_MMU_USER_SPACE_EMPTY || to->allocator || to->root_address || to->root_entries)
        return ARCH_MMU_STATUS_STATE;
    *to=*from; *from=(struct arch_mmu_user_space){.state=ARCH_MMU_USER_SPACE_MOVED}; return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *s)
{
    if (!live(s) || arch_mmu_current_context()==s->root_address) return ARCH_MMU_STATUS_STATE;
    unmap_tree(s,s->root_address,2,0,0,ARCH_MMU_USER_LIMIT,true);
    if (s->table_pages!=1 || s->leaf_pages || s->protected_pages || s->cow_pages) la_virt_fatal("MMU counts");
    if (physical_page_release(s->allocator,s->root_address)!=PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("root release");
    *s=(struct arch_mmu_user_space){.state=ARCH_MMU_USER_SPACE_DESTROYED}; return ARCH_MMU_STATUS_OK;
}
static uint64_t fork_child_entry(uint64_t leaf, int action)
{
    /* Keep the original software provenance and write intent. Only the
     * dirty bit grants hardware write access to a present user mapping. */
    return action == ARCH_MMU_FORK_PRIVATE ? (leaf | PTE_COW) & ~PTE_DIRTY : leaf;
}

static enum arch_mmu_status fork_fill_leaf_table(struct arch_mmu_user_space *to,
    const uint64_t *parent_entries, uint64_t base, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t),
    void *context, const uint64_t *policy_end, int *executable)
{
    uint64_t *child_entries = NULL;
    uint64_t until = policy ? 0 : UINT64_MAX;
    int action = ARCH_MMU_FORK_PRIVATE;
    for (unsigned index = 0; index < ENTRIES;) {
        uint64_t refs[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        uint64_t entries[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        uint16_t slots[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned count = 0, protected = 0, cow = 0;
        while (index < ENTRIES && count < PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
            unsigned slot = index++;
            uint64_t leaf = parent_entries[slot];
            if (!leaf) {
                index = next_slot(parent_entries, index);
                continue;
            }
            if (!(leaf & PTE_PRESENT) || (leaf & PTE_HUGE)) return ARCH_MMU_STATUS_STATE;
            uint64_t address = base + slot * BOAROS_PAGE_SIZE;
            if (address >= until) {
                action = policy(context, address);
                if (policy_end) until = *policy_end;
            }
            if (action == ARCH_MMU_FORK_SKIP) continue;
            if (action != ARCH_MMU_FORK_PRIVATE && action != ARCH_MMU_FORK_SHARED)
                return ARCH_MMU_STATUS_STATE;
            uint64_t entry = fork_child_entry(leaf, action);
            entries[count] = entry;
            refs[count] = entry & PTE_ADDRESS;
            slots[count++] = slot;
            protected += !!(entry & PTE_NONE);
            cow += !!(entry & PTE_COW);
            if (!(entry & (PTE_NONE | PTE_NX))) *executable = 1;
        }
        if (!count) break;
        if (to->leaf_pages > UINT32_MAX - (count - protected) ||
            to->protected_pages > UINT32_MAX - protected || to->cow_pages > UINT32_MAX - cow)
            return ARCH_MMU_STATUS_STATE;
        if (!child_entries) {
            uint64_t *slot;
            enum arch_mmu_status status = walk_order(to, base + slots[0] * BOAROS_PAGE_SIZE, 0, 1, &slot);
            if (status) return status;
            child_entries = slot - slots[0];
        }
        for (unsigned i = 0; i < count; i++)
            if (child_entries[slots[i]]) return ARCH_MMU_STATUS_CONFLICT;
        /* The private child table has never been active. Acquire only after
         * all fallible preparation for this batch, and let teardown own the
         * published leaves if a later batch fails. */
        physical_page_acquire_batch(to->allocator, refs, count);
        for (unsigned i = 0; i < count; i++)
            child_entries[slots[i]] = entries[i];
        to->leaf_pages += count - protected;
        to->protected_pages += protected;
        to->cow_pages += cow;
        resident_peak(to);
        if (copy_pinned && cow) {
            for (unsigned i = 0; i < count; i++) {
                if (!(entries[i] & PTE_COW)) continue;
                uint64_t address = base + slots[i] * BOAROS_PAGE_SIZE;
                enum arch_mmu_status status = copy_pinned(context, address, refs[i], entries[i]);
                if (status) return status;
            }
        }
    }
    return ARCH_MMU_STATUS_OK;
}

static enum arch_mmu_status fork_tree(struct arch_mmu_user_space *to,struct arch_mmu_user_space *from,
    uint64_t root,unsigned level,uint64_t base,int (*shared)(void *,uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t),
    void *context,const uint64_t *policy_end,int *executable)
{
    uint64_t *p=table(from,root), span=UINT64_C(1)<<(14+level*11);
    if (!level) return fork_fill_leaf_table(to, p, base, shared, copy_pinned, context, policy_end, executable);
    for (unsigned i=0;i<ENTRIES;i++) {
        if (!p[i]) {
            i = next_slot(p, i);
            if (i == ENTRIES) break;
        }
        uint64_t v=base+i*span;
        if (level && !(level == 1 && (p[i] & PTE_HUGE))) {
            if (!directory_entry(p[i])) return ARCH_MMU_STATUS_STATE;
            enum arch_mmu_status status=fork_tree(to,from,p[i],level-1,v,shared,copy_pinned,context,policy_end,executable);
            if (status!=ARCH_MMU_STATUS_OK) return status;
        } else {
            uint64_t leaf=p[i]; uint32_t order=HUGE_ORDER, pages=1U<<order;
            if (!(leaf&PTE_PRESENT)) return ARCH_MMU_STATUS_STATE;
            int action=shared ? shared(context,v) : ARCH_MMU_FORK_PRIVATE;
            if (action==ARCH_MMU_FORK_SKIP) continue;
            if (action!=ARCH_MMU_FORK_PRIVATE && action!=ARCH_MMU_FORK_SHARED) return ARCH_MMU_STATUS_STATE;
            uint64_t child_entry = fork_child_entry(leaf, action);
            uint32_t *resident = child_entry & PTE_NONE ? &to->protected_pages : &to->leaf_pages;
            if (*resident > UINT32_MAX - pages || ((child_entry & PTE_COW) && to->cow_pages > UINT32_MAX - pages))
                return ARCH_MMU_STATUS_STATE;
            uint64_t *slot;
            enum arch_mmu_status status = walk_order(to, v, order, 1, &slot);
            if (status) return status;
            if (*slot) return ARCH_MMU_STATUS_CONFLICT;
            if (physical_page_acquire_order(from->allocator, child_entry & PTE_ADDRESS, order))
                la_virt_fatal("fork ref");
            *slot = child_entry;
            *resident += pages;
            if (child_entry & PTE_COW) to->cow_pages += pages;
            if (!(child_entry & (PTE_NONE | PTE_NX))) *executable = 1;
            resident_peak(to);
        }
    }
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_fork_prepare_span(struct arch_mmu_user_space *to,struct arch_mmu_user_space *from,
    int (*shared)(void *,uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *context,
    const uint64_t *policy_end)
{
    if (!live(from)) return ARCH_MMU_STATUS_STATE;
    struct arch_mmu_page_table kernel={.allocator=from->allocator,.state=ARCH_MMU_STATE_ACTIVE};
    enum arch_mmu_status status=arch_mmu_user_space_init(to,from->allocator,&kernel);
    if (status!=ARCH_MMU_STATUS_OK) return status;
    int executable = 0;
    status=fork_tree(to,from,from->root_address,2,0,shared,copy_pinned,context,policy_end,&executable);
    if (status!=ARCH_MMU_STATUS_OK) return status;
    /* The first context activation publishes the child root and flushes user
     * translations. Only the separate commit modifies parent permissions. */
    if (executable) arch_mmu_sync_instructions();
    return ARCH_MMU_STATUS_OK;
}
enum arch_mmu_status arch_mmu_user_space_fork_prepare(struct arch_mmu_user_space *to,
    struct arch_mmu_user_space *from, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *context)
{
    return arch_mmu_user_space_fork_prepare_span(to, from, policy, copy_pinned, context, NULL);
}
enum arch_mmu_status arch_mmu_user_space_fork(struct arch_mmu_user_space *to,
    struct arch_mmu_user_space *from, int (*shared)(void *, uint64_t), void *context)
{
    enum arch_mmu_status status = arch_mmu_user_space_fork_prepare(to, from, shared, NULL, context);
    if (status) return status;
    int changed = 0;
    status = arch_mmu_user_space_fork_commit(from, to, NULL, shared, context, &changed);
    if (changed) flush_user();
    return status;
}
enum arch_mmu_status arch_mmu_user_resolve_cow(struct arch_mmu_user_space *s,uint64_t v,uint32_t perms)
{
    uint64_t *slot;
    enum arch_mmu_status status=walk(s,v,0,&slot);
    if (status!=ARCH_MMU_STATUS_OK) return status;
    uint64_t old=*slot;
    if (!(old&PTE_COW) || (old&PTE_NONE)) return ARCH_MMU_STATUS_NOT_MAPPED;
    uint64_t physical=old&PTE_ADDRESS, replacement=physical; uint32_t refs;
    if (physical_page_reference_count(s->allocator,physical,&refs)!=PHYSICAL_PAGE_STATUS_OK || !refs) la_virt_fatal("COW ref");
    if (refs>1) {
        if (physical_page_allocate(s->allocator,&replacement)!=PHYSICAL_PAGE_STATUS_OK) return ARCH_MMU_STATUS_NO_MEMORY;
        memcpy(table(s,replacement),table(s,physical),BOAROS_PAGE_SIZE); s->cow_copies++;
    } else s->cow_in_place++;
    *slot=encode(replacement,perms,0); s->cow_pages--;
    arch_mmu_flush_address(v);
    if (replacement!=physical && physical_page_release(s->allocator,physical)!=PHYSICAL_PAGE_STATUS_OK) la_virt_fatal("COW release");
    if (perms&ARCH_MMU_EXECUTE) arch_mmu_sync_instructions();
    return ARCH_MMU_STATUS_OK;
}

int arch_dma_image_address(uint64_t address,uint64_t size,uint64_t *physical)
{
    extern unsigned char __kernel_start[],__kernel_end[];
    uint64_t start=(uintptr_t)__kernel_start,end=(uintptr_t)__kernel_end;
    if(!physical || !size || address<start || address>=end || size>end-address)return 0;
    return arch_direct_map_va_to_pa(address,size,physical)==ARCH_DIRECT_MAP_STATUS_OK;
}
