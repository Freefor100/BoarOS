#ifndef BOAROS_ARCH_AARCH64_MMU_H
#define BOAROS_ARCH_AARCH64_MMU_H

#define AARCH64_VA_BITS 39

#ifndef __ASSEMBLER__
#include <kernel/mm_leaf.h>
#include <kernel/mm_prepare.h>
#include <kernel/mm_retire.h>
#include <kernel/stack.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;
struct kernel_raw_rwlock;

#define AARCH64_USER_TOP (UINT64_C(1) << AARCH64_VA_BITS)
#define AARCH64_DIRECT_BASE (~(AARCH64_USER_TOP - 1U))
#define AARCH64_KERNEL_STACK_WINDOW_BASE UINT64_C(0xffffffffc0000000)
#define AARCH64_KERNEL_STACK_WINDOW_SIZE UINT64_C(0x10000000)
#define AARCH64_KERNEL_STACK_SLOT_SIZE (KERNEL_STACK_BYTES + BOAROS_PAGE_SIZE)

static inline uint64_t aarch64_untag_address(uint64_t address)
{
    /* Preserve TTBR1 addresses, including malformed values that must fail
     * user-range checks. Only the TTBR0 top byte is ignored in hardware. */
    return address & (uint64_t)((int64_t)(address << 8) >> 8);
}

static inline void *aarch64_direct_pointer(uint64_t physical)
{ return (void *)(uintptr_t)(AARCH64_DIRECT_BASE | physical); }

static inline uint64_t aarch64_direct_physical(const void *alias)
{ return (uintptr_t)alias - AARCH64_DIRECT_BASE; }
#define ARCH_MMU_PAGE_SIZE BOAROS_PAGE_SIZE
#define ARCH_MMU_HUGE_ORDER 9U
#define ARCH_MMU_HUGE_SIZE (UINT64_C(1) << (BOAROS_PAGE_SHIFT + ARCH_MMU_HUGE_ORDER))
#define ARCH_MMU_USER_LIMIT AARCH64_USER_TOP
#define ARCH_MMU_READ 1U
#define ARCH_MMU_WRITE 2U
#define ARCH_MMU_EXECUTE 4U
#define ARCH_MMU_USER 8U
#define ARCH_MMU_BTI 16U
#define ARCH_MMU_MTE 32U
#define ARCH_MMU_GCS 64U /* Special control-stack access, never ordinary write access. */
#define ARCH_MMU_GCS_ACCESS 128U /* Guarded loads and stores on an active stack leaf. */

int aarch64_mmu_gcs_available(void);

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

enum arch_mmu_page_table_state { ARCH_MMU_STATE_EMPTY, ARCH_MMU_STATE_ACTIVE };
struct arch_mmu_page_table {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
    enum arch_mmu_page_table_state state;
};

enum { ARCH_MMU_FORK_PRIVATE, ARCH_MMU_FORK_SHARED, ARCH_MMU_FORK_SKIP };

struct arch_mmu_user_space {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
    uint32_t table_pages;
    uint32_t leaf_pages;
    uint32_t protected_pages;
    uint32_t peak_resident_pages;
    uint64_t protect_visits;
    uint64_t protect_address_flushes;
    uint64_t protect_global_flushes;
    enum arch_mmu_user_space_state state;
    uint16_t asid;
};

struct arch_mmu_mapping {
    uint64_t physical_address;
    uint32_t permissions;
};

int aarch64_boot_mmu_enable(struct physical_page_allocator *,
                            const struct dtb_boot_info *, const uintptr_t *, size_t);
const struct arch_mmu_page_table *aarch64_kernel_page_table(void);
enum arch_mmu_status arch_mmu_user_space_init(struct arch_mmu_user_space *,
    struct physical_page_allocator *, const struct arch_mmu_page_table *);
/* Populate an unpublished mapping through its kernel alias. */
enum arch_mmu_status arch_mmu_user_space_populate(struct arch_mmu_user_space *,
    uint64_t address, const void *bytes, size_t size);
enum arch_mmu_status aarch64_kernel_stack_window_init(struct physical_page_allocator *);
int arch_mmu_kernel_window_active(void);
int arch_mmu_secret_page_supported(void);
enum arch_mmu_status arch_mmu_secret_page_protect(struct physical_page_allocator *, uint64_t);
enum arch_mmu_status arch_mmu_secret_page_restore(struct physical_page_allocator *, uint64_t);
enum arch_mmu_status arch_mmu_kernel_window_map_pages(struct physical_page_allocator *,
    uint64_t address, uint64_t physical, unsigned count);
enum arch_mmu_status arch_mmu_kernel_window_unmap_pages(struct physical_page_allocator *,
    uint64_t address, unsigned count);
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
enum arch_mmu_status arch_mmu_user_leaf_missing_order(struct arch_mmu_user_space *,
    uint64_t address, uint32_t order, unsigned *missing_tables);
/* The caller keeps both virtual addresses stable and invalidates them before
 * retiring source tables. Preparing empty destination tables can be retried. */
enum arch_mmu_status arch_mmu_user_prepare_move(struct arch_mmu_user_space *,
    uint64_t address, uint32_t order, struct kernel_mm_leaf_preparation *);
enum arch_mmu_status arch_mmu_user_move_leaf(struct arch_mmu_user_space *,
    uint64_t from, uint64_t to, uint32_t order);
enum arch_mmu_status arch_mmu_user_next_owned(struct arch_mmu_user_space *,
    uint64_t *cursor, uint64_t end, uint64_t *address);
/* The caller stabilizes the tables. Advance across one huge leaf or a
 * contiguous run of owned entries in one last-level table. */
enum arch_mmu_status arch_mmu_user_next_owned_run(struct arch_mmu_user_space *,
    uint64_t *cursor, uint64_t end, uint64_t *address,
    struct kernel_mm_frame_batch *frames);
enum arch_mmu_status arch_mmu_user_owned_snapshot(struct arch_mmu_user_space *,
    uint64_t address, uint64_t *physical, int *cow);
/* Consume the data owner and exactly the prepared parents that are published.
 * Failures transfer neither. The caller synchronizes live translations. */
enum arch_mmu_status arch_mmu_user_map_prepared_page(struct arch_mmu_user_space *,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags,
    struct kernel_mm_leaf_preparation *);
enum arch_mmu_status arch_mmu_user_map_prepared_order(struct arch_mmu_user_space *,
    uint64_t address, uint64_t physical, uint32_t permissions, int flags, uint32_t order,
    struct kernel_mm_leaf_preparation *);
/* A window covers up to 32 base pages in one leaf table. The packed vector
 * transfers one reference per published bit; a busy required slot commits
 * none of the window. The caller synchronizes live translations. */
enum arch_mmu_status arch_mmu_user_empty_window(const struct arch_mmu_user_space *,
    uint64_t address, unsigned count, unsigned *empty);
unsigned arch_mmu_user_map_owned_window(struct arch_mmu_user_space *, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags);
unsigned arch_mmu_user_map_required_window(struct arch_mmu_user_space *, uint64_t address,
    unsigned pages, const uint64_t *physical, uint32_t permissions, int flags, unsigned required_slot);
/* Zero permissions retain ownership behind a faulting descriptor.
 * The caller synchronizes translations after modifying permissions. */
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
enum arch_mmu_status arch_mmu_user_cow_commit_order(struct arch_mmu_user_space *,
    uint64_t address, uint64_t cookie, uint64_t replacement, uint32_t permissions, uint32_t order,
    struct kernel_mm_retirement *);
enum arch_mmu_status arch_mmu_user_cow_snapshot(struct arch_mmu_user_space *,
    uint64_t address, uint64_t *cookie, uint64_t *physical);
/* Borrow the slot under the same metadata writer that found the sole
 * reference. Synchronize the permission change before resuming EL0. */
enum arch_mmu_status arch_mmu_user_cow_upgrade(struct arch_mmu_user_space *,
    uint64_t *slot, uint64_t cookie, uint32_t permissions);
/* The caller owns the replacement page and keeps the slot stable. */
enum arch_mmu_status arch_mmu_user_cow_replace_prepared_at(struct arch_mmu_user_space *,
    uint64_t address, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *);
/* A caller requesting the break-before-make result holds the MM metadata guard
 * with interrupts masked. On true the caller receives the detached page owner
 * via the cookie. Otherwise the retirement batch receives it. */
enum arch_mmu_status aarch64_user_cow_replace_fault(struct arch_mmu_user_space *,
    uint64_t address, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *, bool *synchronized);
/* Mark only the descriptor. The caller synchronizes the live translation. */
enum arch_mmu_status arch_mmu_user_mark_cow_page(struct arch_mmu_user_space *, uint64_t address);
/* The caller stabilizes the parent tree and owns an unpublished child. Failed
 * preparation can leave a live child for the caller to destroy. Commit makes
 * shared private leaves read-only; synchronize before publishing the child. */
enum arch_mmu_status arch_mmu_user_space_fork_prepare(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *);
/* The callback may publish the exclusive end of an unchanged policy. */
enum arch_mmu_status arch_mmu_user_space_fork_prepare_span(struct arch_mmu_user_space *child,
    struct arch_mmu_user_space *parent, int (*policy)(void *, uint64_t),
    enum arch_mmu_status (*copy_pinned)(void *, uint64_t, uint64_t, uint64_t), void *,
    const uint64_t *policy_end);
enum arch_mmu_status arch_mmu_user_space_fork_commit(struct arch_mmu_user_space *parent,
    struct arch_mmu_user_space *child, struct kernel_raw_rwlock *, int (*policy)(void *, uint64_t),
    void *, int *changed);
/* Continue the bounded walk on OK. NOT_MAPPED means that the range is done
 * and may accompany a nonempty retirement batch. Synchronize before release. */
enum arch_mmu_status arch_mmu_user_detach_range(struct arch_mmu_user_space *,
    uint64_t start, uint64_t end, struct kernel_mm_detach_cursor *,
    struct kernel_mm_retirement *, void (*before_detach)(void *, uint64_t, uint64_t), void *);
/* Withdraw and invalidate the block before replacing it with the initialized
 * base-page table. The caller prepares the new physical owners. */
uint64_t arch_mmu_user_thp_base_entry(uint64_t physical, const struct kernel_mm_leaf *);
void arch_mmu_user_thp_install_split(struct arch_mmu_user_space *, const struct kernel_mm_leaf *,
    uint64_t table);
/* Pass UINT64_MAX for size when a parent table was detached. */
void aarch64_user_sync_translations(const struct arch_mmu_user_space *, uint64_t address, uint64_t size);
void aarch64_user_note_protection_sync(struct arch_mmu_user_space *, uint64_t size);
void arch_mmu_flush_all(void);
int arch_mmu_new_translation_needs_sync(void);
void arch_mmu_sync_user_space(const struct arch_mmu_user_space *, uint32_t targets,
    uint64_t address, uint64_t size, int instructions);
/* Only for empty descriptors becoming valid. The prior invalid entries
 * cannot supply a cached translation. Make the stores visible to subsequent
 * table walks and discard speculative faults on the publishing CPU. */
static inline void arch_mmu_publish_new_entries(const struct arch_mmu_user_space *space,
    uint64_t address, uint64_t size)
{
    (void)space; (void)address; (void)size;
    __asm__ volatile("dsb ishst\n\tisb" ::: "memory");
}
void aarch64_mmu_check_secondary(void);
/* TTBR0 tag 0 belongs to the empty kernel root, tag 1 is shared on exhaustion. */
enum { AARCH64_ASID_SHIFT = 48, AARCH64_SHARED_ASID = 1 };
static inline int aarch64_context_is_tagged(uint64_t context)
{
    return (context >> AARCH64_ASID_SHIFT) > AARCH64_SHARED_ASID;
}
static inline void arch_mmu_flush_space_address(const struct arch_mmu_user_space *space, uint64_t address)
{
    aarch64_user_sync_translations(space, address & ~BOAROS_PAGE_MASK, BOAROS_PAGE_SIZE);
}
static inline void arch_mmu_flush_space_all(const struct arch_mmu_user_space *space)
{
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
}
void arch_mmu_sync_instruction_cpus(uint32_t targets);
void arch_mmu_sync_instructions(void);
void arch_mmu_clean_user_code_alias(const void *alias, size_t size);
uint64_t arch_mmu_current_context(void);
enum arch_mmu_status arch_mmu_switch_context(uint64_t root);
void aarch64_user_sync_code(void *, size_t);

#endif /* !__ASSEMBLER__ */
#endif
