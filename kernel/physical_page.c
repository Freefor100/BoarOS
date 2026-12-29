#include <kernel/memory_cgroup.h>
#include <kernel/cost.h>
#include <kernel/irq.h>
#include <kernel/console.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mte.h>
#endif

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* 宿主/无终端平台可没有该hook；已有同步sink仍可输出。 */
extern void kernel_console_emergency_begin(void) __attribute__((weak));
extern unsigned kernel_stack_cache_reclaim(struct physical_page_allocator *) __attribute__((weak));

#define PHYSICAL_PAGE_ALLOCATOR_INITIALIZED UINT32_C(0x50414745)
#define PHYSICAL_PAGE_ALLOCATOR_FINALIZED UINT32_C(0x42554459)
#define PHYSICAL_PAGE_NONE UINT64_MAX
#define PHYSICAL_PAGE_INDEX_NONE UINT32_MAX

static void note_allocated_peak(struct physical_page_allocator *allocator)
{
#if BOAROS_COST_DIAGNOSTICS
    uint64_t current = allocator->total_pages - allocator->available_pages;
    if (current > allocator->allocated_peak_pages) allocator->allocated_peak_pages = current;
#else
    (void)allocator;
#endif
}

enum physical_page_state {
    PHYSICAL_PAGE_STATE_ALLOCATED_HEAD = 0,
    PHYSICAL_PAGE_STATE_ALLOCATED_TAIL,
    PHYSICAL_PAGE_STATE_CANDIDATE,
    PHYSICAL_PAGE_STATE_FREE_HEAD,
    PHYSICAL_PAGE_STATE_FREE_TAIL,
    PHYSICAL_PAGE_STATE_INTERNAL,
};

/* Allocated heads use the free-list words for an optional memory owner. */
struct physical_page_metadata {
    uint32_t next;
    uint32_t previous;
    uint32_t reference_count;
    uint8_t order;
    uint8_t state;
    uint16_t cache_state;
};

struct physical_page_root
{
    uint64_t address;
    uint64_t node_offset;
    uint32_t first_page_index;
    uint32_t order;
    uint32_t range_index;
    uint32_t reserved;
};

enum buddy_state
{
    BUDDY_INACTIVE = 0,
    BUDDY_FREE,
    BUDDY_SPLIT,
    BUDDY_ALLOCATED,
    BUDDY_INTERNAL
};

struct page_work
{
    struct kernel_raw_guard guard;
    uintptr_t interrupts;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag;
    uint64_t start, checked, written;
#endif
};

static void page_work_begin(struct page_work *work, const struct physical_page_allocator *allocator)
{
    if (allocator && allocator->initialized == PHYSICAL_PAGE_ALLOCATOR_INITIALIZED)
        kernel_raw_lock_acquire((struct kernel_raw_lock *)&allocator->lock, &work->guard);
    else work->interrupts = arch_interrupt_save();
#if BOAROS_COST_DIAGNOSTICS
    work->tag = kernel_cost_capture();
    if (work->tag.epoch) work->start = kernel_cost_clock();
#endif
}

static void page_work_end(struct page_work *work)
{
#if BOAROS_COST_DIAGNOSTICS
    uint64_t elapsed = work->tag.epoch ? kernel_cost_clock() - work->start : 0;
#endif
    /* 先结束元数据计时并恢复IRQ，集中发布不能扩张每条记录的临界区。 */
    if (work->guard.lock) kernel_raw_lock_release(&work->guard);
    else arch_interrupt_restore(work->interrupts);
#if BOAROS_COST_DIAGNOSTICS
    if (work->tag.epoch)
        kernel_cost_page_metadata(work->tag, work->checked, work->written, elapsed);
#endif
}
#define PAGE_METADATA_SCOPE(name, allocator) \
    struct page_work name __attribute__((cleanup(page_work_end))) = {0}; \
    page_work_begin(&name, (allocator))

/* Borrowing a COW source and returning both base-page references never
 * schedule or call into the compound-page recycler. On UP the IRQ mask
 * excludes all other allocator users for these bounded operations. */
#if BOAROS_MAX_CPUS == 1 && !BOAROS_COST_DIAGNOSTICS && !BOAROS_LOCK_DEBUG
#define PAGE_REFERENCE_SCOPE(name, allocator) \
    KERNEL_IRQ_SCOPE(name##_irq); \
    struct page_work name = {0}
#else
#define PAGE_REFERENCE_SCOPE(name, allocator) PAGE_METADATA_SCOPE(name, allocator)
#endif

static void page_checked(struct page_work *work)
{
#if BOAROS_COST_DIAGNOSTICS
    if (work)
        work->checked++;
#else
    (void)work;
#endif
}
static void page_written(struct page_work *work)
{
#if BOAROS_COST_DIAGNOSTICS
    if (work)
        work->written++;
#else
    (void)work;
#endif
}

_Static_assert(sizeof(struct physical_page_metadata) == 16U,
               "physical page metadata must remain compact");

static const struct physical_page_root *
root_for_page(const struct physical_page_allocator *, uint32_t, struct page_work *);
static const struct physical_page_root *
root_for_address(const struct physical_page_allocator *, uint64_t, struct page_work *);

static int allocator_initialized(
    const struct physical_page_allocator *allocator)
{
    return allocator != 0 &&
           allocator->initialized == PHYSICAL_PAGE_ALLOCATOR_INITIALIZED;
}

int physical_page_allocator_is_finalized(
    const struct physical_page_allocator *allocator)
{
    return allocator_initialized(allocator) &&
           allocator->finalized == PHYSICAL_PAGE_ALLOCATOR_FINALIZED;
}

static int range_end(uint64_t base, uint64_t size, uint64_t *end)
{
    if (size > UINT64_MAX - base) {
        return 0;
    }

    *end = base + size;
    return 1;
}

static int address_was_allocated(
    const struct physical_page_allocator *allocator,
    uint64_t address)
{
    uint32_t index;

    if ((address & BOAROS_PAGE_MASK) != 0U) {
        return 0;
    }

    for (index = 0U; index < allocator->range_count; index++) {
        const struct physical_page_range *range = &allocator->ranges[index];

        if (address >= range->base && address < range->next) {
            return 1;
        }
    }

    return 0;
}

static const struct physical_page_range *page_range_for_address(
    const struct physical_page_allocator *allocator, uint64_t address, struct page_work *work)
{
    for (uint32_t index = 0; index < allocator->range_count; index++) {
        const struct physical_page_range *range = &allocator->ranges[index];
        page_checked(work);
        if (address - range->base < range->end - range->base) return range;
    }
    return NULL;
}

static int page_lookup_work(
    const struct physical_page_allocator *allocator,
    uint64_t address,
    uint32_t *range_index,
    uint32_t *page_index, struct page_work *work)
{
    if (address & BOAROS_PAGE_MASK) return 0;
    /* Flat metadata is indexed by the immutable boot ranges. Only buddy
     * tree mutations and allocation-order queries need the root directory. */
    const struct physical_page_range *range = page_range_for_address(allocator, address, work);
    if (!range) return 0;
    uint64_t flat = range->first_page_index + ((address - range->base) >> BOAROS_PAGE_SHIFT);
    if (flat >= allocator->total_pages || flat > UINT32_MAX) return 0;
    if (range_index) *range_index = (uint32_t)(range - allocator->ranges);
    if (page_index) *page_index = (uint32_t)flat;
    return 1;
}

static int page_lookup(const struct physical_page_allocator *a, uint64_t address,
                       uint32_t *range, uint32_t *page)
{
    return page_lookup_work(a,address,range,page,0);
}

static void release_diagnostic_text(const char *text)
{
    while (*text != '\0') {
        kernel_console_putc(*text++);
    }
}

static void release_diagnostic_hex(uint64_t value)
{
    static const char digits[] = "0123456789abcdef";
    char buffer[sizeof(value) * 2U];
    uint32_t length = 0U;

    release_diagnostic_text("0x");
    do {
        buffer[length++] = digits[value & 0xfU];
        value >>= 4U;
    } while (value != 0U);
    while (length != 0U) {
        kernel_console_putc(buffer[--length]);
    }
}

static void physical_page_release_fatal(
    const struct physical_page_allocator *allocator,
    uint64_t address,
    uint32_t order,
    const char *reason,
    uint64_t metadata_address) __attribute__((cold, noreturn));

static void physical_page_release_fatal(
    const struct physical_page_allocator *allocator,
    uint64_t address,
    uint32_t order,
    const char *reason,
    uint64_t metadata_address)
{
    uint32_t page_index;

    /* Fatal 输出只走同步硬件 sink，不分配、回收或唤醒日志等待者。 */
    if (kernel_console_emergency_begin) kernel_console_emergency_begin();
    release_diagnostic_text("BoarOS: physical page release fatal reason=");
    release_diagnostic_text(reason);
    release_diagnostic_text(" address=");
    release_diagnostic_hex(address);
    release_diagnostic_text(" requested_order=");
    release_diagnostic_hex(order);
    if (allocator_initialized(allocator)) {
        release_diagnostic_text(" available=");
        release_diagnostic_hex(allocator->available_pages);
        release_diagnostic_text(" total=");
        release_diagnostic_hex(allocator->total_pages);
    }
    /* 非法地址及 bootstrap 没有可信 metadata；不追踪 next/previous 指针。 */
    if (physical_page_allocator_is_finalized(allocator) &&
        allocator->metadata != 0 &&
        page_lookup(allocator, metadata_address, 0, &page_index)) {
        const struct physical_page_metadata *metadata =
            &allocator->metadata[page_index];

        release_diagnostic_text(" metadata_address=");
        release_diagnostic_hex(metadata_address);
        release_diagnostic_text(" page_index=");
        release_diagnostic_hex(page_index);
        release_diagnostic_text(" state=");
        release_diagnostic_hex(metadata->state);
        release_diagnostic_text(" stored_order=");
        release_diagnostic_hex(metadata->order);
        release_diagnostic_text(" references=");
        release_diagnostic_hex(metadata->reference_count);
        release_diagnostic_text(" next=");
        release_diagnostic_hex(metadata->next);
        release_diagnostic_text(" previous=");
        release_diagnostic_hex(metadata->previous);
        release_diagnostic_text(" cache_state=");
        release_diagnostic_hex(__atomic_load_n(&metadata->cache_state,__ATOMIC_RELAXED));
    }
    kernel_console_putc('\n');
    __builtin_trap();
}

static int read_recycled_node(
    const struct physical_page_allocator *allocator,
    uint64_t address,
    uint64_t *value)
{
    const unsigned char *bytes = allocator->access(address);
    uint64_t result = 0U;
    uint32_t index;

    if (bytes == 0) {
        return 0;
    }
    for (index = 0U; index < sizeof(result); index++) {
        result |= (uint64_t)bytes[index] << (index * 8U);
    }

    *value = result;
    return 1;
}

static int write_recycled_node(
    const struct physical_page_allocator *allocator,
    uint64_t address,
    uint64_t value)
{
    unsigned char *bytes = allocator->access(address);
    uint32_t index;

    if (bytes == 0) {
        return 0;
    }
    for (index = 0U; index < sizeof(value); index++) {
        bytes[index] = (unsigned char)(value >> (index * 8U));
    }

    return 1;
}

enum physical_page_status physical_page_allocator_init(
    struct physical_page_allocator *allocator,
    const struct boot_memory_layout *layout)
{
    struct physical_page_allocator result;
    uint64_t previous_end = 0U;
    uint32_t index;

    if (allocator == 0 || layout == 0 || layout->usable_count == 0U ||
        layout->usable_count > BOOT_MEMORY_MAX_USABLE_RANGES) {
        return PHYSICAL_PAGE_STATUS_INVALID;
    }

    kernel_raw_lock_init(&result.lock, KERNEL_RAW_RANK_PAGE);
    result.reclaim_hooks = (struct physical_page_reclaim_hooks){0};
    result.compound_recycler = (struct physical_page_compound_recycler){0};
    result.lazy_reclaim = 0;
    result.shared_anon_pages = 0;
    result.transparent_huge_pages = 0;
    result.buffer_bytes = 0;
    result.buffer_context = 0;
    result.total_pages = 0U;
    result.available_pages = 0U;
#if BOAROS_COST_DIAGNOSTICS
    result.allocated_peak_pages = 0;
#endif
    result.recycled_head = PHYSICAL_PAGE_NONE;
    result.pipe_spares[0] = result.pipe_spares[1] = 0;
#if PHYSICAL_PAGE_PIPE_CACHES
    for (index=0;index<PHYSICAL_PAGE_PIPE_CACHES;index++) result.pipe_caches[index]=0;
#endif
    result.base_spare_count = 0;
    for (index = 0; index < PHYSICAL_PAGE_BASE_BATCH; index++) result.base_spares[index] = 0;
#if BOAROS_USER_SMP
    for (index = 0; index < BOAROS_MAX_CPUS; index++) result.local_base[index].range = 0;
#endif
    result.metadata_address = PHYSICAL_PAGE_NONE;
    result.metadata_pages = 0U;
    result.range_count = 0U;
    result.initialized = 0U;
    result.finalized = 0U;
    result.reclaiming = 0U;
    result.access = 0;
    result.metadata = 0;
    result.roots = 0;
    result.tree = 0;
    result.tree_nodes = 0;
    result.root_count = 0;
    for (index = 0U; index <= PHYSICAL_PAGE_MAX_ORDER; index++) {
        result.free_heads[index] = PHYSICAL_PAGE_INDEX_NONE;
    }
    for (index = 0U; index < BOOT_MEMORY_MAX_USABLE_RANGES; index++) {
        result.ranges[index].base = 0U;
        result.ranges[index].next = 0U;
        result.ranges[index].end = 0U;
        result.ranges[index].first_page_index = 0U;
    }

    for (index = 0U; index < layout->usable_count; index++) {
        uint64_t base = layout->usable[index].base;
        uint64_t size = layout->usable[index].size;
        uint64_t end;
        uint64_t aligned_base;
        uint64_t aligned_end;
        uint64_t page_count;

        if (size == 0U || !range_end(base, size, &end) ||
            (index > 0U && base < previous_end)) {
            return PHYSICAL_PAGE_STATUS_INVALID;
        }
        previous_end = end;

        if (base > UINT64_MAX - BOAROS_PAGE_MASK) {
            continue;
        }
        aligned_base = (base + BOAROS_PAGE_MASK) & ~BOAROS_PAGE_MASK;
        aligned_end = end & ~BOAROS_PAGE_MASK;
        if (aligned_base >= aligned_end) {
            continue;
        }

        page_count = (aligned_end - aligned_base) >> BOAROS_PAGE_SHIFT;
        if (page_count > UINT32_MAX - result.total_pages) {
            return PHYSICAL_PAGE_STATUS_INVALID;
        }

        result.ranges[result.range_count].base = aligned_base;
        result.ranges[result.range_count].next = aligned_base;
        result.ranges[result.range_count].end = aligned_end;
        result.ranges[result.range_count].first_page_index =
            (uint32_t)result.total_pages;
        result.range_count++;
        result.total_pages += page_count;
    }

    if (result.total_pages == 0U) {
        return PHYSICAL_PAGE_STATUS_EMPTY;
    }

    result.available_pages = result.total_pages;
    result.initialized = PHYSICAL_PAGE_ALLOCATOR_INITIALIZED;
    *allocator = result;
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status physical_page_allocator_bind_access(
    struct physical_page_allocator *allocator,
    physical_page_access_fn access)
{
    if (!allocator_initialized(allocator) || access == 0) {
        return PHYSICAL_PAGE_STATUS_INVALID;
    }
    if (allocator->access != 0) {
        return PHYSICAL_PAGE_STATUS_STATE;
    }

    allocator->access = access;
    return PHYSICAL_PAGE_STATUS_OK;
}

static enum physical_page_status physical_page_allocate_bootstrap(
    struct physical_page_allocator *allocator,
    uint64_t *address)
{
    KERNEL_IRQ_SCOPE(irq);
    uint32_t index;

    if (allocator->available_pages == 0U) {
        return PHYSICAL_PAGE_STATUS_EMPTY;
    }

    if (allocator->recycled_head != PHYSICAL_PAGE_NONE) {
        uint64_t result = allocator->recycled_head;
        uint64_t next;

        if (allocator->access == 0) {
            return PHYSICAL_PAGE_STATUS_STATE;
        }
        if (!address_was_allocated(allocator, result)) {
            return PHYSICAL_PAGE_STATUS_INVALID;
        }
        if (!read_recycled_node(allocator, result, &next)) {
            return PHYSICAL_PAGE_STATUS_INVALID;
        }
        if (next != PHYSICAL_PAGE_NONE &&
            !address_was_allocated(allocator, next)) {
            return PHYSICAL_PAGE_STATUS_INVALID;
        }

        allocator->recycled_head = next;
        __atomic_store_n(&allocator->available_pages,allocator->available_pages-1,__ATOMIC_RELAXED);
        note_allocated_peak(allocator);
        *address = result;
        return PHYSICAL_PAGE_STATUS_OK;
    }

    for (index = 0U; index < allocator->range_count; index++) {
        struct physical_page_range *range = &allocator->ranges[index];

        if (range->next < range->end) {
            uint64_t result = range->next;

            range->next += BOAROS_PAGE_SIZE;
            __atomic_store_n(&allocator->available_pages,allocator->available_pages-1,__ATOMIC_RELAXED);
            note_allocated_peak(allocator);
            *address = result;
            return PHYSICAL_PAGE_STATUS_OK;
        }
    }

    return PHYSICAL_PAGE_STATUS_INVALID;
}

static void physical_page_release_bootstrap(
    struct physical_page_allocator *allocator,
    uint64_t address)
{
    uint64_t current;
    uint64_t scanned = 0U;

    if (!address_was_allocated(allocator, address)) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "bootstrap-address", address);
    }
    if (allocator->access == 0) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "bootstrap-access", address);
    }

    current = allocator->recycled_head;
    while (current != PHYSICAL_PAGE_NONE &&
           scanned < allocator->total_pages) {
        if (current == address) {
            physical_page_release_fatal(allocator, address, 0U,
                                        "bootstrap-already-free", current);
        }
        if (!address_was_allocated(allocator, current)) {
            physical_page_release_fatal(allocator, address, 0U,
                                        "bootstrap-chain-address", current);
        }
        if (!read_recycled_node(allocator, current, &current)) {
            physical_page_release_fatal(allocator, address, 0U,
                                        "bootstrap-chain-access", current);
        }
        scanned++;
    }
    if (current != PHYSICAL_PAGE_NONE) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "bootstrap-chain-cycle", current);
    }
    if (allocator->available_pages >= allocator->total_pages) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "bootstrap-available-count", address);
    }

    if (!write_recycled_node(allocator, address, allocator->recycled_head)) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "bootstrap-release-access", address);
    }
    allocator->recycled_head = address;
    __atomic_store_n(&allocator->available_pages,allocator->available_pages+1,__ATOMIC_RELAXED);
}

static uint64_t order_page_count(uint32_t order) { return UINT64_C(1) << order; }

static uint32_t largest_fitting_order(uint64_t address, uint64_t pages)
{
    uint32_t order = PHYSICAL_PAGE_MAX_ORDER;
    while (order && ((address & ((order_page_count(order) << BOAROS_PAGE_SHIFT) - 1)) ||
                     order_page_count(order) > pages))
        order--;
    return order;
}

static int root_valid(const struct physical_page_allocator *a, const struct physical_page_root *r)
{
    if (r->order > PHYSICAL_PAGE_MAX_ORDER || r->reserved || r->range_index >= a->range_count)
        return 0;
    const struct physical_page_range *range = &a->ranges[r->range_index];
    uint64_t n = order_page_count(r->order), bytes = n << BOAROS_PAGE_SHIFT;
    uint64_t range_pages = (range->end - range->base) >> BOAROS_PAGE_SHIFT;
    if (r->first_page_index < range->first_page_index || n > a->total_pages || n > range_pages ||
        (uint64_t)r->first_page_index - range->first_page_index > range_pages - n ||
        r->first_page_index > a->total_pages - n ||
        r->address != range->base + (((uint64_t)r->first_page_index - range->first_page_index)
                                     << BOAROS_PAGE_SHIFT) ||
        (r->address & (bytes - 1)) || r->address >= range->end || bytes > range->end - r->address ||
        r->node_offset > a->tree_nodes || 2 * n - 1 > a->tree_nodes - r->node_offset)
        return 0;
    return 1;
}

static const struct physical_page_root *root_for_page(const struct physical_page_allocator *a,
                                                      uint32_t page, struct page_work *work)
{
    uint32_t lo = 0, hi = a->root_count;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        page_checked(work);
        if (a->roots[mid].first_page_index <= page)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return 0;
    const struct physical_page_root *r = &a->roots[lo - 1];
    page_checked(work);
    if (!root_valid(a, r))
        __builtin_trap();
    return (uint64_t)page - r->first_page_index < order_page_count(r->order) ? r : 0;
}

/* Keep the binary-search loop inside a code page: QEMU otherwise splits every iteration. */
static __attribute__((aligned(256))) const struct physical_page_root *root_for_address(const struct physical_page_allocator *a,
                                                         uint64_t address, struct page_work *work)
{
    uint32_t lo = 0, hi = a->root_count;
    while (lo < hi)
    {
        uint32_t mid = lo + (hi - lo) / 2;
        page_checked(work);
        if (a->roots[mid].address <= address)
            lo = mid + 1;
        else
            hi = mid;
    }
    if (!lo)
        return 0;
    const struct physical_page_root *r = &a->roots[lo - 1];
    page_checked(work);
    if (!root_valid(a, r))
        __builtin_trap();
    return address - r->address < (order_page_count(r->order) << BOAROS_PAGE_SHIFT) ? r : 0;
}

/* 根extent已验证；owner walk的深度d<=H，节点在[2^d-1,2^(d+1)-2]。
 * IRQ区内目录不变，仍逐层验证祖先状态；不重复验证同一个索引上界。 */
static inline unsigned tree_read(const struct physical_page_allocator *a,
                                 const struct physical_page_root *root, uint64_t node,
                                 struct page_work *work)
{
    uint64_t bit = (root->node_offset + node) * 3, byte = bit / 8;
    unsigned shift = bit % 8, value = a->tree[byte];
    if (shift > 5)
        value |= (unsigned)a->tree[byte + 1] << 8;
    page_checked(work);
    return (value >> shift) & 7U;
}

static unsigned tree_get(const struct physical_page_allocator *a,
                         const struct physical_page_root *root, uint64_t node,
                         struct page_work *work)
{
    uint64_t index = root->node_offset + node;
    if (node >= 2 * order_page_count(root->order) - 1 || index >= a->tree_nodes)
        __builtin_trap();
    return tree_read(a, root, node, work);
}

static void tree_set(struct physical_page_allocator *a, const struct physical_page_root *root,
                     uint64_t node, unsigned state, struct page_work *work)
{
    uint64_t index = root->node_offset + node;
    if (state > BUDDY_INTERNAL || node >= 2 * order_page_count(root->order) - 1 ||
        index >= a->tree_nodes)
        __builtin_trap();
    uint64_t bit = index * 3, byte = bit / 8;
    unsigned shift = bit % 8, value = a->tree[byte];
    if (shift > 5)
        value |= (unsigned)a->tree[byte + 1] << 8;
    value = (value & ~(7U << shift)) | state << shift;
    a->tree[byte] = value;
    if (shift > 5)
        a->tree[byte + 1] = value >> 8;
    page_written(work);
}

struct buddy_owner
{
    const struct physical_page_root *root;
    uint64_t node;
    uint32_t first, order;
    unsigned state;
};

static int owner_walk(const struct physical_page_allocator *a, const struct physical_page_root *r,
                      uint32_t page, struct buddy_owner *owner, struct page_work *work)
{
    *owner = (struct buddy_owner){r, 0, r->first_page_index, r->order, 0};
    for (;;)
    {
        owner->state = tree_read(a, r, owner->node, work);
        if (owner->state != BUDDY_SPLIT)
            return owner->state >= BUDDY_FREE && owner->state <= BUDDY_INTERNAL;
        if (!owner->order)
            return 0;
        owner->order--;
        unsigned right = (uint64_t)page - owner->first >= order_page_count(owner->order);
        owner->node = 2 * owner->node + 1 + right;
        if (right)
            owner->first += (uint32_t)order_page_count(owner->order);
    }
}

static int owner_find(const struct physical_page_allocator *a, uint32_t page,
                      struct buddy_owner *owner, struct page_work *work)
{
    const struct physical_page_root *r = root_for_page(a, page, work);
    return r && owner_walk(a, r, page, owner, work);
}

/* 0是参数/范围拒绝，-1是权威损坏；完整祖先链只走一次。 */
static int owner_at_address(const struct physical_page_allocator *a, uint64_t address,
                            uint32_t *page, struct buddy_owner *owner, struct page_work *work)
{
    if (address & BOAROS_PAGE_MASK)
        return 0;
    const struct physical_page_root *r = root_for_address(a, address, work);
    if (!r)
        return 0;
    *page = r->first_page_index + (uint32_t)((address - r->address) >> BOAROS_PAGE_SHIFT);
    const struct physical_page_metadata *hint = &a->metadata[*page];
    page_checked(work);
    uint32_t offset = *page - r->first_page_index;
    if (hint->state == PHYSICAL_PAGE_STATE_ALLOCATED_HEAD && hint->order <= r->order &&
        !(offset & (order_page_count(hint->order) - 1)))
    {
        unsigned depth = r->order - hint->order;
        uint64_t node = (order_page_count(depth) - 1) + (offset >> hint->order);
        /* 旧尾载荷只给候选位置；ALLOCATED活动节点才证明owner。
         * 合法合并先退休子节点，过期hint不能越过INACTIVE。祖先损坏由
         * 修改路径/完整审计发现，只读快路径不宣称检查完整祖先关系。 */
        if (tree_get(a, r, node, work) == BUDDY_ALLOCATED)
        {
            *owner = (struct buddy_owner){r, node, *page, hint->order, BUDDY_ALLOCATED};
            return 1;
        }
    }
    return owner_walk(a, r, *page, owner, work) ? 1 : -1;
}

static uint64_t owner_address(const struct buddy_owner *owner)
{
    return owner->root->address +
           (((uint64_t)owner->first - owner->root->first_page_index) << BOAROS_PAGE_SHIFT);
}

static void mark_head(struct physical_page_allocator *a, uint32_t page, unsigned order,
                      enum physical_page_state state, struct page_work *work)
{
    a->metadata[page] =
        (struct physical_page_metadata){PHYSICAL_PAGE_INDEX_NONE,
                                        PHYSICAL_PAGE_INDEX_NONE,
                                        state == PHYSICAL_PAGE_STATE_ALLOCATED_HEAD ? 1U : 0U,
                                        order,
                                        state,
                                        0};
    page_written(work);
}

#define PAGE_STATE_CGROUP (1U<<14)
#define PAGE_CHARGE_MASK 3U
_Static_assert(CG_MEM_SHMEM<=PAGE_CHARGE_MASK,"charge class bits");

static struct kernel_cgroup *page_cgroup_owner(const struct physical_page_metadata *m)
{
    if (!(m->cache_state&PAGE_STATE_CGROUP)) return NULL;
    return (struct kernel_cgroup *)(uintptr_t)((uint64_t)m->previous<<32|m->next);
}

static void set_cgroup_owner(struct physical_page_metadata *m,struct kernel_cgroup *owner)
{
    uint64_t pointer=(uintptr_t)owner;
    m->next=(uint32_t)pointer;m->previous=(uint32_t)(pointer>>32);
    m->cache_state|=PAGE_STATE_CGROUP;
}

void physical_page_set_cgroup_owner(struct physical_page_allocator *allocator,
    uint64_t address,struct kernel_cgroup *owner,enum kernel_memory_class type)
{
    PAGE_METADATA_SCOPE(work,allocator);
    uint32_t index;
    if(!page_lookup_work(allocator,address,NULL,&index,&work))__builtin_trap();
    struct physical_page_metadata *m=&allocator->metadata[index];
    if(m->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || !m->reference_count ||
       (m->cache_state&PAGE_STATE_CGROUP))__builtin_trap();
    set_cgroup_owner(m,owner);
    m->cache_state|=type;
}

/* The caller holds a live cache entry, so final release cannot race the lookup. */
struct kernel_cgroup *physical_page_charge_owner(struct physical_page_allocator *a,uint64_t address)
{
    uint32_t index;
    if (!page_lookup(a,address,NULL,&index)) __builtin_trap();
    return page_cgroup_owner(&a->metadata[index]);
}

/* The two link fields can hold a memory-cgroup owner on allocated heads. */
static inline int head_links_valid(const struct physical_page_metadata *m)
{
    return (m->cache_state & PAGE_STATE_CGROUP) ||
        (m->next == PHYSICAL_PAGE_INDEX_NONE && m->previous == PHYSICAL_PAGE_INDEX_NONE);
}

static int head_valid(const struct physical_page_allocator *a, const struct buddy_owner *owner,
                      struct page_work *work)
{
    const struct physical_page_metadata *m = &a->metadata[owner->first];
    page_checked(work);
    if (m->order != owner->order)
        return 0;
    if (owner->state == BUDDY_FREE)
        return m->state == PHYSICAL_PAGE_STATE_FREE_HEAD && !m->reference_count && !m->cache_state;
    if (!head_links_valid(m)) return 0;
    if (owner->state == BUDDY_INTERNAL)
        return m->state == PHYSICAL_PAGE_STATE_INTERNAL && !m->reference_count && !m->cache_state;
    return owner->state == BUDDY_ALLOCATED && m->state == PHYSICAL_PAGE_STATE_ALLOCATED_HEAD &&
           m->reference_count;
}

/* Linux's stable /proc/kpageflags bit positions. The cache owns the mutable
 * bits; allocator state is sampled independently under its existing lock. */
enum {
    PAGE_FLAG_DIRTY = 1U << 4, PAGE_FLAG_WRITEBACK = 1U << 8, PAGE_FLAG_BUDDY = 1U << 10,
    PAGE_STATE_MEMORY_DIRTY = 1U << 9,
    PAGE_STATE_COLD = 1U << 11, PAGE_STATE_THP = 1U << 15, PAGE_FLAG_COMPOUND_HEAD = 1U << 15,
    PAGE_FLAG_COMPOUND_TAIL = 1U << 16, PAGE_FLAG_THP = 1U << 22,
#if defined(BOAROS_ARCH_AARCH64)
    PAGE_STATE_MTE_PREPARING = 1U << 12, PAGE_STATE_MTE_READY = 1U << 13,
    PAGE_STATE_MTE_MASK = PAGE_STATE_MTE_PREPARING | PAGE_STATE_MTE_READY,
#else
    PAGE_STATE_MTE_MASK = 0,
#endif
};

int physical_page_mark_cold(struct physical_page_allocator *a,uint64_t address)
{
    PAGE_METADATA_SCOPE(work,a);
    uint32_t index;
    if(!page_lookup_work(a,address,NULL,&index,&work))__builtin_trap();
    struct physical_page_metadata *m=&a->metadata[index];
    if(m->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || !m->reference_count)__builtin_trap();
    if(m->order || m->reference_count!=1)return 0;
    m->cache_state|=PAGE_STATE_COLD;
    return 1;
}

int physical_page_is_cold(const struct physical_page_allocator *a,uint64_t address)
{
    uint32_t index;
    if(!page_lookup(a,address,NULL,&index))__builtin_trap();
    return (__atomic_load_n(&a->metadata[index].cache_state,__ATOMIC_RELAXED)&PAGE_STATE_COLD)!=0;
}

#if defined(BOAROS_ARCH_AARCH64) || defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_2)
static void replace_page_state_bits(struct physical_page_metadata *page, uint16_t mask, uint16_t bits)
{
    uint16_t previous = __atomic_load_n(&page->cache_state, __ATOMIC_RELAXED);
    do {
        uint16_t next = (previous & ~mask) | bits;
        if (__atomic_compare_exchange_n(&page->cache_state, &previous, next, 1,
                                        __ATOMIC_RELEASE, __ATOMIC_RELAXED)) return;
    } while (1);
}
#endif

#if defined(BOAROS_ARCH_AARCH64)
static struct physical_page_metadata *allocated_tag_metadata(struct physical_page_allocator *a,
    uint64_t physical, unsigned order)
{
    uint32_t index;
    if (!page_lookup(a, physical, NULL, &index)) __builtin_trap();
    struct physical_page_metadata *page = &a->metadata[index];
    /* Holding the allocation reference excludes free, reuse and splitting. */
    if (page->state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || page->order != order)
        __builtin_trap();
    return page;
}

static int begin_tag_preparation(struct physical_page_metadata *page)
{
    /* The frame's first publisher initializes the tags. Keep its CPU
     * available until publication so a second mapper can wait without a
     * scheduler dependency. A fresh allocation starts with neither bit. */
    uint16_t state = __atomic_load_n(&page->cache_state, __ATOMIC_ACQUIRE);
    for (;;) {
        if (state & PAGE_STATE_MTE_READY) return 0;
        if (!(state & PAGE_STATE_MTE_PREPARING) &&
            __atomic_compare_exchange_n(&page->cache_state, &state, state | PAGE_STATE_MTE_PREPARING,
                                        1, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) return 1;
        __asm__ volatile("yield");
        state = __atomic_load_n(&page->cache_state, __ATOMIC_ACQUIRE);
    }
}

void aarch64_physical_prepare_mte_tags(struct physical_page_allocator *a, uint64_t physical, unsigned order)
{
    KERNEL_IRQ_SCOPE(irq);
    struct physical_page_metadata *page = allocated_tag_metadata(a, physical, order);
    if (!begin_tag_preparation(page)) return;
    aarch64_mte_clear_tags(physical, (uint64_t)BOAROS_PAGE_SIZE << order);
    replace_page_state_bits(page, PAGE_STATE_MTE_MASK, PAGE_STATE_MTE_READY);
}

int aarch64_physical_mte_tags_ready(struct physical_page_allocator *a, uint64_t physical, unsigned order)
{
    const struct physical_page_metadata *page = allocated_tag_metadata(a, physical, order);
    return (__atomic_load_n(&page->cache_state, __ATOMIC_ACQUIRE) & PAGE_STATE_MTE_READY) != 0;
}

int aarch64_physical_copy_mte_tags(struct physical_page_allocator *a, uint64_t destination,
                                   uint64_t source, unsigned order)
{
    if (!aarch64_physical_mte_tags_ready(a, source, order)) return 0;
    KERNEL_IRQ_SCOPE(irq);
    struct physical_page_metadata *copy = allocated_tag_metadata(a, destination, order);
    if (!begin_tag_preparation(copy)) __builtin_trap();
    aarch64_mte_copy_tags(destination, source, (uint64_t)BOAROS_PAGE_SIZE << order);
    replace_page_state_bits(copy, PAGE_STATE_MTE_MASK, PAGE_STATE_MTE_READY);
    return 1;
}
#endif

void physical_page_publish_cache_state(struct physical_page_allocator *allocator,
    uint64_t address, int dirty, int writeback)
{
    uint32_t index;
    if (!page_lookup(allocator,address,NULL,&index)) __builtin_trap();
    struct physical_page_metadata *page=&allocator->metadata[index];
    if (page->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || page->order) __builtin_trap();
    uint16_t flags = (dirty ? PAGE_FLAG_DIRTY : 0) | (writeback ? PAGE_FLAG_WRITEBACK : 0);
    uint16_t old=__atomic_load_n(&page->cache_state,__ATOMIC_RELAXED);
    if (old & PAGE_STATE_CGROUP) {
        struct kernel_cgroup *g=page_cgroup_owner(page);
        if ((old^flags)&PAGE_FLAG_DIRTY)
            kernel_cgroup_memory_adjust(g,CG_MEM_DIRTY,dirty?1:-1);
        if ((old^flags)&PAGE_FLAG_WRITEBACK)
            kernel_cgroup_memory_adjust(g,CG_MEM_WRITEBACK,writeback?1:-1);
    }
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active()) {
        replace_page_state_bits(page, PAGE_FLAG_DIRTY | PAGE_FLAG_WRITEBACK, flags);
        return;
    }
#endif
    __atomic_store_n(&page->cache_state, flags | (old & (PAGE_STATE_CGROUP | PAGE_CHARGE_MASK)), __ATOMIC_RELAXED);
}

uint32_t physical_page_mapped_index(const struct physical_page_allocator *a,
    uint64_t address, int *cache_dirty)
{
    uint32_t index;
    if (!page_lookup(a,address,NULL,&index)) __builtin_trap();
    if (cache_dirty)
        *cache_dirty = !!(__atomic_load_n(&a->metadata[index].cache_state,
            __ATOMIC_RELAXED) & (PAGE_FLAG_DIRTY | PAGE_STATE_MEMORY_DIRTY));
    return index;
}

void physical_page_mark_memory_dirty(struct physical_page_allocator *a,uint64_t address)
{
    uint32_t index=physical_page_mapped_index(a,address,NULL);
    uint16_t *state=&a->metadata[index].cache_state;
    if (__atomic_load_n(state,__ATOMIC_RELAXED) & PAGE_STATE_MEMORY_DIRTY) return;
#if defined(BOAROS_ARCH_AARCH64) || defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_2)
    replace_page_state_bits(&a->metadata[index],PAGE_STATE_MEMORY_DIRTY,PAGE_STATE_MEMORY_DIRTY);
#else
    /* Older toolchains may need libatomic for subword compare-exchange. */
    PAGE_METADATA_SCOPE(work,a);
    uint16_t old=__atomic_load_n(state,__ATOMIC_RELAXED);
    __atomic_store_n(state,old|PAGE_STATE_MEMORY_DIRTY,__ATOMIC_RELAXED);
#endif
}

unsigned physical_page_flags_snapshot(struct physical_page_allocator *allocator,
    uint64_t first_frame, uint64_t *output, unsigned count)
{
    if (!physical_page_allocator_is_finalized(allocator) || !allocator->range_count) return 0;
    uint64_t limit=allocator->ranges[allocator->range_count-1].end>>BOAROS_PAGE_SHIFT;
    if (first_frame>=limit) return 0;
    if (count>PHYSICAL_PAGE_REFERENCE_BATCH_MAX) count=PHYSICAL_PAGE_REFERENCE_BATCH_MAX;
    if (count>limit-first_frame) count=(unsigned)(limit-first_frame);
    KERNEL_RAW_SCOPE(guard,&allocator->lock);
    const struct physical_page_root *root=NULL;
    uint64_t root_end=0;
    for (unsigned i=0; i<count; ++i) {
        uint64_t address=(first_frame+i)<<BOAROS_PAGE_SHIFT;
        if (address>=root_end) {
            root=root_for_address(allocator,address,NULL);
            root_end=root ? root->address+(order_page_count(root->order)<<BOAROS_PAGE_SHIFT) : 0;
        }
        output[i]=0;
        if (!root) continue;
        uint32_t index=root->first_page_index+(uint32_t)((address-root->address)>>BOAROS_PAGE_SHIFT);
        const struct physical_page_metadata *page=&allocator->metadata[index];
        struct buddy_owner owner;
        if (!owner_walk(allocator,root,index,&owner,NULL)) __builtin_trap();
        if (owner.state==BUDDY_ALLOCATED) {
            uint16_t flags = __atomic_load_n(&allocator->metadata[owner.first].cache_state, __ATOMIC_RELAXED) &
                ~(PAGE_STATE_CGROUP | PAGE_CHARGE_MASK | PAGE_STATE_MTE_MASK | PAGE_STATE_COLD |
                  PAGE_STATE_MEMORY_DIRTY);
            if (!owner.order && owner.first==index) output[i]=flags;
            else if (flags&PAGE_STATE_THP) output[i]=PAGE_FLAG_THP |
                (owner.first==index ? PAGE_FLAG_COMPOUND_HEAD : PAGE_FLAG_COMPOUND_TAIL);
        } else if (owner.state==BUDDY_FREE && owner.first==index &&
            page->state==PHYSICAL_PAGE_STATE_FREE_HEAD) output[i]=PAGE_FLAG_BUDDY;
    }
    return count;
}

/* The order list locates an exact buddy node. Under the allocator lock,
 * coalescing marks both child nodes inactive before publishing their parent
 * as free. Splitting does the reverse before publishing the new list heads.
 * A free node and its matching head therefore suffice for list edits. */
static int free_owner_at_order(const struct physical_page_allocator *a,
    uint32_t page, uint32_t order, struct buddy_owner *owner, struct page_work *work)
{
    const struct physical_page_root *root = root_for_page(a, page, work);
    if (!root || order > root->order) return 0;
    uint32_t offset = page - root->first_page_index;
    if (offset & (order_page_count(order) - 1)) return 0;
    uint64_t node = order_page_count(root->order - order) - 1 + (offset >> order);
    if (tree_get(a, root, node, work) != BUDDY_FREE) return 0;
#if BOAROS_LOCK_DEBUG
    for (uint64_t ancestor = node; ancestor;) {
        ancestor = (ancestor - 1) >> 1;
        if (tree_read(a, root, ancestor, work) != BUDDY_SPLIT) return 0;
    }
#endif
    *owner = (struct buddy_owner){root, node, page, order, BUDDY_FREE};
    return 1;
}

static int free_head_plain(const struct physical_page_allocator *a, uint32_t page, uint32_t order,
                           struct page_work *work)
{
    struct buddy_owner owner;
    return free_owner_at_order(a, page, order, &owner, work) && head_valid(a, &owner, work);
}

static int free_head_valid(const struct physical_page_allocator *a,
                           const struct buddy_owner *owner, struct page_work *work)
{
    if (owner->state != BUDDY_FREE || !head_valid(a, owner, work))
        return 0;
    uint32_t page = owner->first, order = owner->order;
    const struct physical_page_metadata *m = &a->metadata[page];
    if (m->previous == PHYSICAL_PAGE_INDEX_NONE)
    {
        page_checked(work);
        if (a->free_heads[order] != page)
            return 0;
    }
    else if (m->previous == page || !free_head_plain(a, m->previous, order, work) ||
             a->metadata[m->previous].next != page)
        return 0;
    if (m->next != PHYSICAL_PAGE_INDEX_NONE &&
        (m->next == page || !free_head_plain(a, m->next, order, work) ||
         a->metadata[m->next].previous != page))
        return 0;
    return 1;
}

/* 调用者持有IRQ元数据区且已检查该head/两邻居，摘链不重复走owner路径。 */
static void free_remove(struct physical_page_allocator *a, uint32_t page,
                        struct page_work *work)
{
    struct physical_page_metadata *m = &a->metadata[page];
    uint32_t previous = m->previous, next = m->next;
    if (previous == PHYSICAL_PAGE_INDEX_NONE)
    {
        a->free_heads[m->order] = next;
        page_written(work);
    }
    else
    {
        a->metadata[previous].next = next;
        page_written(work);
    }
    if (next != PHYSICAL_PAGE_INDEX_NONE)
    {
        a->metadata[next].previous = previous;
        page_written(work);
    }
    m->next = m->previous = PHYSICAL_PAGE_INDEX_NONE;
    page_written(work);
}

static int free_insert(struct physical_page_allocator *a, uint32_t page, uint32_t order,
                       struct page_work *work)
{
    page_checked(work);
    uint32_t old = a->free_heads[order];
    if (old != PHYSICAL_PAGE_INDEX_NONE)
    {
        struct buddy_owner owner;
        /* Insertion rewrites the old head's previous field only. Its next
         * edge is unchanged and will be checked when that edge is edited. */
        if (!free_owner_at_order(a, old, order, &owner, work) ||
#if BOAROS_LOCK_DEBUG
            !free_head_valid(a, &owner, work) ||
#else
            !head_valid(a, &owner, work) ||
#endif
            a->metadata[old].previous != PHYSICAL_PAGE_INDEX_NONE)
            return 0;
    }
    struct physical_page_metadata *m = &a->metadata[page];
    m->next = old;
    m->previous = PHYSICAL_PAGE_INDEX_NONE;
    page_written(work);
    if (old != PHYSICAL_PAGE_INDEX_NONE)
    {
        a->metadata[old].previous = page;
        page_written(work);
    }
    a->free_heads[order] = page;
    page_written(work);
    return 1;
}

/* 仅一次finalize私有构建可以读取逐页导入状态，运行期不扫描旧尾载荷。 */
static unsigned build_tree(struct physical_page_allocator *a,
                           const struct physical_page_root *r, uint64_t node,
                           uint32_t page, unsigned order)
{
    unsigned state;
    if (!order)
    {
        switch (a->metadata[page].state)
        {
        case PHYSICAL_PAGE_STATE_CANDIDATE:
            state = BUDDY_FREE;
            break;
        case PHYSICAL_PAGE_STATE_INTERNAL:
            state = BUDDY_INTERNAL;
            break;
        default:
            state = BUDDY_ALLOCATED;
            break;
        }
    }
    else
    {
        unsigned left = build_tree(a, r, 2 * node + 1, page, order - 1);
        unsigned right =
            build_tree(a, r, 2 * node + 2, page + (uint32_t)order_page_count(order - 1),
                       order - 1);
        if (left == right && (left == BUDDY_FREE || left == BUDDY_INTERNAL))
        {
            tree_set(a, r, 2 * node + 1, BUDDY_INACTIVE, 0);
            tree_set(a, r, 2 * node + 2, BUDDY_INACTIVE, 0);
            state = left;
        }
        else
            state = BUDDY_SPLIT;
    }
    tree_set(a, r, node, state, 0);
    if (state != BUDDY_SPLIT)
        mark_head(a, page, order,
                  state == BUDDY_FREE       ? PHYSICAL_PAGE_STATE_FREE_HEAD
                  : state == BUDDY_INTERNAL ? PHYSICAL_PAGE_STATE_INTERNAL
                                            : PHYSICAL_PAGE_STATE_ALLOCATED_HEAD,
                  0);
    return state;
}

static int publish_free_heads(struct physical_page_allocator *a,
                              const struct physical_page_root *r, uint64_t node,
                              uint32_t page, unsigned order, uint64_t *free_pages)
{
    unsigned state = tree_get(a, r, node, 0);
    if (state == BUDDY_SPLIT)
        return order &&
               publish_free_heads(a, r, 2 * node + 1, page, order - 1, free_pages) &&
               publish_free_heads(a, r, 2 * node + 2,
                                  page + (uint32_t)order_page_count(order - 1),
                                  order - 1, free_pages);
    if (state == BUDDY_FREE)
    {
        if (!free_insert(a, page, order, 0))
            return 0;
        *free_pages += order_page_count(order);
    }
    return state >= BUDDY_FREE && state <= BUDDY_INTERNAL;
}

enum physical_page_status
physical_page_allocator_audit(const struct physical_page_allocator *a)
{
    if (!allocator_initialized(a))
        return PHYSICAL_PAGE_STATUS_INVALID;
    if (!physical_page_allocator_is_finalized(a))
        return PHYSICAL_PAGE_STATUS_STATE;
    if (!a->roots || !a->tree || !a->metadata || !a->root_count)
        __builtin_trap();
    uint64_t free_pages = 0, covered = 0, nodes = 0, internal = 0;
    uint64_t free_by_order[PHYSICAL_PAGE_MAX_ORDER + 1] = {0};
    uint32_t expected_range = 0;
    uint64_t expected_address = a->ranges[0].base;
    struct audit_frame
    {
        uint64_t node;
        uint32_t page, order;
        unsigned active;
    };
    struct audit_frame stack[PHYSICAL_PAGE_MAX_ORDER + 1];
    for (uint32_t i = 0; i < a->root_count; i++)
    {
        const struct physical_page_root *r = &a->roots[i];
        if (!root_valid(a, r) || r->first_page_index != covered ||
            r->node_offset != nodes || r->range_index != expected_range ||
            r->address != expected_address)
            __builtin_trap();
        unsigned depth = 1;
        stack[0] = (struct audit_frame){0, r->first_page_index, r->order, 1};
        while (depth)
        {
            struct audit_frame f = stack[--depth];
            unsigned state = tree_get(a, r, f.node, 0);
            if ((!f.active && state != BUDDY_INACTIVE) ||
                (f.active && (state < BUDDY_FREE || state > BUDDY_INTERNAL)) ||
                (state == BUDDY_SPLIT && !f.order))
                __builtin_trap();
            if (f.active && state != BUDDY_SPLIT)
            {
                struct buddy_owner o = {r, f.node, f.page, f.order, state};
                if (!head_valid(a, &o, 0))
                    __builtin_trap();
                if (state == BUDDY_FREE)
                {
                    if (!free_head_valid(a, &o, 0))
                        __builtin_trap();
                    free_pages += order_page_count(f.order);
                    free_by_order[f.order]++;
                }
                else if (state == BUDDY_INTERNAL)
                {
                    uint64_t address = owner_address(&o),
                             bytes = order_page_count(f.order) << BOAROS_PAGE_SHIFT;
                    if (address < a->metadata_address ||
                        address - a->metadata_address >
                            (a->metadata_pages << BOAROS_PAGE_SHIFT) ||
                        bytes > (a->metadata_pages << BOAROS_PAGE_SHIFT) -
                                    (address - a->metadata_address))
                        __builtin_trap();
                    internal += order_page_count(f.order);
                }
                else
                {
                    uint64_t address = owner_address(&o),
                             bytes = order_page_count(f.order) << BOAROS_PAGE_SHIFT;
                    if (address < a->metadata_address +
                                      (a->metadata_pages << BOAROS_PAGE_SHIFT) &&
                        address + bytes > a->metadata_address)
                        __builtin_trap();
                }
            }
            if (f.order)
            {
                if (depth + 2 > PHYSICAL_PAGE_MAX_ORDER + 1)
                    __builtin_trap();
                unsigned active = f.active && state == BUDDY_SPLIT;
                stack[depth++] = (struct audit_frame){
                    2 * f.node + 2, f.page + (uint32_t)order_page_count(f.order - 1),
                    f.order - 1, active};
                stack[depth++] =
                    (struct audit_frame){2 * f.node + 1, f.page, f.order - 1, active};
            }
        }
        covered += order_page_count(r->order);
        nodes += 2 * order_page_count(r->order) - 1;
        expected_address += order_page_count(r->order) << BOAROS_PAGE_SHIFT;
        if (expected_address == a->ranges[expected_range].end && i + 1 < a->root_count)
        {
            if (++expected_range >= a->range_count)
                __builtin_trap();
            expected_address = a->ranges[expected_range].base;
        }
    }
    if (covered != a->total_pages || nodes != a->tree_nodes ||
        free_pages != a->available_pages || internal != a->metadata_pages ||
        expected_range + 1 != a->range_count ||
        expected_address != a->ranges[expected_range].end)
        __builtin_trap();
    for (unsigned order = 0; order <= PHYSICAL_PAGE_MAX_ORDER; order++)
    {
        uint32_t page = a->free_heads[order], previous = PHYSICAL_PAGE_INDEX_NONE;
        uint64_t visited = 0;
        while (page != PHYSICAL_PAGE_INDEX_NONE)
        {
            if (++visited > free_by_order[order] ||
                !free_head_plain(a, page, order, 0) ||
                a->metadata[page].previous != previous)
                __builtin_trap();
            previous = page;
            page = a->metadata[page].next;
        }
        if (visited != free_by_order[order])
            __builtin_trap();
    }
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status
physical_page_allocator_finalize(struct physical_page_allocator *allocator)
{
    if (!allocator_initialized(allocator))
        return PHYSICAL_PAGE_STATUS_INVALID;
    if (physical_page_allocator_is_finalized(allocator) || !allocator->access)
        return PHYSICAL_PAGE_STATUS_STATE;
    if (allocator->total_pages > UINT32_MAX)
        return PHYSICAL_PAGE_STATUS_INVALID;
    uint64_t nodes = 0, root_count = 0;
    for (uint32_t i = 0; i < allocator->range_count; i++)
    {
        const struct physical_page_range *r = &allocator->ranges[i];
        for (uint64_t address = r->base; address < r->end;)
        {
            unsigned order =
                largest_fitting_order(address, (r->end - address) >> BOAROS_PAGE_SHIFT);
            nodes += 2 * order_page_count(order) - 1;
            root_count++;
            address += order_page_count(order) << BOAROS_PAGE_SHIFT;
        }
    }
    if (root_count > UINT32_MAX || nodes > (UINT64_MAX - 7) / 3 ||
        root_count > UINT64_MAX / sizeof(struct physical_page_root) ||
        allocator->total_pages > UINT64_MAX / sizeof(struct physical_page_metadata))
        return PHYSICAL_PAGE_STATUS_INVALID;
    uint64_t payload = allocator->total_pages * sizeof(struct physical_page_metadata);
    uint64_t roots = root_count * sizeof(struct physical_page_root),
             tree = (nodes * 3 + 7) / 8;
    if (roots > UINT64_MAX - payload || tree > UINT64_MAX - payload - roots ||
        payload + roots + tree > UINT64_MAX - BOAROS_PAGE_MASK)
        return PHYSICAL_PAGE_STATUS_INVALID;
    uint64_t metadata_pages =
        (payload + roots + tree + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
    if (!metadata_pages || metadata_pages > allocator->available_pages ||
        metadata_pages > UINT64_MAX >> BOAROS_PAGE_SHIFT)
        return PHYSICAL_PAGE_STATUS_EMPTY;
    uint64_t span = metadata_pages << BOAROS_PAGE_SHIFT, address = 0;
    uint32_t selected = UINT32_MAX;
    for (uint32_t i = 0; i < allocator->range_count; i++)
    {
        const struct physical_page_range *r = &allocator->ranges[i];
        if (r->next <= r->end && span <= r->end - r->next)
        {
            selected = i;
            address = r->next;
            break;
        }
    }
    if (selected == UINT32_MAX)
        return PHYSICAL_PAGE_STATUS_EMPTY;
    unsigned char *first = allocator->access(address),
                  *last = allocator->access(address + span - BOAROS_PAGE_SIZE);
    if (!first || !last || (uintptr_t)first > UINTPTR_MAX - (span - BOAROS_PAGE_SIZE) ||
        (uintptr_t)last != (uintptr_t)first + span - BOAROS_PAGE_SIZE)
        return PHYSICAL_PAGE_STATUS_INVALID;
    struct physical_page_allocator result = *allocator;
    result.metadata_address = address;
    result.metadata_pages = metadata_pages;
    result.metadata = (struct physical_page_metadata *)first;
    result.roots = (struct physical_page_root *)(first + payload);
    result.root_count = (uint32_t)root_count;
    result.tree = first + payload + roots;
    result.tree_nodes = nodes;
    result.ranges[selected].next += span;
    memset(result.tree, 0, (size_t)tree);
    for (uint32_t i = 0; i <= PHYSICAL_PAGE_MAX_ORDER; i++)
        result.free_heads[i] = PHYSICAL_PAGE_INDEX_NONE;
    for (uint32_t i = 0; (uint64_t)i < result.total_pages; i++)
        mark_head(&result, i, 0, PHYSICAL_PAGE_STATE_ALLOCATED_HEAD, 0);
    for (uint64_t pa = address; pa < address + span; pa += BOAROS_PAGE_SIZE)
    {
        uint32_t index;
        if (!page_lookup(&result, pa, 0, &index))
            return PHYSICAL_PAGE_STATUS_INVALID;
        mark_head(&result, index, 0, PHYSICAL_PAGE_STATE_INTERNAL, 0);
    }
    uint64_t recycled = 0, virgin = 0, current = allocator->recycled_head;
    while (current != PHYSICAL_PAGE_NONE)
    {
        uint32_t index;
        uint64_t next;
        if (recycled >= allocator->total_pages ||
            !address_was_allocated(allocator, current) ||
            !page_lookup(&result, current, 0, &index) ||
            result.metadata[index].state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD ||
            !read_recycled_node(allocator, current, &next) ||
            (next != PHYSICAL_PAGE_NONE && !address_was_allocated(allocator, next)))
            return PHYSICAL_PAGE_STATUS_INVALID;
        mark_head(&result, index, 0, PHYSICAL_PAGE_STATE_CANDIDATE, 0);
        recycled++;
        current = next;
    }
    for (uint32_t i = 0; i < result.range_count; i++)
    {
        const struct physical_page_range *r = &result.ranges[i];
        for (uint64_t pa = r->next; pa < r->end; pa += BOAROS_PAGE_SIZE)
        {
            uint32_t index;
            if (!page_lookup(&result, pa, 0, &index) ||
                result.metadata[index].state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD)
                return PHYSICAL_PAGE_STATUS_INVALID;
            mark_head(&result, index, 0, PHYSICAL_PAGE_STATE_CANDIDATE, 0);
            virgin++;
        }
    }
    if (recycled + virgin != allocator->available_pages - metadata_pages)
        return PHYSICAL_PAGE_STATUS_INVALID;
    uint32_t root = 0;
    uint64_t offset = 0;
    for (uint32_t i = 0; i < result.range_count; i++)
    {
        const struct physical_page_range *r = &result.ranges[i];
        for (uint64_t pa = r->base; pa < r->end;)
        {
            unsigned order =
                largest_fitting_order(pa, (r->end - pa) >> BOAROS_PAGE_SHIFT);
            result.roots[root] = (struct physical_page_root){
                pa,
                offset,
                r->first_page_index + (uint32_t)((pa - r->base) >> BOAROS_PAGE_SHIFT),
                order,
                i,
                0};
            offset += 2 * order_page_count(order) - 1;
            pa += order_page_count(order) << BOAROS_PAGE_SHIFT;
            root++;
        }
    }
    for (uint32_t i = 0; i < result.root_count; i++)
    {
        const struct physical_page_root *r = &result.roots[i];
        build_tree(&result, r, 0, r->first_page_index, r->order);
    }
    uint64_t free_pages = 0;
    for (uint32_t i = 0; i < result.root_count; i++)
    {
        const struct physical_page_root *r = &result.roots[i];
        if (!publish_free_heads(&result, r, 0, r->first_page_index, r->order,
                                &free_pages))
            return PHYSICAL_PAGE_STATUS_INVALID;
    }
    if (free_pages != allocator->available_pages - metadata_pages)
        return PHYSICAL_PAGE_STATUS_INVALID;
    result.available_pages = free_pages;
    result.recycled_head = PHYSICAL_PAGE_NONE;
    result.finalized = PHYSICAL_PAGE_ALLOCATOR_FINALIZED;
    note_allocated_peak(&result);
    (void)physical_page_allocator_audit(&result);
    *allocator = result;
    return PHYSICAL_PAGE_STATUS_OK;
}

static unsigned reclaim_pipe_spares_locked(struct physical_page_allocator *,struct page_work *);
#if PHYSICAL_PAGE_PIPE_CACHES
static unsigned reclaim_pipe_caches_locked(struct physical_page_allocator *,struct page_work *);
#endif
static unsigned drain_base_spares_locked(struct physical_page_allocator *, struct page_work *);

static uint32_t find_free_order(struct physical_page_allocator *a,uint32_t order,struct page_work *work)
{
    for (;order<=PHYSICAL_PAGE_MAX_ORDER;order++) {
        page_checked(work);
        if (a->free_heads[order]!=PHYSICAL_PAGE_INDEX_NONE) break;
    }
    return order;
}

static inline __attribute__((always_inline)) void allocate_free_head(
    struct physical_page_allocator *a,struct buddy_owner owner,
    uint32_t order,uint64_t *address,struct buddy_owner *allocated,struct page_work *work)
{
    uint32_t page=owner.first,found=owner.order;
    if (!free_head_valid(a, &owner, work)) __builtin_trap();
    uint64_t pa = owner_address(&owner);
    if (order_page_count(order) > a->available_pages ||
        a->available_pages > a->total_pages)
        __builtin_trap();
    free_remove(a, page, work);
    while (found > order)
    {
        if (tree_get(a, owner.root, 2 * owner.node + 1, work) != BUDDY_INACTIVE ||
            tree_get(a, owner.root, 2 * owner.node + 2, work) != BUDDY_INACTIVE)
            __builtin_trap();
        found--;
        uint32_t upper = page + (uint32_t)order_page_count(found);
        tree_set(a, owner.root, 2 * owner.node + 1, BUDDY_FREE, work);
        tree_set(a, owner.root, 2 * owner.node + 2, BUDDY_FREE, work);
        tree_set(a, owner.root, owner.node, BUDDY_SPLIT, work);
        mark_head(a, upper, found, PHYSICAL_PAGE_STATE_FREE_HEAD, work);
        if (!free_insert(a, upper, found, work))
            __builtin_trap();
        owner.node = 2 * owner.node + 1;
    }
    tree_set(a, owner.root, owner.node, BUDDY_ALLOCATED, work);
    mark_head(a, page, order, PHYSICAL_PAGE_STATE_ALLOCATED_HEAD, work);
    __atomic_store_n(&a->available_pages,a->available_pages-order_page_count(order),__ATOMIC_RELAXED);
    note_allocated_peak(a);
    *address = pa;
    if (allocated) {
        owner.order=order;owner.state=BUDDY_ALLOCATED;*allocated=owner;
    }
}

static unsigned drain_spares_locked(struct physical_page_allocator *a,struct page_work *work)
{
    unsigned reclaimed=reclaim_pipe_spares_locked(a,work);
#if PHYSICAL_PAGE_PIPE_CACHES
    reclaimed+=reclaim_pipe_caches_locked(a,work);
#endif
    return reclaimed+drain_base_spares_locked(a,work);
}

static enum physical_page_status allocate_order_locked(struct physical_page_allocator *a,
    uint32_t order,uint64_t *address,struct buddy_owner *allocated,struct page_work *work,
    int drain_reserves)
{
    uint32_t found=find_free_order(a,order,work);
    if (found>PHYSICAL_PAGE_MAX_ORDER) {
        if (!drain_reserves || !drain_spares_locked(a,work)) return PHYSICAL_PAGE_STATUS_EMPTY;
        found=find_free_order(a,order,work);
        if (found>PHYSICAL_PAGE_MAX_ORDER) return PHYSICAL_PAGE_STATUS_EMPTY;
    }
    struct buddy_owner owner;
    if (!free_owner_at_order(a,a->free_heads[found],found,&owner,work)) __builtin_trap();
    allocate_free_head(a,owner,order,address,allocated,work);
    return PHYSICAL_PAGE_STATUS_OK;
}

void physical_page_compaction_begin(struct physical_page_allocator *a,
    struct physical_page_compaction *scan,unsigned order)
{
    *scan=(struct physical_page_compaction){.order=order};
    PAGE_METADATA_SCOPE(work,a);
    drain_spares_locked(a,&work);
}

/* Fill holes below the source pageblock. Never split an intact high-order
 * extent or put the destination back into the block being evacuated. */
int physical_page_compaction_target(struct physical_page_allocator *a,
    struct physical_page_compaction *scan,uint64_t source,uint64_t *destination)
{
    if(source<scan->minimum_source)return 0;
    uint32_t index;
    if(!page_lookup(a,source,NULL,&index))__builtin_trap();
    const uint64_t block=order_page_count(scan->order)<<BOAROS_PAGE_SHIFT;
    const uint64_t limit=source&~(block-1);
    while(scan->cursor<index) {
        PAGE_METADATA_SCOPE(work,a);
        struct physical_page_metadata *old=&a->metadata[index];
        if(old->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || old->order ||
           old->reference_count!=1 || (old->cache_state&PAGE_STATE_MTE_MASK))return 0;
        /* Rewalk once on lock entry: coalescence may have made cursor an
         * interior page. Each subsequent step lands on a live head. */
        for(unsigned n=0;n<64 && scan->cursor<index;n++) {
            struct buddy_owner hole;
            if(!n) {
                if(!owner_find(a,scan->cursor,&hole,&work))__builtin_trap();
                if(hole.state!=BUDDY_FREE || hole.order>=scan->order || hole.first<scan->cursor) {
                    scan->cursor=hole.first+order_page_count(hole.order);
                    continue;
                }
            } else {
                const struct physical_page_metadata *head=&a->metadata[scan->cursor];
                page_checked(&work);
                if(head->state!=PHYSICAL_PAGE_STATE_FREE_HEAD || head->order>=scan->order) {
                    scan->cursor+=order_page_count(head->order);
                    continue;
                }
                if(!free_owner_at_order(a,scan->cursor,head->order,&hole,&work))__builtin_trap();
            }
            uint64_t address=owner_address(&hole);
            if(address>=limit) {
                scan->minimum_source=(address&~(block-1))+block;
                return 0;
            }
            allocate_free_head(a,hole,0,destination,NULL,&work);
            a->metadata[hole.first].cache_state|=old->cache_state&PAGE_STATE_COLD;
            scan->cursor++;
            /* Transfer the existing charge and owner reference. The two
             * frames coexist only until the MM finishes the translation. */
            struct kernel_cgroup *owner=page_cgroup_owner(old);
            if(owner) {
                struct physical_page_metadata *replacement=&a->metadata[hole.first];
                set_cgroup_owner(replacement,owner);
                replacement->cache_state|=old->cache_state&PAGE_CHARGE_MASK;
                old->cache_state&=~(PAGE_STATE_CGROUP|PAGE_CHARGE_MASK);
                old->next=old->previous=PHYSICAL_PAGE_INDEX_NONE;
            }
            return 1;
        }
    }
    return 0;
}

static void capture_allocation_hooks(struct physical_page_allocator *a,
    struct physical_page_reclaim_hooks *hooks, int reclaim)
{
    const struct physical_page_reclaim_hooks *bound = &a->reclaim_hooks;
    if (!reclaim && (!bound->notify || (bound->wants_notification &&
        !bound->wants_notification(bound->context, a->available_pages)))) return;
    *hooks = *bound;
    if (hooks->retain) hooks->retain(hooks->context);
}

static enum physical_page_status
physical_page_allocate_order_once(struct physical_page_allocator *a, uint32_t order,
    uint64_t *address, struct physical_page_reclaim_hooks *hooks, uint64_t *available,
    int two_references)
{
    PAGE_METADATA_SCOPE(work,a);
    if (!allocator_initialized(a) || !address || order>PHYSICAL_PAGE_MAX_ORDER)
        return PHYSICAL_PAGE_STATUS_INVALID;
    if (!physical_page_allocator_is_finalized(a)) return PHYSICAL_PAGE_STATUS_STATE;
    struct buddy_owner owner;
    enum physical_page_status status = allocate_order_locked(a, order, address,
        two_references ? &owner : NULL, &work, 1);
    if (!status && two_references) {
        a->metadata[owner.first].reference_count = 2;
        page_written(&work);
    }
    if (hooks) {
        *available = a->available_pages;
        capture_allocation_hooks(a, hooks, status == PHYSICAL_PAGE_STATUS_EMPTY);
    }
    return status;
}

/* 绑定在allocator短锁内固定；卸载只摘绑定，实际后备由本次借用持有。 */
static struct physical_page_reclaim_hooks reclaim_hooks_acquire(
    const struct physical_page_allocator *allocator)
{
    struct physical_page_reclaim_hooks hooks = {0};
    if (!allocator_initialized(allocator)) return hooks;
    KERNEL_RAW_SCOPE(guard, &((struct physical_page_allocator *)allocator)->lock);
    hooks = allocator->reclaim_hooks;
    if (hooks.retain) hooks.retain(hooks.context);
    return hooks;
}
static void reclaim_hooks_release(struct physical_page_reclaim_hooks *hooks)
{
    if (hooks->release) hooks->release(hooks->context);
}

/* A level in a private split block is contiguous in the three-bit
 * buddy tree. Up to sixteen children share at most seven bytes. Adjacent
 * subtrees can share the edge bytes, so only touch the owned fields. */
static inline void claim_inactive_level(struct physical_page_allocator *a,
    const struct physical_page_root *root, uint64_t first, unsigned count,
    unsigned state, struct page_work *work)
{
    uint64_t index=root->node_offset+first;
    if (first+count>2*order_page_count(root->order)-1 || index+count>a->tree_nodes)
        __builtin_trap();
    uint64_t bit=index*3, mask=(UINT64_C(1)<<(count*3))-1;
    uint64_t fields=((mask/7)*state)<<(bit&7);
    mask<<=bit&7;
    unsigned char *p=a->tree+(bit>>3);
    do {
        if (*p & (unsigned char)mask) __builtin_trap();
        *p++|=(unsigned char)fields;
        mask>>=8;
        fields>>=8;
    } while (mask);
#if BOAROS_COST_DIAGNOSTICS
    work->checked+=count;
    work->written+=count;
#else
    (void)work;
#endif
}

/* Split only this private allocated subtree. The free lists and available
 * count do not change: ownership changes from one extent to its base pages. */
static void split_allocated_pages(struct physical_page_allocator *a,
    const struct physical_page_root *root, uint64_t node, uint32_t page,
    unsigned order, struct page_work *work,struct kernel_cgroup *charge, uint16_t tag_state)
{
    if (!BOAROS_LOCK_DEBUG && !charge && !tag_state && order>=2 && order<=4) {
        unsigned pages=1U<<order;
        tree_set(a,root,node,BUDDY_SPLIT,work);
        for (unsigned width=2; width<=pages; width*=2) {
            node=2*node+1;
            claim_inactive_level(a,root,node,width,width==pages?BUDDY_ALLOCATED:BUDDY_SPLIT,work);
        }
        for (unsigned i=0; i<pages; ++i)
            mark_head(a,page+i,0,PHYSICAL_PAGE_STATE_ALLOCATED_HEAD,work);
        return;
    }
    if (!order) {
        tree_set(a, root, node, BUDDY_ALLOCATED, work);
        mark_head(a, page, 0, PHYSICAL_PAGE_STATE_ALLOCATED_HEAD, work);
        if (tag_state) a->metadata[page].cache_state |= tag_state;
        if(charge)set_cgroup_owner(&a->metadata[page],kernel_cgroup_get(charge));
        return;
    }
    if (tree_get(a, root, 2*node+1, work) != BUDDY_INACTIVE ||
        tree_get(a, root, 2*node+2, work) != BUDDY_INACTIVE)
        __builtin_trap();
    tree_set(a, root, node, BUDDY_SPLIT, work);
    split_allocated_pages(a, root, 2*node+1, page, order-1, work,charge,tag_state);
    split_allocated_pages(a, root, 2*node+2,
        page+(uint32_t)order_page_count(order-1), order-1, work,charge,tag_state);
}

void physical_page_mark_thp(struct physical_page_allocator *a,uint64_t address)
{
    PAGE_METADATA_SCOPE(work,a);
    uint32_t index;
    if (!page_lookup_work(a,address,0,&index,&work) || !a->metadata[index].order ||
        a->metadata[index].state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD ||
        (a->metadata[index].cache_state & ~(PAGE_STATE_CGROUP | PAGE_CHARGE_MASK | PAGE_STATE_MTE_MASK)))
        __builtin_trap();
    a->metadata[index].cache_state|=PAGE_STATE_THP;
    struct kernel_cgroup *charge=page_cgroup_owner(&a->metadata[index]);
    if(charge)kernel_cgroup_memory_adjust(charge,CG_MEM_ANON_THP,order_page_count(a->metadata[index].order));
    __atomic_fetch_add(&a->transparent_huge_pages,order_page_count(a->metadata[index].order),__ATOMIC_RELAXED);
}

uint64_t physical_page_thp_pages(const struct physical_page_allocator *a)
{ return __atomic_load_n(&a->transparent_huge_pages,__ATOMIC_RELAXED); }

int physical_page_is_thp(const struct physical_page_allocator *a,uint64_t head)
{
    uint32_t index;
    if (!page_lookup(a,head,NULL,&index)) __builtin_trap();
    return (__atomic_load_n(&a->metadata[index].cache_state,__ATOMIC_RELAXED)&PAGE_STATE_THP)!=0;
}

void physical_page_split_thp(struct physical_page_allocator *a,uint64_t address,uint32_t order)
{
    const unsigned group_order=4;
    const uint64_t pages=order_page_count(order);
    for (uint64_t offset=0;offset<pages;offset+=order_page_count(group_order)) {
        PAGE_METADATA_SCOPE(work,a);
        uint32_t index;
        struct buddy_owner owner;
        if (!page_lookup_work(a,address+offset*BOAROS_PAGE_SIZE,0,&index,&work) ||
            !owner_find(a,index,&owner,&work) || owner.first!=index ||
            owner.state!=BUDDY_ALLOCATED || a->metadata[index].reference_count!=1 ||
            (offset==0 && (owner.order!=order || !(a->metadata[index].cache_state&PAGE_STATE_THP))))
            __builtin_trap();
        if (!offset) __atomic_fetch_sub(&a->transparent_huge_pages,pages,__ATOMIC_RELAXED);
        struct kernel_cgroup *charge=page_cgroup_owner(&a->metadata[index]);
        if(!offset && charge)kernel_cgroup_memory_adjust(charge,CG_MEM_ANON_THP,-(int64_t)pages);
        uint16_t tag_state = a->metadata[index].cache_state & (PAGE_STATE_MTE_MASK | PAGE_CHARGE_MASK);
#if defined(BOAROS_ARCH_AARCH64)
        if (tag_state & PAGE_STATE_MTE_PREPARING) __builtin_trap();
#endif
        /* Both subtrees remain valid, independently owned allocations at
         * every unlock. Work on at most sixteen base pages per critical section. */
        while (owner.order>group_order) {
            uint64_t left=2*owner.node+1;
            uint32_t next_order=owner.order-1;
            uint32_t right_page=index+(uint32_t)order_page_count(next_order);
            tree_set(a,owner.root,owner.node,BUDDY_SPLIT,&work);
            tree_set(a,owner.root,left,BUDDY_ALLOCATED,&work);
            tree_set(a,owner.root,left+1,BUDDY_ALLOCATED,&work);
            mark_head(a,index,next_order,PHYSICAL_PAGE_STATE_ALLOCATED_HEAD,&work);
            mark_head(a,right_page,next_order,PHYSICAL_PAGE_STATE_ALLOCATED_HEAD,&work);
            if (tag_state) {
                a->metadata[index].cache_state |= tag_state;
                a->metadata[right_page].cache_state |= tag_state;
            }
            if(charge) {
                set_cgroup_owner(&a->metadata[index],charge);
                set_cgroup_owner(&a->metadata[right_page],kernel_cgroup_get(charge));
            }
            owner.node=left;
            owner.order=next_order;
        }
        split_allocated_pages(a,owner.root,owner.node,index,owner.order,&work,charge,tag_state);
        if(charge)kernel_cgroup_memory_release(charge,0,CG_MEM_ANON);
    }
}

static unsigned allocate_base_batch_locked(struct physical_page_allocator *a,
    uint64_t *addresses, unsigned count, struct page_work *work, int drain_reserves)
{
    unsigned completed = 0;
    while (completed < count) {
        unsigned order = 0, remaining = count - completed;
        while ((1U << (order + 1)) <= remaining) order++;
        uint64_t base;
        struct buddy_owner owner;
        enum physical_page_status status;
        for (;;) {
            status = allocate_order_locked(a, order, &base, &owner, work, drain_reserves);
            if (!status || !order) break;
            if (status != PHYSICAL_PAGE_STATUS_EMPTY) __builtin_trap();
            order--;
        }
        if (status) {
            if (status != PHYSICAL_PAGE_STATUS_EMPTY) __builtin_trap();
            break;
        }
        if (order) split_allocated_pages(a, owner.root, owner.node, owner.first, order, work, NULL, 0);
        unsigned pages = 1U << order;
        for (unsigned i=0; i<pages; i++) addresses[completed++] = base + (uint64_t)i * BOAROS_PAGE_SIZE;
    }
    return completed;
}

#if BOAROS_USER_SMP
/* The low bits hold the number of already allocated pages. Take the
 * complete prefix in one operation so a simultaneous drain sees only the
 * tail. A miss leaves the reserve intact for smaller allocations. */
static inline bool take_local_base(uint64_t *slot, uint64_t *addresses, unsigned wanted)
{
    uint64_t range = __atomic_load_n(slot, __ATOMIC_RELAXED);
    while ((range & BOAROS_PAGE_MASK) >= wanted) {
        uint64_t first = range & ~(uint64_t)BOAROS_PAGE_MASK;
        unsigned count = range & BOAROS_PAGE_MASK;
        uint64_t remaining = count > wanted ?
            (first + (uint64_t)wanted * BOAROS_PAGE_SIZE) | (count - wanted) : 0;
        if (__atomic_compare_exchange_n(slot, &range, remaining, false,
                __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            for (unsigned i=0; i<wanted; i++) addresses[i]=first+(uint64_t)i*BOAROS_PAGE_SIZE;
            return true;
        }
    }
    return false;
}
#endif

unsigned physical_page_allocate_batch(struct physical_page_allocator *a,
    uint64_t *addresses,unsigned count)
{
    if (!addresses || !count || count>PHYSICAL_PAGE_ALLOCATION_BATCH_MAX ||
        !allocator_initialized(a) || !physical_page_allocator_is_finalized(a)) __builtin_trap();
    kernel_assert_can_block();
#if BOAROS_USER_SMP
    if (count < PHYSICAL_PAGE_BASE_BATCH && kernel_cpu_get_boot_count() > 1 &&
        take_local_base(&a->local_base[kernel_cpu_logical_id()].range, addresses, count)) {
        COST_ADD(PAGE_CALLS,1);COST_ADD(PAGE_ACCEPTED,count);COST_IO_ADD(7,count);
        return count;
    }
#endif
    unsigned completed;
    struct physical_page_reclaim_hooks hooks={0};
    uint64_t available;
    {
        PAGE_METADATA_SCOPE(work,a);
        completed = allocate_base_batch_locked(a, addresses, count, &work, 1);
        available = a->available_pages;
        capture_allocation_hooks(a, &hooks, 0);
    }
    if (hooks.notify) hooks.notify(hooks.context, available);
    reclaim_hooks_release(&hooks);
    COST_ADD(PAGE_CALLS,1);COST_ADD(PAGE_ACCEPTED,completed);COST_IO_ADD(7,completed);
    if (completed<count) COST_ADD(PAGE_FAILURES,1);
    return completed;
}

#if BOAROS_USER_SMP
_Static_assert(PHYSICAL_PAGE_BASE_BATCH >= 2 &&
    !(PHYSICAL_PAGE_BASE_BATCH & (PHYSICAL_PAGE_BASE_BATCH - 1)) &&
    PHYSICAL_PAGE_BASE_BATCH - 1 <= BOAROS_PAGE_MASK,
    "spare count must fit the low address bits of a split buddy block");
static bool allocate_local_base(struct physical_page_allocator *a, uint64_t *address)
{
    uint64_t *slot = &a->local_base[kernel_cpu_logical_id()].range;
    if (take_local_base(slot, address, 1)) return true;

    struct physical_page_reclaim_hooks hooks = {0};
    uint64_t available = 0;
    bool supplied = false;
    {
        PAGE_METADATA_SCOPE(work, a);
        if (take_local_base(slot, address, 1)) return true;
        struct buddy_owner owner;
        unsigned order = __builtin_ctz(PHYSICAL_PAGE_BASE_BATCH);
        if (a->available_pages > a->total_pages / 128 + 64 &&
            !allocate_order_locked(a, order, address, &owner, &work, 0)) {
            split_allocated_pages(a, owner.root, owner.node, owner.first, order, &work, NULL, 0);
            /* One reference per page. Refill publishes the contiguous run
             * after splitting, and reclaim atomically takes any unused tail. */
            __atomic_store_n(slot, (*address + BOAROS_PAGE_SIZE) | (PHYSICAL_PAGE_BASE_BATCH - 1U),
                __ATOMIC_RELEASE);
            available = a->available_pages;
            capture_allocation_hooks(a, &hooks, 0);
            supplied = true;
        }
    }
    if (hooks.notify) hooks.notify(hooks.context, available);
    reclaim_hooks_release(&hooks);
    return supplied;
}
#endif

int physical_page_try_base(struct physical_page_allocator *a, uint64_t *address)
{
#if BOAROS_USER_SMP
    if (kernel_cpu_get_boot_count() > 1) {
        kernel_assert_can_block();
        bool supplied = allocate_local_base(a, address);
        if (supplied) { COST_ADD(PAGE_CALLS, 1); COST_ADD(PAGE_ACCEPTED, 1); COST_IO_ADD(7, 1); }
        return supplied;
    }
#elif BOAROS_MAX_CPUS > 1
    if (kernel_cpu_get_boot_count()!=1) return 0;
#endif
    if (!address || !allocator_initialized(a) || !physical_page_allocator_is_finalized(a)) __builtin_trap();
    kernel_assert_can_block();
#if BOAROS_MAX_CPUS == 1 && !BOAROS_COST_DIAGNOSTICS && !BOAROS_LOCK_DEBUG
    /* The spare is already allocated. Only the stack index changes. */
    {
        KERNEL_IRQ_SCOPE(irq);
        if (a->base_spare_count) {
            *address = a->base_spares[--a->base_spare_count];
            return 1;
        }
    }
#endif
    struct physical_page_reclaim_hooks hooks = {0};
    uint64_t available = 0;
    int supplied = 0;
    {
        PAGE_METADATA_SCOPE(work, a);
        if (!a->base_spare_count) {
            unsigned count = a->available_pages > a->total_pages / 128 + 64 ?
                PHYSICAL_PAGE_BASE_BATCH : 1;
            if (count > 1)
                a->base_spare_count = allocate_base_batch_locked(a, a->base_spares, count, &work, 0);
            if (!a->base_spare_count)
                a->base_spare_count = allocate_base_batch_locked(a, a->base_spares, 1, &work, 1);
            available = a->available_pages;
            capture_allocation_hooks(a, &hooks, 0);
        }
        if (a->base_spare_count) {
            *address = a->base_spares[--a->base_spare_count];
            supplied = 1;
        }
    }
    if (hooks.notify) hooks.notify(hooks.context, available);
    reclaim_hooks_release(&hooks);
    COST_ADD(PAGE_CALLS, 1);
    if (supplied) { COST_ADD(PAGE_ACCEPTED, 1); COST_IO_ADD(7, 1); }
    else COST_ADD(PAGE_FAILURES, 1);
    return supplied;
}

static enum physical_page_status allocate_contiguous(
    struct physical_page_allocator *a, uint32_t order, uint64_t *address, int reclaim)
{
    if (!address) return PHYSICAL_PAGE_STATUS_INVALID;
    uint64_t base;
    enum physical_page_status status=reclaim ? physical_page_allocate_order(a, order, &base) :
        physical_page_allocate_order_nosleep(a, order, &base);
    if (status) return status;
    if (order) {
        PAGE_METADATA_SCOPE(work, a);
        uint32_t page;
        struct buddy_owner owner;
        if (!page_lookup_work(a,base,0,&page,&work) ||
            !owner_find(a,page,&owner,&work) || owner.first!=page ||
            owner.order!=order || owner.state!=BUDDY_ALLOCATED ||
            a->metadata[page].reference_count!=1)
            __builtin_trap();
        split_allocated_pages(a, owner.root, owner.node, page, order, &work, NULL, 0);
    }
    *address=base;
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status physical_page_allocate_contiguous(
    struct physical_page_allocator *a, uint32_t order, uint64_t *address)
{
    return allocate_contiguous(a,order,address,1);
}

enum physical_page_status physical_page_try_contiguous(
    struct physical_page_allocator *a, uint32_t order, uint64_t *address)
{
    return allocate_contiguous(a,order,address,0);
}

enum physical_page_status physical_page_allocate_order_nosleep(
    struct physical_page_allocator *allocator, uint32_t order, uint64_t *address)
{
    COST_ADD(PAGE_CALLS,1);
    enum physical_page_status status=physical_page_allocate_order_once(allocator,order,address,NULL,NULL,0);
    if (status==PHYSICAL_PAGE_STATUS_OK) {
        COST_ADD(PAGE_ACCEPTED,order_page_count(order));COST_IO_ADD(7,order_page_count(order));
    } else COST_ADD(PAGE_FAILURES,1);
    return status;
}

static enum physical_page_status allocate_order_reclaim(
    struct physical_page_allocator *allocator,
    uint32_t order,
    uint64_t *address, int two_references)
{
    kernel_assert_can_block();
    COST_ADD(PAGE_CALLS, 1);
    struct physical_page_reclaim_hooks hooks = {0};
    uint64_t available = 0;
    enum physical_page_status status =
        physical_page_allocate_order_once(allocator, order, address, &hooks, &available,two_references);
    if (hooks.notify) hooks.notify(hooks.context, available);
    if (status == PHYSICAL_PAGE_STATUS_EMPTY && kernel_stack_cache_reclaim &&
        kernel_stack_cache_reclaim(allocator))
        status = physical_page_allocate_order_once(allocator, order, address, NULL, NULL,two_references);
    if (status == PHYSICAL_PAGE_STATUS_EMPTY) {
        uint64_t (*lazy_reclaim)(struct physical_page_allocator *,uint64_t,uint64_t *)=
            __atomic_load_n(&allocator->lazy_reclaim,__ATOMIC_ACQUIRE);
        if (!hooks.reclaim && !lazy_reclaim) goto reclaim_done;
        uint32_t *depth = hooks.depth ? hooks.depth() : &allocator->reclaiming;
        int entered;
        if (hooks.depth) { entered = !*depth; if (entered) *depth = 1; }
        else {
            uint32_t expected = 0;
            entered = __atomic_compare_exchange_n(depth, &expected, 1, 0,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        }
        if (entered) {
            uint64_t released,detached;
            do {
                detached=0;
                released=lazy_reclaim ? lazy_reclaim(allocator,order_page_count(order),&detached) : 0;
                if (released<order_page_count(order) && hooks.reclaim)
                    released+=hooks.reclaim(hooks.context,order_page_count(order)-released);
                status=physical_page_allocate_order_once(allocator,order,address,NULL,NULL,two_references);
                /* LRU归还的页不保证物理相邻；有实际进展就继续尝试所需
                 * order，不能用空闲页总数代替连续块是否已经形成。 */
            } while (status==PHYSICAL_PAGE_STATUS_EMPTY && (released || detached));
            if (hooks.depth) *depth = 0;
            else __atomic_store_n(depth, 0, __ATOMIC_RELEASE);
            if (status==PHYSICAL_PAGE_STATUS_EMPTY &&
                physical_page_available(allocator)<order_page_count(order) && hooks.wait) {
                hooks.wait(hooks.context);
                status=physical_page_allocate_order_once(allocator,order,address,NULL,NULL,two_references);
            }
        }
    }
reclaim_done:
    reclaim_hooks_release(&hooks);

    if (status == PHYSICAL_PAGE_STATUS_OK) {
        COST_ADD(PAGE_ACCEPTED, order_page_count(order)); COST_IO_ADD(7, order_page_count(order));
    } else COST_ADD(PAGE_FAILURES, 1);
    return status;
}

enum physical_page_status physical_page_allocate_order(
    struct physical_page_allocator *allocator, uint32_t order, uint64_t *address)
{ return allocate_order_reclaim(allocator,order,address,0); }

enum physical_page_status physical_page_allocate_two_references(
    struct physical_page_allocator *allocator, uint64_t *address)
{ return allocate_order_reclaim(allocator,0,address,1); }

enum physical_page_status physical_page_allocation_order(
    const struct physical_page_allocator *a, uint64_t address, uint32_t *order)
{
    PAGE_METADATA_SCOPE(work, a);
    uint32_t page;
    if (!allocator_initialized(a) || !order) return PHYSICAL_PAGE_STATUS_INVALID;
    if (!physical_page_allocator_is_finalized(a))
        return page_lookup(a,address,0,&page) ? PHYSICAL_PAGE_STATUS_STATE : PHYSICAL_PAGE_STATUS_INVALID;
    struct buddy_owner owner;
    int found = owner_at_address(a,address,&page,&owner,&work);
    if (!found) return PHYSICAL_PAGE_STATUS_INVALID;
    if (found < 0) __builtin_trap();
    if (owner.state == BUDDY_FREE) return PHYSICAL_PAGE_STATUS_DOUBLE_FREE;
    if (owner.state != BUDDY_ALLOCATED || owner.first != page) return PHYSICAL_PAGE_STATUS_INVALID;
    if (!head_valid(a,&owner,&work)) __builtin_trap();
    *order = owner.order;
    return PHYSICAL_PAGE_STATUS_OK;
}

int physical_page_owned_order(const struct physical_page_allocator *a,
    uint64_t address, uint32_t order)
{
#if BOAROS_LOCK_DEBUG
    uint32_t actual;
    return !physical_page_allocation_order(a,address,&actual) && actual==order;
#else
    uint32_t index;
    if (!physical_page_allocator_is_finalized(a) || !page_lookup(a,address,0,&index))
        return 0;
    /* A reference pins the allocation shape. Other owners can change only
     * the reference count, which is not needed to validate this handoff. */
    const struct physical_page_metadata *page=&a->metadata[index];
    return page->state==PHYSICAL_PAGE_STATE_ALLOCATED_HEAD && page->order==order;
#endif
}

static void physical_page_free_owner(struct physical_page_allocator *a,uint64_t address,
    struct buddy_owner owner,struct page_work *work)
{
    uint32_t order=owner.order;
    uint64_t pages=order_page_count(order);
    if (a->available_pages > a->total_pages ||
        pages > a->total_pages - a->available_pages)
        physical_page_release_fatal(a, address, order, "available-count", address);
    struct kernel_cgroup *charge=page_cgroup_owner(&a->metadata[owner.first]);
    if(charge) {
        uint16_t state=a->metadata[owner.first].cache_state;
        if(state&PAGE_STATE_THP)kernel_cgroup_memory_adjust(charge,CG_MEM_ANON_THP,-(int64_t)pages);
        if(state&PAGE_FLAG_DIRTY)kernel_cgroup_memory_adjust(charge,CG_MEM_DIRTY,-1);
        if(state&PAGE_FLAG_WRITEBACK)kernel_cgroup_memory_adjust(charge,CG_MEM_WRITEBACK,-1);
        kernel_cgroup_memory_release(charge,pages,state&PAGE_CHARGE_MASK);
    }
    /* A parent that merges again never becomes a free-list head. Clear
     * children on the way up and publish the final free node once. */
    uint32_t original=owner.first;
    while (owner.order < owner.root->order)
    {
        uint64_t sibling = (owner.node & 1U) ? owner.node + 1 : owner.node - 1;
        uint32_t buddy;
        /* 平坦索引不一定自然对齐：兄弟位置由同一物理根的局部偏移推导。 */
        buddy = owner.root->first_page_index +
                ((owner.first - owner.root->first_page_index) ^
                 (uint32_t)order_page_count(owner.order));
        unsigned state = tree_get(a, owner.root, sibling, work);
        if (state == BUDDY_FREE)
        {
            struct buddy_owner other = {owner.root, sibling, buddy, owner.order, state};
            if (!free_head_valid(a, &other, work))
                physical_page_release_fatal(a, address, order, "buddy-free-block",
                                            owner_address(&other));
            free_remove(a, buddy, work);
            tree_set(a, owner.root, owner.node, BUDDY_INACTIVE, work);
            tree_set(a, owner.root, sibling, BUDDY_INACTIVE, work);
            owner.node = (owner.node - 1) / 2;
            if (buddy < owner.first)
                owner.first = buddy;
            owner.order++;
        }
        else
        {
            if (state != BUDDY_ALLOCATED && state != BUDDY_INTERNAL &&
                state != BUDDY_SPLIT)
            {
                struct buddy_owner other = {owner.root, sibling, buddy, owner.order,
                                            state};
                physical_page_release_fatal(a, address, order, "buddy-free-block",
                                            owner_address(&other));
            }
            break;
        }
    }
    if (owner.first!=original)
        mark_head(a, original, order, PHYSICAL_PAGE_STATE_FREE_HEAD, work);
    tree_set(a, owner.root, owner.node, BUDDY_FREE, work);
    mark_head(a, owner.first, owner.order, PHYSICAL_PAGE_STATE_FREE_HEAD, work);
    if (!free_insert(a, owner.first, owner.order, work))
        physical_page_release_fatal(a, address, order, "free-list-insert",
                                    owner_address(&owner));
    __atomic_store_n(&a->available_pages,a->available_pages+pages,__ATOMIC_RELAXED);
}

static __attribute__((noinline)) uint32_t physical_page_release_owner(struct physical_page_allocator *a,
    uint64_t address, uint32_t order, const struct physical_page_root *root,
    uint32_t page, struct page_work *work, int discover_order)
{
    struct buddy_owner owner;
    if (!owner_walk(a, root, page, &owner, work))
        physical_page_release_fatal(a,address,order,"tree-owner",address);
    if (owner.state == BUDDY_FREE)
        physical_page_release_fatal(a, address, order, "already-free", address);
    if (owner.state != BUDDY_ALLOCATED || owner.first != page)
        physical_page_release_fatal(a, address, order, "not-allocated-head", address);
    if (discover_order) order = owner.order;
    if (owner.order != order)
        physical_page_release_fatal(a, address, order, "wrong-order", address);
    if (!a->metadata[page].reference_count)
        physical_page_release_fatal(a, address, order, "reference-count", address);
    if (!head_valid(a, &owner, work))
        physical_page_release_fatal(a, address, order, "allocated-block", address);
    if (a->metadata[page].reference_count > 1)
    {
        __atomic_store_n(&a->metadata[page].reference_count,
            a->metadata[page].reference_count - 1U,__ATOMIC_RELAXED);
        page_written(work);
        return order;
    }
    if (order && a->compound_recycler.retain_last) {
        int retained=a->compound_recycler.retain_last(a->compound_recycler.context,address,order);
        if (retained != 0 && retained != 1) __builtin_trap();
        if (retained) return order;
    }
    uint64_t pages = order_page_count(order);
    if (order && (a->metadata[page].cache_state&PAGE_STATE_THP))
        __atomic_fetch_sub(&a->transparent_huge_pages,pages,__ATOMIC_RELAXED);
    physical_page_free_owner(a,address,owner,work);
    return order;
}

static inline __attribute__((always_inline)) void physical_page_release_at_root(
    struct physical_page_allocator *a, uint64_t address, uint32_t order,
    unsigned references, const struct physical_page_root *root, struct page_work *work)
{
    uint32_t page = root->first_page_index + (uint32_t)((address - root->address) >> BOAROS_PAGE_SHIFT);
    if (!order) {
        struct physical_page_metadata *metadata = &a->metadata[page];
        if (metadata->state == PHYSICAL_PAGE_STATE_ALLOCATED_HEAD &&
            !metadata->order && metadata->reference_count >= references &&
            metadata->reference_count > 1) {
            /* 用户复制归还借用只减引用，不进入末引用的树遍历和栈帧。 */
            struct buddy_owner head = {.first=page, .order=0, .state=BUDDY_ALLOCATED};
            if (!head_valid(a, &head, work))
                physical_page_release_fatal(a,address,order,"allocated-block",address);
            if (metadata->reference_count > references) {
                __atomic_store_n(&metadata->reference_count,
                    metadata->reference_count - references,__ATOMIC_RELAXED);
                page_written(work);
                return;
            }
            /* The owner path releases the last reference. */
            __atomic_store_n(&metadata->reference_count,1U,__ATOMIC_RELAXED);
            page_written(work);
        } else if (references != 1) {
            physical_page_release_fatal(a,address,order,"reference-count",address);
        }
    }
    (void)physical_page_release_owner(a,address,order,root,page,work,0);
}

static inline __attribute__((always_inline)) void physical_page_release_buddy(
    struct physical_page_allocator *a, uint64_t address, uint32_t order,
    unsigned references, struct page_work *work)
{
    if (address & BOAROS_PAGE_MASK)
        physical_page_release_fatal(a, address, order, "unaligned-address", address);
    const struct physical_page_root *root = root_for_address(a, address, work);
    if (!root) physical_page_release_fatal(a,address,order,"address-range",address);
    physical_page_release_at_root(a, address, order, references, root, work);
}

static unsigned drain_base_spares_locked(struct physical_page_allocator *a, struct page_work *work)
{
    unsigned count = a->base_spare_count;
    while (a->base_spare_count)
        physical_page_release_buddy(a, a->base_spares[--a->base_spare_count], 0, 1, work);
#if BOAROS_USER_SMP
    for (unsigned cpu = 0; cpu < BOAROS_MAX_CPUS; cpu++) {
        uint64_t range = __atomic_exchange_n(&a->local_base[cpu].range, 0, __ATOMIC_ACQUIRE);
        unsigned pages = range & BOAROS_PAGE_MASK;
        uint64_t address = range & ~(uint64_t)BOAROS_PAGE_MASK;
        count += pages;
        for (unsigned i = 0; i < pages; i++)
            physical_page_release_buddy(a, address + i * BOAROS_PAGE_SIZE, 0, 1, work);
    }
#endif
    return count;
}

void physical_page_drain_base_spares(struct physical_page_allocator *a)
{
    PAGE_METADATA_SCOPE(work, a);
    drain_base_spares_locked(a, &work);
}

/* Bit zero distinguishes an owned physical page at address zero from empty. */
static uint64_t take_pipe_spare(uint64_t *slot)
{
    if (!__atomic_load_n(slot,__ATOMIC_RELAXED)) return 0;
    return __atomic_exchange_n(slot,0,__ATOMIC_ACQUIRE);
}

static __attribute__((noinline)) unsigned reclaim_pipe_spares_locked(
    struct physical_page_allocator *a,struct page_work *work)
{
    unsigned released=0;
    for (unsigned i=0;i<2;i++) {
        uint64_t entry=take_pipe_spare(&a->pipe_spares[i]);
        if (!entry) continue;
        physical_page_release_buddy(a,entry&~UINT64_C(1),0,1,work);
        released++;
    }
    return released;
}

#if PHYSICAL_PAGE_PIPE_CACHES
/* Ordinary reads and writes exchange the direct pointer. Only a detached
 * page returning to the allocator needs a physical address. */
static uint64_t pipe_cache_address(const struct physical_page_pipe_cache *cache, void *page)
{
    uint64_t address;
    if (!cache->physical_address(page,&address) || (address & BOAROS_PAGE_MASK))
        __builtin_trap();
    return address;
}

static unsigned reclaim_pipe_caches_locked(struct physical_page_allocator *a,struct page_work *work)
{
    unsigned released=0;
    for (unsigned i=0;i<PHYSICAL_PAGE_PIPE_CACHES;i++) {
        struct physical_page_pipe_cache *cache=a->pipe_caches[i];
        if (!cache) continue;
        void *page;
        {
            KERNEL_RAW_SCOPE(ring,cache->lock);
            page=cache->page;
            if (!page) continue;
            cache->page=0;
        }
        physical_page_release_buddy(a,pipe_cache_address(cache,page),0,1,work);
        released++;
    }
    return released;
}

void physical_page_pipe_cache_register(struct physical_page_allocator *a,
    struct physical_page_pipe_cache *cache,struct kernel_raw_lock *lock)
{
    PAGE_METADATA_SCOPE(work,a);
    for (unsigned i=0;i<PHYSICAL_PAGE_PIPE_CACHES;i++) {
        if (a->pipe_caches[i]) continue;
        cache->lock=lock;
        a->pipe_caches[i]=cache;
        return;
    }
}

void physical_page_pipe_cache_unregister(struct physical_page_allocator *a,
    struct physical_page_pipe_cache *cache)
{
    if (!cache->lock) return;
    /* Endpoints are gone. Only allocator reclaim could still load this pipe. */
    PAGE_METADATA_SCOPE(work,a);
    for (unsigned i=0;i<PHYSICAL_PAGE_PIPE_CACHES;i++) {
        if (a->pipe_caches[i]!=cache) continue;
        a->pipe_caches[i]=0;
        if (cache->page)
            physical_page_release_buddy(a,pipe_cache_address(cache,cache->page),0,1,&work);
        return;
    }
    __builtin_trap();
}
#endif

int physical_page_pipe_try_reuse(struct physical_page_allocator *a,uint64_t *address)
{
    for (unsigned i=0;i<2;i++) {
        uint64_t entry=take_pipe_spare(&a->pipe_spares[i]);
        if (entry) {
            *address=entry&~UINT64_C(1);
            return 1;
        }
    }
    return 0;
}

void physical_page_pipe_release(struct physical_page_allocator *a,uint64_t address)
{
    if (address&BOAROS_PAGE_MASK) __builtin_trap();
    uint64_t entry=address|1;
    for (unsigned i=0;i<2;i++) {
        uint64_t empty=0;
        if (__atomic_compare_exchange_n(&a->pipe_spares[i],&empty,entry,0,
            __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    }
    (void)physical_page_release(a,address);
}

void physical_page_pipe_drain(struct physical_page_allocator *a)
{
    if (!(__atomic_load_n(&a->pipe_spares[0],__ATOMIC_RELAXED) |
          __atomic_load_n(&a->pipe_spares[1],__ATOMIC_RELAXED))) return;
    PAGE_METADATA_SCOPE(work,a);
    (void)reclaim_pipe_spares_locked(a,&work);
}

enum physical_page_status physical_page_release_order(struct physical_page_allocator *a,
                                                      uint64_t address, uint32_t order)
{
    PAGE_METADATA_SCOPE(work, a);
    if (!allocator_initialized(a))
        physical_page_release_fatal(a, address, order, "allocator-state", address);
    if (order > PHYSICAL_PAGE_MAX_ORDER)
        physical_page_release_fatal(a, address, order, "order-range", address);
    if (!physical_page_allocator_is_finalized(a)) {
        if (address & BOAROS_PAGE_MASK)
            physical_page_release_fatal(a,address,order,"unaligned-address",address);
        if (!page_lookup(a,address,0,0))
            physical_page_release_fatal(a,address,order,"address-range",address);
        physical_page_release_fatal(a,address,order,"not-finalized",address);
    }
    physical_page_release_buddy(a, address, order, 1, &work);
    return PHYSICAL_PAGE_STATUS_OK;
}

uint32_t physical_page_release_allocation(struct physical_page_allocator *a, uint64_t address)
{
    PAGE_METADATA_SCOPE(work, a);
    if (!allocator_initialized(a))
        physical_page_release_fatal(a,address,0,"allocator-state",address);
    if (address & BOAROS_PAGE_MASK)
        physical_page_release_fatal(a,address,0,"unaligned-address",address);
    if (!physical_page_allocator_is_finalized(a))
        physical_page_release_fatal(a,address,0,"not-finalized",address);
    const struct physical_page_root *root = root_for_address(a,address,&work);
    if (!root) physical_page_release_fatal(a,address,0,"address-range",address);
    uint32_t page = root->first_page_index + (uint32_t)((address-root->address) >> BOAROS_PAGE_SHIFT);
    /* 已有真实owner；一次完整祖先检查后直接归还，不再查询hint再走一次树。 */
    return physical_page_release_owner(a,address,0,root,page,&work,1);
}

enum physical_page_status physical_page_allocate(
    struct physical_page_allocator *allocator,
    uint64_t *address)
{
    if (!allocator_initialized(allocator) || address == 0) {
        return PHYSICAL_PAGE_STATUS_INVALID;
    }
    if (physical_page_allocator_is_finalized(allocator)) {
        return physical_page_allocate_order(allocator, 0U, address);
    }
    return physical_page_allocate_bootstrap(allocator, address);
}

enum physical_page_status physical_page_release(
    struct physical_page_allocator *allocator,
    uint64_t address)
{
    if (!allocator_initialized(allocator)) {
        physical_page_release_fatal(allocator, address, 0U,
                                    "allocator-state", address);
    }
    if (physical_page_allocator_is_finalized(allocator)) {
        return physical_page_release_order(allocator, address, 0U);
    }
    KERNEL_IRQ_SCOPE(irq);
    physical_page_release_bootstrap(allocator, address);
    return PHYSICAL_PAGE_STATUS_OK;
}

/* Two base-page owners can retire straight to their common parent. No
 * intermediate free-list entry is needed for the first page. */
static int physical_page_release_pair(struct physical_page_allocator *a,uint64_t address,
    const struct physical_page_root *root,struct page_work *work)
{
    uint32_t first=root->first_page_index+(uint32_t)((address-root->address)>>BOAROS_PAGE_SHIFT);
    const struct physical_page_metadata *left=&a->metadata[first],*right=left+1;
    if (left->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || right->state!=PHYSICAL_PAGE_STATE_ALLOCATED_HEAD ||
        left->order || right->order || left->reference_count!=1 || right->reference_count!=1 ||
        left->cache_state || right->cache_state) return 0;
    struct buddy_owner owner;
    if (!owner_walk(a,root,first,&owner,work) || owner.first!=first || owner.order ||
        owner.state!=BUDDY_ALLOCATED || !head_valid(a,&owner,work)) return 0;
    struct buddy_owner sibling={root,owner.node+1,first+1,0,BUDDY_ALLOCATED};
    if (tree_get(a,root,sibling.node,work)!=BUDDY_ALLOCATED || !head_valid(a,&sibling,work)) return 0;
    tree_set(a,root,owner.node,BUDDY_INACTIVE,work);
    tree_set(a,root,sibling.node,BUDDY_INACTIVE,work);
    owner.node=(owner.node-1)/2;
    owner.order=1;
    physical_page_free_owner(a,address,owner,work);
    return 1;
}

/* One level of an aligned subtree occupies contiguous three-bit fields.
 * Up to 16 nodes fit in seven bytes, including an unaligned first bit.
 * Validate the whole level before changing anything in the subtree. */
static inline int tree_level_matches(const struct physical_page_allocator *a,
    const struct physical_page_root *root, uint64_t first, unsigned count,
    unsigned state, struct page_work *work)
{
    uint64_t index=root->node_offset+first;
    if (first+count>2*order_page_count(root->order)-1 || index+count>a->tree_nodes)
        __builtin_trap();
    uint64_t start=index*3;
    unsigned shift=start&7U;
    const unsigned char *p=a->tree+(start>>3);
    uint64_t bits=0;
    for (unsigned i=0;i<shift+count*3U;i+=8)
        bits|=(uint64_t)*p++<<i;
    uint64_t mask=(UINT64_C(1)<<(3*count))-1;
#if BOAROS_COST_DIAGNOSTICS
    work->checked+=count;
#else
    (void)work;
#endif
    return ((bits>>shift)&mask)==(mask/7U)*state;
}

static inline void tree_clear_level(struct physical_page_allocator *a,
    const struct physical_page_root *root,uint64_t first,unsigned count,struct page_work *work)
{
    uint64_t bit=(root->node_offset+first)*3;
    unsigned shift=bit&7U;
    unsigned char *p=a->tree+(bit>>3);
    uint64_t mask=((UINT64_C(1)<<(3*count))-1)<<shift;
    do {
        *p++ &= (unsigned char)~mask;
        mask>>=8;
    } while (mask);
#if BOAROS_COST_DIAGNOSTICS
    work->written+=count;
#else
    (void)work;
#endif
}

/* An ordered run can retire its complete subtree with one free-list insert.
 * Only base pages whose sole owner is returning in this batch may join. */
static unsigned release_contiguous_base_pages(struct physical_page_allocator *a,
    const uint64_t *addresses, unsigned count, const struct physical_page_root *root,
    struct page_work *work)
{
    if (count < 4 || root->order < 2) return 0;
    uint64_t start = addresses[0];
    uint64_t span = order_page_count(root->order) << BOAROS_PAGE_SHIFT;
    uint64_t step = addresses[1] - start;
    if (step != BOAROS_PAGE_SIZE && step != -(uint64_t)BOAROS_PAGE_SIZE) return 0;
    unsigned run = 2;
    while (run < count && addresses[run] == start + run * step &&
           addresses[run] - root->address < span) run++;
    for (unsigned order = 4; order >= 2; order--) {
        unsigned pages = 1U << order;
        if (pages > run) continue;
        uint64_t base = step == BOAROS_PAGE_SIZE ? start : addresses[pages-1];
        uint64_t offset = (base - root->address) >> BOAROS_PAGE_SHIFT;
        if (offset & (pages - 1U)) continue;
        uint32_t first = root->first_page_index + (uint32_t)offset;
        uint64_t leaf = order_page_count(root->order) - 1U + offset;
        struct buddy_owner walked;
        if (!owner_walk(a,root,first,&walked,work) || walked.node!=leaf ||
            walked.first!=first || walked.order || walked.state!=BUDDY_ALLOCATED) return 0;
        for (unsigned i = 0; i < pages; i++) {
            const struct physical_page_metadata *m = &a->metadata[first+i];
            if (m->state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || m->order ||
                m->reference_count != 1 || m->cache_state || !head_links_valid(m))
                return 0;
        }
        if (!tree_level_matches(a,root,leaf,pages,BUDDY_ALLOCATED,work)) return 0;
        uint64_t parent = leaf;
        for (unsigned width = pages; width > 1;) {
            parent = (parent - 1U) / 2U;
            width >>= 1;
            if (!tree_level_matches(a,root,parent,width,BUDDY_SPLIT,work)) return 0;
        }
        for (unsigned width = pages; width > 1; width >>= 1) {
            tree_clear_level(a,root,leaf,width,work);
            leaf = (leaf - 1U) / 2U;
        }
        struct buddy_owner owner = {root,leaf,first,order,BUDDY_ALLOCATED};
        physical_page_free_owner(a,base,owner,work);
        return pages;
    }
    return 0;
}

/* Number nodes from one here, so a shift names the parent. The highest
 * differing bit gives the first common ancestor of two base pages. Recheck
 * that ancestor too: if the first release merged through it, it is no longer
 * split. Otherwise its already-validated ancestors cannot have changed under
 * this allocator guard. A fresh root starts with a full validation. */
static inline int batch_base_owner(const struct physical_page_allocator *a,
    const struct physical_page_root *root, uint32_t page, uint64_t *previous,
    struct buddy_owner *owner, struct page_work *work)
{
    uint64_t leaf=order_page_count(root->order)+(page-root->first_page_index);
    if (tree_get(a,root,leaf-1,work)!=BUDDY_ALLOCATED) return 0;
    uint64_t different=leaf^*previous;
    for (uint64_t node=leaf>>1; node && different; node>>=1,different>>=1)
        if (tree_read(a,root,node-1,work)!=BUDDY_SPLIT) return 0;
    *previous=leaf;
    *owner=(struct buddy_owner){root,leaf-1,page,0,BUDDY_ALLOCATED};
    return 1;
}

void physical_page_release_batch(struct physical_page_allocator *a,
    const uint64_t *addresses, unsigned count)
{
    if (!count) return;
    if (!addresses || count > PHYSICAL_PAGE_REFERENCE_BATCH_MAX) __builtin_trap();
    if (!allocator_initialized(a))
        physical_page_release_fatal(a, addresses[0], 0U, "allocator-state", addresses[0]);
    if (!physical_page_allocator_is_finalized(a)) {
        KERNEL_IRQ_SCOPE(irq);
        for (unsigned i = 0; i < count; i++)
            physical_page_release_bootstrap(a, addresses[i]);
        return;
    }
    if (count == 2 && addresses[0] == addresses[1]) {
        PAGE_REFERENCE_SCOPE(work, a);
        uint32_t page;
        if (page_lookup_work(a, addresses[0], NULL, &page, &work)) {
            struct physical_page_metadata *metadata = &a->metadata[page];
            struct buddy_owner head = {.first = page, .order = 0, .state = BUDDY_ALLOCATED};
            if (metadata->reference_count > 2 && head_valid(a, &head, &work)) {
                __atomic_store_n(&metadata->reference_count,
                    metadata->reference_count - 2U,__ATOMIC_RELAXED);
                page_written(&work);
                return;
            }
        }
        physical_page_release_buddy(a, addresses[0], 0U, 2, &work);
        return;
    }
    PAGE_METADATA_SCOPE(work, a);
    const struct physical_page_root *root = NULL;
    uint64_t length = 0, previous = 0;
    for (unsigned i = 0; i < count; i++) {
        uint64_t address = addresses[i];
        if (address & BOAROS_PAGE_MASK)
            physical_page_release_fatal(a, address, 0, "unaligned-address", address);
        if (!root || address - root->address >= length) {
            previous=0;
            root = root_for_address(a, address, &work);
            if (!root) physical_page_release_fatal(a, address, 0, "address-range", address);
            length = order_page_count(root->order) << BOAROS_PAGE_SHIFT;
        }
        /* A mapped cache page usually retains another owner. Only the
         * last reference can join a free run, so decide that before
         * looking for adjacent pages or walking the buddy tree. */
        uint32_t page = root->first_page_index + ((address - root->address) >> BOAROS_PAGE_SHIFT);
        struct physical_page_metadata *m = &a->metadata[page];
        if (m->reference_count > 1U) {
            page_checked(&work);
            if (m->order || m->state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD || !head_links_valid(m))
                physical_page_release_fatal(a, address, 0, "allocated-block", address);
            __atomic_store_n(&m->reference_count, m->reference_count - 1U, __ATOMIC_RELAXED);
            page_written(&work);
            continue;
        }
        if (!BOAROS_LOCK_DEBUG && count-i>=4) {
            unsigned merged=release_contiguous_base_pages(a,addresses+i,count-i,root,&work);
            if (merged) {
                previous=0;
                i += merged - 1;
                continue;
            }
        }
        if (root->order && i+1<count && addresses[i+1]==(address^BOAROS_PAGE_SIZE) &&
            physical_page_release_pair(a,address&~(uint64_t)BOAROS_PAGE_SIZE,root,&work)) {
            previous=0;
            i++;
            continue;
        }
        struct buddy_owner owner;
        if (!BOAROS_LOCK_DEBUG && batch_base_owner(a,root,page,&previous,&owner,&work) && head_valid(a,&owner,&work))
            physical_page_free_owner(a,address,owner,&work);
        else
            (void)physical_page_release_owner(a,address,0,root,page,&work,0);
    }
}

void physical_page_release_order_batch(struct physical_page_allocator *a,
    const uint64_t *addresses, const uint8_t *orders, unsigned count)
{
    if (!count) return;
    if (!addresses || !orders || count > PHYSICAL_PAGE_REFERENCE_BATCH_MAX)
        __builtin_trap();
    PAGE_METADATA_SCOPE(work, a);
    if (!allocator_initialized(a) || !physical_page_allocator_is_finalized(a))
        physical_page_release_fatal(a, addresses[0], orders[0],
                                    "allocator-state", addresses[0]);
    for (unsigned i = 0; i < count; i++) {
        if (orders[i] > PHYSICAL_PAGE_MAX_ORDER)
            physical_page_release_fatal(a, addresses[i], orders[i],
                                        "order-range", addresses[i]);
        physical_page_release_buddy(a, addresses[i], orders[i], 1, &work);
    }
}

static uint32_t *page_references_locked(const struct physical_page_allocator *a,uint64_t address,
    uint32_t *page,struct page_work *work)
{
    if (!physical_page_allocator_is_finalized(a) || !page_lookup_work(a,address,0,page,work))
        __builtin_trap();
    struct buddy_owner head={.first=*page,.order=a->metadata[*page].order,.state=BUDDY_ALLOCATED};
    if (!head_valid(a,&head,work)) __builtin_trap();
    return &a->metadata[*page].reference_count;
}
static void acquire_order_locked(struct physical_page_allocator *a,uint64_t address,
    uint32_t order, struct page_work *work)
{
    uint32_t page;
    uint32_t *references=page_references_locked(a,address,&page,work);
    if (a->metadata[page].order != order || *references==UINT32_MAX) __builtin_trap();
    __atomic_store_n(references,*references + 1U,__ATOMIC_RELAXED);
    page_written(work);
}

uint32_t physical_page_cow_borrow_order(struct physical_page_allocator *a,
    uint64_t address, uint32_t order)
{
    PAGE_REFERENCE_SCOPE(work,a);
    uint32_t page;
    uint32_t *references=page_references_locked(a,address,&page,&work);
    if (a->metadata[page].order != order) __builtin_trap();
    uint32_t count=*references;
    if (count>1) {
        if (*references==UINT32_MAX) __builtin_trap();
        __atomic_store_n(references,count + 1U,__ATOMIC_RELAXED);
        page_written(&work);
    }
    return count;
}

uint32_t physical_page_cow_borrow(struct physical_page_allocator *a, uint64_t address)
{ return physical_page_cow_borrow_order(a, address, 0); }

enum physical_page_status physical_page_acquire_order(struct physical_page_allocator *a,
    uint64_t address, uint32_t order)
{
    PAGE_METADATA_SCOPE(work, a);
    acquire_order_locked(a, address, order, &work);
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status physical_page_acquire(struct physical_page_allocator *a,
                                                uint64_t address)
{
    PAGE_METADATA_SCOPE(work, a);
    acquire_order_locked(a, address, 0, &work);
    return PHYSICAL_PAGE_STATUS_OK;
}

void physical_page_acquire_batch(struct physical_page_allocator *a,
    const uint64_t *addresses, unsigned count)
{
    if (!count) return;
    if (!addresses || count > PHYSICAL_PAGE_REFERENCE_BATCH_MAX) __builtin_trap();
    PAGE_METADATA_SCOPE(work, a);
    if (!physical_page_allocator_is_finalized(a)) __builtin_trap();
    /* Boot ranges are immutable. Validate the flat metadata slice once
     * per range and specialize the order-zero head check. Repeated frames
     * still take a separate reference on every occurrence. */
    uint64_t base = 0, size = 0;
    struct physical_page_metadata *first = NULL;
    for (unsigned i = 0; i < count; i++) {
        uint64_t address = addresses[i];
        if (address & BOAROS_PAGE_MASK) __builtin_trap();
        if (__builtin_expect(address - base >= size, 0)) {
            const struct physical_page_range *range = page_range_for_address(a, address, &work);
            if (!range) __builtin_trap();
            base = range->base;
            size = range->end - base;
            if ((size & BOAROS_PAGE_MASK) ||
                range->first_page_index + (size >> BOAROS_PAGE_SHIFT) > a->total_pages)
                __builtin_trap();
            first = a->metadata + range->first_page_index;
        }
        struct physical_page_metadata *m = first + ((address - base) >> BOAROS_PAGE_SHIFT);
        page_checked(&work);
        uint32_t refs = m->reference_count;
        if (m->order || m->state != PHYSICAL_PAGE_STATE_ALLOCATED_HEAD ||
            !head_links_valid(m) || refs - 1U >= UINT32_MAX - 1U) __builtin_trap();
        __atomic_store_n(&m->reference_count, refs + 1U, __ATOMIC_RELAXED);
        page_written(&work);
    }
}

enum physical_page_status
physical_page_reference_count(const struct physical_page_allocator *a, uint64_t address,
                              uint32_t *references)
{
    PAGE_METADATA_SCOPE(work, a);
    uint32_t page;
    if (!references) __builtin_trap();
    *references=*page_references_locked(a,address,&page,&work);
    return PHYSICAL_PAGE_STATUS_OK;
}

unsigned physical_page_exclusive_mask(const struct physical_page_allocator *a,
    const uint64_t *addresses, unsigned count)
{
    if (!count) return 0;
    if (count > PHYSICAL_PAGE_REFERENCE_BATCH_MAX) __builtin_trap();
    PAGE_METADATA_SCOPE(work, a);
    unsigned mask = 0;
    for (unsigned i=0;i<count;i++) {
        uint32_t page;
        if (*page_references_locked(a,addresses[i],&page,&work)==1) mask |= 1U<<i;
    }
    return mask;
}

unsigned physical_page_owned_exclusive_mask(const struct physical_page_allocator *a,
    const uint64_t *addresses, unsigned count)
{
    unsigned mask = 0;
    const struct physical_page_range *range = NULL;
    for (unsigned i=0;i<count;i++) {
        uint64_t address = addresses[i];
        if (!range || address - range->base >= range->end - range->base)
            range = page_range_for_address(a,address,NULL);
        if (!range) __builtin_trap();
        uint32_t page = range->first_page_index + ((address-range->base)>>BOAROS_PAGE_SHIFT);
        if (__atomic_load_n(&a->metadata[page].reference_count,__ATOMIC_RELAXED) == 1U)
            mask |= 1U << i;
    }
    return mask;
}

enum physical_page_status physical_page_allocator_set_compound_recycler(
    struct physical_page_allocator *a, const struct physical_page_compound_recycler *recycler)
{
    if (!physical_page_allocator_is_finalized(a) || !recycler ||
        !recycler->context || !recycler->retain_last) return PHYSICAL_PAGE_STATUS_INVALID;
    KERNEL_RAW_SCOPE(guard,&a->lock);
    if (a->compound_recycler.retain_last) return PHYSICAL_PAGE_STATUS_STATE;
    a->compound_recycler=*recycler;
    return PHYSICAL_PAGE_STATUS_OK;
}
enum physical_page_status physical_page_allocator_clear_compound_recycler(
    struct physical_page_allocator *a, void *context)
{
    if (!physical_page_allocator_is_finalized(a) || !context) return PHYSICAL_PAGE_STATUS_INVALID;
    KERNEL_RAW_SCOPE(guard,&a->lock);
    if (!a->compound_recycler.retain_last || a->compound_recycler.context!=context)
        return PHYSICAL_PAGE_STATUS_STATE;
    a->compound_recycler=(struct physical_page_compound_recycler){0};
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status physical_page_allocator_set_reclaimer(
    struct physical_page_allocator *allocator,
    const struct physical_page_reclaim_hooks *hooks)
{
    if (!physical_page_allocator_is_finalized(allocator) || !hooks || !hooks->reclaim ||
        (!!hooks->retain != !!hooks->release)) return PHYSICAL_PAGE_STATUS_INVALID;
    KERNEL_RAW_SCOPE(guard, &allocator->lock);
    if (allocator->reclaim_hooks.reclaim) return PHYSICAL_PAGE_STATUS_STATE;
    if (hooks->retain) hooks->retain(hooks->context);
    allocator->reclaim_hooks = *hooks;
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status physical_page_allocator_clear_reclaimer(
    struct physical_page_allocator *allocator)
{
    if (!physical_page_allocator_is_finalized(allocator)) return PHYSICAL_PAGE_STATUS_INVALID;
    struct physical_page_reclaim_hooks hooks;
    {
        KERNEL_RAW_SCOPE(guard, &allocator->lock);
        hooks = allocator->reclaim_hooks;
        if (!hooks.reclaim) return PHYSICAL_PAGE_STATUS_STATE;
        allocator->reclaim_hooks = (struct physical_page_reclaim_hooks){0};
    }
    reclaim_hooks_release(&hooks);
    return PHYSICAL_PAGE_STATUS_OK;
}

/* The 34-byte RV mapping entry must keep its successful return in one code
 * page; crossing it adds a QEMU TB to every page-table and user-page access. */
#if defined(__riscv)
__attribute__((aligned(64)))
#endif
enum physical_page_status physical_page_map_owned(
    const struct physical_page_allocator *allocator, uint64_t address,
    void **pointer)
{
    void *mapped = allocator->access(address);
    if (!mapped) return PHYSICAL_PAGE_STATUS_INVALID;
    *pointer = mapped;
    return PHYSICAL_PAGE_STATUS_OK;
}

enum physical_page_status
physical_page_resolve(const struct physical_page_allocator *allocator,
                      uint64_t physical_address, void **pointer)
{
    {
        PAGE_METADATA_SCOPE(work, allocator);
        if (!allocator_initialized(allocator) || !pointer)
            return PHYSICAL_PAGE_STATUS_INVALID;
        if (!allocator->access)
            return PHYSICAL_PAGE_STATUS_STATE;
        if (physical_page_allocator_is_finalized(allocator))
        {
            uint32_t page;
            struct buddy_owner owner;
            int found = owner_at_address(allocator,physical_address,&page,&owner,&work);
            if (!found) return PHYSICAL_PAGE_STATUS_INVALID;
            if (found < 0) __builtin_trap();
            if (owner.state != BUDDY_ALLOCATED)
                return PHYSICAL_PAGE_STATUS_INVALID;
            if (!head_valid(allocator, &owner, &work))
                __builtin_trap();
        }
        else if (!address_was_allocated(allocator, physical_address))
            return PHYSICAL_PAGE_STATUS_INVALID;
    }
    /* 调用者已持有页owner；映射回调可只读查询，不借用buddy半成品。 */
    void *result = allocator->access(physical_address);
    if (!result)
        return PHYSICAL_PAGE_STATUS_INVALID;
    *pointer = result;
    return PHYSICAL_PAGE_STATUS_OK;
}

uint64_t physical_page_total(
    const struct physical_page_allocator *allocator)
{
    if (!allocator_initialized(allocator)) {
        return 0U;
    }

    return allocator->total_pages;
}

uint64_t physical_page_available(
    const struct physical_page_allocator *allocator)
{
    if (!allocator_initialized(allocator)) {
        return 0U;
    }
    /* Watermarks sample only this counter. Allocation and return keep their
     * existing protection for buddy membership and reserve ownership. */
    return __atomic_load_n(&allocator->available_pages,__ATOMIC_RELAXED);
}

uint64_t physical_page_metadata_pages(
    const struct physical_page_allocator *allocator)
{
    if (!physical_page_allocator_is_finalized(allocator)) {
        return 0U;
    }

    return allocator->metadata_pages;
}

void kernel_memory_totals(const struct physical_page_allocator *allocator,
                          struct kernel_memory_statistics *out)
{
    *out = (struct kernel_memory_statistics){0};
    out->total = physical_page_total(allocator) * BOAROS_PAGE_SIZE;
    out->free = physical_page_available(allocator) * BOAROS_PAGE_SIZE;
    out->shared = __atomic_load_n(&allocator->shared_anon_pages, __ATOMIC_ACQUIRE) * BOAROS_PAGE_SIZE;
    if (allocator->buffer_bytes)
        out->buffers = allocator->buffer_bytes(allocator->buffer_context);
}

void kernel_memory_snapshot(const struct physical_page_allocator *allocator,
                            struct kernel_memory_statistics *out)
{
    kernel_memory_totals(allocator, out);
    out->available = out->free;
    out->cached = out->shared;
    struct physical_page_reclaim_hooks hooks = reclaim_hooks_acquire(allocator);
    if (hooks.snapshot) hooks.snapshot(hooks.context, out);
    reclaim_hooks_release(&hooks);
}
