#include <kernel/cost.h>
#include <kernel/heap.h>
#include <kernel/errno.h>
#include <kernel/page.h>
#include <kernel/mm.h>
#include <kernel/rlimit.h>
#include <kernel/task.h>
#include <kernel/vma.h>
#include <arch/mmu.h>
#include <kernel/shm.h>

#include <stddef.h>
#include <stdint.h>

#define KERNEL_VMA_INITIAL_CAPACITY 8U

struct vma_usage { uint64_t total, data, locked; };

struct kernel_vma_set {
    struct kernel_heap *heap;
    struct kernel_vma *entries;
    uint32_t count;
    uint32_t capacity;
    uint32_t head; /* Free descriptors before entries[0] in the heap allocation. */
    uint64_t deferred_merge; /* One boundary, or UINT64_MAX for several. */
    uint64_t packed_start, packed_end;
    uint64_t generation;
    struct vma_usage usage;
};

static int set_valid(const struct kernel_vma_set *set)
{
    return set != 0 && set->heap != 0 &&
           ((set->entries == 0 && set->count == 0U &&
             set->capacity == 0U) ||
            (set->entries != 0 && set->capacity != 0U &&
             set->count <= set->capacity));
}

static inline uint32_t vma_flags(const struct kernel_vma *vma)
{
    return __atomic_load_n(&vma->flags, __ATOMIC_RELAXED);
}

static inline void snapshot_vma_with_flags(const struct kernel_vma *entry, struct kernel_vma *out,
    uint32_t flags)
{
    *out = (struct kernel_vma){
        .start = entry->start, .end = entry->end, .backing_offset = entry->backing_offset,
        .permissions = entry->permissions, .maximum_permissions = entry->maximum_permissions,
        .kind = entry->kind, .role = entry->role, .fault_policy = entry->fault_policy,
        .flags = flags, .backing = entry->backing,
        .backing_owner = entry->backing_owner, .shared_mapping_bytes = entry->shared_mapping_bytes,
    };
}

/* A VMA reader fixes the descriptor's shape. Other readers may only set
 * ANON_HISTORY, so keep that field separate from the ordinary copy. */
static inline void snapshot_vma(const struct kernel_vma *entry, struct kernel_vma *out)
{
    snapshot_vma_with_flags(entry, out, vma_flags(entry));
}

uint64_t kernel_vma_set_generation(const struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    return set->generation;
}

uint64_t kernel_vma_set_total_bytes(const struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    return set->usage.total;
}

static int private_data_mapping(const struct kernel_vma *vma)
{
    return !kernel_vma_grows_down(vma) &&
        (vma->kind == KERNEL_VMA_KIND_ANONYMOUS ||
         vma->kind == KERNEL_VMA_KIND_FILE_PRIVATE ||
         vma->kind == KERNEL_VMA_KIND_ELF_PRIVATE);
}

int kernel_vma_is_data(const struct kernel_vma *vma)
{
    return (vma->permissions & 2U) && private_data_mapping(vma);
}

uint64_t kernel_vma_set_data_bytes(const struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    return set->usage.data;
}

static void account_bytes(struct vma_usage *usage, const struct kernel_vma *vma,
    uint64_t bytes, int add)
{
    int data = kernel_vma_is_data(vma), locked = vma->flags & KERNEL_VMA_LOCKED;
    if (add) {
        if (bytes > UINT64_MAX - usage->total) __builtin_trap();
        usage->total += bytes;
        if (data) usage->data += bytes;
        if (locked) usage->locked += bytes;
    } else {
        if (bytes > usage->total || (data && bytes > usage->data) ||
            (locked && bytes > usage->locked)) __builtin_trap();
        usage->total -= bytes;
        if (data) usage->data -= bytes;
        if (locked) usage->locked -= bytes;
    }
}

static void account_shared_mapping(const struct kernel_vma *vma,uint64_t bytes,int add)
{
    uint64_t *counter=vma->shared_mapping_bytes;
    if (!counter) return;
    if (add) {
        if (__atomic_fetch_add(counter,bytes,__ATOMIC_RELAXED)>UINT64_MAX-bytes)
            __builtin_trap();
    } else if (__atomic_fetch_sub(counter,bytes,__ATOMIC_RELEASE)<bytes) __builtin_trap();
}

uint64_t kernel_vma_set_locked_bytes(const struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    return set->usage.locked;
}

static void merge_all(struct kernel_vma_set *set);

void kernel_vma_set_clear_locks(struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    uint64_t locked = 0;
    for (uint32_t i = 0; i < set->count; i++) {
        struct kernel_vma *vma = &set->entries[i];
        if (!(vma->flags & KERNEL_VMA_SECRET)) vma->flags &= ~KERNEL_VMA_LOCK_MASK;
        else if (vma->flags & KERNEL_VMA_LOCKED) locked += vma->end - vma->start;
    }
    set->usage.locked = locked;
    merge_all(set);
    set->generation++;
}

static int vma_valid(const struct kernel_vma *vma)
{
    if (vma == 0 || vma->start >= vma->end ||
        vma->kind < KERNEL_VMA_KIND_ANONYMOUS ||
        vma->kind > KERNEL_VMA_KIND_HUGETLB_SHARED ||
        vma->role < KERNEL_VMA_ROLE_NONE ||
        vma->role > KERNEL_VMA_ROLE_HUGETLB_FILE ||
        vma->fault_policy < KERNEL_VMA_FAULT_RESIDENT_REQUIRED ||
        vma->fault_policy > KERNEL_VMA_FAULT_HUGETLB) {
        return 0;
    }
    if ((vma->flags & ~KERNEL_VMA_ALL_FLAGS) || (vma->flags & KERNEL_VMA_LOCK_MASK) == KERNEL_VMA_LOCK_ONFAULT) return 0;
    if ((vma->maximum_permissions & ~KERNEL_VMA_ALL_PERMISSIONS) ||
        (vma->permissions & KERNEL_VMA_ALL_PERMISSIONS & ~vma->maximum_permissions))
        return 0;
    if ((vma->flags & KERNEL_VMA_USERFAULT_MISSING) &&
        (vma->kind != KERNEL_VMA_KIND_ANONYMOUS || !vma->backing_owner))
        return 0;
    if (vma->backing_owner && !kernel_vma_userfault(vma) &&
        vma->kind != KERNEL_VMA_KIND_FILE_PRIVATE &&
        vma->kind != KERNEL_VMA_KIND_FILE_SHARED && vma->kind != KERNEL_VMA_KIND_ELF_PRIVATE &&
        vma->kind != KERNEL_VMA_KIND_OBJECT_SHARED && !kernel_vma_shm_attachment(vma) &&
        vma->role != KERNEL_VMA_ROLE_HUGETLB_FILE)
        return 0;
    if (vma->role == KERNEL_VMA_ROLE_HUGETLB_FILE &&
        (!vma->backing_owner || (vma->kind != KERNEL_VMA_KIND_HUGETLB_PRIVATE &&
                                vma->kind != KERNEL_VMA_KIND_HUGETLB_SHARED)))
        return 0;
    if (vma->kind == KERNEL_VMA_KIND_ANONYMOUS &&
        (vma->backing_offset != 0U || vma->backing != 0 ||
         vma->fault_policy == KERNEL_VMA_FAULT_FILE_PRIVATE ||
         vma->fault_policy == KERNEL_VMA_FAULT_ELF ||
         vma->fault_policy == KERNEL_VMA_FAULT_ANON_SHARED)) {
        return 0;
    }
    if ((vma->kind == KERNEL_VMA_KIND_FILE_PRIVATE &&
        (vma->backing == 0 ||
         vma->fault_policy != KERNEL_VMA_FAULT_FILE_PRIVATE ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start))) ||
        (vma->kind == KERNEL_VMA_KIND_ELF_PRIVATE &&
         (vma->backing == 0 ||
          vma->fault_policy != KERNEL_VMA_FAULT_ELF ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start)))) {
        return 0;
    }
    if (vma->kind == KERNEL_VMA_KIND_ANON_SHARED &&
        (vma->backing == 0 ||
         vma->fault_policy != KERNEL_VMA_FAULT_ANON_SHARED ||
         (vma->backing_offset & BOAROS_PAGE_MASK) != 0U ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start))) {
        return 0;
    }
    if (vma->kind == KERNEL_VMA_KIND_SYSV_SHM &&
        (vma->backing == 0 ||
         vma->backing_owner == 0 ||
         vma->fault_policy != KERNEL_VMA_FAULT_ANON_SHARED ||
         (vma->backing_offset & BOAROS_PAGE_MASK) != 0U ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start))) {
        return 0;
    }
    if (vma->kind == KERNEL_VMA_KIND_FILE_SHARED &&
        (vma->backing == 0 ||
         vma->fault_policy != KERNEL_VMA_FAULT_FILE_SHARED ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start))) return 0;
    if (vma->kind == KERNEL_VMA_KIND_OBJECT_SHARED &&
        (!vma->backing || vma->fault_policy != KERNEL_VMA_FAULT_OBJECT_SHARED ||
         (vma->backing_offset & BOAROS_PAGE_MASK) ||
         vma->backing_offset > UINT64_MAX - (vma->end - vma->start))) return 0;
    if (vma->kind==KERNEL_VMA_KIND_HUGETLB_PRIVATE || vma->kind==KERNEL_VMA_KIND_HUGETLB_SHARED) {
        if (!vma->backing || vma->fault_policy!=KERNEL_VMA_FAULT_HUGETLB ||
            ((vma->start|vma->end|vma->backing_offset)&(ARCH_MMU_HUGE_SIZE-1)) ||
            vma->backing_offset>UINT64_MAX-(vma->end-vma->start)) return 0;
    }
    return 1;
}

static int can_merge(const struct kernel_vma *left,
                     const struct kernel_vma *right)
{
    uint64_t left_size;

    if (left->end != right->start ||
        left->permissions != right->permissions ||
        left->kind != right->kind || left->role != right->role ||
        left->fault_policy != right->fault_policy ||
        vma_flags(left) != vma_flags(right) ||
        left->backing != right->backing ||
        left->backing_owner != right->backing_owner ||
        left->shared_mapping_bytes != right->shared_mapping_bytes ||
        left->maximum_permissions != right->maximum_permissions) {
        return 0;
    }
    if (left->backing_owner && kernel_vma_shm_attachment(left)) {
        return 0;
    }
    if (left->kind == KERNEL_VMA_KIND_ANONYMOUS) {
        return 1;
    }
    left_size = left->end - left->start;
    return left->backing_offset <= UINT64_MAX - left_size &&
           left->backing_offset + left_size == right->backing_offset;
}

static uint32_t lower_bound(const struct kernel_vma_set *set,
                            uint64_t start)
{
    uint32_t low = 0U;
    uint32_t high = set->count;

    while (low < high) {
        COST_ADD(VMA_QUERY, 1);
        uint32_t middle = low + (high - low) / 2U;

        if (set->entries[middle].start < start) {
            low = middle + 1U;
        } else {
            high = middle;
        }
    }
    return low;
}

static uint32_t first_overlap(const struct kernel_vma_set *set, uint64_t start)
{
    uint32_t index = lower_bound(set, start);
    if (index && set->entries[index - 1].end > start) index--;
    return index;
}

const struct kernel_vma *kernel_vma_set_suffix(const struct kernel_vma_set *set,
    uint64_t address, uint32_t *count)
{
    if (!set) { *count = 0; return NULL; }
    uint32_t first = first_overlap(set, address);
    *count = set->count - first;
    return *count ? set->entries + first : NULL;
}

static uint32_t overlap_end(const struct kernel_vma_set *set, uint32_t first, uint64_t end)
{
    if (first == set->count || set->entries[first].start >= end) return first;
    if (set->entries[first].end >= end) return first + 1;
    return lower_bound(set, end);
}

uint64_t kernel_vma_set_locked_range(const struct kernel_vma_set *set, uint64_t start, uint64_t end)
{
    if (!set->usage.locked || start >= end) return 0;
    uint64_t bytes = 0;
    for (uint32_t i = first_overlap(set, start);
         i < set->count && set->entries[i].start < end; i++) {
        const struct kernel_vma *v = &set->entries[i];
        if (!(vma_flags(v) & KERNEL_VMA_LOCKED)) continue;
        uint64_t a = v->start > start ? v->start : start;
        uint64_t b = v->end < end ? v->end : end;
        bytes += b - a;
    }
    return bytes;
}

/* Holes carry no backing and do not require exclusive MM operation access. */
int kernel_vma_set_range_is_anonymous(const struct kernel_vma_set *set,
                                      uint64_t start, uint64_t end)
{
    if (!set || start >= end) return 1;
    if (!set_valid(set)) __builtin_trap();
    for (uint32_t index = first_overlap(set, start);
         index < set->count && set->entries[index].start < end; index++)
        if (set->entries[index].kind != KERNEL_VMA_KIND_ANONYMOUS) return 0;
    return 1;
}

/* Caller holds the VMA qualification. The ordered array needs one seek
 * even when a permission increase spans many existing fragments. */
int kernel_vma_set_permission_addition(const struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t permissions, int *unchanged)
{
    *unchanged=1;
    if (!set_valid(set) || start>=end) return 0;
    uint32_t index=first_overlap(set,start);
    while (start<end) {
        if (index==set->count) return 0;
        const struct kernel_vma *vma=&set->entries[index++];
        if (vma->start>start || vma->kind!=KERNEL_VMA_KIND_ANONYMOUS ||
            (vma->permissions & ~permissions)) return 0;
        if (vma->permissions!=permissions) *unchanged=0;
        start=vma->end;
    }
    return 1;
}

uint32_t kernel_vma_set_count(const struct kernel_vma_set *set)
{
    if (!set_valid(set)) __builtin_trap();
    return set->count;
}

enum kernel_vma_status kernel_vma_set_get_at(
    const struct kernel_vma_set *set,
    uint32_t index,
    struct kernel_vma *vma)
{
    if (!set_valid(set) || vma == 0)
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    if (index >= set->count) return KERNEL_VMA_STATUS_NOT_FOUND;
    snapshot_vma(&set->entries[index], vma);
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_next(
    const struct kernel_vma_set *set, uint64_t address,
    struct kernel_vma *vma)
{
    uint32_t index;
    if (!set_valid(set) || vma == 0)
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    index = lower_bound(set, address);
    if (index == set->count) return KERNEL_VMA_STATUS_NOT_FOUND;
    snapshot_vma(&set->entries[index], vma);
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_previous(
    const struct kernel_vma_set *set, uint64_t address,
    struct kernel_vma *vma)
{
    if (!set_valid(set) || !vma) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t index = lower_bound(set, address);
    if (!index) return KERNEL_VMA_STATUS_NOT_FOUND;
    snapshot_vma(&set->entries[index - 1], vma);
    return KERNEL_VMA_STATUS_OK;
}

static enum kernel_vma_status reserve_entries(struct kernel_vma_set *set,
                                               uint32_t required)
{
    struct kernel_vma *resized;
    uint32_t capacity;
    enum kernel_heap_status status;

    if (required <= set->capacity) {
        return KERNEL_VMA_STATUS_OK;
    }
    capacity = set->capacity == 0U ? KERNEL_VMA_INITIAL_CAPACITY
                                   : set->capacity;
    while (capacity < required) {
        if (capacity > UINT32_MAX / 2U) {
            return KERNEL_VMA_STATUS_NO_MEMORY;
        }
        capacity *= 2U;
    }
    status = kernel_heap_resize(set->heap,
                                set->entries ? set->entries - set->head : NULL,
                                (size_t)capacity * sizeof(*resized),
                                (void **)&resized);
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        return KERNEL_VMA_STATUS_NO_MEMORY;
    }
    if (status != KERNEL_HEAP_STATUS_OK) {
        return KERNEL_VMA_STATUS_STATE;
    }
    set->entries = resized + set->head;
    set->capacity = capacity;
    return KERNEL_VMA_STATUS_OK;
}

static void move_entries(struct kernel_vma_set *set,
                         uint32_t destination,
                         uint32_t source,
                         uint32_t count)
{
    uint32_t index;

    if (count == 0U || destination == source) {
        return;
    }
    COST_ADD(VMA_MOVED, count);
    if (destination < source) {
        for (index = 0U; index < count; index++) {
            set->entries[destination + index] =
                set->entries[source + index];
        }
        return;
    }
    for (index = count; index > 0U; index--) {
        set->entries[destination + index - 1U] =
            set->entries[source + index - 1U];
    }
}

/* Change the index of the unmodified suffix without breaking the contiguous
 * view borrowed by range walkers. Grow by one slot or contract by any number.
 * Edits near the low end move the prefix and adjust the array origin instead
 * of copying every VMA above a newly allocated stack. Redistribute slack
 * only when the chosen end is full. The caller publishes the new count. */
static void shift_suffix(struct kernel_vma_set *set, uint32_t to, uint32_t from)
{
    if (to == from) return;
    uint32_t suffix = set->count - from;
    if (to < from) {
        if (to < suffix) {
            uint32_t n = from - to;
            move_entries(set, n, 0, to);
            set->entries += n;
            set->head += n;
        } else {
            move_entries(set, to, from, suffix);
        }
        return;
    }

    uint32_t free = set->capacity - set->count;
    int front = from < suffix;
    if (free == 1) front = set->head != 0;
    if (front) {
        if (!set->head) {
            /* Just after doubling, keep the new slots on the growing end.
             * If the direction changes, share the remaining slack. */
            uint32_t n = free >= set->count ? free : (free + 1) / 2;
            move_entries(set, n, 0, set->count);
            set->entries += n;
            set->head = n;
        }
        set->entries--;
        set->head--;
        move_entries(set, 0, 1, from);
    } else {
        if (free == set->head) {
            uint32_t n = (free + 1) / 2;
            set->entries -= n;
            set->head -= n;
            move_entries(set, 0, n, set->count);
        }
        move_entries(set, to, from, suffix);
    }
}

static void erase_entry(struct kernel_vma_set *set, uint32_t index)
{
    struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&set->entries[index]);
    if (attachment) kernel_shm_attachment_close(attachment);
    shift_suffix(set, index, index + 1U);
    set->count--;
}

static enum kernel_vma_status insert_entry(struct kernel_vma_set *set,
    const struct kernel_vma *vma, uint32_t index)
{
    struct kernel_vma merged;
    enum kernel_vma_status status;

    if ((index > 0U && set->entries[index - 1U].end > vma->start) ||
        (index < set->count && set->entries[index].start < vma->end)) {
        return KERNEL_VMA_STATUS_CONFLICT;
    }
    merged = *vma;
    if (index > 0U && can_merge(&set->entries[index - 1U], &merged)) {
        set->entries[index - 1U].end = merged.end;
        if (index < set->count &&
            can_merge(&set->entries[index - 1U], &set->entries[index])) {
            set->entries[index - 1U].end = set->entries[index].end;
            erase_entry(set, index);
        }
        return KERNEL_VMA_STATUS_OK;
    }
    if (index < set->count && can_merge(&merged, &set->entries[index])) {
        merged.end = set->entries[index].end;
        set->entries[index] = merged;
        return KERNEL_VMA_STATUS_OK;
    }
    if (set->count == UINT32_MAX) {
        return KERNEL_VMA_STATUS_NO_MEMORY;
    }
    status = reserve_entries(set, set->count + 1U);
    if (status != KERNEL_VMA_STATUS_OK) {
        return status;
    }
    shift_suffix(set, index + 1U, index);
    set->entries[index] = merged;
    struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&merged);
    if (attachment) kernel_shm_attachment_open(attachment);
    set->count++;
    return KERNEL_VMA_STATUS_OK;
}

static enum kernel_vma_status split_entry(struct kernel_vma_set *set,
    uint32_t index, uint64_t address)
{
    if (set->count >= set->capacity) {
        return KERNEL_VMA_STATUS_STATE;
    }
    struct kernel_vma right = set->entries[index];
    uint64_t delta = address - right.start;
    if (right.kind != KERNEL_VMA_KIND_ANONYMOUS) {
        if (right.backing_offset > UINT64_MAX - delta) {
            return KERNEL_VMA_STATUS_STATE;
        }
        right.backing_offset += delta;
    }
    right.start = address;
    set->entries[index].end = address;
    shift_suffix(set, index + 2U, index + 1U);
    set->entries[index + 1U] = right;
    struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&right);
    if (attachment) kernel_shm_attachment_open(attachment);
    set->count++;
    return KERNEL_VMA_STATUS_OK;
}

static enum kernel_vma_status split_range(struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t *first, uint32_t *last)
{
    if (*first == *last) return KERNEL_VMA_STATUS_OK;
    if (set->entries[*first].start < start) {
        enum kernel_vma_status status = split_entry(set, *first, start);
        if (status) return status;
        ++*first;
        ++*last;
    }
    if (set->entries[*last - 1].end > end)
        return split_entry(set, *last - 1, end);
    return KERNEL_VMA_STATUS_OK;
}

/* Only entries inside the edit and the two adjacent boundaries can have
 * become mergeable. Close all holes left by the merge in one step. */
static void merge_window(struct kernel_vma_set *set, uint32_t first, uint32_t end)
{
    if (end-first<2) return;
    uint32_t output=first;
    for (uint32_t index=first+1;index<end;index++) {
        COST_ADD(VMA_MERGE,1);
        if (can_merge(&set->entries[output],&set->entries[index])) {
            set->entries[output].end=set->entries[index].end;
            struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&set->entries[index]);
            if (attachment) kernel_shm_attachment_close(attachment);
        } else {
            output++;
            if (output!=index) {
                set->entries[output]=set->entries[index];
                COST_ADD(VMA_MOVED,1);
            }
        }
    }
    shift_suffix(set, output + 1, end);
    set->count-=end-output-1;
}

static void merge_all(struct kernel_vma_set *set)
{
    merge_window(set,0,set->count);
    set->deferred_merge=0;
}

static void merge_pending(struct kernel_vma_set *set)
{
    if (set->deferred_merge == UINT64_MAX) {
        merge_all(set);
        return;
    }
    /* A fault may have joined two neighbours in the heap. The intervening
     * edit can move or remove that boundary, so resolve it by address. */
    uint64_t boundary = set->deferred_merge;
    set->deferred_merge = 0;
    uint32_t i = lower_bound(set, boundary);
    if (i && i < set->count && set->entries[i].start == boundary)
        merge_window(set, i - 1, i + 1);
}

enum kernel_vma_status kernel_vma_set_create(
    struct kernel_heap *heap,
    struct kernel_vma_set **set)
{
    struct kernel_vma_set *result;
    enum kernel_heap_status status;

    if (heap == 0 || set == 0 || *set != 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    status = kernel_heap_allocate_zeroed(heap,
                                         1U,
                                         sizeof(*result),
                                         (void **)&result);
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        return KERNEL_VMA_STATUS_NO_MEMORY;
    }
    if (status != KERNEL_HEAP_STATUS_OK) {
        return KERNEL_VMA_STATUS_STATE;
    }
    result->heap = heap;
    *set = result;
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_fork(
    const struct kernel_vma_set *source,
    struct kernel_vma_set **destination,
    kernel_vma_fork_rebind_fn rebind, void *context)
{
    struct kernel_vma_set *working = 0;
    enum kernel_vma_status status;
    uint32_t index;

    if (!set_valid(source) || destination == 0 || *destination != 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    status = kernel_vma_set_create(source->heap, &working);
    if (status != KERNEL_VMA_STATUS_OK) {
        return status;
    }
    status = reserve_entries(working, source->count);
    if (status == KERNEL_VMA_STATUS_OK) {
        for (index = 0U; index < source->count; index++) {
            if (source->entries[index].flags & KERNEL_VMA_DONTFORK) continue;
            struct kernel_vma *entry = &working->entries[working->count];
            *entry = source->entries[index];
            entry->flags &= ~KERNEL_VMA_LOCK_MASK;
            if (kernel_vma_userfault(entry)) kernel_vma_clear_userfault(entry);
            if (entry->flags & KERNEL_VMA_WIPEONFORK) entry->flags &= ~KERNEL_VMA_ANON_HISTORY;
            struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(entry);
            if (attachment) kernel_shm_attachment_open(attachment);
            else if (rebind && entry->backing_owner) {
                status = rebind(entry, context);
                if (status) break;
            }
            account_bytes(&working->usage, entry, entry->end - entry->start, 1);
            account_shared_mapping(entry,entry->end-entry->start,1);
            /* Clearing locks or a userfault registration can join neighbours.
             * Compact while both rebound descriptors are still in hand. */
            if (working->count && can_merge(entry-1,entry)) {
                entry[-1].end=entry->end;
                if (attachment) kernel_shm_attachment_close(attachment);
            } else working->count++;
        }
        *destination = working;
        return status;
    }
    (void)kernel_vma_set_destroy(&working);
    return status;
}

enum kernel_vma_status kernel_vma_set_destroy_for_task(struct kernel_vma_set **set,const struct kernel_task *task)
{
    struct kernel_vma_set *working;

    if (set == 0 || !set_valid(*set)) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    working = *set;
    if (working->entries != 0) {
        for (uint32_t i = 0; i < working->count; i++) {
            const struct kernel_vma *entry=&working->entries[i];
            account_shared_mapping(entry,entry->end-entry->start,0);
            struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(entry);
            if (attachment) kernel_shm_attachment_close_for_task(attachment,task);
        }
        kernel_heap_release(working->heap, working->entries - working->head);
        working->entries = 0;
        working->count = 0U;
        working->capacity = 0U;
        working->usage = (struct vma_usage){0};
    }
    kernel_heap_release(working->heap, working);
    *set = 0;
    return KERNEL_VMA_STATUS_OK;
}

static uint64_t unmapped_start(const struct kernel_vma *vma)
{
    uint64_t gap = 0;
    if (kernel_vma_grows_down(vma)) gap = KERNEL_VMA_STACK_GUARD_PAGES * BOAROS_PAGE_SIZE;
#if defined(BOAROS_ARCH_AARCH64)
    else if (vma->permissions & KERNEL_MM_GCS) gap = BOAROS_PAGE_SIZE;
#endif
    return vma->start > gap ? vma->start - gap : 0;
}

/* Cache one run of consecutive, unguarded mappings by address. A split or
 * permission change can turn a single stack allocation into several VMAs
 * without creating any free space. No slot number survives an edit. */
static void note_occupied(struct kernel_vma_set *set, const struct kernel_vma *vma)
{
    /* brk grows independently from the other end of the address space. */
    if (vma->role != KERNEL_VMA_ROLE_MMAP || unmapped_start(vma) != vma->start) return;
    if (vma->end == set->packed_start) {
        set->packed_start = vma->start;
    } else if (vma->start == set->packed_end) {
        set->packed_end = vma->end;
    } else {
        set->packed_start = vma->start;
        set->packed_end = vma->end;
    }
}

/* Keep the part above a new hole, visited first by the next top-down scan. */
static void forget_occupied(struct kernel_vma_set *set, uint64_t start, uint64_t end)
{
    if (start >= set->packed_end || end <= set->packed_start) return;
    if (end < set->packed_end)
        set->packed_start = end;
    else if (start > set->packed_start)
        set->packed_end = start;
    else
        set->packed_start = set->packed_end = 0;
}

enum kernel_vma_status kernel_vma_set_insert(
    struct kernel_vma_set *set,
    const struct kernel_vma *vma)
{
    enum kernel_vma_status status;

    if (!set_valid(set) || !vma_valid(vma)) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    if (set->generation == UINT64_MAX) {
        return KERNEL_VMA_STATUS_STATE;
    }
    status = insert_entry(set, vma, lower_bound(set, vma->start));
    if (status == KERNEL_VMA_STATUS_OK) {
        /* 相邻合并不改变原用量；成功后只计本次新增区间。 */
        account_bytes(&set->usage, vma, vma->end - vma->start, 1);
        account_shared_mapping(vma,vma->end-vma->start,1);
        note_occupied(set, vma);
        set->generation++;
    }
    return status;
}

enum kernel_vma_status kernel_vma_set_overlaps(
    const struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    int *overlaps)
{
    uint32_t index;

    if (!set_valid(set) || start >= end || overlaps == 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    index = lower_bound(set, start);
    *overlaps = (index > 0U && set->entries[index - 1U].end > start) ||
                (index < set->count && set->entries[index].start < end);
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_backing_in_use(
    const struct kernel_vma_set *set,
    const void *backing,
    int *in_use)
{
    uint32_t index;

    if (!set_valid(set) || backing == 0 || in_use == 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    *in_use = 0;
    for (index = 0U; index < set->count; index++) {
        if (set->entries[index].backing == backing ||
            set->entries[index].backing_owner == backing) {
            *in_use = 1;
            break;
        }
    }
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_rebind_backing(struct kernel_vma_set *set,
    const void *old, void *replacement)
{
    if (!set_valid(set) || !old || !replacement || set->generation==UINT64_MAX)
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    for (uint32_t i=0;i<set->count;i++) {
        if (set->entries[i].backing!=old) continue;
        set->entries[i].backing=replacement;
        set->deferred_merge=UINT64_MAX;
    }
    set->generation++;
    return KERNEL_VMA_STATUS_OK;
}

static int huge_edit_aligned(const struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t first, uint32_t last)
{
    if (first == last || !((start | end) & (ARCH_MMU_HUGE_SIZE - 1))) return 1;
    /* Interior descriptors are fully covered, so only the two clipped
     * descriptors can cut through a large page. */
    const struct kernel_vma *left = &set->entries[first];
    const struct kernel_vma *right = &set->entries[last - 1];
    if ((start & (ARCH_MMU_HUGE_SIZE - 1)) && start > left->start &&
        (left->kind == KERNEL_VMA_KIND_HUGETLB_PRIVATE ||
         left->kind == KERNEL_VMA_KIND_HUGETLB_SHARED)) return 0;
    return !(end & (ARCH_MMU_HUGE_SIZE - 1)) || end >= right->end ||
        (right->kind != KERNEL_VMA_KIND_HUGETLB_PRIVATE &&
         right->kind != KERNEL_VMA_KIND_HUGETLB_SHARED);
}

enum kernel_vma_status kernel_vma_set_find_bottomup_gap(
    const struct kernel_vma_set *set, uint64_t hint, uint64_t lower,
    uint64_t upper, uint64_t length, uint64_t alignment, uint64_t *address)
{
    if (!set_valid(set) || !length || !address || !alignment ||
        (alignment & (alignment-1))) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    if (length > upper) return KERNEL_VMA_STATUS_NOT_FOUND;
    /* A valid user hint takes precedence even below the legacy search base. */
    uint64_t mask=alignment-1;
    if (hint && !(hint & mask) && hint <= upper-length) {
        uint32_t i=first_overlap(set,hint);
        if (i==set->count || hint+length<=unmapped_start(&set->entries[i])) {
            *address=hint;
            return KERNEL_VMA_STATUS_OK;
        }
    }
    uint32_t i=first_overlap(set,lower);
    while (lower<=upper-length && lower<=UINT64_MAX-mask) {
        uint64_t start=(lower+mask)&~mask;
        if (start>upper-length) break;
        if (i==set->count || start+length<=unmapped_start(&set->entries[i])) {
            *address=start;
            return KERNEL_VMA_STATUS_OK;
        }
        lower=set->entries[i++].end;
    }
    return KERNEL_VMA_STATUS_NOT_FOUND;
}

enum kernel_vma_status kernel_vma_set_find_topdown_gap(
    const struct kernel_vma_set *set,
    uint64_t hint,
    uint64_t lower,
    uint64_t upper,
    uint64_t length,
    uint64_t *address)
{
    uint64_t cursor;
    uint32_t index;
    int conflict;

    if (!set_valid(set) || lower >= upper || length == 0U ||
        length > upper - lower || address == 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    if (hint >= lower && hint <= upper - length &&
        kernel_vma_set_overlaps(set,
                                hint,
                                hint + length,
                                &conflict) == KERNEL_VMA_STATUS_OK &&
        conflict == 0) {
        uint32_t next = lower_bound(set, hint + length);
        if (next == set->count || hint + length <= unmapped_start(&set->entries[next])) {
            *address = hint;
            return KERNEL_VMA_STATUS_OK;
        }
    }

    cursor = upper;
    index = lower_bound(set, upper);
    if (index < set->count && unmapped_start(&set->entries[index]) < cursor)
        cursor = unmapped_start(&set->entries[index]);
    while (index > 0U) {
        const struct kernel_vma *entry = &set->entries[index - 1U];
        uint64_t gap_start;

        index--;
        if (entry->end <= lower) {
            break;
        }
        gap_start = entry->end > lower ? entry->end : lower;
        if (cursor > gap_start && cursor - gap_start >= length) {
            *address = cursor - length;
            return KERNEL_VMA_STATUS_OK;
        }
        /* Test the gap above this entry first. If its start lies within the
         * packed run, jump past all interior permission fragments at once. */
        if (entry->start > set->packed_start && entry->start < set->packed_end) {
            if (cursor > set->packed_start) cursor = set->packed_start;
            index = lower_bound(set, set->packed_start);
        } else if (unmapped_start(entry) < cursor) {
            cursor = unmapped_start(entry);
        }
    }
    if (cursor >= lower && cursor - lower >= length) {
        *address = cursor - length;
        return KERNEL_VMA_STATUS_OK;
    }
    return KERNEL_VMA_STATUS_NOT_FOUND;
}

static enum kernel_vma_status reserve_edit_capacity(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    uint32_t first, uint32_t last, int replacement)
{
    if (!huge_edit_aligned(set, start, end, first, last))
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t extra = first == last ? (unsigned)replacement :
        (uint32_t)(set->entries[first].start < start) +
        (uint32_t)(set->entries[last - 1].end > end);
    if (set->count > UINT32_MAX - extra)
        return KERNEL_VMA_STATUS_NO_MEMORY;
    return reserve_entries(set, set->count + extra);
}

enum kernel_vma_status kernel_vma_set_prepare_replace(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    const struct kernel_vma *replacement,
    struct kernel_vma_edit *edit)
{
    enum kernel_vma_status status;

    if (!set_valid(set) || start >= end || edit == 0 ||
        (replacement != 0 &&
         (!vma_valid(replacement) || replacement->start != start ||
          replacement->end != end))) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    if (set->generation == UINT64_MAX) {
        return KERNEL_VMA_STATUS_STATE;
    }
    uint32_t first = first_overlap(set, start);
    uint32_t last = overlap_end(set, first, end);
    if (replacement) {
        status = reserve_edit_capacity(set, start, end, first, last, 1);
    } else {
        if (!huge_edit_aligned(set, start, end, first, last)) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
        /* Only punching the middle of one VMA increases the final count. */
        status = KERNEL_VMA_STATUS_OK;
        if (first != last && start > set->entries[first].start &&
            end < set->entries[first].end) {
            if (set->count == UINT32_MAX) return KERNEL_VMA_STATUS_NO_MEMORY;
            status = reserve_entries(set, set->count + 1U);
        }
    }
    if (status != KERNEL_VMA_STATUS_OK) {
        return status;
    }
    *edit = (struct kernel_vma_edit){
        .set = set,
        .generation = set->generation,
        .start = start,
        .end = end,
        .first = first,
        .last = last,
        .kind = replacement == 0 ? KERNEL_VMA_EDIT_REMOVE
                                 : KERNEL_VMA_EDIT_REPLACE,
    };
    if (replacement != 0) {
        edit->replacement = *replacement;
    }
    return KERNEL_VMA_STATUS_OK;
}

static int range_is_covered(const struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t first, uint32_t last)
{
    uint64_t cursor = start;
    uint32_t index = first;
    while (index < last && cursor < end) {
        COST_ADD(VMA_COVERAGE, 1);
        if (set->entries[index].start > cursor ||
            set->entries[index].end <= cursor) {
            return 0;
        }
        cursor = set->entries[index].end;
        index++;
    }
    return cursor >= end;
}

enum kernel_vma_status kernel_vma_set_prepare_remap(struct kernel_vma_set *set,
    uint64_t start, uint64_t end, const struct kernel_vma *replacement,
    struct kernel_vma_remap *edit)
{
    if (!set_valid(set) || !edit || !replacement || !vma_valid(replacement) ||
        start >= end || set->generation > UINT64_MAX - 2)
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    int overlaps;
    uint64_t check_start = replacement->start == start ? end : replacement->start;
    if (check_start < replacement->end &&
        (kernel_vma_set_overlaps(set, check_start, replacement->end, &overlaps) || overlaps))
        return KERNEL_VMA_STATUS_CONFLICT;
    if (set->count > UINT32_MAX - 3) return KERNEL_VMA_STATUS_NO_MEMORY;
    /* 源区间两次split及新目标插入均先预留；PTE迁移后没有分配失败点。 */
    enum kernel_vma_status status = reserve_entries(set, set->count + 3);
    if (status) return status;
    *edit = (struct kernel_vma_remap){.set=set, .generation=set->generation,
        .start=start, .end=end, .replacement=*replacement};
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_prepare_duplicate(struct kernel_vma_set *set,
    uint64_t start, uint64_t end, const struct kernel_vma *replacement,
    int clear_source_lock, struct kernel_vma_remap *edit)
{
    if (!set_valid(set) || !edit || !replacement || !vma_valid(replacement) ||
        start > end || (clear_source_lock && start == end) ||
        set->generation > UINT64_MAX - 2) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    int overlaps;
    if (kernel_vma_set_overlaps(set, replacement->start, replacement->end, &overlaps) || overlaps)
        return KERNEL_VMA_STATUS_CONFLICT;
    if (set->count > UINT32_MAX - 3) return KERNEL_VMA_STATUS_NO_MEMORY;
    enum kernel_vma_status status = reserve_entries(set, set->count + 3);
    if (status) return status;
    *edit = (struct kernel_vma_remap){.set=set, .generation=set->generation,
        .start=start, .end=end, .replacement=*replacement,
        .retain_source=1, .clear_source_lock=clear_source_lock};
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_commit_remap(struct kernel_vma_set *set,
    const struct kernel_vma_remap *edit)
{
    if (!edit || edit->set != set || edit->generation != set->generation)
        return KERNEL_VMA_STATUS_STATE;
    if (edit->retain_source) {
        if (edit->clear_source_lock) {
            struct kernel_vma_edit unlock;
            if (kernel_vma_set_prepare_flags(set, edit->start, edit->end,
                KERNEL_VMA_LOCK_MASK, 0, &unlock) || kernel_vma_set_commit_edit(set, &unlock))
                __builtin_trap();
        }
        if (kernel_vma_set_insert(set, &edit->replacement)) __builtin_trap();
        return KERNEL_VMA_STATUS_OK;
    }
    struct kernel_vma_edit removal;
    uint64_t bytes=edit->replacement.end-edit->replacement.start;
    /* A move cannot expose zero eligibility between removing and inserting
     * the same writable mapping: a concurrent WRITE seal would be irreversible. */
    account_shared_mapping(&edit->replacement,bytes,1);
    if (kernel_vma_set_prepare_replace(set, edit->start, edit->end, 0, &removal) ||
        kernel_vma_set_commit_edit(set, &removal) ||
        kernel_vma_set_insert(set, &edit->replacement)) __builtin_trap();
    account_shared_mapping(&edit->replacement,bytes,0);
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_prepare_protect(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t end,
    uint32_t permissions,
    struct kernel_vma_edit *edit)
{
    COST_SCOPE(cost_prepare, VMA_PREPARE_TICKS);
    enum kernel_vma_status status;

    if (!set_valid(set) || start >= end || edit == 0) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    uint32_t first = first_overlap(set, start);
    uint32_t last = overlap_end(set, first, end);
    if (!range_is_covered(set, start, end, first, last)) {
        return KERNEL_VMA_STATUS_NOT_FOUND;
    }
    for (uint32_t index = first; index < last; index++) {
        COST_ADD(VMA_PERMISSION, 1);
#if defined(BOAROS_ARCH_AARCH64)
        if ((set->entries[index].permissions & KERNEL_MM_GCS) && (permissions & KERNEL_MM_EXECUTE))
            return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
#endif
        if (permissions & KERNEL_VMA_ALL_PERMISSIONS & ~set->entries[index].maximum_permissions)
            return KERNEL_VMA_STATUS_ACCESS;
    }
    if (set->generation == UINT64_MAX) {
        return KERNEL_VMA_STATUS_STATE;
    }
    status = reserve_edit_capacity(set, start, end, first, last, 0);
    if (status != KERNEL_VMA_STATUS_OK) {
        return status;
    }
    *edit = (struct kernel_vma_edit){
        .set = set,
        .generation = set->generation,
        .start = start,
        .end = end,
        .first = first,
        .last = last,
        .permissions = permissions,
        .kind = KERNEL_VMA_EDIT_PROTECT,
    };
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_prepare_mprotect(
    struct kernel_vma_set *set, uint64_t start, uint64_t end,
    uint32_t permissions, struct kernel_vma_edit *edit)
{
    COST_SCOPE(cost_prepare, VMA_PREPARE_TICKS);
    if (!edit) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    edit->set = 0;
    if (!set_valid(set) || start >= end)
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t index = first_overlap(set, start);
    if (((start | end) & (ARCH_MMU_HUGE_SIZE - 1)) &&
        !huge_edit_aligned(set, start, end, index, overlap_end(set, index, end)))
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t first_split = 0;
    uint64_t data = set->usage.data;
    struct kernel_memory_limits limits;
    int have_limits = 0;
    while (start < end) {
        if (index == set->count || set->entries[index].start > start ||
            set->entries[index].end <= start)
            return KERNEL_VMA_STATUS_NO_MEMORY;
        const struct kernel_vma *vma = &set->entries[index++];
        COST_ADD(VMA_COVERAGE, 1);
        COST_ADD(VMA_PERMISSION, 1);
        uint64_t finish = vma->end < end ? vma->end : end;
#if defined(BOAROS_ARCH_AARCH64)
        if ((vma->permissions & KERNEL_MM_GCS) && (permissions & KERNEL_MM_EXECUTE))
            return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
#endif
        if (permissions & KERNEL_VMA_ALL_PERMISSIONS & ~vma->maximum_permissions)
            return KERNEL_VMA_STATUS_ACCESS;
        uint32_t effective = permissions;
#if defined(BOAROS_ARCH_AARCH64)
        if ((permissions & KERNEL_MM_MTE) && !(vma->flags & KERNEL_VMA_MTE_FILE) &&
            vma->kind != KERNEL_VMA_KIND_ANONYMOUS && vma->kind != KERNEL_VMA_KIND_ANON_SHARED &&
            vma->kind != KERNEL_VMA_KIND_SYSV_SHM && vma->kind != KERNEL_VMA_KIND_HUGETLB_PRIVATE &&
            vma->kind != KERNEL_VMA_KIND_HUGETLB_SHARED) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
        effective |= vma->permissions & (KERNEL_MM_MTE | KERNEL_MM_GCS);
#endif
        if (vma->permissions == effective) { start = finish; continue; }
        uint64_t bytes = finish - start;
        if (((vma->permissions ^ permissions) & 2U) && private_data_mapping(vma)) {
            if (permissions & 2U) {
                if (!have_limits) {
                    kernel_task_current_memory_limits(&limits);
                    have_limits = 1;
                }
                uint64_t limit = limits.data_soft ? limits.data_soft : limits.data_hard;
                /* 新旧属性都拒绝AS扩张时，Linux仍允许这次权限转换。 */
                if (set->usage.total <= limits.address_space &&
                    bytes <= limits.address_space - set->usage.total &&
                    (data > limit || bytes > limit - data))
                    return KERNEL_VMA_STATUS_NO_MEMORY;
                data += bytes;
            } else data -= bytes;
        }
        uint32_t end_split = finish < vma->end;
        if (!edit->set) {
            if (set->generation == UINT64_MAX) return KERNEL_VMA_STATUS_STATE;
            first_split = start > vma->start;
        }
        if (!edit->set || end_split) {
            uint32_t extra = first_split + end_split;
            if (set->count > UINT32_MAX - extra) return KERNEL_VMA_STATUS_NO_MEMORY;
            /* 扩容可移动数组；此后不再借用vma。失败保留已预留的前缀。 */
            enum kernel_vma_status status = reserve_entries(set, set->count + extra);
            if (status) return status;
        }
        if (!edit->set) {
            *edit = (struct kernel_vma_edit){
                .set = set, .generation = set->generation,
                .start = start, .first = index - 1, .permissions = permissions,
                .kind = KERNEL_VMA_EDIT_PROTECT,
            };
        }
        edit->end = finish;
        edit->last = index;
        start = finish;
    }
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_prepare_flags(struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t mask, uint32_t flags, struct kernel_vma_edit *edit)
{
    if (!set_valid(set) || start >= end || !edit || (mask & ~KERNEL_VMA_ALL_FLAGS) ||
        (flags & ~mask) || (mask & KERNEL_VMA_LOCK_MASK &&
        ((mask & KERNEL_VMA_LOCK_MASK) != KERNEL_VMA_LOCK_MASK ||
         (flags & KERNEL_VMA_LOCK_MASK) == KERNEL_VMA_LOCK_ONFAULT)))
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t first = first_overlap(set, start);
    uint32_t last = overlap_end(set, first, end);
    if (!range_is_covered(set, start, end, first, last)) return KERNEL_VMA_STATUS_NOT_FOUND;
    if (set->generation == UINT64_MAX) return KERNEL_VMA_STATUS_STATE;
    enum kernel_vma_status status = reserve_edit_capacity(set, start, end, first, last, 0);
    if (status) return status;
    *edit = (struct kernel_vma_edit){ .set = set, .generation = set->generation,
        .start = start, .end = end, .first = first, .last = last,
        .kind = KERNEL_VMA_EDIT_FLAGS, .flags = flags, .flags_mask = mask };
    return KERNEL_VMA_STATUS_OK;
}

void kernel_vma_clear_userfault(struct kernel_vma *vma)
{
    vma->flags &= ~KERNEL_VMA_USERFAULT_MISSING;
    vma->backing_owner = NULL;
}

void kernel_vma_set_clear_userfault(struct kernel_vma_set *set,
    struct kernel_userfault_ctx *ctx)
{
    int changed = 0;
    for (uint32_t i = 0; i < set->count; i++) {
        struct kernel_vma *vma = &set->entries[i];
        struct kernel_userfault_ctx *owner = kernel_vma_userfault(vma);
        if (owner && (!ctx || owner == ctx)) {
            kernel_vma_clear_userfault(vma);
            changed = 1;
        }
    }
    if (changed) {
        merge_all(set);
        if (!++set->generation) __builtin_trap();
    }
}

int kernel_vma_set_userfault(struct kernel_vma_set *set, uint64_t start, uint64_t end,
    struct kernel_userfault_ctx *ctx, int enable)
{
    uint32_t first = first_overlap(set, start);
    uint32_t last = overlap_end(set, first, end);
    if (first == last) return -KERNEL_EINVAL;
    int changed = 0;
    for (uint32_t i = first; i < last; i++) {
        struct kernel_vma *vma = &set->entries[i];
        if (vma->kind != KERNEL_VMA_KIND_ANONYMOUS ||
            vma->fault_policy != KERNEL_VMA_FAULT_DEMAND_ZERO ||
            vma->role == KERNEL_VMA_ROLE_VDSO || vma->role == KERNEL_VMA_ROLE_VVAR ||
            kernel_vma_grows_down(vma))
            return -KERNEL_EINVAL;
        if (enable && !(vma->maximum_permissions & KERNEL_MM_WRITE)) return -KERNEL_EPERM;
        struct kernel_userfault_ctx *owner = kernel_vma_userfault(vma);
        if (owner && owner != ctx) return enable ? -KERNEL_EBUSY : -KERNEL_EINVAL;
        if (enable ? owner == NULL : owner != NULL) changed = 1;
    }
    if (!changed) return 0;
    if (reserve_edit_capacity(set, start, end, first, last, 0)) return -KERNEL_ENOMEM;
    if (split_range(set, start, end, &first, &last)) __builtin_trap();
    for (uint32_t i = first; i < last; i++) {
        struct kernel_vma *vma = &set->entries[i];
        if (enable) {
            vma->flags |= KERNEL_VMA_USERFAULT_MISSING;
            vma->backing_owner = ctx;
        } else kernel_vma_clear_userfault(vma);
    }
    merge_window(set, first ? first - 1 : 0, last < set->count ? last + 1 : last);
    if (!++set->generation) __builtin_trap();
    return 0;
}

static enum kernel_vma_status remove_range(struct kernel_vma_set *set,
    uint64_t start, uint64_t end, uint32_t first, uint32_t last)
{
    if (first == last) return KERNEL_VMA_STATUS_OK;

    int keep_left = set->entries[first].start < start;
    int keep_right = set->entries[last - 1].end > end;
    uint32_t output = first + keep_left + keep_right;
    uint32_t remaining = set->count - last;
    if (output > set->capacity || remaining > set->capacity - output)
        return KERNEL_VMA_STATUS_STATE;

    struct kernel_vma right;
    if (keep_right) {
        right = set->entries[last - 1];
        if (right.kind != KERNEL_VMA_KIND_ANONYMOUS) {
            uint64_t delta = end - right.start;
            if (right.backing_offset > UINT64_MAX - delta)
                return KERNEL_VMA_STATUS_STATE;
            right.backing_offset += delta;
        }
        right.start = end;
    }

    /* Retain the split/close hooks, which also publish SysV SHM times and
     * the last operator. Only the movement of VMA entries is coalesced. */
    struct kernel_shm_attachment *attachment;
    if (keep_left && (attachment = kernel_vma_shm_attachment(&set->entries[first])))
        kernel_shm_attachment_open(attachment);
    if (keep_right && (attachment = kernel_vma_shm_attachment(&right)))
        kernel_shm_attachment_open(attachment);

    struct vma_usage usage = set->usage;
    for (uint32_t i = first; i < last; i++) {
        const struct kernel_vma *entry = &set->entries[i];
        COST_ADD(VMA_EDITED, 1);
        uint64_t a = entry->start > start ? entry->start : start;
        uint64_t b = entry->end < end ? entry->end : end;
        account_bytes(&usage, entry, b - a, 0);
        account_shared_mapping(entry, b - a, 0);
        attachment = kernel_vma_shm_attachment(entry);
        if (attachment) kernel_shm_attachment_close(attachment);
    }
    if (keep_left) set->entries[first].end = start;
    /* Resize once, even when both boundaries split. */
    shift_suffix(set, output, last);
    if (keep_right) set->entries[output - 1] = right;
    set->count = output + remaining;
    set->usage = usage;
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_commit_edit(
    struct kernel_vma_set *set,
    const struct kernel_vma_edit *edit)
{
    COST_SCOPE(cost_commit, VMA_COMMIT_TICKS);
    uint32_t first;
    uint32_t last;
    uint32_t index;
    enum kernel_vma_status status;

    if (!set_valid(set) || edit == 0 || edit->set != set ||
        edit->generation != set->generation ||
        edit->start >= edit->end ||
        edit->kind < KERNEL_VMA_EDIT_REMOVE ||
        edit->kind > KERNEL_VMA_EDIT_FLAGS) {
        return KERNEL_VMA_STATUS_STATE;
    }
    if (edit->kind == KERNEL_VMA_EDIT_REPLACE &&
        (!vma_valid(&edit->replacement) ||
         edit->replacement.start != edit->start ||
         edit->replacement.end != edit->end)) {
        return KERNEL_VMA_STATUS_STATE;
    }
    first = edit->first;
    last = edit->last;
    if (edit->kind == KERNEL_VMA_EDIT_REMOVE) {
        status = remove_range(set, edit->start, edit->end, first, last);
        if (status != KERNEL_VMA_STATUS_OK) return status;
        forget_occupied(set, edit->start, edit->end);
        if (set->deferred_merge) merge_pending(set);
        set->generation++;
        return KERNEL_VMA_STATUS_OK;
    }
    /* An exact replacement can keep its slot if insertion would not merge.
     * Decide before splitting; subranges still use the ordinary edit path. */
    int replace_in_place = edit->kind == KERNEL_VMA_EDIT_REPLACE &&
        last - first == 1U && last < set->count &&
        set->entries[first].start == edit->start && set->entries[first].end == edit->end &&
        (!first || !can_merge(&set->entries[first - 1U], &edit->replacement)) &&
        !can_merge(&edit->replacement, &set->entries[last]);
    status = split_range(set, edit->start, edit->end, &first, &last);
    if (status != KERNEL_VMA_STATUS_OK) {
        return KERNEL_VMA_STATUS_STATE;
    }
    /* split/merge只改变描述符；用量随本次受影响项计算，整次成功才发布。 */
    struct vma_usage usage = set->usage;
    if (edit->kind == KERNEL_VMA_EDIT_PROTECT || edit->kind == KERNEL_VMA_EDIT_FLAGS) {
        for (index = first; index < last; index++) {
            COST_ADD(VMA_EDITED, 1);
            uint64_t bytes = set->entries[index].end - set->entries[index].start;
            account_bytes(&usage, &set->entries[index], bytes, 0);
            if (edit->kind == KERNEL_VMA_EDIT_PROTECT) {
                uint32_t permissions = edit->permissions;
#if defined(BOAROS_ARCH_AARCH64)
                permissions |= set->entries[index].permissions & (KERNEL_MM_MTE | KERNEL_MM_GCS);
#endif
                set->entries[index].permissions = permissions;
            } else set->entries[index].flags = (set->entries[index].flags & ~edit->flags_mask) | edit->flags;
            account_bytes(&usage, &set->entries[index], bytes, 1);
        }
    } else {
        /* mmap holds file/object admission until publication. On replacement the
         * new charge precedes retirement; the old PTEs are already revoked. */
        account_shared_mapping(&edit->replacement,edit->end-edit->start,1);
        for (index = first; index < last; index++) {
            const struct kernel_vma *entry=&set->entries[index];
            uint64_t bytes=entry->end-entry->start;
            account_bytes(&usage,entry,bytes,0);
            account_shared_mapping(entry,bytes,0);
            struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&set->entries[index]);
            if (attachment) kernel_shm_attachment_close(attachment);
        }
        if (replace_in_place) {
            set->entries[first] = edit->replacement;
            struct kernel_shm_attachment *attachment = kernel_vma_shm_attachment(&edit->replacement);
            if (attachment) kernel_shm_attachment_open(attachment);
        } else {
            shift_suffix(set, first, last);
            set->count -= last - first;
            status = insert_entry(set, &edit->replacement, first);
            if (status != KERNEL_VMA_STATUS_OK) {
                account_shared_mapping(&edit->replacement,edit->end-edit->start,0);
                return KERNEL_VMA_STATUS_STATE;
            }
        }
        account_bytes(&usage, &edit->replacement, edit->end - edit->start, 1);
    }
    if (edit->kind == KERNEL_VMA_EDIT_REPLACE ||
        (edit->flags_mask & KERNEL_VMA_GROWSDOWN)
#if defined(BOAROS_ARCH_AARCH64)
        || (edit->permissions & KERNEL_MM_GCS)
#endif
       ) forget_occupied(set, edit->start, edit->end);
    if (edit->kind != KERNEL_VMA_EDIT_REPLACE)
        merge_window(set,first ? first-1 : 0,last<set->count ? last+1 : last);
    if (set->deferred_merge) merge_pending(set);
    set->usage = usage;
    set->generation++;
    return KERNEL_VMA_STATUS_OK;
}

static inline uint32_t containing_index(const struct kernel_vma_set *set, uint64_t address)
{
    uint32_t index = lower_bound(set, address + (address != UINT64_MAX));
    return index && address < set->entries[index-1].end ? index-1 : set->count;
}

enum kernel_vma_status kernel_vma_set_lookup(
    const struct kernel_vma_set *set, uint64_t virtual_address, struct kernel_vma *vma)
{
    if (!set_valid(set) || !vma) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t index = containing_index(set, virtual_address);
    if (index == set->count) return KERNEL_VMA_STATUS_NOT_FOUND;
    snapshot_vma(&set->entries[index], vma);
    return KERNEL_VMA_STATUS_OK;
}

static inline int recent_contains(const struct kernel_vma_set *set, uint64_t address, uint32_t index)
{
    return index < set->count && address >= set->entries[index].start &&
        address < set->entries[index].end;
}

enum kernel_vma_status kernel_vma_set_lookup_recent(
    const struct kernel_vma_set *set, uint64_t address, uint32_t *slot,
    struct kernel_vma *vma, uint64_t *generation)
{
    if (!set_valid(set)) return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    uint32_t previous = __atomic_load_n(slot, __ATOMIC_RELAXED);
    uint32_t index = previous;
    /* The caller stabilizes the array. A stale index after an insertion or
     * split may point elsewhere, so always test the current interval. */
    if (!recent_contains(set, address, index)) {
        index = containing_index(set, address);
        if (index == set->count) return KERNEL_VMA_STATUS_NOT_FOUND;
        if (index != previous) __atomic_store_n(slot, index, __ATOMIC_RELAXED);
    }
    snapshot_vma(&set->entries[index], vma);
    *generation = set->generation;
    return KERNEL_VMA_STATUS_OK;
}

int kernel_vma_set_mark_anonymous_at(struct kernel_vma_set *set, uint64_t address,
    uint64_t generation, struct kernel_vma *snapshot, uint32_t hint)
{
    uint32_t index=recent_contains(set,address,hint) ? hint+1 : lower_bound(set,address+1);
    if (!index || address>=set->entries[index-1].end) {
        if (generation==set->generation) __builtin_trap();
        return 0;
    }
    struct kernel_vma *entry=&set->entries[index-1];
    /* A change to another range or another fault marking the same VMA
     * need not send this fault through MM admission and lookup again.
     * No page or backing borrow has been started from this view yet. */
    if (generation!=set->generation &&
        (entry->start!=snapshot->start || entry->end!=snapshot->end ||
         entry->backing_offset!=snapshot->backing_offset ||
         entry->permissions!=snapshot->permissions ||
         entry->maximum_permissions!=snapshot->maximum_permissions ||
         entry->kind!=snapshot->kind || entry->role!=snapshot->role ||
         entry->fault_policy!=snapshot->fault_policy ||
         ((vma_flags(entry)^snapshot->flags)&~KERNEL_VMA_ANON_HISTORY) ||
         entry->backing!=snapshot->backing || entry->backing_owner!=snapshot->backing_owner ||
         entry->shared_mapping_bytes!=snapshot->shared_mapping_bytes)) return 0;
    uint32_t flags = vma_flags(entry);
    if (!(flags & KERNEL_VMA_ANON_HISTORY)) {
        __atomic_store_n(&entry->flags, flags | KERNEL_VMA_ANON_HISTORY, __ATOMIC_RELAXED);
        if (index>1 && can_merge(entry-1,entry))
            set->deferred_merge = set->deferred_merge ? UINT64_MAX : entry->start;
        if (index<set->count && can_merge(entry,entry+1))
            set->deferred_merge = set->deferred_merge ? UINT64_MAX : entry->end;
    }
    snapshot->flags |= KERNEL_VMA_ANON_HISTORY;
    return 1;
}

enum kernel_vma_status kernel_vma_set_trim_end(
    struct kernel_vma_set *set,
    uint64_t start,
    uint64_t old_end,
    uint64_t new_end)
{
    uint32_t index;

    if (!set_valid(set) || start >= old_end || new_end < start ||
        new_end >= old_end) {
        return KERNEL_VMA_STATUS_INVALID_ARGUMENT;
    }
    if (set->generation == UINT64_MAX) {
        return KERNEL_VMA_STATUS_STATE;
    }
    index = lower_bound(set, start);
    if (index >= set->count || set->entries[index].start != start ||
        set->entries[index].end != old_end) {
        return KERNEL_VMA_STATUS_NOT_FOUND;
    }
    struct vma_usage usage = set->usage;
    account_bytes(&usage, &set->entries[index], old_end - new_end, 0);
    account_shared_mapping(&set->entries[index],old_end-new_end,0);
    forget_occupied(set, new_end, old_end);
    if (new_end == start) {
        erase_entry(set, index);
    } else {
        set->entries[index].end = new_end;
    }
    set->usage = usage;
    set->generation++;
    return KERNEL_VMA_STATUS_OK;
}

enum kernel_vma_status kernel_vma_set_destroy(struct kernel_vma_set **set)
{ return kernel_vma_set_destroy_for_task(set,kernel_task_current()); }
