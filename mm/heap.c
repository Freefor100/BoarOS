#include <kernel/cost.h>
#include <kernel/bitops.h>
#include <kernel/irq.h>
#include <kernel/sync.h>
#include <kernel/heap.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define KERNEL_HEAP_INITIALIZED UINT32_C(0x48454150)
#define KERNEL_SLAB_MAGIC UINT64_C(0x424f4152534c4142)
#define KERNEL_SLAB_BITMAP_WORDS \
    (((BOAROS_PAGE_SIZE >> KERNEL_HEAP_MIN_CLASS_SHIFT) + 63U) / 64U)
#define KERNEL_SLAB_INDEX_NONE UINT32_MAX
#define KERNEL_HEAP_BITS_PER_BYTE 8U

struct kernel_slab {
    uint64_t magic;
    struct kernel_heap *heap;
    struct kernel_slab *next;
    struct kernel_slab *previous;
    uint64_t allocated[KERNEL_SLAB_BITMAP_WORDS];
    uint32_t free_head;
    uint16_t class_index;
    uint16_t slot_count;
    uint16_t free_count;
    uint16_t slot_offset;
    uint32_t reserved;
};

_Static_assert(KERNEL_HEAP_ALIGNMENT != 0U &&
                   (KERNEL_HEAP_ALIGNMENT & (KERNEL_HEAP_ALIGNMENT - 1U)) ==
                       0U,
               "kernel heap alignment must be a power of two");
_Static_assert(KERNEL_HEAP_MIN_CLASS_SHIFT >= 4U,
               "kernel heap classes must provide 16-byte alignment");
_Static_assert(KERNEL_HEAP_SIZE_CLASS_COUNT > 0U,
               "a page must contain at least one small size class");
_Static_assert(sizeof(struct kernel_slab) % KERNEL_HEAP_ALIGNMENT == 0U,
               "slab header must preserve slot alignment");

static int heap_initialized(const struct kernel_heap *heap)
{
    return heap != 0 && heap->initialized == KERNEL_HEAP_INITIALIZED &&
           heap->page_allocator != 0 && heap->physical_address != 0;
}

static enum kernel_heap_status page_status_to_heap(
    enum physical_page_status status)
{
    switch (status) {
    case PHYSICAL_PAGE_STATUS_OK:
        return KERNEL_HEAP_STATUS_OK;
    case PHYSICAL_PAGE_STATUS_EMPTY:
        return KERNEL_HEAP_STATUS_EMPTY;
    case PHYSICAL_PAGE_STATUS_DOUBLE_FREE:
        return KERNEL_HEAP_STATUS_DOUBLE_FREE;
    case PHYSICAL_PAGE_STATUS_STATE:
        return KERNEL_HEAP_STATUS_STATE;
    case PHYSICAL_PAGE_STATUS_INVALID:
    default:
        return KERNEL_HEAP_STATUS_INVALID;
    }
}

/* A 4 KiB slab cannot fit two 2 KiB slots after its header. These
 * intermediate classes fit two large nodes or five smaller controls. */
enum { CLASS_768 = KERNEL_HEAP_POWER_CLASSES, CLASS_1792 };
static size_t class_size(uint32_t class_index)
{
    if (class_index < KERNEL_HEAP_POWER_CLASSES)
        return (size_t)1U << (KERNEL_HEAP_MIN_CLASS_SHIFT + class_index);
    return class_index == CLASS_768 ? 768U : 1792U;
}

static int small_class_for_size(size_t size, uint32_t *class_index)
{
    if (size > BOAROS_PAGE_SIZE / 2U) return 0;
    if (size > 1024 && size <= 1792) *class_index = CLASS_1792;
    else if (size > 512 && size <= 768) *class_index = CLASS_768;
    else *class_index = size <= class_size(0) ? 0 :
        kernel_last_set_u64(size - 1U) + 1U - KERNEL_HEAP_MIN_CLASS_SHIFT;
    return 1;
}

static void statistics_add_pages(struct kernel_heap *heap, uint32_t order)
{
    uint64_t pages = UINT64_C(1) << order;

    heap->statistics.current_pages += pages;
    if (heap->statistics.current_pages > heap->statistics.peak_pages) {
        heap->statistics.peak_pages = heap->statistics.current_pages;
    }
}

static void statistics_remove_pages(struct kernel_heap *heap, uint32_t order)
{
    uint64_t pages = UINT64_C(1) << order;

    if (pages <= heap->statistics.current_pages) {
        heap->statistics.current_pages -= pages;
    } else {
        __builtin_trap();
    }
}

static void partial_insert(struct kernel_heap *heap,
                           struct kernel_slab *slab)
{
    uint32_t class_index = slab->class_index;
    struct kernel_slab *head = heap->partial_slabs[class_index];

    slab->previous = 0;
    slab->next = head;
    if (head != 0) {
        head->previous = slab;
    }
    heap->partial_slabs[class_index] = slab;
}

static void partial_remove(struct kernel_heap *heap,
                           struct kernel_slab *slab)
{
    uint32_t class_index = slab->class_index;

    if ((slab->previous != 0 && slab->previous->next != slab) ||
        (slab->previous == 0 && heap->partial_slabs[class_index] != slab) ||
        (slab->next != 0 && slab->next->previous != slab)) {
        __builtin_trap();
    }
    if (slab->previous != 0) {
        slab->previous->next = slab->next;
    } else {
        heap->partial_slabs[class_index] = slab->next;
    }
    if (slab->next != 0) {
        slab->next->previous = slab->previous;
    }
    slab->next = 0;
    slab->previous = 0;
}

static unsigned slab_capacity(unsigned index)
{
    const unsigned bytes=BOAROS_PAGE_SIZE-sizeof(struct kernel_slab);
    if (index < KERNEL_HEAP_POWER_CLASSES)
        return bytes >> (KERNEL_HEAP_MIN_CLASS_SHIFT+index);
    return index==CLASS_768 ? bytes/class_size(CLASS_768) : bytes/class_size(CLASS_1792);
}

/* Free slots are heap-aligned. The link is private to the allocator
 * and can be accessed as a native word regardless of the old payload. */
typedef uint32_t slab_link __attribute__((__may_alias__));
_Static_assert(KERNEL_HEAP_ALIGNMENT >= _Alignof(slab_link), "slab link alignment");

static uint32_t slot_next(const unsigned char *slot)
{
    return *(const slab_link *)(const void *)slot;
}

static void slot_set_next(void *slot, uint32_t next)
{
    *(slab_link *)slot = next;
}

static int bitmap_test(const struct kernel_slab *slab,
                       uint32_t slot_index)
{
    uint32_t word = slot_index / 64U;
    uint32_t bit = slot_index % 64U;

    return (slab->allocated[word] & (UINT64_C(1) << bit)) != 0U;
}

static void bitmap_set(struct kernel_slab *slab, uint32_t slot_index)
{
    uint32_t word = slot_index / 64U;
    uint32_t bit = slot_index % 64U;

    slab->allocated[word] |= UINT64_C(1) << bit;
}

static void bitmap_clear(struct kernel_slab *slab, uint32_t slot_index)
{
    uint32_t word = slot_index / 64U;
    uint32_t bit = slot_index % 64U;

    slab->allocated[word] &= ~(UINT64_C(1) << bit);
}

static uint32_t bitmap_count(uint64_t value)
{
    value = value - ((value >> 1U) & UINT64_C(0x5555555555555555));
    value = (value & UINT64_C(0x3333333333333333)) +
            ((value >> 2U) & UINT64_C(0x3333333333333333));
    value = (value + (value >> 4U)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (uint32_t)((value * UINT64_C(0x0101010101010101)) >> 56U);
}

static enum kernel_heap_status slab_metadata_validate(const struct kernel_heap *heap,
    const struct kernel_slab *slab, int full_audit)
{
    if (slab->magic != KERNEL_SLAB_MAGIC || slab->heap != heap ||
        slab->class_index >= KERNEL_HEAP_SIZE_CLASS_COUNT ||
        slab->slot_offset != sizeof(*slab) || slab->slot_count == 0U ||
        slab->slot_count > KERNEL_SLAB_BITMAP_WORDS * 64U) {
        return KERNEL_HEAP_STATUS_INVALID;
    }
    if (slab->slot_count != slab_capacity(slab->class_index) ||
        slab->reserved != 0U || slab->free_count > slab->slot_count) {
        return KERNEL_HEAP_STATUS_STATE;
    }

    /* Release checks the actual slot below. It only pushes onto the
     * free list. Allocation checks a link as it consumes it, and list
     * removal checks both neighbors when they are changed. */
    if (!BOAROS_LOCK_DEBUG && !full_audit) return KERNEL_HEAP_STATUS_OK;
    {
        uint32_t allocated_count = 0U;
        uint32_t slots_remaining = slab->slot_count;
        for (uint32_t word = 0U; word < KERNEL_SLAB_BITMAP_WORDS; word++) {
            uint64_t mask;

            if (slots_remaining >= 64U) {
                mask = UINT64_MAX;
                slots_remaining -= 64U;
            } else {
                mask = (UINT64_C(1) << slots_remaining) - 1U;
                slots_remaining = 0U;
            }
            if ((slab->allocated[word] & ~mask) != 0U)
                return KERNEL_HEAP_STATUS_STATE;
            allocated_count += bitmap_count(slab->allocated[word]);
        }
        if (allocated_count + slab->free_count != slab->slot_count)
            return KERNEL_HEAP_STATUS_STATE;
    }

    if (slab->free_count == 0U) {
        if (slab->free_head != KERNEL_SLAB_INDEX_NONE) {
            return KERNEL_HEAP_STATUS_STATE;
        }
    } else {
        uint32_t next;

        if (slab->free_head >= slab->slot_count ||
            bitmap_test(slab, slab->free_head)) {
            return KERNEL_HEAP_STATUS_STATE;
        }
        const unsigned char *payload = (const unsigned char *)slab + slab->slot_offset +
            class_size(slab->class_index) * slab->free_head;
        next = slot_next(payload);
        if (next != KERNEL_SLAB_INDEX_NONE &&
            (next >= slab->slot_count || bitmap_test(slab, next))) {
            return KERNEL_HEAP_STATUS_STATE;
        }
    }

    if (slab->free_count == 0U) {
        return !slab->next && !slab->previous ? KERNEL_HEAP_STATUS_OK : KERNEL_HEAP_STATUS_STATE;
    }
    if (slab->previous == 0) {
        if (heap->partial_slabs[slab->class_index] != slab) {
            return KERNEL_HEAP_STATUS_STATE;
        }
    } else if (slab->previous->magic != KERNEL_SLAB_MAGIC ||
               slab->previous->heap != heap ||
               slab->previous->class_index != slab->class_index ||
               slab->previous->next != slab) {
        return KERNEL_HEAP_STATUS_STATE;
    }
    if (slab->next != 0 &&
        (slab->next->magic != KERNEL_SLAB_MAGIC ||
         slab->next->heap != heap ||
         slab->next->class_index != slab->class_index ||
         slab->next->previous != slab)) {
        return KERNEL_HEAP_STATUS_STATE;
    }

    return KERNEL_HEAP_STATUS_OK;
}

/* Only growing the heap can enter the page reclaimer. Keep its I/O
 * exclusion off the occupied-slab path and outside the heap lock. */
static enum physical_page_status heap_pages(struct kernel_heap *heap,
    uint32_t order, uint64_t *address, int nosleep)
{
    if (nosleep) return physical_page_allocate_order_nosleep(heap->page_allocator,order,address);
    KERNEL_NO_RECLAIM_IO;
    return physical_page_allocate_order(heap->page_allocator,order,address);
}

static enum kernel_heap_status slab_create(struct kernel_heap *heap,
                                           uint32_t class_index,
                                           struct kernel_slab **slab_out, int nosleep)
{
    uint64_t physical_address;
    void *pointer;
    struct kernel_slab *slab;
    uint32_t slot_count;
    uint32_t index;
    enum physical_page_status page_status;

    page_status = heap_pages(heap,0U,&physical_address,nosleep);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        return page_status_to_heap(page_status);
    }
    /* Allocation already owns this page, so mapping it needs no buddy lookup. */
    page_status = physical_page_map_owned(heap->page_allocator, physical_address, &pointer);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        (void)physical_page_release_order(heap->page_allocator,
                                          physical_address,
                                          0U);
        return page_status_to_heap(page_status);
    }

    slab = pointer;
    slot_count = slab_capacity(class_index);
    if (slot_count == 0U ||
        slot_count > KERNEL_SLAB_BITMAP_WORDS * 64U) {
        (void)physical_page_release_order(heap->page_allocator,
                                          physical_address,
                                          0U);
        return KERNEL_HEAP_STATUS_STATE;
    }

    slab->magic = KERNEL_SLAB_MAGIC;
    slab->heap = heap;
    slab->next = 0;
    slab->previous = 0;
    for (index = 0U; index < KERNEL_SLAB_BITMAP_WORDS; index++) {
        slab->allocated[index] = 0U;
    }
    slab->free_head = 0U;
    slab->class_index = (uint16_t)class_index;
    slab->slot_count = (uint16_t)slot_count;
    slab->free_count = (uint16_t)slot_count;
    slab->slot_offset = (uint16_t)sizeof(*slab);
    slab->reserved = 0U;
    const size_t stride=class_size(class_index);
    unsigned char *slot=(unsigned char *)slab+sizeof(*slab);
    for (index=1;index<slot_count;index++,slot+=stride)
        slot_set_next(slot,index);
    slot_set_next(slot,KERNEL_SLAB_INDEX_NONE);
    /* 私有页初始化不占用共享 slab 临界区。 */
    *slab_out = slab;
    return KERNEL_HEAP_STATUS_OK;
}

/* The heap guard keeps the slab and its free list stable for the batch. */
static inline __attribute__((always_inline)) enum kernel_heap_status slab_allocate_slots(
    struct kernel_heap *heap, struct kernel_slab *slab, uint32_t class_index,
    void **pointers, unsigned count)
{
    if (slab->magic != KERNEL_SLAB_MAGIC || slab->heap != heap ||
        slab->class_index != class_index || slab->free_count < count)
        return KERNEL_HEAP_STATUS_STATE;

    uint32_t slot = slab->free_head;
    size_t stride = class_size(class_index);
    unsigned char *base = (unsigned char *)slab + slab->slot_offset;
    for (unsigned i = 0; i < count; i++) {
        if (slot >= slab->slot_count || bitmap_test(slab, slot))
            return KERNEL_HEAP_STATUS_STATE;
        unsigned char *payload = base + stride * slot;
        pointers[i] = payload;
        bitmap_set(slab, slot);
        slot = slot_next(payload);
    }
    slab->free_head = slot;
    slab->free_count -= count;
    if (!slab->free_count) partial_remove(heap, slab);
    heap->statistics.live_allocations += count;
    return KERNEL_HEAP_STATUS_OK;
}

static enum kernel_heap_status allocate_small(struct kernel_heap *heap,
                                              uint32_t class_index,
                                              void **pointer, int nosleep)
{
    struct kernel_slab *prepared = 0;
    enum kernel_heap_status status;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
        /* The entry depth predates this guard. Reject a blocking allocator
         * in an atomic context even when a free slot happens to exist. */
        if (!nosleep && (guard.task.previous_depth || guard.task.cpu->raw_locks))
            __builtin_trap();
#endif
        heap->statistics.allocation_calls++;
        struct kernel_slab *slab = heap->partial_slabs[class_index];
        if (slab) return slab_allocate_slots(heap, slab, class_index, pointer, 1);
    }
    /* 回收可能重入堆；申请页时尚未借用任何共享 slab 指针。 */
    status = slab_create(heap, class_index, &prepared,nosleep);
    if (status != KERNEL_HEAP_STATUS_OK) return status;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        partial_insert(heap, prepared);
        statistics_add_pages(heap, 0U);
        return slab_allocate_slots(heap, prepared, class_index, pointer, 1);
    }
}

unsigned kernel_heap_allocate_zeroed_batch_nosleep(struct kernel_heap *heap,
    unsigned count, size_t size, void **out)
{
    uint32_t class_index;
    if (!heap_initialized(heap) || !out || !size || count > 16 ||
        !small_class_for_size(size, &class_index)) __builtin_trap();
    unsigned allocated = 0;
    struct kernel_slab *prepared = NULL;
    while (allocated < count) {
        {
            KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
            if (prepared) {
                partial_insert(heap, prepared);
                statistics_add_pages(heap, 0U);
                prepared = NULL;
            }
            while (allocated < count) {
                struct kernel_slab *slab = heap->partial_slabs[class_index];
                if (!slab) break;
                unsigned take = count - allocated;
                if (slab->free_count < take) take = slab->free_count;
                if (!take || slab_allocate_slots(heap, slab, class_index, out + allocated, take))
                    __builtin_trap();
                heap->statistics.allocation_calls += take;
                allocated += take;
            }
        }
        if (allocated == count) break;
        enum kernel_heap_status status = slab_create(heap, class_index, &prepared, 1);
        if (status == KERNEL_HEAP_STATUS_EMPTY) {
            KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
            heap->statistics.allocation_calls++;
            heap->statistics.allocation_failures++;
            COST_ADD(HEAP_FAILURES, 1);
            break;
        }
        if (status) __builtin_trap();
    }
    for (unsigned i = 0; i < allocated; i++) memset(out[i], 0, size);
    COST_ADD(HEAP_CALLS, allocated + (allocated != count));
    COST_ADD(HEAP_REQUESTED, size * (allocated + (allocated != count)));
    COST_ADD(HEAP_ACCEPTED, size * allocated);
    COST_IO_ADD(6, size * allocated);
    return allocated;
}

static int allocation_order_for_size(size_t size, uint32_t *order)
{
    uint64_t pages;
    uint64_t capacity = 1U;
    uint32_t result = 0U;

    if (size == 0U || size > UINT64_MAX - BOAROS_PAGE_MASK) {
        return 0;
    }
    pages = ((uint64_t)size + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
    while (capacity < pages && result < PHYSICAL_PAGE_MAX_ORDER) {
        capacity <<= 1U;
        result++;
    }
    if (capacity < pages) {
        return 0;
    }

    *order = result;
    return 1;
}

static enum kernel_heap_status allocate_large(struct kernel_heap *heap,
                                              size_t size,
                                              void **pointer, int nosleep)
{
    uint32_t order;
    uint64_t physical_address;
    void *result = 0;
    enum physical_page_status page_status;

    if (!allocation_order_for_size(size, &order)) {
        return KERNEL_HEAP_STATUS_OVERFLOW;
    }
    page_status = heap_pages(heap,order,&physical_address,nosleep);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        return page_status_to_heap(page_status);
    }
    page_status = physical_page_map_owned(heap->page_allocator, physical_address, &result);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        (void)physical_page_release_order(heap->page_allocator,
                                          physical_address,
                                          order);
        return page_status_to_heap(page_status);
    }

    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        statistics_add_pages(heap, order);
        heap->statistics.allocation_calls++;
        heap->statistics.live_allocations++;
    }
    *pointer = result;
    return KERNEL_HEAP_STATUS_OK;
}

enum kernel_heap_status kernel_heap_init(
    struct kernel_heap *heap,
    struct physical_page_allocator *page_allocator,
    kernel_heap_physical_address_fn physical_address)
{
    struct kernel_heap result;
    uint32_t index;

    if (heap == 0 || page_allocator == 0 || physical_address == 0) {
        return KERNEL_HEAP_STATUS_INVALID;
    }
    if (!physical_page_allocator_is_finalized(page_allocator)) {
        return KERNEL_HEAP_STATUS_STATE;
    }

    result.page_allocator = page_allocator;
    kernel_raw_lock_init(&result.lock, KERNEL_RAW_RANK_HEAP);
    result.physical_address = physical_address;
    for (index = 0U; index < KERNEL_HEAP_SIZE_CLASS_COUNT; index++) {
        result.partial_slabs[index] = 0;
    }
    result.statistics.allocation_calls = 0U;
    result.statistics.allocation_failures = 0U;
    result.statistics.live_allocations = 0U;
    result.statistics.current_pages = 0U;
    result.statistics.peak_pages = 0U;
    result.initialized = KERNEL_HEAP_INITIALIZED;
    *heap = result;
    return KERNEL_HEAP_STATUS_OK;
}

static enum kernel_heap_status heap_allocate_valid(
    struct kernel_heap *heap, size_t size, void **pointer, int nosleep)
{
    uint32_t class_index;
    void *result = 0;
    enum kernel_heap_status status;

    COST_ADD(HEAP_CALLS, 1); COST_ADD(HEAP_REQUESTED, size);
    if (size == 0U) {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        heap->statistics.allocation_calls++;
        *pointer = 0;
        return KERNEL_HEAP_STATUS_OK;
    }

    int small = small_class_for_size(size, &class_index);
    if (small) {
        status = allocate_small(heap, class_index, &result,nosleep);
    } else {
        status = allocate_large(heap, size, &result,nosleep);
    }
    if (status != KERNEL_HEAP_STATUS_OK) {
        {
            KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
            if (!small) heap->statistics.allocation_calls++;
            heap->statistics.allocation_failures++;
        }
        COST_ADD(HEAP_FAILURES, 1);
        return status;
    }

    COST_ADD(HEAP_ACCEPTED, size); COST_IO_ADD(6, size);
    *pointer = result;
    return KERNEL_HEAP_STATUS_OK;
}

static inline enum kernel_heap_status allocate_valid_sleepable(
    struct kernel_heap *heap,size_t size,void **pointer)
{
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    if (!size || size>BOAROS_PAGE_SIZE/2U) kernel_assert_can_block();
#else
    kernel_assert_can_block();
#endif
    return heap_allocate_valid(heap,size,pointer,0);
}

enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *heap,size_t size,void **pointer)
{
    if (!heap_initialized(heap) || !pointer) return KERNEL_HEAP_STATUS_INVALID;
    return allocate_valid_sleepable(heap,size,pointer);
}
enum kernel_heap_status kernel_heap_allocate_nosleep(struct kernel_heap *heap,size_t size,void **pointer)
{
    if (!heap_initialized(heap) || !pointer) return KERNEL_HEAP_STATUS_INVALID;
    return heap_allocate_valid(heap,size,pointer,1);
}

static enum kernel_heap_status heap_allocate_zeroed(
    struct kernel_heap *heap, size_t count, size_t size, void **pointer, int nosleep)
{
    size_t total;
    void *result;
    enum kernel_heap_status status;

    if (!heap_initialized(heap) || pointer == 0) {
        return KERNEL_HEAP_STATUS_INVALID;
    }
    if (size != 0U && count > SIZE_MAX / size) {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        heap->statistics.allocation_calls++;
        heap->statistics.allocation_failures++;
        return KERNEL_HEAP_STATUS_OVERFLOW;
    }
    total = count * size;
    status = nosleep ? heap_allocate_valid(heap,total,&result,1)
                     : allocate_valid_sleepable(heap,total,&result);
    if (status != KERNEL_HEAP_STATUS_OK) {
        return status;
    }
    {
#if BOAROS_COST_DIAGNOSTICS
        struct kernel_cost_tag memory_tag = kernel_cost_capture();
        uint64_t memory_start = kernel_cost_clock();
#endif
        memset(result, 0, total);
#if BOAROS_COST_DIAGNOSTICS
        uint64_t memory_elapsed = kernel_cost_clock() - memory_start;
        kernel_cost_add_tag(memory_tag, COST_HEAP_ZERO_TICKS, memory_elapsed);
        kernel_cost_add_tag(memory_tag, COST_HEAP_ZERO_BYTES, total);
#endif
    }
    *pointer = result;
    return KERNEL_HEAP_STATUS_OK;
}

enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *heap,size_t count,size_t size,void **pointer)
{ return heap_allocate_zeroed(heap,count,size,pointer,0); }
enum kernel_heap_status kernel_heap_allocate_zeroed_nosleep(struct kernel_heap *heap,size_t count,size_t size,void **pointer)
{ return heap_allocate_zeroed(heap,count,size,pointer,1); }

static enum kernel_heap_status allocated_slot(const struct kernel_slab *slab,
    uintptr_t pointer, uint32_t *slot)
{
    uintptr_t first = (uintptr_t)slab + slab->slot_offset;
    if (pointer < first) return KERNEL_HEAP_STATUS_INVALID;
    unsigned offset = (unsigned)(pointer - first);
    unsigned index = slab->class_index;
    if (index < KERNEL_HEAP_POWER_CLASSES)
        *slot = offset >> (KERNEL_HEAP_MIN_CLASS_SHIFT + index);
    else
        *slot = index == CLASS_768 ? offset / 768U : offset / 1792U;
    if (*slot >= slab->slot_count || *slot * class_size(index) != offset)
        return KERNEL_HEAP_STATUS_INVALID;
    return bitmap_test(slab, *slot) ? KERNEL_HEAP_STATUS_OK : KERNEL_HEAP_STATUS_DOUBLE_FREE;
}

static enum kernel_heap_status allocation_information(
    struct kernel_heap *heap,
    void *pointer,
    uint64_t *physical_address,
    uint32_t *order,
    size_t *capacity,
    struct kernel_slab **slab_out,
    uint32_t *slot_index_out,
    int owned_small)
{
    uintptr_t value = (uintptr_t)pointer;
    uintptr_t page_value = value & ~(uintptr_t)BOAROS_PAGE_MASK;
    uint64_t page_address;
    uint32_t page_order = 0U;

    if (!heap->physical_address((const void *)page_value, &page_address) ||
        (page_address & BOAROS_PAGE_MASK) != 0U) {
        return KERNEL_HEAP_STATUS_INVALID;
    }
    if (owned_small) {
        /* A live small allocation retains its slab until the last slot is
         * returned under this heap lock. Its physical allocation is order 0. */
        if (!physical_page_owned_order(heap->page_allocator, page_address, 0U))
            return KERNEL_HEAP_STATUS_INVALID;
    } else {
        enum physical_page_status status = physical_page_allocation_order(
            heap->page_allocator, page_address, &page_order);
        if (status != PHYSICAL_PAGE_STATUS_OK) return page_status_to_heap(status);
    }

    if ((value & BOAROS_PAGE_MASK) == 0U) {
        if (page_order > PHYSICAL_PAGE_MAX_ORDER ||
            page_order > (sizeof(size_t) * KERNEL_HEAP_BITS_PER_BYTE -
                          BOAROS_PAGE_SHIFT - 1U)) {
            return KERNEL_HEAP_STATUS_STATE;
        }
        *physical_address = page_address;
        *order = page_order;
        *capacity = (size_t)BOAROS_PAGE_SIZE << page_order;
        *slab_out = 0;
        *slot_index_out = 0U;
        return KERNEL_HEAP_STATUS_OK;
    }

    {
        struct kernel_slab *slab = (struct kernel_slab *)page_value;

        if (page_order != 0U) return KERNEL_HEAP_STATUS_INVALID;
        enum kernel_heap_status status = slab_metadata_validate(heap, slab, !owned_small);
        if (status) return status;
        size_t size = class_size(slab->class_index);
        status = allocated_slot(slab, value, slot_index_out);
        if (status) return status;

        *physical_address = page_address;
        *order = 0U;
        *capacity = size;
        *slab_out = slab;
        return KERNEL_HEAP_STATUS_OK;
    }
}

/* The heap guard owns the validated slab until its last slot is returned. */
static int release_slab_slot(struct kernel_heap *heap, struct kernel_slab *slab,
    uint32_t slot, void *payload)
{
    int was_full = slab->free_count == 0U;
    if (slab->free_count >= slab->slot_count) __builtin_trap();
    bitmap_clear(slab, slot);
    heap->statistics.live_allocations--;
    if (++slab->free_count != slab->slot_count) {
        slot_set_next(payload, slab->free_head);
        slab->free_head = slot;
        if (was_full) partial_insert(heap, slab);
        return 0;
    }
    /* The empty count must agree with every slot before retiring the page. */
    for (unsigned word = 0; word < KERNEL_SLAB_BITMAP_WORDS; word++)
        if (slab->allocated[word]) __builtin_trap();
    if (!was_full) partial_remove(heap, slab);
    slab->magic = 0U;
    statistics_remove_pages(heap, 0U);
    return 1;
}

void kernel_heap_release(
    struct kernel_heap *heap,
    void *pointer)
{
    uint64_t physical_address;
    uint32_t order;
    size_t capacity;
    struct kernel_slab *slab;
    uint32_t slot_index;
    enum kernel_heap_status status;

    if (!heap_initialized(heap)) {
        __builtin_trap();
    }
    if (pointer == 0) {
        return;
    }
    KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);

    if (heap->statistics.live_allocations == 0U) __builtin_trap();
    if (!((uintptr_t)pointer & BOAROS_PAGE_MASK)) {
        if (!heap->physical_address(pointer, &physical_address) ||
            (physical_address & BOAROS_PAGE_MASK)) __builtin_trap();
        order = physical_page_release_allocation(heap->page_allocator, physical_address);
        statistics_remove_pages(heap, order);
        heap->statistics.live_allocations--;
        return;
    }

    status = allocation_information(heap,
                                    pointer,
                                    &physical_address,
                                    &order,
                                    &capacity,
                                    &slab,
                                    &slot_index, 1);
    (void)capacity;
    if (status != KERNEL_HEAP_STATUS_OK) {
        __builtin_trap();
    }
    if (release_slab_slot(heap, slab, slot_index, pointer))
        (void)physical_page_release_order(heap->page_allocator, physical_address, 0U);
}

void kernel_heap_release_small_batch(struct kernel_heap *heap, void *const *pointers,
    unsigned count)
{
    if (!count) return;
    if (count == 1) {
        kernel_heap_release(heap, pointers[0]);
        return;
    }
    if (!heap_initialized(heap) || count > 16) __builtin_trap();
    uint64_t empty[16];
    unsigned retired = 0;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        if (heap->statistics.live_allocations < count) __builtin_trap();
        struct kernel_slab *slab = NULL;
        uint64_t physical_address = 0;
        size_t capacity = 0;
        for (unsigned i = 0; i < count; i++) {
            uintptr_t pointer = (uintptr_t)pointers[i];
            uintptr_t base = pointer & ~(uintptr_t)BOAROS_PAGE_MASK;
            uint32_t slot;
            if (!base || pointer == base) __builtin_trap();
            if (base != (uintptr_t)slab) {
                uint32_t order;
                if (allocation_information(heap, pointers[i], &physical_address,
                    &order, &capacity, &slab, &slot, 1)) __builtin_trap();
            } else if (allocated_slot(slab, pointer, &slot)) __builtin_trap();
            if (release_slab_slot(heap, slab, slot, pointers[i])) {
                empty[retired++] = physical_address;
                slab = NULL;
            }
        }
    }
    physical_page_release_batch(heap->page_allocator, empty, retired);
}

enum kernel_heap_status kernel_heap_resize(
    struct kernel_heap *heap,
    void *old_pointer,
    size_t new_size,
    void **new_pointer)
{
    kernel_assert_can_block();
    KERNEL_NO_RECLAIM_IO;
    uint64_t physical_address;
    uint32_t order;
    size_t capacity;
    struct kernel_slab *slab;
    uint32_t slot_index;
    void *result;
    enum kernel_heap_status status;

    if (!heap_initialized(heap) || new_pointer == 0) {
        return KERNEL_HEAP_STATUS_INVALID;
    }
    if (old_pointer == 0) {
        return kernel_heap_allocate(heap, new_size, new_pointer);
    }
    if (new_size == 0U) {
        kernel_heap_release(heap, old_pointer);
        *new_pointer = 0;
        return KERNEL_HEAP_STATUS_OK;
    }
    if (!allocation_order_for_size(new_size, &order)) {
        return KERNEL_HEAP_STATUS_OVERFLOW;
    }

    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &heap->lock);
        status = allocation_information(heap,
                                        old_pointer,
                                        &physical_address,
                                        &order,
                                        &capacity,
                                        &slab,
                                        &slot_index, 0);
    }
    (void)physical_address;
    (void)slab;
    (void)slot_index;
    if (status != KERNEL_HEAP_STATUS_OK) {
        return status;
    }
    if (new_size <= capacity) {
        *new_pointer = old_pointer;
        return KERNEL_HEAP_STATUS_OK;
    }

    status = kernel_heap_allocate(heap, new_size, &result);
    if (status != KERNEL_HEAP_STATUS_OK) {
        return status;
    }
    {
#if BOAROS_COST_DIAGNOSTICS
        struct kernel_cost_tag memory_tag = kernel_cost_capture();
        uint64_t memory_start = kernel_cost_clock();
#endif
        memcpy(result, old_pointer, capacity);
#if BOAROS_COST_DIAGNOSTICS
        uint64_t memory_elapsed = kernel_cost_clock() - memory_start;
        kernel_cost_add_tag(memory_tag, COST_HEAP_COPY_TICKS, memory_elapsed);
        kernel_cost_add_tag(memory_tag, COST_HEAP_COPY_BYTES, capacity);
#endif
    }
    kernel_heap_release(heap, old_pointer);

    *new_pointer = result;
    return KERNEL_HEAP_STATUS_OK;
}

void kernel_heap_get_statistics(
    const struct kernel_heap *heap,
    struct kernel_heap_statistics *statistics)
{
    if (!heap_initialized(heap) || statistics == 0) {
        return;
    }
    KERNEL_IRQ_LOCK_SCOPE(guard, (struct kernel_raw_lock *)&heap->lock);

    *statistics = heap->statistics;
}
