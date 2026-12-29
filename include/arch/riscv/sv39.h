#ifndef BOAROS_ARCH_RISCV_SV39_H
#define BOAROS_ARCH_RISCV_SV39_H

#define RISCV_SV39_FORK_PRIVATE 0
#define RISCV_SV39_FORK_SHARED 1
#define RISCV_SV39_FORK_SKIP 2

#include <kernel/physical_page.h>
#include <kernel/mm_retire.h>
#include <kernel/mm_prepare.h>
#include <kernel/mm_leaf.h>
#include <kernel/cpu_config.h>

#include <stddef.h>
#include <stdint.h>

#define RISCV_SV39_PAGE_SIZE_4K UINT64_C(0x1000)
#define RISCV_SV39_PAGE_SIZE_2M UINT64_C(0x200000)
#define RISCV_SV39_USER_LIMIT (UINT64_C(1) << 38U)
#define RISCV_SV39_SATP_ASID_SHIFT 44U
#define RISCV_SV39_SATP_ASID_MASK (UINT64_C(0xffff) << RISCV_SV39_SATP_ASID_SHIFT)
/* Boot publishes the intersection for the harts that will execute userspace. */
extern unsigned riscv_mmu_svvptc;
extern unsigned riscv_mmu_cboz64;

#define RISCV_SV39_READ (UINT32_C(1) << 0U)
#define RISCV_SV39_WRITE (UINT32_C(1) << 1U)
#define RISCV_SV39_EXECUTE (UINT32_C(1) << 2U)
#define RISCV_SV39_USER (UINT32_C(1) << 3U)

enum riscv_sv39_status {
    RISCV_SV39_STATUS_OK = 0,
    RISCV_SV39_STATUS_INVALID,
    RISCV_SV39_STATUS_NO_MEMORY,
    RISCV_SV39_STATUS_CONFLICT,
    RISCV_SV39_STATUS_STATE,
    RISCV_SV39_STATUS_NOT_MAPPED,
    RISCV_SV39_STATUS_NEED_TABLES,
};

enum riscv_sv39_page_table_state {
    RISCV_SV39_STATE_UNINITIALIZED = 0,
    RISCV_SV39_STATE_BUILDING,
    RISCV_SV39_STATE_FAILED,
    RISCV_SV39_STATE_ACTIVE,
};

struct riscv_sv39_page_table {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
    uint64_t table_pages;
    uint64_t leaf_4k;
    uint64_t leaf_2m;
    enum riscv_sv39_page_table_state state;
};

enum riscv_sv39_user_space_state {
    RISCV_SV39_USER_SPACE_EMPTY = 0,
    RISCV_SV39_USER_SPACE_LIVE,
    RISCV_SV39_USER_SPACE_MOVED,
    RISCV_SV39_USER_SPACE_DESTROYED,
};

struct riscv_sv39_user_space {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
    /* The address space owns this root and its direct mapping until teardown. */
    uint64_t *root_entries;
    uint32_t table_pages;
    uint32_t leaf_pages;
    uint32_t protected_pages;
    uint32_t asid_residency; /* Live fields: hart history and teardown publication. */
    uint64_t peak_resident_pages;
    uint32_t cow_pages;
    uint64_t cow_copies;
    uint64_t cow_in_place;
    uint64_t protect_visits;
    uint64_t protect_address_flushes;
    uint64_t protect_global_flushes;
    enum riscv_sv39_user_space_state state;
};

static inline uint32_t riscv_sv39_asid_resident_harts(
    const struct riscv_sv39_user_space *space)
{
    return __atomic_load_n(&space->asid_residency, __ATOMIC_SEQ_CST) &
        ((UINT32_C(1) << BOAROS_MAX_CPUS) - 1U);
}

struct riscv_sv39_mapping {
    uint64_t physical_address;
    uint32_t permissions;
};

/* The table object must be zero-initialized before its first initialization. */
enum riscv_sv39_status riscv_sv39_page_table_init(
    struct riscv_sv39_page_table *table,
    struct physical_page_allocator *allocator);

/*
 * Build mappings before activation, while every page-table physical address is
 * directly accessible.  Invalid inputs leave a BUILDING table reusable.  An
 * allocation or mapping conflict changes it to FAILED and may leave earlier
 * leaves and intermediate tables installed.
 */
enum riscv_sv39_status riscv_sv39_map_range(
    struct riscv_sv39_page_table *table,
    uint64_t virtual_address,
    uint64_t physical_address,
    uint64_t size,
    uint32_t permissions);

/* Both address spaces must keep the current execution context and table writable. */
enum riscv_sv39_status riscv_sv39_activate(
    struct riscv_sv39_page_table *table);

/* Bind only the final runtime table, after low boot aliases are gone. */
enum riscv_sv39_status riscv_sv39_secret_direct_map_enable(
    const struct riscv_sv39_page_table *);
int riscv_sv39_secret_page_supported(void);
enum riscv_sv39_status riscv_sv39_secret_page_protect(
    struct physical_page_allocator *, uint64_t);
enum riscv_sv39_status riscv_sv39_secret_page_restore(
    struct physical_page_allocator *, uint64_t);

/*
 * Kernel stack window: reserve the empty subtree while the table is
 * BUILDING so every later user root copy inherits it, then insert and
 * remove 4 KiB leaves at runtime.  The window must stay inside one root
 * index; unmapped pages inside it fault instead of following a fallback.
 * The runtime allocator is passed per call: reserve runs before relocation,
 * so it must not capture pointers.
 */
enum riscv_sv39_status riscv_sv39_kernel_window_reserve(
    struct riscv_sv39_page_table *table,
    uint64_t virtual_address,
    uint64_t size);
int riscv_sv39_kernel_window_active(void);
/* 仅CPU0修改；候选表私有准备，全部叶子及远程失效完成后才返回。 */
enum riscv_sv39_status riscv_sv39_kernel_window_map_pages(
    struct physical_page_allocator *, uint64_t va, uint64_t pa, unsigned pages);
enum riscv_sv39_status riscv_sv39_kernel_window_unmap_pages(
    struct physical_page_allocator *, uint64_t va, unsigned pages);
enum riscv_sv39_status riscv_sv39_kernel_window_map(
    struct physical_page_allocator *allocator,
    uint64_t virtual_address,
    uint64_t physical_address);
enum riscv_sv39_status riscv_sv39_kernel_window_unmap(
    struct physical_page_allocator *allocator,
    uint64_t virtual_address);

uint64_t riscv_sv39_current_satp(void);

/* Root identity used by the scheduler and MM; hardware tag belongs to a hart. */
static inline uint64_t riscv_sv39_current_context(void)
{ return riscv_sv39_current_satp() & ~RISCV_SV39_SATP_ASID_MASK; }

/* Only Bare or Sv39 with ASID 0 is accepted. */
enum riscv_sv39_status riscv_sv39_switch_satp(uint64_t satp);

#if defined(__riscv)
/* Probe once on each hart with its kernel root installed, before scheduling. */
void riscv_sv39_asid_init(unsigned logical);
extern unsigned riscv_sv39_asid_count[BOAROS_MAX_CPUS];
/* Caller pins next's MM and keeps interrupts disabled through the switch. */
void riscv_sv39_switch_user_context(uint64_t root, uint64_t identity,
    uint64_t generation, unsigned logical);
enum riscv_sv39_status riscv_sv39_switch_kernel_context(uint64_t root,
    unsigned logical);
void riscv_sv39_note_asid_residency(struct riscv_sv39_user_space *, unsigned logical);
void riscv_sv39_release_borrowed_asid(const struct riscv_sv39_user_space *,
    uint64_t identity, unsigned logical);
#endif

/* The user-space object and kernel table must use the same allocator. */
enum riscv_sv39_status riscv_sv39_user_space_init(
    struct riscv_sv39_user_space *space,
    struct physical_page_allocator *allocator,
    const struct riscv_sv39_page_table *kernel_table);

/* Success transfers ownership of physical_address to space. */
enum riscv_sv39_status riscv_sv39_user_map_owned_page(
    struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    uint64_t physical_address,
    uint32_t permissions);

/* Success transfers one already-acquired shared page reference to space. */
enum riscv_sv39_status riscv_sv39_user_map_cow_page(
    struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    uint64_t physical_address,
    uint32_t permissions);

/* Releases a detached owned page. Invalid ownership is fail-stop. */
enum riscv_sv39_status riscv_sv39_user_discard_owned_page(
    struct riscv_sv39_user_space *space,
    uint64_t physical_address);

/* Success allocates, zeroes, maps, and transfers one page to space. */
enum riscv_sv39_status riscv_sv39_user_map_zeroed_page(
    struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    uint32_t permissions);

enum riscv_sv39_status riscv_sv39_user_lookup(
    const struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    struct riscv_sv39_mapping *mapping);

/*
 * Removes owned leaves in [start, end).  The caller must establish that this
 * is the active address space before relying on the local TLB flush.  A
 * release is fail-stop. All owners are released before this call returns.
 */
enum riscv_sv39_status riscv_sv39_user_unmap_owned_range(
    struct riscv_sv39_user_space *space,
    uint64_t start,
    uint64_t end);
/* MM短保护内只摘PTE/交接owner，无分配、flush、物理释放。 */
enum riscv_sv39_status riscv_sv39_user_detach_range(
    struct riscv_sv39_user_space *, uint64_t start, uint64_t end,
    struct kernel_mm_detach_cursor *, struct kernel_mm_retirement *,
    void (*before_detach)(void *, uint64_t, uint64_t), void *);
enum riscv_sv39_status riscv_sv39_user_leaf_missing(
    struct riscv_sv39_user_space *, uint64_t, unsigned *);
/* Install only empty destination tables; move transfers the exact leaf owner.
 * Both run under MM metadata protection; caller synchronizes before reclaim. */
enum riscv_sv39_status riscv_sv39_user_prepare_move(
    struct riscv_sv39_user_space *, uint64_t, uint32_t, struct kernel_mm_leaf_preparation *);
enum riscv_sv39_status riscv_sv39_user_move_leaf(
    struct riscv_sv39_user_space *, uint64_t from, uint64_t to, uint32_t order);
uint64_t riscv_sv39_user_thp_base_entry(uint64_t, const struct kernel_mm_leaf *);
void riscv_sv39_user_thp_install_split(struct riscv_sv39_user_space *,
    const struct kernel_mm_leaf *, uint64_t table);
enum riscv_sv39_status riscv_sv39_user_map_prepared_page(
    struct riscv_sv39_user_space *, uint64_t, uint64_t, uint32_t, int cow,
    struct kernel_mm_leaf_preparation *);
/* Transfer one already allocated, charged and cleared private page into
 * the empty slot returned by a leaf probe. */
enum riscv_sv39_status riscv_sv39_user_install_anon_slot(
    struct riscv_sv39_user_space *, uint64_t *, uint64_t, uint32_t);
enum riscv_sv39_status riscv_sv39_user_cow_snapshot(
    struct riscv_sv39_user_space *, uint64_t, uint64_t *, uint64_t *);
/* replacement==KERNEL_MM_NO_PAGE只请求末引用原地恢复；0是合法新页。 */
enum riscv_sv39_status riscv_sv39_user_cow_commit(
    struct riscv_sv39_user_space *, uint64_t, uint64_t, uint64_t, uint32_t,
    struct kernel_mm_retirement *);
enum riscv_sv39_status riscv_sv39_user_next_owned(
    struct riscv_sv39_user_space *, uint64_t *, uint64_t end, uint64_t *);
/* The caller stabilizes the tables. Advance across one huge leaf or a
 * contiguous run of owned entries in one last-level table. */
enum riscv_sv39_status riscv_sv39_user_next_owned_run(
    struct riscv_sv39_user_space *, uint64_t *, uint64_t end, uint64_t *,
    struct kernel_mm_frame_batch *frames);
enum riscv_sv39_status riscv_sv39_user_owned_snapshot(
    struct riscv_sv39_user_space *, uint64_t, uint64_t *, int *);
/* The caller keeps the parent page-table topology stable and owns the
 * unpublished child. Commit takes the optional parent metadata lock in
 * bounded windows. The caller completes TLB synchronization if changed. */
enum riscv_sv39_status riscv_sv39_user_space_fork_commit(
    struct riscv_sv39_user_space *, const struct riscv_sv39_user_space *,
    struct kernel_raw_rwlock *metadata, int *changed);
/* One base-leaf table. Transfer owned base-page references for returned
 * bits only, consuming the packed vector in increasing selected-bit order. */
unsigned riscv_sv39_user_map_owned_window(struct riscv_sv39_user_space *, uint64_t,
    unsigned, const uint64_t *, uint32_t, int flags);
/* Publish the window only if its required demand slot is still empty. */
unsigned riscv_sv39_user_map_required_window(struct riscv_sv39_user_space *, uint64_t,
    unsigned, const uint64_t *, uint32_t, int flags, unsigned required_slot);
enum riscv_sv39_status riscv_sv39_user_mark_cow_page(
    struct riscv_sv39_user_space *, uint64_t);
enum riscv_sv39_status riscv_sv39_user_space_fork_prepare(
    struct riscv_sv39_user_space *, struct riscv_sv39_user_space *,
    int (*)(void *, uint64_t),
    enum riscv_sv39_status (*)(void *, uint64_t, uint64_t, uint64_t), void *);
/* The policy callback publishes the exclusive end of the current VMA.
 * With no span, retain the per-address policy contract. */
enum riscv_sv39_status riscv_sv39_user_space_fork_prepare_span(
    struct riscv_sv39_user_space *, struct riscv_sv39_user_space *,
    int (*)(void *, uint64_t),
    enum riscv_sv39_status (*)(void *, uint64_t, uint64_t, uint64_t), void *, const uint64_t *);
/* Hold the parent operation gate exclusively across preparation and commit.
 * Caller performs the parent TLB synchronization when changed is set. */
enum riscv_sv39_status riscv_sv39_user_space_fork_locked(
    struct riscv_sv39_user_space *, struct riscv_sv39_user_space *,
    int (*)(void *, uint64_t),
    enum riscv_sv39_status (*)(void *, uint64_t, uint64_t, uint64_t), void *, const uint64_t *,
    struct kernel_raw_rwlock *metadata, int *changed);

/*
 * Changes access for owned leaves in [start, end).  permissions == 0 keeps
 * each physical page owned behind an invalid software PTE (PROT_NONE).
 * Missing leaves are unchanged; present leaves retain content.
 */
/* Pure PTE update: caller publishes TLB/instruction changes after leaving raw. */
enum riscv_sv39_status riscv_sv39_user_protect_owned_page(
    struct riscv_sv39_user_space *space, uint64_t address, uint32_t permissions);

enum riscv_sv39_status riscv_sv39_user_protect_owned_range(
    struct riscv_sv39_user_space *space,
    uint64_t start,
    uint64_t end,
    uint32_t permissions);
enum riscv_sv39_status riscv_sv39_user_protect_resident_page(
    struct riscv_sv39_user_space *, uint64_t, uint32_t);
enum riscv_sv39_status riscv_sv39_user_protect_batch(struct riscv_sv39_user_space *,
    uint64_t *cursor, uint64_t begin, uint64_t end,
    uint32_t (*permissions)(void *, uint64_t), void *context);



/* Populate mapped owned pages before this address space becomes active. */
enum riscv_sv39_status riscv_sv39_user_space_populate(
    struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    const void *bytes,
    size_t size);

enum riscv_sv39_status riscv_sv39_user_space_satp(
    const struct riscv_sv39_user_space *space,
    uint64_t *satp);

/*
 * Build child tables from owned user pages. fork_leaf returns PRIVATE for
 * copy-on-write, SHARED for unchanged sharing, or SKIP to omit the leaf.
 * Skipped and shared parent pages keep their original permissions.
 * The destination borrows the same kernel root entries as source. Parent
 * private leaves are committed to COW only after child construction;
 * after initialization, failure may leave destination as a LIVE owner for
 * the caller to destroy.
 */
enum riscv_sv39_status riscv_sv39_user_space_fork(
    struct riscv_sv39_user_space *destination,
    struct riscv_sv39_user_space *source,
    int (*fork_leaf)(void *context, uint64_t virtual_address),
    void *context);

/* Resolves only a present COW leaf; other mappings return NOT_MAPPED. */
enum riscv_sv39_status riscv_sv39_user_resolve_cow(
    struct riscv_sv39_user_space *space,
    uint64_t virtual_address,
    uint32_t permissions);

/* Success consumes a LIVE source; failure changes neither object. */
enum riscv_sv39_status riscv_sv39_user_space_move(
    struct riscv_sv39_user_space *destination,
    struct riscv_sv39_user_space *source);

/* The active satp root cannot be destroyed. */
enum riscv_sv39_status riscv_sv39_user_space_destroy(
    struct riscv_sv39_user_space *space);

enum riscv_sv39_status riscv_sv39_user_leaf_snapshot(const struct riscv_sv39_user_space *,
    uint64_t, struct kernel_mm_leaf *);
/* The MM metadata lock keeps the leaf table live until its pages are borrowed. */
#if BOAROS_MAX_CPUS == 1
int riscv_sv39_user_accessible_page(const struct riscv_sv39_user_space *,
    uint64_t address, uint32_t access, uint64_t *physical);
#endif
unsigned riscv_sv39_user_accessible_pages(const struct riscv_sv39_user_space *,
    uint64_t first, unsigned count, uint32_t access, uint64_t *physical);
enum riscv_sv39_status riscv_sv39_user_leaf_probe(const struct riscv_sv39_user_space *,
    uint64_t, struct kernel_mm_leaf *, unsigned *missing_tables);
/* Existing base tables supply a slot even for an empty leaf. Reuse it
 * under the metadata writer with the same gate and retirement generation. */
enum riscv_sv39_status riscv_sv39_user_leaf_probe_slot(const struct riscv_sv39_user_space *,
    uint64_t, struct kernel_mm_leaf *, unsigned *missing_tables, uint64_t **slot);
enum riscv_sv39_status riscv_sv39_user_empty_window(const struct riscv_sv39_user_space *,
    uint64_t, unsigned, unsigned *);
/* A continuously held MM writer keeps the returned base table and empty
 * slots stable. A missing base table returns a NULL slot. */
enum riscv_sv39_status riscv_sv39_user_empty_window_slot(const struct riscv_sv39_user_space *,
    uint64_t address, unsigned count, unsigned *empty, uint64_t **slot);
void riscv_sv39_user_publish_empty_window(struct riscv_sv39_user_space *, uint64_t *slot,
    unsigned empty, const uint64_t *physical, uint32_t permissions, int flags);
enum riscv_sv39_status riscv_sv39_user_leaf_missing_order(struct riscv_sv39_user_space *,
    uint64_t, uint32_t, unsigned *);
enum riscv_sv39_status riscv_sv39_user_map_prepared_order(struct riscv_sv39_user_space *,
    uint64_t, uint64_t, uint32_t, int, uint32_t, struct kernel_mm_leaf_preparation *);
enum riscv_sv39_status riscv_sv39_user_cow_commit_order(struct riscv_sv39_user_space *,
    uint64_t, uint64_t, uint64_t, uint32_t, uint32_t, struct kernel_mm_retirement *);
/* Requires the same metadata writer as the slot lookup and a sole PTE
 * reference observed by physical_page_cow_borrow under that writer. */
enum riscv_sv39_status riscv_sv39_user_cow_upgrade(struct riscv_sv39_user_space *,
    uint64_t *slot, uint64_t cookie, uint32_t permissions);
/* Single CPU, MM metadata writer held. The supplied base-page slot belongs
 * to the same writable private anonymous VMA throughout the operation. */
unsigned riscv_sv39_user_cow_reuse_neighbors(struct riscv_sv39_user_space *,
    uint64_t *slot, uint64_t address, uint64_t vma_start, uint64_t vma_end);
/* The caller stabilizes the slot and owns the newly allocated base page.
 * Success transfers that reference to the table and retires the old one. */
enum riscv_sv39_status riscv_sv39_user_cow_replace_prepared(
    struct riscv_sv39_user_space *, uint64_t *slot, uint64_t cookie, uint64_t replacement,
    uint32_t permissions, struct kernel_mm_retirement *);
#endif
