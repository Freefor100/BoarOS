#include <kernel/memory_cgroup.h>
#include <arch/mmu.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/memory_object.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/swap.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* Exchange four inline bucket pointers for the first page record. */
#define SHARED_ANON_INITIAL_BUCKETS 4U

enum page_publication { PAGE_DIRECT, PAGE_PREPARING, PAGE_ADOPTED, PAGE_SWAPPED };

struct kernel_memory_object_page {
    struct kernel_memory_object_page *next;
    uint64_t index;
    union {uint64_t physical_address;struct swap_slot *slot;};
    uint32_t preparations;
    uint32_t publication : 2;
    uint32_t preallocated : 1;
    uint32_t swapped_dirty : 1;
};

struct kernel_memory_object {
    struct kernel_mutex lock;
    struct kernel_mutex mutation;
    struct kernel_raw_lock mapping_metadata;
    struct kernel_wait_queue mapping_changed;
    struct kernel_memory_mapping *mappings;
    uint64_t epoch;
    uint32_t mapping_borrows;
    unsigned closing,swap_locked;
    struct kernel_memory_budget *budget;
    struct kernel_heap *heap;
    struct physical_page_allocator *allocator;
    struct kernel_memory_object_page **buckets;
    struct kernel_memory_object_page *initial_buckets[SHARED_ANON_INITIAL_BUCKETS];
    size_t bucket_count;
    size_t page_count,swapped;
    uint64_t reclaim_cursor;
    uint64_t mapping_size;
    uint32_t references;
    unsigned inline_used;
    struct kernel_memory_object_page inline_page;
};

/* 只在实际后备页发布/撤销时收费；PTE及临时页引用不重复记账。 */
static int charge(uint64_t *counter, uint64_t limit)
{
    uint64_t value = __atomic_load_n(counter, __ATOMIC_RELAXED);
    for (;;) {
        if (value == UINT64_MAX) __builtin_trap();
        if (limit && value >= limit) return 0;
        if (__atomic_compare_exchange_n(counter, &value, value + 1, 1,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 1;
    }
}
static void uncharge(uint64_t *counter)
{
    uint64_t value = __atomic_load_n(counter, __ATOMIC_RELAXED);
    for (;;) {
        if (!value) __builtin_trap();
        if (__atomic_compare_exchange_n(counter, &value, value - 1, 1,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return;
    }
}
static void unaccount_page(struct kernel_memory_object *object)
{
    uncharge(&object->allocator->shared_anon_pages);
    if (object->budget) uncharge(&object->budget->used);
}

static size_t bucket_for(uint64_t index, size_t bucket_count)
{
    index ^= index >> 33U;
    index *= UINT64_C(0xff51afd7ed558ccd);
    index ^= index >> 33U;
    return (size_t)index & (bucket_count - 1U);
}

static enum kernel_memory_object_status grow_buckets(
    struct kernel_memory_object *object, size_t pages)
{
    struct kernel_memory_object_page **buckets;
    size_t capacity;
    enum kernel_heap_status status;

    if (pages / 2U < object->bucket_count)
        return KERNEL_MEMORY_OBJECT_OK;
    if (object->bucket_count > SIZE_MAX / 2U / sizeof(*buckets))
        return KERNEL_MEMORY_OBJECT_NO_MEMORY;
    capacity = object->bucket_count;
    do {
        if (capacity > SIZE_MAX / 2U / sizeof(*buckets)) return KERNEL_MEMORY_OBJECT_NO_MEMORY;
        capacity *= 2U;
    } while (pages / 2U >= capacity);
    status = kernel_heap_allocate_zeroed(object->heap, capacity,
                                         sizeof(*buckets), (void **)&buckets);
    if (status == KERNEL_HEAP_STATUS_EMPTY)
        return KERNEL_MEMORY_OBJECT_NO_MEMORY;
    if (status != KERNEL_HEAP_STATUS_OK)
        return KERNEL_MEMORY_OBJECT_STATE;
    for (size_t bucket = 0U; bucket < object->bucket_count; bucket++) {
        struct kernel_memory_object_page *page = object->buckets[bucket];

        while (page != 0) {
            struct kernel_memory_object_page *next = page->next;
            size_t target = bucket_for(page->index, capacity);

            page->next = buckets[target];
            buckets[target] = page;
            page = next;
        }
    }
    if (object->buckets != object->initial_buckets)
        kernel_heap_release(object->heap, object->buckets);
    object->buckets = buckets;
    object->bucket_count = capacity;
    return KERNEL_MEMORY_OBJECT_OK;
}

enum kernel_memory_object_status kernel_memory_object_create(
    struct kernel_heap *heap, struct physical_page_allocator *allocator,
    struct kernel_memory_object **object)
{
    return kernel_memory_object_create_with_storage(heap,allocator,object,0,NULL);
}

enum kernel_memory_object_status kernel_memory_object_create_with_storage(
    struct kernel_heap *heap, struct physical_page_allocator *allocator,
    struct kernel_memory_object **object, size_t bytes, void **storage)
{
    struct kernel_memory_object *result;
    enum kernel_heap_status status;

    size_t offset = (sizeof(*result) + KERNEL_HEAP_ALIGNMENT - 1U) &
                    ~(size_t)(KERNEL_HEAP_ALIGNMENT - 1U);
    if (!heap || !allocator || !object || *object || (bytes && !storage) ||
        bytes > SIZE_MAX - offset)
        return KERNEL_MEMORY_OBJECT_STATE;
    status = kernel_heap_allocate_zeroed(heap, 1U, bytes ? offset + bytes : sizeof(*result),
                                         (void **)&result);
    if (status == KERNEL_HEAP_STATUS_EMPTY)
        return KERNEL_MEMORY_OBJECT_NO_MEMORY;
    if (status != KERNEL_HEAP_STATUS_OK)
        return KERNEL_MEMORY_OBJECT_STATE;
    result->buckets = result->initial_buckets;
    kernel_rwlock_init_zeroed(&result->lock.lock, 35, (uintptr_t)result);
    kernel_rwlock_init_zeroed(&result->mutation.lock, 20, (uintptr_t)result);
    kernel_raw_lock_init(&result->mapping_metadata, KERNEL_RAW_RANK_FILE_MAPPING);
    kernel_wait_queue_init(&result->mapping_changed);
    result->epoch = 1;
    result->heap = heap;
    result->allocator = allocator;
    result->bucket_count = SHARED_ANON_INITIAL_BUCKETS;
    result->mapping_size = UINT64_MAX;
    result->references = 1U;
    if (bytes) *storage = (unsigned char *)result + offset;
    *object = result;
    return KERNEL_MEMORY_OBJECT_OK;
}

void kernel_memory_object_set_mapping_size(struct kernel_memory_object *object, uint64_t size)
{
    if (!object || !size || object->mapping_size != UINT64_MAX ||
        object->page_count || object->references != 1) __builtin_trap();
    object->mapping_size = size;
}

int kernel_memory_object_contains_offset(const struct kernel_memory_object *object, uint64_t offset)
{
    if (!object) __builtin_trap();
    return offset < object->mapping_size;
}

enum kernel_memory_object_status kernel_memory_object_acquire(
    struct kernel_memory_object *object)
{
    if (!object) return KERNEL_MEMORY_OBJECT_STATE;
    uint32_t value = __atomic_load_n(&object->references, __ATOMIC_RELAXED);
    for (;;) {
        if (!value || value == UINT32_MAX) return KERNEL_MEMORY_OBJECT_STATE;
        if (__atomic_compare_exchange_n(&object->references, &value, value + 1, 1,
            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return KERNEL_MEMORY_OBJECT_OK;
    }
}

/* The first record lives in the object's slab slot. A staged reservation
 * also occupies that slot before it appears in page_count. */
static void release_page_record(struct kernel_memory_object *object,
                                struct kernel_memory_object_page *page)
{
    if (page == &object->inline_page)
        object->inline_used = 0;
    else
        kernel_heap_release(object->heap, page);
}

static void release_backing(struct kernel_memory_object *object,struct kernel_memory_object_page *page)
{
    if(page->publication==PAGE_SWAPPED) {
        __atomic_fetch_sub(&object->swapped,1,__ATOMIC_RELAXED);
        kernel_swap_drop_shared(page->slot);
    } else {
        unaccount_page(object);
        if(physical_page_release(object->allocator,page->physical_address))__builtin_trap();
    }
    release_page_record(object,page);
}

void kernel_memory_object_release(struct kernel_memory_object **object)
{
    struct kernel_memory_object *owner;

    if (object == 0 || *object == 0 || __atomic_load_n(&(*object)->references, __ATOMIC_ACQUIRE) == 0U)
        __builtin_trap();
    owner = *object;
    *object = 0;
    if (__atomic_fetch_sub(&owner->references, 1, __ATOMIC_ACQ_REL) != 1) return;
    if (owner->mappings || owner->mapping_borrows || owner->closing) __builtin_trap();
    /* 末次owner唯一负责销毁；所有操作的实际对象引用都已结束。 */
    for (size_t bucket = 0U; bucket < owner->bucket_count; bucket++) {
        struct kernel_memory_object_page *page = owner->buckets[bucket];

        while (page != 0) {
            struct kernel_memory_object_page *next = page->next;

            if (page->preparations) __builtin_trap();
            release_backing(owner,page);
            page = next;
        }
    }
    if (owner->buckets != owner->initial_buckets)
        kernel_heap_release(owner->heap, owner->buckets);
    kernel_heap_release(owner->heap, owner);
}

/* The caller owns object->lock; the returned page has one backing reference
 * and a budget charge but is not yet visible in the page index. A write
 * completed under the mutex needs only the backing reference. A failed
 * nonfaulting copy hands a zeroed, pinned page to the normal prepare path. */
static enum kernel_memory_object_status allocate_backing(struct kernel_memory_object *object,
    uint64_t page_index, int pin, struct kernel_memory_object_page **out,
    struct kernel_memory_page_write *write)
{
    struct kernel_memory_object_page *page;
    enum kernel_heap_status heap_status;
    enum physical_page_status page_status;
    void *bytes;
    if (object->budget && object->budget->limit && __atomic_load_n(&object->budget->used, __ATOMIC_ACQUIRE) >= object->budget->limit)
        return KERNEL_MEMORY_OBJECT_NO_SPACE;
    if (!object->inline_used) {
        object->inline_used = 1;
        page = &object->inline_page;
        *page = (struct kernel_memory_object_page){0};
    } else {
        heap_status = kernel_heap_allocate_zeroed(object->heap, 1U,
                                                   sizeof(*page), (void **)&page);
        if (heap_status == KERNEL_HEAP_STATUS_EMPTY)
            return KERNEL_MEMORY_OBJECT_NO_MEMORY;
        if (heap_status != KERNEL_HEAP_STATUS_OK)
            return KERNEL_MEMORY_OBJECT_STATE;
    }
    page_status = pin ? physical_page_allocate_two_references(object->allocator,
        &page->physical_address) : physical_page_allocate(object->allocator,&page->physical_address);
    if (page_status != PHYSICAL_PAGE_STATUS_OK) {
        release_page_record(object,page);
        return page_status == PHYSICAL_PAGE_STATUS_EMPTY
                   ? KERNEL_MEMORY_OBJECT_NO_MEMORY
                   : KERNEL_MEMORY_OBJECT_STATE;
    }
    if (kernel_memory_charge_pages(object->allocator,&page->physical_address,1,0,CG_MEM_SHMEM)) {
        if (pin) physical_page_release(object->allocator,page->physical_address);
        physical_page_release(object->allocator,page->physical_address);
        release_page_record(object,page);
        return KERNEL_MEMORY_OBJECT_NO_MEMORY;
    }
    if (object->budget && !charge(&object->budget->used, object->budget->limit)) {
        if (pin) physical_page_release(object->allocator,page->physical_address);
        physical_page_release(object->allocator, page->physical_address);
        release_page_record(object,page);
        return KERNEL_MEMORY_OBJECT_NO_SPACE;
    }
    if (!charge(&object->allocator->shared_anon_pages, 0)) __builtin_trap();
    if (physical_page_map_owned(object->allocator, page->physical_address,
                                &bytes) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    if (write && write->copy(write->context, (unsigned char *)bytes + write->offset,
                             page->physical_address, write->length)) {
        /* The page is still private. Only the hole and the suffix need zeroing. */
        size_t end = write->offset + write->length;
        arch_zero_owned_memory(bytes, write->offset);
        arch_zero_owned_memory((unsigned char *)bytes + end, BOAROS_PAGE_SIZE - end);
        physical_page_mark_memory_dirty(object->allocator,page->physical_address);
        write->copied = 1;
    } else {
        arch_zero_owned_memory(bytes, BOAROS_PAGE_SIZE);
        if (write && physical_page_acquire(object->allocator,page->physical_address))
            __builtin_trap();
    }
    page->index = page_index;
    *out=page;
    return KERNEL_MEMORY_OBJECT_OK;
}

static struct kernel_memory_object_page *lookup_page_locked(const struct kernel_memory_object *object,
    uint64_t index)
{
    struct kernel_memory_object_page *page = object->buckets[bucket_for(index, object->bucket_count)];
    while (page && page->index != index) page = page->next;
    return page;
}

static struct kernel_memory_object_page *adopted_page(struct kernel_memory_object *object,
    uint64_t index)
{
    struct kernel_memory_object_page *page = lookup_page_locked(object, index);
    return page && page->publication == PAGE_ADOPTED && !page->preallocated ? page : NULL;
}

/* Every alias resolves this one object entry. Its writer serializes
 * competing faults with swapoff and final destruction. */
static int restore_backing(struct kernel_memory_object *object,struct kernel_memory_object_page *page)
{
    uint64_t physical;
    struct swap_slot *slot=page->slot;
    int error=kernel_swap_load_shared(slot,&physical);
    if(error)return error;
    page->physical_address=physical;
    if (page->swapped_dirty) physical_page_mark_memory_dirty(object->allocator,physical);
    page->publication=PAGE_ADOPTED;
    if(!charge(&object->allocator->shared_anon_pages,0))__builtin_trap();
    __atomic_fetch_sub(&object->swapped,1,__ATOMIC_RELAXED);
    kernel_swap_drop_shared(slot);
    return 0;
}

int kernel_memory_object_drain_slot(struct kernel_memory_object *object,uint64_t index,struct swap_slot *slot)
{
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock,&guard);
    struct kernel_memory_object_page *page=lookup_page_locked(object,index);
    if(!page || page->publication!=PAGE_SWAPPED || page->slot!=slot)return 0;
    return restore_backing(object,page);
}

static enum kernel_memory_object_status get_page_locked(
    struct kernel_memory_object *object, uint64_t page_index,
    uint64_t *physical_address, int *created, int preparing, int *pending,
    struct kernel_memory_page_write *write)
{
    struct kernel_memory_object_page *page;
    enum kernel_memory_object_status status;
    size_t bucket = bucket_for(page_index, object->bucket_count);
    for (page = object->buckets[bucket]; page != 0; page = page->next) {
        if (page->index != page_index) continue;
        if(page->publication==PAGE_SWAPPED) {
            int error=restore_backing(object,page);
            if(error)return error==-KERNEL_ENOMEM?KERNEL_MEMORY_OBJECT_NO_MEMORY:KERNEL_MEMORY_OBJECT_STATE;
        }
        if (write) {
            void *bytes;
            if (physical_page_map_owned(object->allocator,page->physical_address,&bytes))
                __builtin_trap();
            if (write->copy(write->context, (unsigned char *)bytes + write->offset,
                            page->physical_address, write->length)) {
                page->publication = PAGE_ADOPTED;
                page->preallocated = 0;
                physical_page_mark_memory_dirty(object->allocator,page->physical_address);
                write->copied = 1;
                return KERNEL_MEMORY_OBJECT_OK;
            }
        }
        if (physical_page_acquire(object->allocator,
                                  page->physical_address) !=
            PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
        if (pending && page->publication == PAGE_ADOPTED && !page->preallocated) {
            /* The backing is already committed. The fault gets an ordinary
             * reference and has no page publication or rollback to finish. */
            *pending = 0;
        } else if (preparing) {
            if (page->preparations == UINT32_MAX) __builtin_trap();
            page->preparations++;
            /* 继承直接消费者保存的页；新协议不能撤销其既有内容。 */
            if (page->publication == PAGE_DIRECT) page->publication = PAGE_ADOPTED;
        } else {
            if (page->publication == PAGE_PREPARING) page->publication = PAGE_ADOPTED;
            page->preallocated = 0;
        }
        *physical_address = page->physical_address;
        *created = 0;
        return KERNEL_MEMORY_OBJECT_OK;
    }
    size_t pages=object->page_count;
    if (pages/2U>=object->bucket_count) {
        if (object->budget && object->budget->limit &&
            __atomic_load_n(&object->budget->used,__ATOMIC_ACQUIRE)>=object->budget->limit)
            return KERNEL_MEMORY_OBJECT_NO_SPACE;
        status = grow_buckets(object,pages);
        if (status != KERNEL_MEMORY_OBJECT_OK) return status;
        bucket = bucket_for(page_index, object->bucket_count);
    }
    status = allocate_backing(object,page_index,!write,&page,write);
    if (status != KERNEL_MEMORY_OBJECT_OK) return status;
    if (write && write->copied) page->publication = PAGE_ADOPTED;
    else {
        page->preparations = preparing != 0;
        page->publication = preparing ? PAGE_PREPARING : PAGE_DIRECT;
    }
    page->next = object->buckets[bucket];
    object->buckets[bucket] = page;
    __atomic_store_n(&object->page_count,pages+1,__ATOMIC_RELEASE);
    *physical_address = page->physical_address;
    *created = 1;
    return KERNEL_MEMORY_OBJECT_OK;
}

static enum kernel_memory_object_status get_page(struct kernel_memory_object *object,
    uint64_t index, uint64_t *address, int *created, int preparing, int *pending)
{
    if (!object || !address || !created ||
        !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE))
        return KERNEL_MEMORY_OBJECT_STATE;
    KERNEL_NO_RECLAIM_IO;
    KERNEL_LOCK_SCOPE(guard);
#if BOAROS_MAX_CPUS > 1
    if (pending) {
        kernel_rwlock_read(&object->lock.lock, &guard);
        struct kernel_memory_object_page *page = adopted_page(object, index);
        if (page) {
            if (physical_page_acquire(object->allocator,page->physical_address)) __builtin_trap();
            *address=page->physical_address;
            *created=0;
            *pending=0;
            return KERNEL_MEMORY_OBJECT_OK;
        }
        if (!kernel_rwlock_try_upgrade(&guard)) kernel_lock_release(&guard);
    }
#endif
    if (!guard.lock) kernel_mutex_lock(&object->lock, &guard);
    if (pending) *pending = 1;
    return get_page_locked(object,index,address,created,preparing,pending,NULL);
}

enum kernel_memory_object_status kernel_memory_object_prepare_write(
    struct kernel_memory_object *object, uint64_t index, uint64_t *address,
    struct kernel_memory_page_write *write)
{
    if (!object || !address || !write || !write->copy || !write->length ||
        write->offset >= BOAROS_PAGE_SIZE || write->length > BOAROS_PAGE_SIZE - write->offset)
        return KERNEL_MEMORY_OBJECT_STATE;
    KERNEL_NO_RECLAIM_IO;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock,&guard);
    int created;
    write->copied = 0;
    return get_page_locked(object,index,address,&created,1,NULL,write);
}

/* Publish the range once, rather than get/pin/unpin and relock each page.
 * Staged nodes use their normal next pointer, so rollback needs no side array.
 * Existing pages are never zeroed, copied, or enrolled in rollback. */
enum kernel_memory_object_status kernel_memory_object_preallocate(
    struct kernel_memory_object *object,uint64_t first,uint64_t last)
{
    KERNEL_NO_RECLAIM_IO;
    if (!object || first>=last || !__atomic_load_n(&object->references,__ATOMIC_ACQUIRE))
        return KERNEL_MEMORY_OBJECT_STATE;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock,&guard);
    /* Every page in the range counts against this mount, including pages
     * already present. Reject impossible ranges before staging any backing. */
    if (object->budget && object->budget->limit && last-first>object->budget->limit)
        return KERNEL_MEMORY_OBJECT_NO_SPACE;
    struct kernel_memory_object_page *staged=NULL;
    size_t added=0;int pending=0;
    enum kernel_memory_object_status status=KERNEL_MEMORY_OBJECT_OK;
    for (uint64_t index=first;index<last;index++) {
        struct kernel_memory_object_page *page=object->buckets[bucket_for(index,object->bucket_count)];
        while (page && page->index!=index) page=page->next;
        if (page) { pending |= page->publication==PAGE_PREPARING || page->preallocated; continue; }
        status=allocate_backing(object,index,0,&page,NULL);
        if (status) break;
        page->next=staged;staged=page;added++;
    }
    if (!status) status=grow_buckets(object,object->page_count+added);
    if (!status && pending) {
        /* Existing zero pages become data on a second fallocate. Newly staged
         * pages have not yet joined the object and remain unwritten. */
        for (uint64_t index=first;index<last;index++) {
            struct kernel_memory_object_page *page=object->buckets[bucket_for(index,object->bucket_count)];
            while (page && page->index!=index) page=page->next;
            if (!page) continue;
            page->preallocated = page->publication == PAGE_PREPARING;
            if (page->preallocated) page->publication=PAGE_ADOPTED;
        }
    }
    while (staged) {
        struct kernel_memory_object_page *page=staged;staged=page->next;
        if (status) {
            unaccount_page(object);
            if (physical_page_release(object->allocator,page->physical_address)) __builtin_trap();
            release_page_record(object,page);
        } else {
            size_t bucket=bucket_for(page->index,object->bucket_count);
            page->publication=PAGE_DIRECT;
            page->preallocated=1;
            page->next=object->buckets[bucket];object->buckets[bucket]=page;
        }
    }
    if (!status)
        __atomic_fetch_add(&object->page_count,added,__ATOMIC_RELEASE);
    return status;
}

enum kernel_memory_object_status kernel_memory_object_get_page(
    struct kernel_memory_object *object, uint64_t index, uint64_t *address, int *created)
{ return get_page(object, index, address, created, 0, NULL); }

enum kernel_memory_object_status kernel_memory_object_prepare_page(
    struct kernel_memory_object *object, uint64_t index, uint64_t *address, int *created)
{ return get_page(object, index, address, created, 1, NULL); }

enum kernel_memory_object_status kernel_memory_object_prepare_fault(
    struct kernel_memory_object *object, uint64_t index, uint64_t *address, int *created, int *pending)
{ return get_page(object, index, address, created, 1, pending); }

int kernel_memory_object_try_read_locked(struct kernel_memory_object *object,
    uint64_t index, struct kernel_lock_guard *guard, uint64_t *physical)
{
    if (!kernel_rwlock_try_read(&object->lock.lock,guard)) return 0;
    struct kernel_memory_object_page *page=adopted_page(object,index);
    if (!page) {
        kernel_lock_release(guard);
        return 0;
    }
    *physical=page->physical_address;
    return 1;
}

unsigned kernel_memory_object_try_borrow_adopted(struct kernel_memory_object *object,
    uint64_t first, unsigned selected, unsigned demand, uint64_t *physical)
{
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_rwlock_try_read(&object->lock.lock, &guard)) return 0;
    struct kernel_memory_object_page *required = adopted_page(object, first + demand);
    if (!required) return 0;
    unsigned ready = 0, count = 0;
    for (unsigned bits = selected, slot = 0; bits; bits >>= 1, slot++) {
        if (!(bits & 1U)) continue;
        struct kernel_memory_object_page *page = slot == demand ? required :
            adopted_page(object, first + slot);
        if (!page) continue;
        physical[count++] = page->physical_address;
        ready |= 1U << slot;
    }
    physical_page_acquire_batch(object->allocator, physical, count);
    return ready;
}

static void finish_page_locked(struct kernel_memory_object *object,
    uint64_t index, uint64_t address, int accepted)
{
    struct kernel_memory_object_page **link = &object->buckets[bucket_for(index, object->bucket_count)];
    while (*link && (*link)->index != index) link = &(*link)->next;
    if (!*link || (*link)->physical_address != address) {
        /* 截断可摘除对象槽；失败准备仍独立拥有返回页，不能复活旧身份。 */
        if (accepted || physical_page_release(object->allocator, address) != PHYSICAL_PAGE_STATUS_OK)
            __builtin_trap();
        return;
    }
    struct kernel_memory_object_page *page = *link;
    if (!page->preparations || page->publication == PAGE_DIRECT) __builtin_trap();
    if (accepted) {
        page->publication = PAGE_ADOPTED;
        page->preallocated = 0;
    }
    else if (physical_page_release(object->allocator, address) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    page->preparations--;
    /* 只有最后一个失败准备者可撤销未接纳页；PTE结束不抹去接纳历史。 */
    if (page->preparations || page->publication == PAGE_ADOPTED) return;
    uint32_t references;
    if (physical_page_reference_count(object->allocator, address, &references) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    if (references != 1U) __builtin_trap();
    *link = page->next;
    __atomic_fetch_sub(&object->page_count, 1, __ATOMIC_RELEASE);
    unaccount_page(object);
    if (physical_page_release(object->allocator, address) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    release_page_record(object,page);
}

void kernel_memory_object_finish_page(struct kernel_memory_object *object,
    uint64_t index, uint64_t address, int accepted)
{
    if (!object || !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE)) __builtin_trap();
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    finish_page_locked(object,index,address,accepted);
}

#if defined(__riscv) && BOAROS_MAX_CPUS == 1
unsigned kernel_memory_object_prepare_page_run(struct kernel_memory_object *object,
    uint64_t first, uint64_t *physical, unsigned count, unsigned *pending)
{
    KERNEL_NO_RECLAIM_IO;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    unsigned ready=0;
    *pending=0;
    /* Other address spaces may already have adopted this shared backing.
     * Borrow the resident prefix in one allocator section. */
    for (;ready<count;ready++) {
        struct kernel_memory_object_page *page=adopted_page(object,first+ready);
        if (!page) break;
        physical[ready]=page->physical_address;
    }
    if (ready) physical_page_acquire_batch(object->allocator,physical,ready);
    for (;ready<count;ready++) {
        int created, needs_finish=1;
        if (get_page_locked(object,first+ready,&physical[ready],&created,1,&needs_finish,NULL)) break;
        if (needs_finish) *pending |= 1U<<ready;
    }
    return ready;
}

void kernel_memory_object_finish_page_run(struct kernel_memory_object *object,
    uint64_t first, const uint64_t *physical, unsigned count, unsigned pending, unsigned installed)
{
    if (pending) {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&object->lock, &guard);
        for (unsigned i=0;pending>>i;i++)
            if (pending&(1U<<i))
                finish_page_locked(object,first+i,physical[i],installed&(1U<<i));
    }
    unsigned rejected=((1U<<count)-1)&~(pending|installed);
    if (rejected) {
        uint64_t addresses[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned release=0;
        for (unsigned i=0;rejected>>i;i++)
            if (rejected&(1U<<i)) addresses[release++]=physical[i];
        physical_page_release_batch(object->allocator,addresses,release);
    }
}
#endif

void kernel_memory_object_discard_new_page(
    struct kernel_memory_object *object, uint64_t page_index,
    uint64_t physical_address)
{
    struct kernel_memory_object_page **link;
    uint32_t references;

    if (object == 0 || __atomic_load_n(&object->references, __ATOMIC_ACQUIRE) == 0U) __builtin_trap();
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    link = &object->buckets[bucket_for(page_index, object->bucket_count)];
    while (*link != 0 && (*link)->index != page_index)
        link = &(*link)->next;
    /* 另一个映射已接管时保留页；truncate/replacement 也不能误删新身份。 */
    if (*link == 0 || (*link)->physical_address != physical_address ||
        (*link)->preparations || (*link)->publication == PAGE_ADOPTED) return;
    if (physical_page_reference_count(object->allocator, physical_address,
                                      &references) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    if (references != 1U) return;
    struct kernel_memory_object_page *page = *link;
    *link = page->next;
    __atomic_fetch_sub(&object->page_count, 1, __ATOMIC_RELEASE);
    unaccount_page(object);
    if (physical_page_release(object->allocator, physical_address) !=
            PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
    release_page_record(object,page);
}

enum kernel_memory_object_status kernel_memory_object_find_page(
    struct kernel_memory_object *object, uint64_t index, uint64_t *address)
{
    if (!object || !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE) || !address) return KERNEL_MEMORY_OBJECT_STATE;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    struct kernel_memory_object_page *p = lookup_page_locked(object, index);
    if (p) {
        if(p->publication==PAGE_SWAPPED && restore_backing(object,p))return KERNEL_MEMORY_OBJECT_NO_MEMORY;
        if (physical_page_acquire(object->allocator, p->physical_address) != PHYSICAL_PAGE_STATUS_OK)
            __builtin_trap();
        if (p->publication == PAGE_PREPARING) p->publication = PAGE_ADOPTED;
        *address = p->physical_address;
        return KERNEL_MEMORY_OBJECT_OK;
    }
    return KERNEL_MEMORY_OBJECT_NOT_FOUND;
}

void kernel_memory_object_mincore(struct kernel_memory_object *object, uint64_t first,
    unsigned count, unsigned char *present)
{
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    for (unsigned i = 0; i < count; ++i) {
        if (present[i]) continue;
        const struct kernel_memory_object_page *page = lookup_page_locked(object, first + i);
        /* Observation must not adopt an uncommitted fault candidate. */
        present[i] = page && page->publication != PAGE_PREPARING &&
            (page->publication!=PAGE_SWAPPED || kernel_swap_resident(page->slot));
    }
}

void kernel_memory_object_cold(struct kernel_memory_object *object,uint64_t index,uint64_t physical)
{
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock,&guard);
    struct kernel_memory_object_page *page=adopted_page(object,index);
    if(page && page->physical_address==physical)object->reclaim_cursor=index;
}

static int seek_data_page(const struct kernel_memory_object_page *page)
{ return page->publication != PAGE_PREPARING && !page->preallocated; }

static int page_has_data(const struct kernel_memory_object *object, uint64_t index)
{
    const struct kernel_memory_object_page *page = lookup_page_locked(object, index);
    return page && seek_data_page(page);
}

int kernel_memory_object_seek_sparse(struct kernel_memory_object *object, uint64_t start,
    uint64_t end, int seek_hole, uint64_t *position)
{
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    uint64_t first = start >> BOAROS_PAGE_SHIFT;
    if (seek_hole) {
        while (start < end && page_has_data(object, first))
            start = ++first << BOAROS_PAGE_SHIFT;
        *position = start < end ? start : end;
    } else if (page_has_data(object, first)) {
        *position = start;
    } else {
        /* A large hole costs at most a scan of actual backing slots. */
        uint64_t next = ((end - 1) >> BOAROS_PAGE_SHIFT) + 1;
        for (size_t i = 0; i < object->bucket_count; i++) {
            for (const struct kernel_memory_object_page *page = object->buckets[i]; page; page = page->next)
                if (page->index > first && page->index < next && seek_data_page(page))
                    next = page->index;
        }
        *position = next << BOAROS_PAGE_SHIFT;
        if (*position >= end) return -KERNEL_ENXIO;
    }
    return 0;
}

uint64_t kernel_memory_object_swapped_pages(const struct kernel_memory_object *object)
{ return __atomic_load_n(&object->swapped,__ATOMIC_RELAXED); }
void kernel_memory_object_swap_lock(struct kernel_memory_object *object,int locked)
{ __atomic_store_n(&object->swap_locked,locked,__ATOMIC_RELEASE); }
/* Count only slots in the mapped object interval. For a sparse object avoid
 * probing every index in a potentially multi-gigabyte virtual mapping. */
uint64_t kernel_memory_object_swapped_range(struct kernel_memory_object *object,
    uint64_t first,uint64_t end)
{
    if(!kernel_memory_object_swapped_pages(object))return 0;
    KERNEL_LOCK_SCOPE(guard);
    kernel_rwlock_read(&object->lock.lock,&guard);
    uint64_t count=0;
    if(end-first<=object->page_count) {
        for(uint64_t index=first;index<end;index++) {
            struct kernel_memory_object_page *p=lookup_page_locked(object,index);
            if(p && p->publication==PAGE_SWAPPED)count++;
        }
    } else {
        for(size_t i=0;i<object->bucket_count;i++)
            for(struct kernel_memory_object_page *p=object->buckets[i];p;p=p->next)
                if(p->index>=first && p->index<end && p->publication==PAGE_SWAPPED)count++;
    }
    return count;
}

uint64_t kernel_memory_object_resident_pages(const struct kernel_memory_object *object)
{
    uint64_t total=__atomic_load_n(&object->page_count,__ATOMIC_ACQUIRE);
    uint64_t swapped=kernel_memory_object_swapped_pages(object);
    return total>swapped?total-swapped:0;
}

void kernel_memory_object_truncate(struct kernel_memory_object *object, uint64_t size)
{
    if (!object || !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE)) __builtin_trap();
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    uint64_t last = size >> BOAROS_PAGE_SHIFT;
    size_t tail = size & BOAROS_PAGE_MASK;
    for (size_t i = 0; i < object->bucket_count; i++) {
        struct kernel_memory_object_page **link = &object->buckets[i];
        while (*link) {
            struct kernel_memory_object_page *page = *link;
            if (page->index > last || (page->index == last && !tail)) {
                *link = page->next;
                __atomic_fetch_sub(&object->page_count, 1, __ATOMIC_RELEASE);
                release_backing(object,page);
                continue;
            }
            if (tail && page->index == last) {
                void *bytes;
                if (physical_page_resolve(object->allocator, page->physical_address, &bytes) !=
                    PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
                /* 缩短后保留的末页不允许在再次增长时暴露旧内容。 */
                memset((unsigned char *)bytes + tail, 0, BOAROS_PAGE_SIZE - tail);
            }
            link = &page->next;
        }
    }
}

void kernel_memory_object_punch(struct kernel_memory_object *object, uint64_t start, uint64_t end)
{
    if (!object || start >= end || !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE))
        __builtin_trap();
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&object->lock, &guard);
    for (size_t i = 0; i < object->bucket_count; i++) {
        struct kernel_memory_object_page **link = &object->buckets[i];
        while (*link) {
            struct kernel_memory_object_page *page = *link;
            uint64_t offset = page->index << BOAROS_PAGE_SHIFT;
            if (offset >= end || (start >= offset && start - offset >= BOAROS_PAGE_SIZE)) {
                link = &page->next;
                continue;
            }
            size_t first = start > offset ? (size_t)(start - offset) : 0;
            size_t last = end - offset < BOAROS_PAGE_SIZE ? (size_t)(end - offset) : BOAROS_PAGE_SIZE;
            if (!first && last == BOAROS_PAGE_SIZE) {
                *link = page->next;
                __atomic_fetch_sub(&object->page_count, 1, __ATOMIC_RELEASE);
                release_backing(object,page);
                continue;
            }
            void *bytes;
            if (physical_page_resolve(object->allocator, page->physical_address, &bytes)) __builtin_trap();
            memset((unsigned char *)bytes + first, 0, last - first);
            link = &page->next;
        }
    }
}

static void mapping_changed(struct kernel_memory_object *object)
{
    KERNEL_IRQ_SCOPE(irq);
    enum kernel_scheduler_status status=kernel_wait_queue_wake_all(&object->mapping_changed);
    if (status != KERNEL_SCHEDULER_STATUS_OK &&
        !(status == KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED &&
          !object->mapping_changed.registrations && !object->mapping_changed.borrows))
        __builtin_trap();
}

static void mapping_borrow(struct kernel_memory_object *object,struct kernel_memory_mapping *mapping)
{
    if (!mapping) return;
    if (mapping->object!=object || mapping->borrows==UINT32_MAX || object->mapping_borrows==UINT32_MAX)
        __builtin_trap();
    mapping->borrows++;object->mapping_borrows++;
}

static void mapping_put(struct kernel_memory_object *object,struct kernel_memory_mapping *mapping)
{
    do {
        { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
          for (unsigned count=0;mapping && count<16;count++) {
              if (mapping->object!=object || !mapping->borrows || !object->mapping_borrows) __builtin_trap();
              object->mapping_borrows--;
              if (--mapping->borrows || mapping->previous) {mapping=0;break;}
              struct kernel_memory_mapping *next=mapping->retired_next;
              mapping->next=mapping->retired_next=0;mapping=next;
          } }
        mapping_changed(object);
    } while (mapping);
}

int kernel_memory_object_mapping_register(struct kernel_memory_mapping *mapping,uint64_t expected_epoch)
{
    if (!mapping || !mapping->object || !mapping->owner || !mapping->invalidate ||
        mapping->previous || mapping->borrows || mapping->retired_next) __builtin_trap();
    struct kernel_memory_object *object=mapping->object;
    KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
    if (expected_epoch && (object->closing || object->epoch!=expected_epoch)) return -KERNEL_EBUSY;
    mapping->next=object->mappings;mapping->previous=&object->mappings;
    if (mapping->next) mapping->next->previous=&mapping->next;
    object->mappings=mapping;return 0;
}

void kernel_memory_object_mapping_stop(struct kernel_memory_mapping *mapping)
{
    struct kernel_memory_object *object=mapping->object;
    KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
    if (!mapping->previous) return;
    if (*mapping->previous!=mapping || mapping->retired_next) __builtin_trap();
    *mapping->previous=mapping->next;
    if (mapping->next) mapping->next->previous=mapping->previous;
    mapping->previous=0;
    if (mapping->borrows) {
        mapping->retired_next=mapping->next;mapping_borrow(object,mapping->retired_next);
    } else mapping->next=0;
}

void kernel_memory_object_mapping_drain(struct kernel_memory_mapping *mapping)
{
    struct kernel_memory_object *object=mapping->object;
    KERNEL_IRQ_SCOPE(irq);
    for (;;) {
        { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
          if (mapping->previous) __builtin_trap();
          if (!mapping->borrows) return; }
        enum kernel_wait_wake_reason reason;
        int busy;
        struct kernel_wait_token token;
        if (kernel_wait_prepare(&object->mapping_changed,0,0,&token)) __builtin_trap();
        { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);busy=mapping->borrows!=0; }
        if (busy && kernel_wait_park(&token,&reason)) __builtin_trap();
        if (kernel_wait_finish(&token)) __builtin_trap();
    }
}

int kernel_memory_object_epoch(struct kernel_memory_object *object,uint64_t *epoch)
{
    KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
    *epoch=object->epoch;return object->closing ? -KERNEL_EBUSY : 0;
}

void kernel_memory_object_wait(struct kernel_memory_object *object)
{
    KERNEL_IRQ_SCOPE(irq);
    uint64_t epoch;
    while (kernel_memory_object_epoch(object,&epoch)) {
        enum kernel_wait_wake_reason reason;
        if (KERNEL_WAIT_RECHECK(&object->mapping_changed,0,0,&reason,
                kernel_memory_object_epoch(object,&epoch))) __builtin_trap();
    }
}

static int reclaimable(struct kernel_memory_object *object,struct kernel_memory_object_page *p,
                       struct kernel_memory_scan *scan)
{
    if(!p || p->publication!=PAGE_ADOPTED || p->preparations || p->preallocated ||
       p->physical_address==scan->fault_frame)return 0;
    return !scan->root || kernel_cgroup_memory_contains(scan->root,
        physical_page_charge_owner(object->allocator,p->physical_address));
}

static __attribute__((noinline)) int store_run(struct kernel_memory_object *object,uint64_t index,
                                        unsigned limit,struct kernel_memory_scan *scan)
{
    struct kernel_memory_object_page *pages[KERNEL_SWAP_BATCH];
    struct swap_slot *slots[KERNEL_SWAP_BATCH];
    uint64_t physical[KERNEL_SWAP_BATCH];
    unsigned n=0;
    for(;n<limit;n++) {
        pages[n]=adopted_page(object,index+n);
        if(!pages[n] || pages[n]->preparations ||
           (scan && pages[n]->physical_address==scan->fault_frame))break;
        physical[n]=pages[n]->physical_address;
    }
    if(!n)return 0;
    int status=kernel_swap_store_shared(object,object->allocator,index,physical,n,scan,slots);
    if(status<=0)return status;
    if(__atomic_load_n(&object->swap_locked,__ATOMIC_ACQUIRE)) {
        for(int i=0;i<status;i++)kernel_swap_drop_shared(slots[i]);
        return -KERNEL_EBUSY;
    }
    for(int i=0;i<status;i++) {
        int dirty;
        physical_page_mapped_index(object->allocator,physical[i],&dirty);
        pages[i]->swapped_dirty=dirty;
        pages[i]->slot=slots[i];
        pages[i]->publication=PAGE_SWAPPED;
    }
    __atomic_fetch_add(&object->swapped,status,__ATOMIC_RELAXED);
    __atomic_fetch_sub(&object->allocator->shared_anon_pages,status,__ATOMIC_RELAXED);
    physical_page_release_batch(object->allocator,physical,status);
    return status;
}

static uint64_t mutate_backing(struct kernel_memory_object *object,uint64_t start,uint64_t end,
    int pageout,struct kernel_memory_scan *scan,uint64_t target)
{
    KERNEL_LOCK_SCOPE(mutation);
    kernel_mutex_lock(&object->mutation,&mutation);
    /* Choose an actual resident run before closing aliases. With a small
     * deficit, removing every PTE can itself free a leaf table which the
     * next fault then has to allocate again. */
    if(pageout && scan) {
        KERNEL_LOCK_SCOPE(select);
        kernel_mutex_lock(&object->lock,&select);
        uint64_t first=start>>BOAROS_PAGE_SHIFT,last=end>>BOAROS_PAGE_SHIFT;
        uint64_t cursor=object->reclaim_cursor;
        if(cursor<first || cursor>=last)cursor=first;
        uint64_t selected=reclaimable(object,lookup_page_locked(object,cursor),scan)?cursor:UINT64_MAX;
        for(size_t bucket=0;selected!=cursor && bucket<object->bucket_count;bucket++) {
            for(struct kernel_memory_object_page *p=object->buckets[bucket];p;p=p->next) {
                if(p->index<first || p->index>=last || !reclaimable(object,p,scan))continue;
                if(selected==UINT64_MAX || (p->index-cursor)<(selected-cursor))selected=p->index;
            }
            if(selected==cursor)break;
        }
        if(selected==UINT64_MAX)return 0;
        start=selected<<BOAROS_PAGE_SHIFT;
        if(last-selected>target)last=selected+target;
        end=last<<BOAROS_PAGE_SHIFT;
        object->reclaim_cursor=last;
    }
    int eligible=1;
    uint64_t freed=0;
    struct kernel_memory_mapping *mapping;
    { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
      if (object->closing || object->epoch==UINT64_MAX) __builtin_trap();
      object->closing=1;object->epoch++;
      mapping=object->mappings;mapping_borrow(object,mapping); }
    while (mapping) {
        int active;
        { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);active=mapping->previous!=0; }
        if(active && eligible) {
            if(pageout)eligible=kernel_swap_unmap_shared(mapping->owner,object,start,end);
            else mapping->invalidate(mapping->owner,object,start,end);
        }
        struct kernel_memory_mapping *next;
        { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);
          next=mapping->previous?mapping->next:mapping->retired_next;mapping_borrow(object,next); }
        mapping_put(object,mapping);mapping=next;
    }
    if(!pageout)kernel_memory_object_punch(object,start,end);
    else if(eligible) {
        KERNEL_LOCK_SCOPE(io);
        kernel_mutex_lock(&object->lock,&io);
        uint64_t first=start>>BOAROS_PAGE_SHIFT,last=end>>BOAROS_PAGE_SHIFT;
        if(last-first>object->page_count*4) {
            /* A sparse multi-gigabyte mapping can have only a handful of pages. */
            for(size_t i=0;i<object->bucket_count && freed<target;i++)
                for(struct kernel_memory_object_page *p=object->buckets[i];p && freed<target;p=p->next) {
                    if(p->index<first || p->index>=last)continue;
                    int status=store_run(object,p->index,1,scan);
                    if(status<0)goto done;
                    freed+=status;
                }
        } else while(first<last && freed<target) {
            uint64_t count=last-first;
            if(count>KERNEL_SWAP_BATCH)count=KERNEL_SWAP_BATCH;
            if(count>target-freed)count=target-freed;
            int status=store_run(object,first,count,scan);
            if(status<0)break;
            first+=status?status:1;
            freed+=status;
        }
done:
        (void)0;
    }
    { KERNEL_RAW_SCOPE(guard,&object->mapping_metadata);object->closing=0; }
    mapping_changed(object);
    return freed;
}

void kernel_memory_object_remove(struct kernel_memory_object *object,uint64_t start,uint64_t end)
{ (void)mutate_backing(object,start,end,0,NULL,0); }

uint64_t kernel_memory_object_pageout(struct kernel_memory_object *object,uint64_t start,uint64_t end,
                                      struct kernel_memory_scan *scan,uint64_t target)
{
    if(object->budget || __atomic_load_n(&object->swap_locked,__ATOMIC_ACQUIRE) ||
       !kernel_memory_object_resident_pages(object))return 0;
    return mutate_backing(object,start,end,1,scan,target);
}

void kernel_memory_object_set_budget(struct kernel_memory_object *object,
                                      struct kernel_memory_budget *budget)
{
    if (!object || __atomic_load_n(&object->page_count, __ATOMIC_ACQUIRE) || object->budget) __builtin_trap();
    object->budget = budget;
}

enum kernel_memory_object_status kernel_memory_object_check_domain(
    const struct kernel_memory_object *object, const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    if (!object || !heap || !allocator ||
        !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE) ||
        object->heap != heap || object->allocator != allocator || object->budget)
        return KERNEL_MEMORY_OBJECT_STATE;
    return KERNEL_MEMORY_OBJECT_OK;
}

enum kernel_memory_object_status kernel_memory_object_check_budget_domain(
    const struct kernel_memory_object *object, const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator,
    const struct kernel_memory_budget *budget)
{
    if (!object || !heap || !allocator || !budget ||
        !__atomic_load_n(&object->references, __ATOMIC_ACQUIRE) ||
        object->heap != heap || object->allocator != allocator || object->budget != budget)
        return KERNEL_MEMORY_OBJECT_STATE;
    return KERNEL_MEMORY_OBJECT_OK;
}
