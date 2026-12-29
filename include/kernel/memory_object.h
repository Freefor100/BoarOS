#ifndef BOAROS_KERNEL_MEMORY_OBJECT_H
#define BOAROS_KERNEL_MEMORY_OBJECT_H

#include <stdint.h>
#include <stddef.h>

struct kernel_heap;
struct physical_page_allocator;
struct kernel_memory_object;
/* MM owns this node and an actual object reference. stop only unlinks; drain
 * runs after dropping the MM gate. Notifications borrow nodes, drop metadata
 * protection and may sleep while acquiring one MM gate; never enter from the
 * page-index mutex. */
struct kernel_memory_mapping {
    struct kernel_memory_mapping *next, **previous, *retired_next;
    struct kernel_memory_object *object;
    void *owner;
    void (*invalidate)(void *, struct kernel_memory_object *, uint64_t, uint64_t);
    uint32_t borrows;
};
struct kernel_memory_budget { uint64_t limit, used; };
/* limit/budget绑定仅在私有构造期设置；used由对象原子收费，读取用atomic load。 */
void kernel_memory_object_set_budget(struct kernel_memory_object *, struct kernel_memory_budget *);
/* 私有构造期确定共享匿名或 SysV 的后备长度，发布后不可改变。 */
void kernel_memory_object_set_mapping_size(struct kernel_memory_object *, uint64_t);
int kernel_memory_object_contains_offset(const struct kernel_memory_object *, uint64_t);

enum kernel_memory_object_status {
    KERNEL_MEMORY_OBJECT_OK = 0,
    KERNEL_MEMORY_OBJECT_NO_MEMORY,
    KERNEL_MEMORY_OBJECT_NOT_FOUND,
    KERNEL_MEMORY_OBJECT_NO_SPACE,
    KERNEL_MEMORY_OBJECT_STATE,
};

/* An object owns one reference per resident page. Each mapped PTE owns one
 * additional reference returned by get_page. References to the object are
 * held by MM backing registries, independently of VMA array movement.
 * Every operation needs an actual live object owner; acquire cannot stabilize
 * an unprotected raw pointer. Last release destroys only after all such owners
 * end. The rank-35 object writer serializes swap transfers and publication.
 * Alias invalidation takes MM locks before acquiring this writer.
 * Returned get/find references belong to the caller. */
enum kernel_memory_object_status kernel_memory_object_check_domain(
    const struct kernel_memory_object *, const struct kernel_heap *,
    const struct physical_page_allocator *);
/* 已持owner的内存文件验证真实实例预算；不放宽匿名域的无budget规则。 */
enum kernel_memory_object_status kernel_memory_object_check_budget_domain(
    const struct kernel_memory_object *, const struct kernel_heap *,
    const struct physical_page_allocator *, const struct kernel_memory_budget *);
enum kernel_memory_object_status kernel_memory_object_create(
    struct kernel_heap *heap, struct physical_page_allocator *allocator,
    struct kernel_memory_object **object);
/* The zeroed private storage shares the lifetime of the backing object.
 * Its owner must finish using it before dropping the last object reference. */
enum kernel_memory_object_status kernel_memory_object_create_with_storage(
    struct kernel_heap *, struct physical_page_allocator *, struct kernel_memory_object **,
    size_t bytes, void **storage);
enum kernel_memory_object_status kernel_memory_object_acquire(
    struct kernel_memory_object *object);
void kernel_memory_object_release(struct kernel_memory_object **object);
enum kernel_memory_object_status kernel_memory_object_get_page(
    struct kernel_memory_object *object, uint64_t page_index,
    uint64_t *physical_address, int *created);
/* Concurrent MM preparation returns a page reference plus one pending claim.
 * The caller's actual object owner covers both until exactly one finish:
 * accepted transfers the page reference to the PTE; rejected consumes it.
 * Finish runs outside MM raw protection (the MM gate may remain held).
 * All rejected claims remove an unadopted page/charge; a prior acceptance is
 * permanent until truncate or object destruction, even after that PTE ends.
 * Direct get/find consumers accept existing prepared content immediately. */
enum kernel_memory_object_status kernel_memory_object_prepare_page(
    struct kernel_memory_object *, uint64_t index, uint64_t *address, int *created);
/* copy runs under the page-index mutex. It must not block, fault or acquire
 * an MM lock. Return nonzero after copying the full range, zero without
 * touching the destination. On successful prepare_write, copied == 1 ends
 * the operation. Otherwise address carries a normal prepare_page claim. */
struct kernel_memory_page_write {
    size_t offset, length;
    int (*copy)(void *context, void *destination, uint64_t physical, size_t length);
    void *context;
    int copied;
};
enum kernel_memory_object_status kernel_memory_object_prepare_write(
    struct kernel_memory_object *, uint64_t index, uint64_t *address,
    struct kernel_memory_page_write *write);
/* If pending is zero on success, the caller owns an ordinary reference and
 * needs no finish_page call even if PTE installation fails. */
enum kernel_memory_object_status kernel_memory_object_prepare_fault(
    struct kernel_memory_object *, uint64_t index, uint64_t *address, int *created, int *pending);
void kernel_memory_object_finish_page(struct kernel_memory_object *,
    uint64_t index, uint64_t address, int accepted);
#if defined(__riscv) && BOAROS_MAX_CPUS == 1
/* Prepare a contiguous prefix. Only new or unadopted pages need publication
 * or rollback. An already adopted page supplies an ordinary reference. */
unsigned kernel_memory_object_prepare_page_run(struct kernel_memory_object *,
    uint64_t first, uint64_t *physical, unsigned count, unsigned *pending);
void kernel_memory_object_finish_page_run(struct kernel_memory_object *,
    uint64_t first, const uint64_t *physical, unsigned count, unsigned pending, unsigned installed);
#endif
/* Caller already released its failed publication reference. Discard only the
 * matching page with no PTE/other pin owners; an adopted page is preserved. */
void kernel_memory_object_discard_new_page(
    struct kernel_memory_object *object, uint64_t page_index,
    uint64_t physical_address);

/* The caller serializes mutations and invalidates affected PTEs before truncate.
 * A successful lookup owns one page reference; a hole never allocates. */
enum kernel_memory_object_status kernel_memory_object_find_page(
    struct kernel_memory_object *object, uint64_t page_index, uint64_t *physical_address);
struct kernel_lock_guard;
/* On a hit the caller holds the page index read lock through one nonfaulting
 * copy. No page reference is transferred. On a miss the guard stays empty. */
int kernel_memory_object_try_read_locked(struct kernel_memory_object *,
    uint64_t index, struct kernel_lock_guard *, uint64_t *physical);
/* Borrow already adopted backing without waiting or allocating. Selected
 * includes demand and fits one physical reference batch. Output references
 * are packed in bit order, and a nonempty result always includes demand. */
unsigned kernel_memory_object_try_borrow_adopted(struct kernel_memory_object *,
    uint64_t first, unsigned selected, unsigned demand, uint64_t *physical);
/* Add published resident bits to one bounded mincore batch. */
void kernel_memory_object_mincore(struct kernel_memory_object *, uint64_t first,
    unsigned count, unsigned char *present);
void kernel_memory_object_cold(struct kernel_memory_object *,uint64_t index,uint64_t physical);
/* Query published backing without adopting, allocating or pinning a page. */
int kernel_memory_object_seek_sparse(struct kernel_memory_object *, uint64_t start,
    uint64_t end, int seek_hole, uint64_t *position);
/* Allocate zeroed backing for [first,last) page indices atomically. Existing
 * content is retained; failure releases only this request's private pages.
 * The file mutation owner excludes size changes and mapping publication. */
enum kernel_memory_object_status kernel_memory_object_preallocate(
    struct kernel_memory_object *, uint64_t first, uint64_t last);
void kernel_memory_object_truncate(struct kernel_memory_object *object, uint64_t size);
/* The mutation owner has stopped affected mapping publication and invalidated
 * PTEs. Remove full backing pages; clear only retained boundary fragments. */
void kernel_memory_object_punch(struct kernel_memory_object *, uint64_t start, uint64_t end);
/* Registrations belong to actual MM object owners. A zero expected epoch is
 * for an empty mapping; nonzero rejects stale fork leaves before publication. */
int kernel_memory_object_mapping_register(struct kernel_memory_mapping *, uint64_t expected_epoch);
void kernel_memory_object_mapping_stop(struct kernel_memory_mapping *);
void kernel_memory_object_mapping_drain(struct kernel_memory_mapping *);
int kernel_memory_object_epoch(struct kernel_memory_object *, uint64_t *);
void kernel_memory_object_wait(struct kernel_memory_object *);
/* The caller drops MM qualification and keeps an actual object reference. */
void kernel_memory_object_remove(struct kernel_memory_object *, uint64_t start, uint64_t end);
uint64_t kernel_memory_object_swapped_pages(const struct kernel_memory_object *);
uint64_t kernel_memory_object_swapped_range(struct kernel_memory_object *,uint64_t first,uint64_t end);
void kernel_memory_object_swap_lock(struct kernel_memory_object *,int);
uint64_t kernel_memory_object_resident_pages(const struct kernel_memory_object *object);

#endif
