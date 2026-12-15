#ifndef BOAROS_KERNEL_HEAP_H
#define BOAROS_KERNEL_HEAP_H

#include <kernel/page.h>
#include <kernel/physical_page.h>

#include <stddef.h>
#include <stdint.h>

#define KERNEL_HEAP_ALIGNMENT 16U
#define KERNEL_HEAP_MIN_CLASS_SHIFT 4U
#define KERNEL_HEAP_POWER_CLASSES \
    (BOAROS_PAGE_SHIFT - KERNEL_HEAP_MIN_CLASS_SHIFT)
#define KERNEL_HEAP_SIZE_CLASS_COUNT (KERNEL_HEAP_POWER_CLASSES + 2U)

enum kernel_heap_status {
    KERNEL_HEAP_STATUS_OK = 0,
    KERNEL_HEAP_STATUS_INVALID,
    KERNEL_HEAP_STATUS_EMPTY,
    KERNEL_HEAP_STATUS_OVERFLOW,
    KERNEL_HEAP_STATUS_DOUBLE_FREE,
    KERNEL_HEAP_STATUS_STATE,
};

/* Return nonzero only when pointer belongs to the heap's direct-map domain. */
typedef int (*kernel_heap_physical_address_fn)(
    const void *pointer,
    uint64_t *physical_address);

struct kernel_heap_statistics {
    uint64_t allocation_calls;
    uint64_t allocation_failures;
    uint64_t live_allocations;
    uint64_t current_pages;
    uint64_t peak_pages;
};

struct kernel_heap {
    struct kernel_raw_lock lock;
    struct physical_page_allocator *page_allocator;
    kernel_heap_physical_address_fn physical_address;
    void *partial_slabs[KERNEL_HEAP_SIZE_CLASS_COUNT];
    struct kernel_heap_statistics statistics;
    uint32_t initialized;
};

enum kernel_heap_status kernel_heap_init(
    struct kernel_heap *heap,
    struct physical_page_allocator *page_allocator,
    kernel_heap_physical_address_fn physical_address);

enum kernel_heap_status kernel_heap_allocate(
    struct kernel_heap *heap,
    size_t size,
    void **pointer);

enum kernel_heap_status kernel_heap_allocate_zeroed(
    struct kernel_heap *heap,
    size_t count,
    size_t size,
    void **pointer);

/* Same ownership and corruption checks; one attempt without reclaim, source
 * callbacks or sleeping. No caller raw/state lock may cover allocation or
 * zeroing; sleepable source qualifications may remain held. */
enum kernel_heap_status kernel_heap_allocate_nosleep(struct kernel_heap *,size_t,void **);
enum kernel_heap_status kernel_heap_allocate_zeroed_nosleep(struct kernel_heap *,size_t,size_t,void **);

/* Up to 16 objects from a small size class. Returns the allocated prefix
 * on memory pressure. Each object is zeroed and individually releasable. */
unsigned kernel_heap_allocate_zeroed_batch_nosleep(struct kernel_heap *,
    unsigned count, size_t size, void **out);

/* On failure, both the old allocation and output value remain unchanged. */
enum kernel_heap_status kernel_heap_resize(
    struct kernel_heap *heap,
    void *old_pointer,
    size_t new_size,
    void **new_pointer);

/* Releasing a live allocation cannot fail; invalid ownership is fatal. */
void kernel_heap_release(
    struct kernel_heap *heap,
    void *pointer);
/* Return up to 16 live small allocations under one heap guard. */
void kernel_heap_release_small_batch(struct kernel_heap *, void *const *, unsigned count);

void kernel_heap_get_statistics(
    const struct kernel_heap *heap,
    struct kernel_heap_statistics *statistics);

#endif
