#ifndef BOAROS_KERNEL_VMA_H
#define BOAROS_KERNEL_VMA_H

#include <stdint.h>

struct kernel_heap;
struct kernel_vma_set;
struct kernel_userfault_ctx;
struct kernel_vma;
struct kernel_shm_attachment;
#define KERNEL_VMA_ALL_PERMISSIONS UINT32_C(7)
#define KERNEL_VMA_STACK_GUARD_PAGES UINT64_C(256)
uint64_t kernel_vma_set_generation(const struct kernel_vma_set *set);
/* Sum of currently mapped virtual bytes; updated with each committed edit. */
uint64_t kernel_vma_set_total_bytes(const struct kernel_vma_set *set);
uint64_t kernel_vma_set_locked_bytes(const struct kernel_vma_set *set);
uint64_t kernel_vma_set_locked_range(const struct kernel_vma_set *, uint64_t, uint64_t);
void kernel_vma_set_clear_locks(struct kernel_vma_set *);
#define KERNEL_VMA_LOCKED 1U
#define KERNEL_VMA_LOCK_ONFAULT 2U
#define KERNEL_VMA_LOCK_MASK 3U
#define KERNEL_VMA_DONTFORK 4U
#define KERNEL_VMA_WIPEONFORK 8U
#define KERNEL_VMA_DONTDUMP 16U
#define KERNEL_VMA_RANDOM_READ 32U
#define KERNEL_VMA_GROWSDOWN 64U
#define KERNEL_VMA_ANON_HISTORY 128U /* established private backing (including anonymous read faults); survives DONTNEED */
#define KERNEL_VMA_ANON_SOURCE 256U /* lazy ELF zero-fill, not file-backed */
#define KERNEL_VMA_AIO_RING 512U
#define KERNEL_VMA_USERFAULT_MISSING 1024U
#define KERNEL_VMA_SECRET 2048U
#define KERNEL_VMA_THP_ADVISE 4096U
#define KERNEL_VMA_THP_DENY 8192U
#define KERNEL_VMA_THP_TRACKED 16384U
#define KERNEL_VMA_MTE_FILE 32768U /* File backing allows a Normal-Tagged mapping. */
#define KERNEL_VMA_DROPPABLE 65536U
#define KERNEL_VMA_ALL_FLAGS 131071U
/* Caller excludes edits and serializes concurrent history marks. This changes
 * fork provenance only and leaves the mapping generation unchanged. */
int kernel_vma_set_mark_anonymous_at(struct kernel_vma_set *, uint64_t address,
    uint64_t generation, struct kernel_vma *snapshot, uint32_t hint);
static inline int kernel_vma_set_mark_anonymous(struct kernel_vma_set *set, uint64_t address,
    uint64_t generation, struct kernel_vma *snapshot)
{ return kernel_vma_set_mark_anonymous_at(set, address, generation, snapshot, UINT32_MAX); }
uint64_t kernel_vma_set_data_bytes(const struct kernel_vma_set *set);
int kernel_vma_is_data(const struct kernel_vma *vma);

enum kernel_vma_edit_kind {
    KERNEL_VMA_EDIT_REMOVE = 0,
    KERNEL_VMA_EDIT_REPLACE,
    KERNEL_VMA_EDIT_PROTECT,
    KERNEL_VMA_EDIT_FLAGS,
};

enum kernel_vma_status {
    KERNEL_VMA_STATUS_OK = 0,
    KERNEL_VMA_STATUS_INVALID_ARGUMENT,
    KERNEL_VMA_STATUS_NO_MEMORY,
    KERNEL_VMA_STATUS_CONFLICT,
    KERNEL_VMA_STATUS_NOT_FOUND,
    KERNEL_VMA_STATUS_ACCESS,
    KERNEL_VMA_STATUS_STATE,
};

enum kernel_vma_kind {
    KERNEL_VMA_KIND_ANONYMOUS = 0,
    KERNEL_VMA_KIND_FILE_PRIVATE,
    KERNEL_VMA_KIND_ELF_PRIVATE,
    KERNEL_VMA_KIND_ANON_SHARED,
    KERNEL_VMA_KIND_FILE_SHARED,
    KERNEL_VMA_KIND_SYSV_SHM,
    KERNEL_VMA_KIND_OBJECT_SHARED,
    KERNEL_VMA_KIND_HUGETLB_PRIVATE,
    KERNEL_VMA_KIND_HUGETLB_SHARED,
};

enum kernel_vma_role {
    KERNEL_VMA_ROLE_NONE = 0,
    KERNEL_VMA_ROLE_ELF,
    KERNEL_VMA_ROLE_VDSO,
    KERNEL_VMA_ROLE_VVAR,
    KERNEL_VMA_ROLE_STACK,
    KERNEL_VMA_ROLE_HEAP,
    KERNEL_VMA_ROLE_MMAP,
    KERNEL_VMA_ROLE_SYSV_SHM,
    KERNEL_VMA_ROLE_HUGETLB_FILE,
};

enum kernel_vma_fault_policy {
    KERNEL_VMA_FAULT_RESIDENT_REQUIRED = 0,
    KERNEL_VMA_FAULT_DEMAND_ZERO,
    KERNEL_VMA_FAULT_FILE_PRIVATE,
    KERNEL_VMA_FAULT_ELF,
    KERNEL_VMA_FAULT_ANON_SHARED,
    KERNEL_VMA_FAULT_FILE_SHARED,
    KERNEL_VMA_FAULT_OBJECT_SHARED,
    KERNEL_VMA_FAULT_HUGETLB,
};

/* A value copy; backing and its owner may only be borrowed with MM protection. */
struct kernel_vma {
    uint64_t start;
    uint64_t end;
    uint64_t backing_offset;
    uint32_t permissions;
    uint32_t maximum_permissions;
    enum kernel_vma_kind kind;
    enum kernel_vma_role role;
    enum kernel_vma_fault_policy fault_policy;
    uint32_t flags;
    void *backing;
    /* Backing source, SysV attachment, or userfaultfd registration for anonymous VMAs. */
    void *backing_owner;
    /* Optional byte count for sealable file mappings or shared object views.
     * The backing file description keeps the counter alive. */
    uint64_t *shared_mapping_bytes;
};

static inline struct kernel_shm_attachment *kernel_vma_shm_attachment(const struct kernel_vma *vma)
{
    if (vma->kind == KERNEL_VMA_KIND_SYSV_SHM ||
        (vma->kind == KERNEL_VMA_KIND_HUGETLB_SHARED && vma->role == KERNEL_VMA_ROLE_SYSV_SHM))
        return vma->backing_owner;
    return 0;
}

static inline int kernel_vma_grows_down(const struct kernel_vma *vma)
{
    return vma->role == KERNEL_VMA_ROLE_STACK || (vma->flags & KERNEL_VMA_GROWSDOWN);
}

/*
 * A prepared edit reserves every descriptor it can need without changing the
 * logical VMA set.  Architecture MM code may then commit page-table state and
 * finish the edit without another allocation.
 */
static inline struct kernel_userfault_ctx *kernel_vma_userfault(const struct kernel_vma *vma)
{
    return vma->flags & KERNEL_VMA_USERFAULT_MISSING ? vma->backing_owner : 0;
}

int kernel_vma_set_userfault(struct kernel_vma_set *, uint64_t start, uint64_t end,
    struct kernel_userfault_ctx *, int enable);
void kernel_vma_clear_userfault(struct kernel_vma *);
void kernel_vma_set_clear_userfault(struct kernel_vma_set *, struct kernel_userfault_ctx *);

struct kernel_vma_edit {
    const struct kernel_vma_set *set;
    uint64_t generation;
    uint64_t start;
    uint64_t end;
    uint32_t first, last; /* Half-open descriptor interval at generation. */
    uint32_t permissions;
    uint32_t flags, flags_mask;
    enum kernel_vma_edit_kind kind;
    struct kernel_vma replacement;
};

struct kernel_vma_remap {
    const struct kernel_vma_set *set;
    uint64_t generation, start, end;
    struct kernel_vma replacement;
    int retain_source;
    int clear_source_lock;
};
/* The destination must be empty or start at source; commit cannot allocate. */
enum kernel_vma_status kernel_vma_set_prepare_remap(struct kernel_vma_set *,
    uint64_t start, uint64_t end, const struct kernel_vma *, struct kernel_vma_remap *);
enum kernel_vma_status kernel_vma_set_prepare_duplicate(struct kernel_vma_set *,
    uint64_t start, uint64_t end, const struct kernel_vma *, int clear_source_lock,
    struct kernel_vma_remap *);
enum kernel_vma_status kernel_vma_set_commit_remap(struct kernel_vma_set *,
    const struct kernel_vma_remap *);

/*
 * These helpers are private to architecture MM backends.  A set borrows heap;
 * its owner must keep heap live through set destruction.
 */
enum kernel_vma_status kernel_vma_set_create(
    struct kernel_heap *heap,
    struct kernel_vma_set **set);

/* Rebind receives an unpublished file-backed entry. On rebind failure the
 * caller owns the completed prefix in *destination and any source copies. */
typedef enum kernel_vma_status (*kernel_vma_fork_rebind_fn)(struct kernel_vma *, void *);
enum kernel_vma_status kernel_vma_set_fork(
    const struct kernel_vma_set *source,
    struct kernel_vma_set **destination,
    kernel_vma_fork_rebind_fn rebind, void *context);

/* Success clears *set. */
struct kernel_task;
enum kernel_vma_status kernel_vma_set_destroy_for_task(struct kernel_vma_set **,const struct kernel_task *);
enum kernel_vma_status kernel_vma_set_destroy(struct kernel_vma_set **set);

enum kernel_vma_status kernel_vma_set_insert(
    struct kernel_vma_set *set,
    const struct kernel_vma *vma);

enum kernel_vma_status kernel_vma_set_lookup(
    const struct kernel_vma_set *set,
    uint64_t virtual_address,
    struct kernel_vma *vma);
/* Caller holds the mapping-set protection and provides a per-space index. */
enum kernel_vma_status kernel_vma_set_lookup_recent(
    const struct kernel_vma_set *, uint64_t address, uint32_t *slot,
    struct kernel_vma *, uint64_t *generation);

int kernel_vma_set_range_is_anonymous(const struct kernel_vma_set *, uint64_t start, uint64_t end);
int kernel_vma_set_permission_addition(const struct kernel_vma_set *, uint64_t start,
    uint64_t end, uint32_t permissions, int *unchanged);
uint32_t kernel_vma_set_count(const struct kernel_vma_set *set);

enum kernel_vma_status kernel_vma_set_get_at(
    const struct kernel_vma_set *set,
    uint32_t index,
    struct kernel_vma *vma);

/* Borrow the ordered suffix starting at the first area ending after
 * address. The caller excludes edits for the duration of the borrow. */
const struct kernel_vma *kernel_vma_set_suffix(const struct kernel_vma_set *,
    uint64_t address, uint32_t *count);

/* First VMA whose start is at or after address. */
enum kernel_vma_status kernel_vma_set_next(
    const struct kernel_vma_set *set, uint64_t address,
    struct kernel_vma *vma);

/* Last VMA whose start is strictly below address. */
enum kernel_vma_status kernel_vma_set_previous(
    const struct kernel_vma_set *set, uint64_t address,
    struct kernel_vma *vma);

enum kernel_vma_status kernel_vma_set_find_bottomup_gap(
    const struct kernel_vma_set *set, uint64_t hint, uint64_t lower,
    uint64_t upper, uint64_t length, uint64_t alignment, uint64_t *address);

enum kernel_vma_status kernel_vma_set_find_topdown_gap(
    const struct kernel_vma_set *set,
    uint64_t hint,
    uint64_t lower,
    uint64_t upper,
    uint64_t length,
    uint64_t *address);

enum kernel_vma_status kernel_vma_set_overlaps(
    const struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    int *overlaps);

enum kernel_vma_status kernel_vma_set_backing_in_use(
    const struct kernel_vma_set *set,
    const void *backing,
    int *in_use);

/* replacement == NULL prepares a Linux munmap-style range removal. */
enum kernel_vma_status kernel_vma_set_prepare_replace(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    const struct kernel_vma *replacement,
    struct kernel_vma_edit *edit);

/* Every byte in the interval must already be covered by VMAs. */
enum kernel_vma_status kernel_vma_set_prepare_protect(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    uint32_t permissions,
    struct kernel_vma_edit *edit);

/* Linux mprotect admission in VMA order, using the initiating task's limits.
 * edit->set is nonnull iff a changed prefix was reserved, even on failure.
 * The caller holds the MM edit gate and commits that prefix before returning. */
enum kernel_vma_status kernel_vma_set_prepare_mprotect(
    struct kernel_vma_set *set, uint64_t start, uint64_t end,
    uint32_t permissions, struct kernel_vma_edit *edit);

enum kernel_vma_status kernel_vma_set_prepare_flags(struct kernel_vma_set *,
    uint64_t start, uint64_t end, uint32_t mask, uint32_t flags, struct kernel_vma_edit *);

/* No allocation is performed; a stale or foreign edit returns STATE. */
enum kernel_vma_status kernel_vma_set_commit_edit(
    struct kernel_vma_set *set,
    const struct kernel_vma_edit *edit);

/* Shrinks one exact VMA at its high end; new_end == start removes it. */
enum kernel_vma_status kernel_vma_set_trim_end(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t old_end,
    uint64_t new_end);

/* Fork's unpublished child replaces an inherited backing identity without
 * changing ranges or taking ownership of either object. */
enum kernel_vma_status kernel_vma_set_rebind_backing(struct kernel_vma_set *,
    const void *old_backing, void *new_backing);
#endif
