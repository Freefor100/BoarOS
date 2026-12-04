#ifndef BOAROS_ARCH_AARCH64_MMU_H
#define BOAROS_ARCH_AARCH64_MMU_H

#include <kernel/mm_leaf.h>
#include <kernel/mm_prepare.h>
#include <kernel/mm_retire.h>
#include <stddef.h>
#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;
struct kernel_raw_rwlock;

#define AARCH64_VA_BITS 39U
#define AARCH64_USER_TOP (UINT64_C(1) << AARCH64_VA_BITS)
#define AARCH64_DIRECT_BASE (~(AARCH64_USER_TOP - 1U))

static inline void *aarch64_direct_pointer(uint64_t physical)
{ return (void *)(uintptr_t)(AARCH64_DIRECT_BASE | physical); }

static inline uint64_t aarch64_direct_physical(const void *alias)
{ return (uintptr_t)alias - AARCH64_DIRECT_BASE; }
#define ARCH_MMU_PAGE_SIZE BOAROS_PAGE_SIZE
#define ARCH_MMU_USER_LIMIT AARCH64_USER_TOP
#define ARCH_MMU_READ 1U
#define ARCH_MMU_WRITE 2U
#define ARCH_MMU_EXECUTE 4U
#define ARCH_MMU_USER 8U

enum arch_mmu_status {
    ARCH_MMU_STATUS_OK,
    ARCH_MMU_STATUS_INVALID,
    ARCH_MMU_STATUS_NO_MEMORY,
    ARCH_MMU_STATUS_CONFLICT,
    ARCH_MMU_STATUS_STATE,
    ARCH_MMU_STATUS_NOT_MAPPED,
    ARCH_MMU_STATUS_NEED_TABLES,
};

enum arch_mmu_user_space_state {
    ARCH_MMU_USER_SPACE_EMPTY,
    ARCH_MMU_USER_SPACE_LIVE,
    ARCH_MMU_USER_SPACE_MOVED,
    ARCH_MMU_USER_SPACE_DESTROYED,
};

enum { ARCH_MMU_FORK_PRIVATE, ARCH_MMU_FORK_SHARED, ARCH_MMU_FORK_SKIP };

struct arch_mmu_user_space {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
    uint32_t leaf_pages;
    uint32_t protected_pages;
    uint32_t peak_resident_pages;
    uint64_t protect_visits;
    enum arch_mmu_user_space_state state;
};

struct arch_mmu_mapping {
    uint64_t physical_address;
    uint32_t permissions;
};

int aarch64_boot_mmu_enable(struct physical_page_allocator *,
                            const struct dtb_boot_info *, const uintptr_t *, size_t);
int aarch64_user_space_create(struct physical_page_allocator *, struct arch_mmu_user_space *);
enum arch_mmu_status arch_mmu_user_space_context(const struct arch_mmu_user_space *, uint64_t *root);
enum arch_mmu_status arch_mmu_user_space_move(struct arch_mmu_user_space *destination,
    struct arch_mmu_user_space *source);
enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *);

/* A successful map consumes one base-page owner. A snapshot is a borrow.
 * Callers serialize changes and synchronize new executable contents before
 * allowing EL0 to fetch them. */
enum arch_mmu_status arch_mmu_user_map_owned_page(
    struct arch_mmu_user_space *, uint64_t address, uint64_t physical, uint32_t permissions);
enum arch_mmu_status arch_mmu_user_map_zeroed_page(
    struct arch_mmu_user_space *, uint64_t address, uint32_t permissions);
enum arch_mmu_status arch_mmu_user_leaf_snapshot(
    const struct arch_mmu_user_space *, uint64_t address, struct kernel_mm_leaf *);
/* Lookup returns the physical byte address of an accessible leaf. The
 * base-page helper returns a frame without acquiring another reference. */
enum arch_mmu_status arch_mmu_user_lookup(const struct arch_mmu_user_space *,
    uint64_t address, struct arch_mmu_mapping *);
int arch_mmu_user_base_page(const struct arch_mmu_user_space *, uint64_t address,
    uint32_t access, uint64_t *physical);
/* A returned slot borrows the caller's page-table protection. Missing bits
 * describe the required middle and leaf tables even when no leaf exists. */
enum arch_mmu_status arch_mmu_user_leaf_probe_slot(const struct arch_mmu_user_space *,
    uint64_t address, struct kernel_mm_leaf *, unsigned *missing_tables, uint64_t **slot);
enum arch_mmu_status arch_mmu_user_leaf_probe(const struct arch_mmu_user_space *,
    uint64_t address, struct kernel_mm_leaf *, unsigned *missing_tables);
enum arch_mmu_status arch_mmu_user_leaf_missing(struct arch_mmu_user_space *,
    uint64_t address, unsigned *missing_tables);
enum arch_mmu_status arch_mmu_user_next_owned(struct arch_mmu_user_space *,
    uint64_t *cursor, uint64_t end, uint64_t *address);
enum arch_mmu_status arch_mmu_user_owned_snapshot(struct arch_mmu_user_space *,
    uint64_t address, uint64_t *physical, int *cow);
/* Consume the data owner and exactly the prepared parents that are published.
 * Failures transfer neither. The caller synchronizes live translations. */
enum arch_mmu_status arch_mmu_user_map_prepared_page(struct arch_mmu_user_space *,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags,
    struct kernel_mm_leaf_preparation *);
/* Zero permissions retain ownership behind a faulting descriptor. */
enum arch_mmu_status arch_mmu_user_protect_resident_page(
    struct arch_mmu_user_space *, uint64_t address, uint32_t permissions);
enum arch_mmu_status arch_mmu_user_protect_owned_page(
    struct arch_mmu_user_space *, uint64_t address, uint32_t permissions);
/* The caller holds page-table protection and invalidates the resulting range.
 * Resume at cursor after dropping the protection between batches. */
enum arch_mmu_status arch_mmu_user_protect_batch(struct arch_mmu_user_space *,
    uint64_t *cursor, uint64_t start, uint64_t end,
    uint32_t (*permissions)(void *, uint64_t), void *);
/* A live replacement invalidates the old translation before installing the
 * new leaf and moves the old owner to the batch. An in-place upgrade requires
 * a sole, non-file-backed owner. */
enum arch_mmu_status arch_mmu_user_cow_commit(struct arch_mmu_user_space *,
    uint64_t address, uint64_t cookie, uint64_t replacement, uint32_t permissions,
    struct kernel_mm_retirement *);
/* Mark only the descriptor. The caller synchronizes the live translation. */
enum arch_mmu_status arch_mmu_user_mark_cow_page(struct arch_mmu_user_space *, uint64_t address);
/* The caller stabilizes the parent tree and owns an unpublished child. Failed
 * preparation can leave a live child for the caller to destroy. Commit makes
 * shared private leaves read-only; synchronize before publishing the child. */
enum arch_mmu_status arch_mmu_user_space_fork_prepare(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *);
enum arch_mmu_status arch_mmu_user_space_fork_commit(struct arch_mmu_user_space *parent,
    struct arch_mmu_user_space *child, struct kernel_raw_rwlock *, int (*policy)(void *, uint64_t),
    void *, int *changed);
/* Continue the bounded walk on OK. NOT_MAPPED means that the range is done
 * and may accompany a nonempty retirement batch. Synchronize before release. */
enum arch_mmu_status arch_mmu_user_detach_range(struct arch_mmu_user_space *,
    uint64_t start, uint64_t end, struct kernel_mm_detach_cursor *,
    struct kernel_mm_retirement *, void (*before_detach)(void *, uint64_t, uint64_t), void *);
/* Pass UINT64_MAX for size when a parent table was detached. */
void aarch64_user_sync_translations(uint64_t address, uint64_t size);
uint64_t arch_mmu_current_context(void);
enum arch_mmu_status arch_mmu_switch_context(uint64_t root);
void aarch64_user_sync_code(void *, size_t);

#endif
