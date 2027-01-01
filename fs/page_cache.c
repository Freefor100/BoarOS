#include <kernel/memory_cgroup.h>
#include "vfs_objects.h"
#include "write_source.h"
#include <misc/tree.h>

#include <kernel/bitops.h>
#include <kernel/cost.h>
#include <kernel/heap.h>
#include <kernel/sync.h>
#include <kernel/irq.h>
#include <kernel/file_mapping.h>
#include <arch/context.h>
#include <arch/platform_io.h>
#include <kernel/errno.h>
#include <kernel/page.h>
#include <kernel/task.h>
#if CACHE_WRITE_PREFILL
#include <kernel/task_state.h>
#endif
#include <kernel/accounting.h>
#include <kernel/time.h>
#include <kernel/page_cache.h>
#include <kernel/block.h>
#include <kernel/physical_page.h>
#include <kernel/vfs.h>
#if BOAROS_MAX_CPUS == 1 && ARCH_UACCESS_NATIVE
#include <arch/mmu.h>
#if defined(__riscv)
#include <arch/riscv/uaccess.h>
#endif
#endif
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mte.h>
#endif

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

struct kernel_page_cache_entry {
    uint64_t writes;
    uint8_t retry_blocked;
    uint8_t dirty_indexed;
    uint8_t page_references_owned;
#if BOAROS_MAX_CPUS == 1
    uint8_t retired;
#else
    uint8_t accessed;
#endif
    struct kernel_page_cache_entry *lru_previous;
    struct kernel_page_cache_entry *lru_next;
    struct kernel_page_cache_entry *cleanup_next;
    RB_ENTRY(kernel_page_cache_entry) dirty_link;
    RB_ENTRY(kernel_page_cache_entry) page_link;
    struct kernel_page_cache *cache;
    struct kernel_vfs_node *node;
    uint64_t page_index;
    uint64_t physical_address;
    unsigned char *data; /* Fixed direct mapping for the owned physical page. */
    size_t dirty_begin;
    size_t dirty_end;
    uint64_t generation;
    int writeback_error;
    uint8_t writeback;
    uint32_t users;
    uint32_t load_status;
#if BOAROS_PAGE_SIZE > 4096
    uint16_t valid_begin, valid_end;
#endif
    struct kernel_wait_queue ready;
    struct kernel_page_cache_alias *aliases;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    uint64_t dirty_blocks;
#endif
};
_Static_assert(sizeof(struct kernel_page_cache_entry)<=256,"page cache entry must fit its heap class");


#define CACHE_LOAD_EARLY UINT32_C(0x80000000)
#define CACHE_LOAD_PARTIAL ((enum kernel_page_cache_status)0x100U)
#define CACHE_LOAD_PARTIAL_BUSY ((enum kernel_page_cache_status)0x101U)
#if BOAROS_PAGE_SIZE > 4096
_Static_assert(BOAROS_PAGE_SIZE <= UINT16_MAX, "partial cache offsets must fit");
#endif
/* 索引保护内读最终结果无需额外fence；提前发布的页先取得DMA内容可见性。
 * producer借用覆盖entry寿命，整批排空后在cache保护内清除EARLY。 */
static enum kernel_page_cache_status entry_load_status(const struct kernel_page_cache_entry *entry)
{
    uint32_t status = __atomic_load_n(&entry->load_status, __ATOMIC_RELAXED);
    if (status & CACHE_LOAD_EARLY) __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return (enum kernel_page_cache_status)(status & ~CACHE_LOAD_EARLY);
}
static int entry_loading(const struct kernel_page_cache_entry *entry)
{ return entry_load_status(entry) == KERNEL_PAGE_CACHE_STATUS_BUSY; }

static inline bool read_pending(enum kernel_page_cache_status status)
{
    return status==KERNEL_PAGE_CACHE_STATUS_BUSY
#if BOAROS_PAGE_SIZE > 4096
        || status==CACHE_LOAD_PARTIAL_BUSY
#endif
        ;
}

struct page_cache_group {
    struct physical_page_allocator *allocator;
    struct kernel_heap *heap;
    struct kernel_page_cache_record *head, *cursor;
    struct kernel_wait_queue progress;
    struct kernel_raw_lock metadata;
    struct kernel_mutex walk;
    uint64_t refs, round, pending, progressed, dirty;
    struct kernel_writeback_domain *domains;
    uint64_t domain_count,share_high,share_low;
    unsigned closing;
};

struct kernel_writeback_domain {
    struct page_cache_group *group;
    struct kernel_block_device *device;
    struct kernel_writeback_domain *next;
    struct kernel_writeback_owner *members;
    uint64_t references;
    uint64_t dirty_bytes,version_bytes,metadata_bytes;
};
static void domain_charge(uint64_t *counter,size_t bytes,int acquiring)
{
    uint64_t old=acquiring?__atomic_fetch_add(counter,bytes,__ATOMIC_RELAXED):
        __atomic_fetch_sub(counter,bytes,__ATOMIC_RELAXED);
    if (acquiring?old>UINT64_MAX-bytes:old<bytes) __builtin_trap();
}
static uint64_t domain_bytes(const struct kernel_writeback_domain *domain)
{
    return __atomic_load_n(&domain->dirty_bytes,__ATOMIC_RELAXED)+
        __atomic_load_n(&domain->version_bytes,__ATOMIC_RELAXED)+
        __atomic_load_n(&domain->metadata_bytes,__ATOMIC_RELAXED);
}
/* Fixed shares change with membership, not with every page admission. */
static void domain_shares_locked(struct page_cache_group *group)
{
    uint64_t high=0,low=0,count=group->domain_count;
    if (count) {
        uint64_t total=physical_page_total(group->allocator)*BOAROS_PAGE_SIZE;
        high=total/8;low=total/20;
        if (high<BOAROS_PAGE_SIZE) high=BOAROS_PAGE_SIZE;
        if (low<BOAROS_PAGE_SIZE) low=BOAROS_PAGE_SIZE;
    }
    __atomic_store_n(&group->share_high,high,__ATOMIC_RELAXED);
    __atomic_store_n(&group->share_low,low,__ATOMIC_RELAXED);
}
static uint64_t domain_limit(const struct kernel_writeback_domain *domain,int low)
{
    return __atomic_load_n(low?&domain->group->share_low:&domain->group->share_high,__ATOMIC_RELAXED);
}
static uint64_t background_limit(uint64_t high)
{
    return high/100*BOAROS_PAGE_CACHE_BACKGROUND_PERCENT+
        high%100*BOAROS_PAGE_CACHE_BACKGROUND_PERCENT/100;
}
static void cache_wake(struct kernel_wait_queue *queue);
static void group_returned(struct page_cache_group *group)
{
    /* JBD可在STATE及计量raw锁下归还；共同owner只通知调度器，
     * 不反向取得缓存mutex，也不在此等待。 */
    struct kernel_wait_queue *progress=&group->progress;
    /* 与登记后的复查配对，禁止额度归还及空队列查询互相越过。 */
#if BOAROS_MAX_CPUS > 1
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
    __asm__ volatile("" ::: "memory");
#endif
    if (__atomic_load_n(&progress->registrations,__ATOMIC_ACQUIRE)) cache_wake(progress);
}
void kernel_writeback_domain_memory(void *context,size_t bytes,bool acquiring)
{
    struct kernel_writeback_domain *domain=context;
    domain_charge(&domain->metadata_bytes,bytes,acquiring);
    if (bytes && !acquiring) group_returned(domain->group);
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
enum { READAHEAD_DEFAULT_JOBS = 8,
       READAHEAD_COMPANIONS_MAX = BOAROS_MAX_CPUS > 1 ? (BOAROS_MAX_CPUS < 4 ? BOAROS_MAX_CPUS - 1 : 3) : 1,
       READAHEAD_JOBS = BOAROS_MAX_CPUS == 1 ? KERNEL_PAGE_CACHE_READ_BATCH_MAX : READAHEAD_DEFAULT_JOBS };
_Static_assert(READAHEAD_JOBS <= 32, "readahead slots must fit their bitmap");
struct readahead_job {
    struct kernel_vfs_node *node;
    struct kernel_cgroup *memory_owner;
    uint64_t cookie, first;
    unsigned pages;
    bool active, from_nonblocking_read;
    bool cancelled; /* The active owner also checks this outside cache metadata. */
    uint8_t previous, next; /* Slot indices plus one. Zero ends the queue. */
};
#endif

enum { CACHE_SHADOW_LIMIT = 1024, CACHE_SHADOW_BUCKETS = 256 };
struct cache_shadow {
    struct kernel_vfs_node *node;
    uint64_t index, generation;
    uint16_t next, previous; /* Slot zero is the end of a bucket chain. */
};
struct cache_shadow_table {
    struct cache_shadow slots[CACHE_SHADOW_LIMIT];
    uint16_t buckets[CACHE_SHADOW_BUCKETS];
    uint16_t cursor;
};
#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
enum { APPEND_HEADER_BATCH = 4 };
struct append_header_reserve {
    _Alignas(64) unsigned count;
    void *entries[APPEND_HEADER_BATCH];
};
#endif

struct kernel_page_cache_record {
    struct kernel_mutex metadata;
    struct cache_request *reads_head, **reads_tail;
    struct range_writeback *range_head, **range_tail;
    uint64_t range_collect_until;
    struct kernel_wait_queue range_progress, range_slots;
    uint64_t range_sequence;
    unsigned range_count;
    struct kernel_io_context *executor_io;
    uint32_t read_requests, reads_running;
    /* Atomic lifetime: final unwind returns without reacquiring metadata. */
    uint32_t request_borrows;
#if CACHE_WRITE_PREFILL
    unsigned prefill_batches;
#endif
    uint64_t requests_queued, requests_completed, entry_borrows;
    uint64_t deferred_snapshots;
    uint64_t executions_queued, executions_completed;
    uint64_t queue_ns, execute_ns, max_queue_ns, max_execute_ns;
    uint8_t force_writeback;
    struct page_cache_group *group;
    struct kernel_page_cache_record *next;
    struct kernel_page_cache *owner;
    uint64_t wait_round;
    /* Dirty entries belong to their inode's writeback tree until clean. */
    struct kernel_page_cache_entry *lru_head;
    struct kernel_page_cache_entry *lru_tail;
    struct kernel_page_cache_entry *cleanup_entries;
    struct kernel_page_cache_statistics statistics;
#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
    struct append_header_reserve append_headers[BOAROS_MAX_CPUS];
#endif
#if BOAROS_MAX_CPUS > 1
    uint64_t staged_dirty_pages;
    /* Keep writers on different CPUs from sharing a coherence line. */
    struct {
        uint64_t hits, misses;
        int64_t entry_borrows;
        unsigned char padding[40];
    } read_stats[BOAROS_MAX_CPUS];
#endif
    unsigned int writeback_active;
    uint64_t dirty_pages;
    struct kernel_page_cache_dirty *dirty_head, *dirty_tail, *dirty_cursor;
    uint64_t dirty_remaining, dirty_scan_index;
    struct kernel_thread_join worker;
    struct kernel_wait_queue work;
    uint64_t low, high, dirty_high, dirty_low;
    uint64_t completed;
    _Atomic uint64_t requested;
    _Atomic int started, stopping;
    struct version_pool *versions;
    size_t writeback_capacity;
    struct writeback_workspace *writeback_workspace;
#if BOAROS_USER_SMP
    struct writeback_lane *lane;
#endif
    union foreground_workspace *foreground_workspace[BOAROS_MAX_CPUS];
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
#if BOAROS_MAX_CPUS > 1
    struct kernel_mutex readahead_queue;
#endif
    struct readahead_job readahead_jobs[READAHEAD_JOBS];
    struct kernel_thread_join readahead_worker;
    struct kernel_thread_join readahead_companions[READAHEAD_COMPANIONS_MAX];
    bool readahead_overlap;
    unsigned readahead_slots, readahead_pending;
    uint32_t readahead_occupied;
    uint8_t readahead_head, readahead_tail;
    struct kernel_wait_queue readahead_work;
    uint64_t readahead_cookie;
    _Atomic uint64_t readahead_completed;
    _Atomic uint64_t readahead_queued, readahead_cancelled;
    _Atomic int readahead_started;
#endif
    struct kernel_page_cache_entry *reclaim_cursor;
    uint64_t reclaim_generation;
    struct kernel_memory_sweep protection;
    bool sweep_dirty;
    bool reclaim_writeback; /* Selected under group->walk. */
    struct cache_shadow_table *shadows;
    uint32_t mounts;
#if BOAROS_PAGE_CACHE_DIRTY_AGE
    uint64_t dirty_deadline;
    uint64_t expire_through;
#endif
};

static int dirty_compare(struct kernel_page_cache_entry *a,struct kernel_page_cache_entry *b)
{
    return a->page_index<b->page_index?-1:a->page_index>b->page_index;
}
RB_GENERATE_INTERNAL(kernel_page_cache_dirty_tree,kernel_page_cache_entry,dirty_link,dirty_compare,static inline)
RB_GENERATE_INTERNAL(kernel_page_cache_tree,kernel_page_cache_entry,page_link,dirty_compare,static inline)

/* An append starts at the known maximum. Internal rotations keep that
 * maximum unchanged. Removing it captures the predecessor before unlink. */
#define CACHE_INDEX_METHODS(prefix, tree_type, link) \
static inline struct kernel_page_cache_entry *prefix##_insert(struct tree_type *tree, \
    struct kernel_page_cache_entry *entry) \
{ \
    struct kernel_page_cache_entry *last = tree->last; \
    if (last && entry->page_index > last->page_index) { \
        RB_SET(entry, last, link); \
        RB_RIGHT(last, link) = entry; \
        tree_type##_RB_INSERT_COLOR(tree, entry); \
    } else { \
        struct kernel_page_cache_entry *existing = RB_INSERT(tree_type, tree, entry); \
        if (existing || last) return existing; \
    } \
    tree->last = entry; \
    return NULL; \
} \
static inline void prefix##_remove(struct tree_type *tree, struct kernel_page_cache_entry *entry) \
{ \
    if (tree->last == entry) tree->last = RB_PREV(tree_type, tree, entry); \
    RB_REMOVE(tree_type, tree, entry); \
}
CACHE_INDEX_METHODS(cache_page, kernel_page_cache_tree, page_link)
CACHE_INDEX_METHODS(cache_dirty, kernel_page_cache_dirty_tree, dirty_link)
#undef CACHE_INDEX_METHODS

/* The inode index protects page lookup and membership. Cache metadata owns
 * the instance lists and counters. If both are needed, take metadata first. */
#if BOAROS_MAX_CPUS > 1
#define CACHE_INDEX_SCOPE(name,node) KERNEL_RAW_WRITE_SCOPE(name,&(node)->cache_index_lock)
#else
#define CACHE_INDEX_SCOPE(name,node) ((void)(node))
#endif

/* On a miss the last turns in the tree identify both neighbours. */
static inline struct kernel_page_cache_entry *index_lower_bound(struct kernel_vfs_node *node,
    uint64_t index, struct kernel_page_cache_entry **previous)
{
    struct kernel_page_cache_entry *entry=RB_ROOT(&node->cache_pages), *next=NULL;
    while (entry) {
        COST_ADD(CACHE_PROBES,1);
        if (entry->page_index==index) return entry;
        if (entry->page_index>index) {
            next=entry;
            entry=RB_LEFT(entry,page_link);
        } else {
            if (previous) *previous=entry;
            entry=RB_RIGHT(entry,page_link);
        }
    }
    return next;
}

static struct kernel_page_cache_entry *index_at_or_after(struct kernel_vfs_node *node,uint64_t index)
{
    return index_lower_bound(node,index,NULL);
}
static __attribute__((noinline)) struct kernel_page_cache_entry *index_find(
    const struct kernel_vfs_node *node, uint64_t index)
{
    struct kernel_page_cache_entry *entry=RB_ROOT(&node->cache_pages);
    while (entry) {
        COST_ADD(CACHE_PROBES,1);
        if (index==entry->page_index) break;
        entry=index<entry->page_index?RB_LEFT(entry,page_link):RB_RIGHT(entry,page_link);
    }
    return entry;
}

/* Small copies within the same file page reuse the last indexed entry.
 * The inode index lock or UP exclusion also protects the hint's lifetime. */
static inline __attribute__((always_inline)) struct kernel_page_cache_entry *index_find_scalar(
    struct kernel_vfs_node *node, uint64_t index)
{
    /* Concurrent readers may advance the hint, but only an exclusive
     * index owner can unlink its target or invalidate its storage. */
    struct kernel_page_cache_entry *entry = __atomic_load_n(&node->cache_read_hint,__ATOMIC_RELAXED);
    if (!entry || entry->page_index != index) {
        /* The index lock protects both neighbours. A gap in either
         * direction still means the requested page is absent. */
        if (entry && (entry->page_index + 1U == index || index + 1U == entry->page_index)) {
            entry = entry->page_index < index ?
                RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry) :
                RB_PREV(kernel_page_cache_tree, &node->cache_pages, entry);
            if (entry && entry->page_index != index) entry = NULL;
        } else entry = index_find(node, index);
        __atomic_store_n(&node->cache_read_hint,entry,__ATOMIC_RELAXED);
    }
    return entry;
}

static struct kernel_page_cache_entry *dirty_tree_at_or_after(
    struct kernel_page_cache_dirty *dirty,uint64_t index)
{
    struct kernel_page_cache_entry key={.page_index=index};
    return RB_NFIND(kernel_page_cache_dirty_tree,&dirty->tree,&key);
}

/* caller的等待现场持有节点及file借用，DONE之前不得退栈；worker只借用。
 * 请求发布不等于缓存页loading发布，后者须在CPU0取得inode保护后完成。 */
struct cache_request {
    struct cache_request *next;
    void (*execute)(void *);
    void *argument;
    const int *finished;
    struct kernel_task *account_task;
    uint64_t queued_at;
    unsigned observed;
    enum kernel_page_cache_status status;
    unsigned done;
    struct kernel_wait_queue changed;
};

#define CACHE_SCOPE(name, cache) \
    KERNEL_LOCK_SCOPE(name); \
    kernel_mutex_lock(&(cache)->record->metadata, &(name))

#if BOAROS_MAX_CPUS > 1
#define READAHEAD_SCOPE(name, cache) \
    KERNEL_LOCK_SCOPE(name); \
    kernel_mutex_lock(&(cache)->record->readahead_queue, &(name))
#else
#define READAHEAD_SCOPE(name, cache) CACHE_SCOPE(name, cache)
#endif

static unsigned shadow_bucket(const struct kernel_vfs_node *node, uint64_t index)
{
    uint64_t hash = ((uintptr_t)node >> 6) ^ index;
    return (hash * UINT64_C(0x9e3779b97f4a7c15)) >> 56;
}

/* Shadows borrow identity only. All links and keys are protected by the
 * cache metadata lock; final VFS release clears them before freeing a node. */
static void shadow_remove(struct cache_shadow_table *table, uint16_t slot)
{
    struct cache_shadow *shadow = &table->slots[slot - 1];
    struct kernel_vfs_node *node = shadow->node;
    if (shadow->previous)
        table->slots[shadow->previous - 1].next = shadow->next;
    else
        table->buckets[shadow_bucket(node, shadow->index)] = shadow->next;
    if (shadow->next)
        table->slots[shadow->next - 1].previous = shadow->previous;
    shadow->node = NULL;
    /* This is the last use of node by a cross-inode replacement. */
    __atomic_sub_fetch(&node->cache_shadow_count, 1, __ATOMIC_RELEASE);
}

static void shadow_refill(struct kernel_page_cache_record *record,
    struct kernel_vfs_node *node, uint64_t index)
{
    if (!__atomic_load_n(&node->cache_shadow_count, __ATOMIC_RELAXED)) return;
    struct cache_shadow_table *table = record->shadows;
    uint16_t slot = table->buckets[shadow_bucket(node, index)];
    for (; slot; slot = table->slots[slot - 1].next) {
        struct cache_shadow *shadow = &table->slots[slot - 1];
        if (shadow->node == node && shadow->index == index) {
            shadow_remove(table, slot);
            return;
        }
    }
}

static void shadow_record_reclaim(struct kernel_page_cache_record *record,
    struct kernel_vfs_node *node, uint64_t index)
{
    /* Publication removes a previous shadow for this page under this lock. */
    uint64_t generation = ++record->reclaim_generation;
    if (!kernel_vfs_node_cache_reporting(node)) return;
    struct cache_shadow_table *table = record->shadows;
    uint16_t slot = table->cursor + 1;
    table->cursor = slot % CACHE_SHADOW_LIMIT;
    struct cache_shadow *shadow = &table->slots[slot - 1];
    if (shadow->node) shadow_remove(table, slot);
    unsigned bucket = shadow_bucket(node, index);
    uint16_t next = table->buckets[bucket];
    *shadow = (struct cache_shadow){.node = node, .index = index,
        .generation = generation, .next = next};
    if (next) table->slots[next - 1].previous = slot;
    table->buckets[bucket] = slot;
    __atomic_add_fetch(&node->cache_shadow_count, 1, __ATOMIC_RELAXED);
}

static void shadow_forget_range(struct kernel_page_cache_record *record,
    struct kernel_vfs_node *node, uint64_t first, uint64_t last)
{
    if (!__atomic_load_n(&node->cache_shadow_count, __ATOMIC_RELAXED)) return;
    struct cache_shadow_table *table = record->shadows;
    for (uint16_t slot = 1; slot <= CACHE_SHADOW_LIMIT; slot++) {
        struct cache_shadow *shadow = &table->slots[slot - 1];
        if (shadow->node == node && shadow->index >= first && shadow->index <= last)
            shadow_remove(table, slot);
    }
}

void kernel_page_cache_forget_node(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node)
{
    CACHE_SCOPE(guard, cache);
    shadow_forget_range(cache->record, node, 0, UINT64_MAX);
}

int kernel_page_cache_enable_shadows(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_record *record = cache->record;
    {
        CACHE_SCOPE(guard, cache);
        if (record->shadows) return 0;
    }
    struct cache_shadow_table *table = NULL;
    if (kernel_heap_allocate_zeroed(cache->heap, 1, sizeof(*table), (void **)&table))
        return -KERNEL_ENOMEM;
    {
        CACHE_SCOPE(guard, cache);
        if (!record->shadows) {
            record->shadows = table;
            return 0;
        }
    }
    kernel_heap_release(cache->heap, table);
    return 0;
}

struct read_workspace {
    struct file_read_workspace backend;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    struct kernel_page_cache_read_page fault_pages[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
#endif
    struct kernel_page_cache_entry *entries[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
    struct kernel_page_cache_entry *loads[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
    uint64_t allocation_pages[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
    struct file_read_span spans[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
    struct kernel_page_cache_read_page *outputs[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
};
struct prepared_writeback {
    struct cache_version *version;
    uint64_t generation;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    uint64_t blocks;
#endif
    uint32_t begin,end;
    /* 捕获／复制阶段使用valid；批发布后转为实际已提交字节。 */
    union { uint32_t valid,written; };
    uint8_t closed;
};
struct writeback_storage {
    struct prepared_writeback prepared[BOAROS_PAGE_CACHE_WRITEBACK_PAGES];
    struct file_write_span spans[BOAROS_PAGE_CACHE_WRITEBACK_PAGES];
    struct kernel_page_cache_entry *selected[BOAROS_PAGE_CACHE_WRITEBACK_PAGES];
    uint8_t owners[BOAROS_PAGE_CACHE_WRITEBACK_PAGES];
};
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
enum { READ_STREAM_SPANS = 8 };
struct stream_read {
    struct file_read_workspace backend;
#if defined(__loongarch__)
    struct kernel_page_cache_entry *entries[KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES];
#else
    struct kernel_page_cache_entry *entries[KERNEL_PAGE_CACHE_STREAM_PAGES];
#endif
    struct file_read_span spans[READ_STREAM_SPANS];
};
#if BOAROS_MAX_CPUS == 1
struct independent_read {
    struct file_read_workspace backend;
    struct kernel_vfs_node *nodes[READAHEAD_JOBS];
    struct kernel_page_cache_entry *entries[READAHEAD_JOBS];
    struct kernel_file_mapping_state *loans[READAHEAD_JOBS];
    struct file_read_span spans[READAHEAD_JOBS];
    struct readahead_job *jobs[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
    uint64_t pages[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
    void *headers[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
};
#endif
#endif
union foreground_workspace {
    struct read_workspace read;
    struct writeback_storage writeback;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    struct stream_read stream;
#if BOAROS_MAX_CPUS == 1
    struct independent_read independent;
#endif
#endif
};
_Static_assert(sizeof(union foreground_workspace) <= 2U*BOAROS_PAGE_SIZE,
    "foreground descriptors must fit two physical pages");

/* Each active CPU can keep one idle workspace. A borrowed workspace remains
 * exclusive to that operation and may be returned on another CPU. */
static union foreground_workspace *foreground_workspace_take(struct kernel_page_cache *cache)
{
    union foreground_workspace *workspace=__atomic_exchange_n(
        &cache->record->foreground_workspace[kernel_cpu_logical_id()],NULL,__ATOMIC_ACQUIRE);
    if (!workspace && kernel_heap_allocate(cache->heap,sizeof(*workspace),(void **)&workspace)) return NULL;
    return workspace;
}
static void foreground_workspace_put(struct kernel_page_cache *cache,union foreground_workspace *workspace)
{
    union foreground_workspace *empty=NULL;
    if (__atomic_compare_exchange_n(&cache->record->foreground_workspace[kernel_cpu_logical_id()],&empty,
        workspace,0,__ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    kernel_heap_release(cache->heap,workspace);
}
struct read_batch_load {
    struct kernel_page_cache *cache;
    const struct kernel_vfs_file *file;
    uint64_t first;
    struct kernel_page_cache_read_page *pages;
    size_t count;
    struct kernel_page_cache_entry **entries,**loads;
    struct kernel_page_cache_read_page **outputs;
    struct file_read_span *spans;
    struct file_read_workspace *backend;
    enum kernel_page_cache_status allocation;
    int no_reuse,required;
};

static int remote_cache_client(void)
{
#if BOAROS_MAX_CPUS > 1
    if (kernel_cpu_current()->logical_id != 0) return 1;
    const struct kernel_mm *bound=0;
    struct kernel_task *task=kernel_task_current();
    if (!task || kernel_task_mm_borrow(task,&bound)!=KERNEL_TASK_STATUS_OK) return 0;
#if BOAROS_USER_SMP
    if (kernel_task_has_user_context(task) && kernel_scheduler_user_service_active()) return 0;
#endif
    return 1;
#else
    return 0;
#endif
}
static void cache_wake(struct kernel_wait_queue *queue)
{
    KERNEL_IRQ_SCOPE(irq);
    enum kernel_scheduler_status status = kernel_wait_queue_wake_all(queue);
    if (status && !(status == KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED &&
        !__atomic_load_n(&queue->registrations,__ATOMIC_ACQUIRE) && !queue->borrows)) __builtin_trap();
}


/* A pool outlives the cache while a journal/DMA borrower still owns a
 * version. Idle entries have no borrowers; their page and object move together. */
#define CACHE_VERSION_IDLE_MIN (262144U / BOAROS_PAGE_SIZE)
#define CACHE_VERSION_IDLE_MAX (16U * 1024U * 1024U / BOAROS_PAGE_SIZE)
struct version_pool {
    struct kernel_raw_lock lock;
    struct kernel_heap *heap;
    struct physical_page_allocator *allocator;
    struct cache_version *idle;
    size_t idle_count, reserve, idle_limit;
    unsigned references, closed, stopping;
    struct kernel_wait_queue ready;
};
struct cache_version {
    struct version_pool *pool;
    struct cache_version *next;
    uint64_t physical;
    unsigned references;
    struct kernel_writeback_domain *domain;
    void *data;
};
static size_t version_bytes(void)
{
    size_t owner=KERNEL_HEAP_ALIGNMENT;
    while (owner<sizeof(struct cache_version)) owner*=2;
    return BOAROS_PAGE_SIZE+owner;
}
static void version_pool_put(struct version_pool *pool)
{
    unsigned old=__atomic_fetch_sub(&pool->references,1,__ATOMIC_ACQ_REL);
    if (!old) __builtin_trap();
    if (old!=1) return;
    if (!pool->closed || pool->idle || kernel_wait_queue_destroy(&pool->ready))
        __builtin_trap();
    kernel_heap_release(pool->heap,pool);
}
static struct version_pool *version_pool_new(struct kernel_heap *heap,
    struct physical_page_allocator *allocator)
{
    struct version_pool *pool;
    if (kernel_heap_allocate(heap,sizeof(*pool),(void **)&pool)) return NULL;
    size_t limit=physical_page_total(allocator)/32;
    if (limit<CACHE_VERSION_IDLE_MIN) limit=CACHE_VERSION_IDLE_MIN;
    if (limit>CACHE_VERSION_IDLE_MAX) limit=CACHE_VERSION_IDLE_MAX;
    /* Reuse an ordered writeback group's worth of versions, allocated only
     * as needed. Pressure can reclaim idle versions above the worker reserve. */
    *pool=(struct version_pool){.heap=heap,.allocator=allocator,.references=1,.idle_limit=limit};
    kernel_raw_lock_init(&pool->lock,KERNEL_RAW_RANK_OBJECT);
    kernel_wait_queue_init(&pool->ready);
    return pool;
}
static struct cache_version *version_new(struct version_pool *pool)
{
    struct cache_version *version;
    enum kernel_heap_status heap_status=kernel_heap_allocate(pool->heap,sizeof(*version),(void **)&version);
    if (heap_status) {
        if (heap_status!=KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
        return NULL;
    }
    uint64_t address;
    enum physical_page_status status=physical_page_allocate(pool->allocator,&address);
    if (status) {
        if (status!=PHYSICAL_PAGE_STATUS_EMPTY) __builtin_trap();
        kernel_heap_release(pool->heap,version);
        return NULL;
    }
    unsigned old=__atomic_fetch_add(&pool->references,1,__ATOMIC_ACQ_REL);
    if (!old || old==UINT32_MAX) __builtin_trap();
    void *data;
    if (physical_page_map_owned(pool->allocator,address,&data)) __builtin_trap();
    *version=(struct cache_version){.pool=pool,.physical=address,.references=1,.data=data};
    return version;
}
static void version_dispose(struct cache_version *version)
{
    struct version_pool *pool=version->pool;
    if (physical_page_release(pool->allocator,version->physical)) __builtin_trap();
    kernel_heap_release(pool->heap,version);
    version_pool_put(pool);
}
static void version_retain(void *owner)
{
    struct cache_version *version=owner;
    unsigned old=__atomic_fetch_add(&version->references,1,__ATOMIC_ACQ_REL);
    if (!old || old==UINT32_MAX) __builtin_trap();
}
/* A detached list still owns one pool reference per version. Keep a bounded
 * prefix in the pool; freeing the rest may enter the allocator. */
static void version_idle_return(struct version_pool *pool,struct cache_version *list)
{
    if (!list) return;
    {
        KERNEL_RAW_SCOPE(guard,&pool->lock);
        if (!pool->closed && pool->idle_count<pool->idle_limit) {
            struct cache_version *first=list,*tail=list;
            size_t count=1,available=pool->idle_limit-pool->idle_count;
            while (tail->next && count<available) {
                tail=tail->next;count++;
            }
            list=tail->next;
            tail->next=pool->idle;pool->idle=first;pool->idle_count+=count;
            /* version_wait() registers under this same pool lock. */
            if (kernel_wait_queue_registrations(&pool->ready)) cache_wake(&pool->ready);
        }
    }
    while (list) {
        struct cache_version *version=list;
        list=version->next;
        version_dispose(version);
    }
}

static int version_drop(struct cache_version *version,int notify,struct cache_version **idle)
{
    unsigned old=__atomic_fetch_sub(&version->references,1,__ATOMIC_ACQ_REL);
    if (!old) __builtin_trap();
    if (old!=1) return 0;
    struct kernel_writeback_domain *domain=version->domain;
    int returned=domain!=NULL;
    if (domain) {
        version->domain=NULL;domain_charge(&domain->version_bytes,version_bytes(),0);
        if (notify) group_returned(domain->group);
        kernel_writeback_domain_put(domain);
    }
    version->next=*idle;
    *idle=version;
    return returned;
}
static void version_release(void *owner)
{
    struct cache_version *version=owner,*idle=NULL;
    struct version_pool *pool=version->pool;
    (void)version_drop(version,1,&idle);
    version_idle_return(pool,idle);
}
/* Detach only idle owners under the raw lock. Physical/heap releases can take
 * lower-ranked allocator locks and therefore always happen after unlocking. */
static uint64_t version_pool_reclaim(struct version_pool *pool,uint64_t target)
{
    uint64_t released=0;
    while (released<target) {
        struct cache_version *retired=NULL;
        unsigned count=0;
        {
            KERNEL_RAW_SCOPE(guard,&pool->lock);
            /* 池可以容纳多批版本；扩大保留量不扩大一次关中断摘链。 */
            while (pool->idle && pool->idle_count>pool->reserve &&
                   count<64 && count<target-released) {
                struct cache_version *version=pool->idle;
                pool->idle=version->next; pool->idle_count--;
                version->next=retired; retired=version; count++;
            }
        }
        if (!count) break;
        while (retired) {
            struct cache_version *version=retired;retired=version->next;
            version_dispose(version);
        }
        released+=count;
    }
    return released;
}
static void version_pool_close(struct version_pool *pool)
{
    {
        KERNEL_RAW_SCOPE(guard,&pool->lock);
        if (pool->closed) __builtin_trap();
        pool->closed=1;pool->reserve=0;
    }
    enum kernel_scheduler_status status=kernel_wait_queue_close(&pool->ready);
    if (status && status!=KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED) __builtin_trap();
    (void)version_pool_reclaim(pool,UINT64_MAX);
    version_pool_put(pool);
}
/* One lock acquisition per available batch. Detached entries are exclusively
 * owned here, including through activation and later allocation failures. */
static struct cache_version *version_idle_take(struct version_pool *pool,size_t maximum)
{
    if (!maximum) return NULL;
    KERNEL_RAW_SCOPE(guard,&pool->lock);
    if (pool->closed) __builtin_trap();
    struct cache_version *head=pool->idle,*tail=head;
    if (!tail) return NULL;
    size_t count=1;
    while (tail->next && count<maximum) {
        tail=tail->next;count++;
    }
    pool->idle=tail->next;tail->next=NULL;pool->idle_count-=count;
    return head;
}
static struct cache_version *version_take_from(struct version_pool *pool,
    struct cache_version **idle,struct kernel_vfs_node *node)
{
    struct cache_version *version=*idle;
    if (version) {
        *idle=version->next;
        version->next=NULL;
        if (__atomic_exchange_n(&version->references,1,__ATOMIC_ACQ_REL)) __builtin_trap();
    } else version=version_new(pool);
    if (version) {
        if (version->domain) __builtin_trap();
        struct kernel_writeback_domain *domain=node->instance->writeback.domain;
        if (domain) {
            kernel_writeback_domain_get(domain);version->domain=domain;
            domain_charge(&domain->version_bytes,version_bytes(),1);
        }
    }
    return version;
}
#if BOAROS_MAX_CPUS > 1
static __attribute__((noinline)) struct cache_version *version_prepare_pages(
    struct version_pool *pool, size_t remaining)
{
    uint64_t addresses[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
    void *headers[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
    unsigned wanted = remaining < PHYSICAL_PAGE_ALLOCATION_BATCH_MAX ?
        (unsigned)remaining : PHYSICAL_PAGE_ALLOCATION_BATCH_MAX;
    unsigned header_count = kernel_heap_allocate_zeroed_batch_nosleep(
        pool->heap, wanted, sizeof(struct cache_version), headers);
    if (!header_count) return NULL;
    unsigned count = physical_page_allocate_batch(pool->allocator, addresses, header_count);
    if (count < header_count)
        kernel_heap_release_small_batch(pool->heap, headers + count, header_count - count);
    if (!count) return NULL;

    unsigned old = __atomic_fetch_add(&pool->references, count, __ATOMIC_ACQ_REL);
    if (!old || old > UINT32_MAX - count) __builtin_trap();
    struct cache_version *list = NULL;
    /* Consume adjacent physical pages in the order supplied by the allocator. */
    while (count) {
        unsigned i = --count;
        struct cache_version *version = headers[i];
        void *data;
        if (physical_page_map_owned(pool->allocator, addresses[i], &data)) __builtin_trap();
        *version = (struct cache_version){.next=list, .pool=pool,
            .physical=addresses[i], .data=data};
        list = version;
    }
    return list;
}
#endif

static struct cache_version *version_take(struct kernel_page_cache *cache,struct kernel_vfs_node *node)
{
    struct version_pool *pool=cache->record->versions;
    struct cache_version *idle=version_idle_take(pool,1);
    return version_take_from(pool,&idle,node);
}
/* No entry writeback qualification or prepared versions may be held here:
 * a foreground borrower may need those entries before returning its version. */
static int version_wait(struct kernel_page_cache *cache)
{
    struct version_pool *pool=cache->record->versions;
    struct kernel_wait_token token={0};
    {
        KERNEL_RAW_SCOPE(guard,&pool->lock);
        if (pool->stopping) return 0;
        if (pool->idle) return 1;
        if (kernel_wait_prepare(&pool->ready,0,0,&token)) __builtin_trap();
    }
    enum kernel_wait_wake_reason reason;
    if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
    return 1;
}
static size_t version_pool_reserve(struct version_pool *pool)
{
    size_t count;
    {
        KERNEL_RAW_SCOPE(guard,&pool->lock);
        pool->stopping=0;
        pool->reserve=BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
        count=pool->idle_count;
    }
    while (count<BOAROS_PAGE_CACHE_WRITEBACK_PAGES) {
        struct cache_version *version=version_new(pool);
        if (!version) break;
        version_release(version);count++;
    }
    if (count>BOAROS_PAGE_CACHE_WRITEBACK_PAGES) count=BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
    {KERNEL_RAW_SCOPE(guard,&pool->lock);pool->reserve=count;}
    return count;
}
static void version_pool_unreserve(struct version_pool *pool)
{
    KERNEL_RAW_SCOPE(guard,&pool->lock);pool->reserve=0;
}
static void version_pool_stop(struct version_pool *pool)
{
    KERNEL_RAW_SCOPE(guard,&pool->lock);
    pool->stopping=1;cache_wake(&pool->ready);
}
static void *version_data(struct cache_version *version)
{
    /* 页由version/pool持续持有；借用期间映射不变，不逐span重查分配器。 */
    return version->data;
}

/* The SMP count shares one word with retirement: a reader can return a live
 * entry without racing the removal that hands the last return to cleanup. */
#define CACHE_USERS_RETIRED UINT32_C(0x80000000)
#define CACHE_USERS_COUNT (CACHE_USERS_RETIRED - 1U)

static inline uint32_t entry_users(const struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS > 1
    return __atomic_load_n(&entry->users,__ATOMIC_ACQUIRE)&CACHE_USERS_COUNT;
#else
    return entry->users;
#endif
}

static inline int entry_retired(const struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS > 1
    return (__atomic_load_n(&entry->users,__ATOMIC_RELAXED)&CACHE_USERS_RETIRED)!=0;
#else
    return entry->retired;
#endif
}

static inline void entry_retire(struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS > 1
    if (__atomic_fetch_or(&entry->users,CACHE_USERS_RETIRED,__ATOMIC_ACQ_REL)&CACHE_USERS_RETIRED)
        __builtin_trap();
#else
    if (entry->retired) __builtin_trap();
    entry->retired=1;
#endif
}

static inline void entry_borrows_add(struct kernel_page_cache_record *record, size_t count)
{
#if BOAROS_MAX_CPUS > 1
    unsigned cpu = kernel_cpu_current()->logical_id;
    __atomic_fetch_add(&record->read_stats[cpu].entry_borrows, (int64_t)count, __ATOMIC_RELAXED);
#else
    uint64_t previous = record->entry_borrows;
    record->entry_borrows += count;
    if (previous > UINT64_MAX-count) __builtin_trap();
#endif
}

/* Acquisition is serialized by the cache index; page references are separate. */
static inline void entry_borrow_indexed(struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS > 1
    if ((__atomic_fetch_add(&entry->users,1,__ATOMIC_RELAXED)&CACHE_USERS_COUNT)==CACHE_USERS_COUNT)
        __builtin_trap();
#else
    if (entry->users == UINT32_MAX) __builtin_trap();
    entry->users++;
#endif
}

static void entry_borrow(struct kernel_page_cache_entry *entry)
{
    entry_borrow_indexed(entry);
    entry_borrows_add(entry->cache->record, 1);
}

#if BOAROS_MAX_CPUS > 1
/* The caller retains the cache record after dropping the last entry borrow. */
static inline bool entry_drop_borrow(struct kernel_page_cache_entry *entry)
{
    uint32_t users=__atomic_fetch_sub(&entry->users,1,__ATOMIC_ACQ_REL);
    if (!(users&CACHE_USERS_COUNT)) __builtin_trap();
    return users==(CACHE_USERS_RETIRED|1U);
}
#endif

static inline int entry_return_locked(struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS > 1
    int last_retired=entry_drop_borrow(entry);
#else
    if (!entry->users) __builtin_trap();
    entry->users--;
    int last_retired=!entry->users && entry->retired;
#endif
    if (last_retired && entry->cache->record->started) {
        entry->cache->record->requested=1; cache_wake(&entry->cache->record->work);
    }
    return last_retired;
}

static inline void entry_borrows_sub(struct kernel_page_cache_record *record, size_t count)
{
#if BOAROS_MAX_CPUS > 1
    unsigned cpu = kernel_cpu_current()->logical_id;
    __atomic_fetch_sub(&record->read_stats[cpu].entry_borrows, (int64_t)count, __ATOMIC_RELEASE);
#else
    if (record->entry_borrows < count) __builtin_trap();
    record->entry_borrows -= count;
#endif
}

static inline int64_t entry_borrows_total(const struct kernel_page_cache_record *record)
{
#if BOAROS_MAX_CPUS > 1
    int64_t total = 0;
    for (unsigned cpu = 0; cpu < BOAROS_MAX_CPUS; cpu++)
        total += __atomic_load_n(&record->read_stats[cpu].entry_borrows, __ATOMIC_ACQUIRE);
    return total;
#else
    return (int64_t)record->entry_borrows;
#endif
}

static int entry_return(struct kernel_page_cache_entry *entry)
{
    int retired = entry_return_locked(entry);
    entry_borrows_sub(entry->cache->record, 1);
    return retired;
}

static void readahead_cancel_node(struct kernel_page_cache *cache, struct kernel_vfs_node *node);
static void group_notify(void *context);
static void group_allocation_notify(void *context, uint64_t available);
static int group_allocation_needs_notify(void *context, uint64_t available);
static void pressure_wait(void *context);
static size_t entry_valid_bytes(const struct kernel_page_cache_entry *entry);

static int cache_live(const struct kernel_page_cache *cache)
{
    return cache && cache->state == KERNEL_PAGE_CACHE_LIVE &&
        cache->heap && cache->allocator && cache->record;
}

static void lru_remove(struct kernel_page_cache_record *record,
                       struct kernel_page_cache_entry *entry)
{
    if (record->reclaim_cursor==entry) record->reclaim_cursor=entry->lru_previous;
    if (entry->lru_previous != 0) {
        entry->lru_previous->lru_next = entry->lru_next;
    } else {
        record->lru_head = entry->lru_next;
    }
    if (entry->lru_next != 0) {
        entry->lru_next->lru_previous = entry->lru_previous;
    } else {
        record->lru_tail = entry->lru_previous;
    }
    entry->lru_previous = 0;
    entry->lru_next = 0;
}

static void lru_insert_head(struct kernel_page_cache_record *record,
                            struct kernel_page_cache_entry *entry)
{
    entry->lru_previous = 0;
    entry->lru_next = record->lru_head;
    if (record->lru_head != 0) {
        record->lru_head->lru_previous = entry;
    } else {
        record->lru_tail = entry;
    }
    record->lru_head = entry;
}

#if BOAROS_MAX_CPUS == 1
static void lru_touch(struct kernel_page_cache_record *record,
                      struct kernel_page_cache_entry *entry)
{
    if (entry->dirty_indexed || record->lru_head == entry) {
        return;
    }
    lru_remove(record, entry);
    lru_insert_head(record, entry);
}

/* The caller visited this run from tail to head, the order that produces
 * the same recency list as touching each page separately. */
static void lru_touch_run(struct kernel_page_cache_record *record,
    struct kernel_page_cache_entry *head, struct kernel_page_cache_entry *tail,
    int cursor_in_run)
{
    struct kernel_page_cache_entry *previous = head->lru_previous;
    if (cursor_in_run && (previous || head != tail))
        record->reclaim_cursor = previous ? previous : tail;
    if (!previous) return;
    struct kernel_page_cache_entry *next = tail->lru_next;
    previous->lru_next = next;
    if (next) next->lru_previous = previous;
    else record->lru_tail = previous;
    head->lru_previous = NULL;
    tail->lru_next = record->lru_head;
    record->lru_head->lru_previous = tail;
    record->lru_head = head;
}

struct lru_read_run {
    struct kernel_page_cache_entry *head, *tail;
    int cursor_in_run;
};
static inline void lru_read_run_add(struct kernel_page_cache_record *record,
    struct lru_read_run *run, struct kernel_page_cache_entry *entry)
{
    if (entry->dirty_indexed) return;
    if (!run->head || entry->lru_next != run->head) {
        if (run->head) lru_touch_run(record,run->head,run->tail,run->cursor_in_run);
        run->tail=entry;
        run->cursor_in_run=0;
    }
    run->head=entry;
    run->cursor_in_run|=record->reclaim_cursor==entry;
}
static inline void lru_read_run_finish(struct kernel_page_cache_record *record,
    const struct lru_read_run *run)
{
    if (run->head) lru_touch_run(record,run->head,run->tail,run->cursor_in_run);
}
#endif

/* The inode writer publishes a bounded range for reclaim and snapshot
 * qualification. Only the writer and cache index can change it. */
enum { WRITE_RANGE_SHIFT = 3, WRITE_RANGE_COUNT = (1U << WRITE_RANGE_SHIFT) - 1U };
static inline bool entry_range_writer(const struct kernel_page_cache_entry *entry)
{
#if defined(__loongarch__) && BOAROS_USER_SMP
    uint32_t range = __atomic_load_n(&entry->node->cache_write_range, __ATOMIC_RELAXED);
    return entry->page_index - (range >> WRITE_RANGE_SHIFT) < (range & WRITE_RANGE_COUNT);
#else
    (void)entry;
    return false;
#endif
}

/* A retired entry cannot gain new borrowers. Check under cache protection
 * before its cleanup owner can release the backing page and node. */
static int entry_cleanup_ready(const struct kernel_page_cache_entry *entry)
{
    return !entry_users(entry) &&
        !(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&UINT32_MAX);
}

static int cleanup_release_node(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry)
{
    if (entry->node != 0 &&
        kernel_vfs_node_release(&entry->node) != 0) {
        return 0;
    }
    kernel_heap_release(cache->heap, entry);
    return 1;
}

static int cleanup_entry(struct kernel_page_cache *cache,
                         struct kernel_page_cache_entry *entry,
                         uint64_t *pages_released)
{
    {
        CACHE_SCOPE(guard,cache);
        if (!entry_cleanup_ready(entry)) return 0;
    }
    while (entry->page_references_owned != 0U) {
        (void)physical_page_release(cache->allocator, entry->physical_address);
        entry->page_references_owned--;
        (*pages_released)++;
    }
    entry->physical_address = 0;
    entry->data = NULL;
    return cleanup_release_node(cache,entry);
}

static enum kernel_page_cache_status abandon_entry(
    struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,
    enum kernel_page_cache_status result)
{
    uint64_t pages_released = 0U;

    if (cleanup_entry(cache, entry, &pages_released)) {
        return result;
    }
    { CACHE_SCOPE(guard,cache);
      entry->cleanup_next = cache->record->cleanup_entries;
      cache->record->cleanup_entries = entry; }
    return KERNEL_PAGE_CACHE_STATUS_CLEANUP_REQUIRED;
}

static void take_cleanup_entries(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries)
{
    CACHE_SCOPE(guard,cache);
    *entries=cache->record->cleanup_entries;
    cache->record->cleanup_entries=NULL;
}

static int drain_cleanup_entries(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries, size_t limit, uint64_t *pages_released)
{
    int failed=0;
    while (*entries && limit) {
        struct kernel_page_cache_entry *ready[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned count=0;
        {
            CACHE_SCOPE(guard,cache);
            for (unsigned i=0; *entries && limit && i<PHYSICAL_PAGE_REFERENCE_BATCH_MAX; i++,limit--) {
                struct kernel_page_cache_entry *entry=*entries;
                *entries=entry->cleanup_next;
                if (entry_cleanup_ready(entry)) ready[count++]=entry;
                else {
                    entry->cleanup_next=cache->record->cleanup_entries;
                    cache->record->cleanup_entries=entry;
                    failed=1;
                }
            }
        }
        uint64_t pages[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned used=0;
        for (unsigned i=0;i<count;i++) {
            struct kernel_page_cache_entry *entry=ready[i];
            while (entry->page_references_owned) {
                pages[used++]=entry->physical_address;
                entry->page_references_owned--;
                if (used==PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
                    physical_page_release_batch(cache->allocator,pages,used);
                    *pages_released+=used;
                    used=0;
                }
            }
            entry->physical_address=0;
            entry->data=NULL;
        }
        if (used) {
            physical_page_release_batch(cache->allocator,pages,used);
            *pages_released+=used;
        }
        for (unsigned i=0;i<count;i++) {
            struct kernel_page_cache_entry *entry=ready[i];
            if (!cleanup_release_node(cache,entry)) {
                CACHE_SCOPE(guard,cache);
                entry->cleanup_next=cache->record->cleanup_entries;
                cache->record->cleanup_entries=entry;
                failed=1;
            }
        }
    }
    return !failed;
}

static int drain_entries(struct kernel_page_cache *cache,
                         uint64_t *pages_released)
{
    if (remote_cache_client()) {
        CACHE_SCOPE(guard,cache);
        if (!cache->record->cleanup_entries) return 1;
        /* The shared retired list may own the final reference to a different
         * inode. Its backend close and registry removal remain CPU0 work. */
        cache->record->requested=1;
        cache_wake(&cache->record->work);
        return 0;
    }
    struct kernel_page_cache_entry *entries;
    take_cleanup_entries(cache,&entries);
    return drain_cleanup_entries(cache,&entries,SIZE_MAX,pages_released);
}

#if BOAROS_PAGE_CACHE_DIRTY_AGE
#define DIRTY_DATA_EXPIRE_NS UINT64_C(30000000000)
#define DIRTY_DATA_RETRY_NS UINT64_C(5000000000)

static uint64_t dirty_deadline_after(uint64_t delay)
{
    uint64_t now=kernel_time_monotonic_ns();
    return now>UINT64_MAX-delay?UINT64_MAX:now+delay;
}
#endif
/* The inode queue borrows its dirty entries. One offset tree replaces the
 * dirty chain, so foreground and background select the same ordered windows. */
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
static inline size_t dirty_block_size(const struct kernel_page_cache_entry *entry)
{
    size_t block = entry->node->instance->writeback_block_size;
    if (!block || block >= BOAROS_PAGE_SIZE) return 0;
    return !(block & (block - 1U)) && block >= (BOAROS_PAGE_SIZE >> 6) ? block : 0;
}
static inline uint64_t dirty_block_range(size_t block, size_t begin, size_t end)
{
    if (__builtin_expect(begin >= end, 0)) return 0;
    unsigned shift = (unsigned)__builtin_ctzl(block);
    unsigned first = (unsigned)(begin >> shift);
    unsigned last = (unsigned)((end + block - 1U) >> shift);
    uint64_t mask = last == 64U ? UINT64_MAX : (UINT64_C(1) << last) - 1U;
    return mask & ~((UINT64_C(1) << first) - 1U);
}
#endif
static void publish_cache_page_state(struct kernel_page_cache_entry *entry)
{
    physical_page_publish_cache_state(entry->cache->allocator,entry->physical_address,
        entry->dirty_indexed,entry->writeback);
}

static inline void dirty_charge(struct kernel_page_cache_record *record,
    const struct kernel_vfs_node *node, unsigned pages)
{
    size_t bytes = (size_t)pages * BOAROS_PAGE_SIZE;
    kernel_task_account_write(bytes);
    struct kernel_writeback_domain *domain = node->instance->writeback.domain;
    if (domain) domain_charge(&domain->dirty_bytes, bytes, 1);
    if (record->group) __atomic_fetch_add(&record->group->dirty, pages, __ATOMIC_RELAXED);
}

static inline void dirty_notify_forced(struct kernel_page_cache_record *record)
{
    if (record->started && !record->stopping && record->force_writeback) {
        record->requested=1;
        cache_wake(&record->work);
    }
}

static inline void dirty_update_range(struct kernel_page_cache_entry *entry, size_t begin, size_t end)
{
    if (begin<entry->dirty_begin) entry->dirty_begin=begin;
    if (end>entry->dirty_end) entry->dirty_end=end;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    size_t block=dirty_block_size(entry);
    if (block) entry->dirty_blocks|=dirty_block_range(block,begin,end);
#endif
    entry->generation++;
}

#if BOAROS_MAX_CPUS > 1
#if defined(__loongarch__) && BOAROS_USER_SMP
#define DIRTY_STAGE_RUNS 1
#else
#define DIRTY_STAGE_RUNS 0
#endif
enum { DIRTY_TREE = 1, DIRTY_STAGED = 2, DIRTY_STAGE_MAX = DIRTY_STAGE_RUNS ? 64 : 16 };

#if ARCH_UACCESS_NATIVE || defined(__loongarch__)
/* The inode index protects staging. The first dirty page is registered in
 * the instance queue before later writers can stage pages for this inode. */
static inline void stage_dirty_link(struct kernel_page_cache_entry *entry,
    struct kernel_page_cache_dirty *dirty, size_t begin, size_t end)
{
    entry->dirty_begin=begin;
    entry->dirty_end=end;
    dirty_update_range(entry,begin,end);
    entry->dirty_indexed=DIRTY_STAGED;
    publish_cache_page_state(entry);
    /* Keep sequential writes in file order. Store the tail of a circular
     * list so draining a run can append at the tree's cached right edge.
     * Scalar staging needs only a head and one link store. */
    if (DIRTY_STAGE_RUNS) {
        struct kernel_page_cache_entry *tail=dirty->staged;
        entry->cleanup_next=tail ? tail->cleanup_next : entry;
        if (tail) tail->cleanup_next=entry;
    } else {
        entry->cleanup_next=dirty->staged;
    }
    dirty->staged=entry;
}
static inline void stage_dirty_charge(struct kernel_page_cache_record *record,
    struct kernel_page_cache_dirty *dirty,unsigned previous,unsigned added)
{
    __atomic_fetch_add(&record->staged_dirty_pages,added,__ATOMIC_RELAXED);
    __atomic_store_n(&dirty->staged_count,previous+added,__ATOMIC_RELEASE);
}
static inline void stage_dirty_indexed(struct kernel_page_cache_entry *entry,
    struct kernel_page_cache_dirty *dirty, unsigned count, size_t begin, size_t end)
{
    struct kernel_page_cache_record *record=entry->cache->record;
    dirty_charge(record,entry->node,1);
    stage_dirty_link(entry,dirty,begin,end);
    stage_dirty_charge(record,dirty,count,1);
}
#endif

/* Called with both the cache mutex and the inode index. Staged pages are
 * already dirty and charged. Move their cache-list and ordered-tree links
 * together before selecting or clearing dirty pages. */
static void flush_staged_dirty_indexed(struct kernel_page_cache_record *record,
    struct kernel_page_cache_dirty *dirty)
{
    struct kernel_page_cache_entry *entry=dirty->staged;
    if (!entry) return;
    if (DIRTY_STAGE_RUNS) {
        struct kernel_page_cache_entry *tail=entry;
        entry=tail->cleanup_next;
        tail->cleanup_next=NULL;
    }
    unsigned count=__atomic_load_n(&dirty->staged_count,__ATOMIC_RELAXED);
    dirty->staged=NULL;
    __atomic_store_n(&dirty->staged_count,0,__ATOMIC_RELAXED);
    do {
        struct kernel_page_cache_entry *next=entry->cleanup_next;
        entry->cleanup_next=NULL;
        lru_remove(record,entry);
        if (cache_dirty_insert(&dirty->tree,entry)) __builtin_trap();
        entry->dirty_indexed=DIRTY_TREE;
        entry=next;
    } while (entry);
    dirty->count+=count;
    record->dirty_pages+=count;
    __atomic_fetch_sub(&record->staged_dirty_pages,count,__ATOMIC_RELAXED);
}

static void flush_staged_dirty(struct kernel_page_cache_dirty *dirty)
{
    if (!__atomic_load_n(&dirty->staged_count,__ATOMIC_ACQUIRE)) return;
    struct kernel_page_cache_entry *last=dirty->tree.last;
    CACHE_INDEX_SCOPE(index,last->node);
    flush_staged_dirty_indexed(last->cache->record,dirty);
}
#else
static void flush_staged_dirty(struct kernel_page_cache_dirty *dirty) { (void)dirty; }
#endif

static struct kernel_page_cache_entry *dirty_at_or_after(struct kernel_vfs_node *node,uint64_t index)
{
    struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(node);
    flush_staged_dirty(dirty);
    return dirty_tree_at_or_after(dirty,index);
}

/* The cache mutex owns dirty-tree membership and the instance queue.
 * The inode index guard also serializes the byte range and generation with
 * writers updating an entry that already belongs to the dirty tree. */
static inline bool dirty_mark_entry_indexed(struct kernel_page_cache_entry *entry,
    size_t begin, size_t end, bool account, bool on_lru)
{
    if (__builtin_expect((((uint64_t)(begin >= end) | (uint64_t)(end > BOAROS_PAGE_SIZE)) != 0U), 0))
        __builtin_trap();
    struct kernel_page_cache_record *r=entry->cache->record;
    bool first_dirty=!entry->dirty_indexed;
    if (__builtin_expect(first_dirty, 0)) {
        if (account) dirty_charge(r, entry->node, 1);
        struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(entry->node);
        if (entry->dirty_end) __builtin_trap();
        if (!dirty->count) {
            if (!RB_EMPTY(&dirty->tree) || dirty->queue_next || dirty->queue_previous) __builtin_trap();
#if BOAROS_PAGE_CACHE_DIRTY_AGE
            /* Give ordinary buffered data time to coalesce or be discarded.
             * Pressure and explicit sync can select it before this deadline. */
            dirty->expiry=dirty_deadline_after(DIRTY_DATA_EXPIRE_NS);
            if (!r->dirty_head) {
                r->dirty_deadline=dirty->expiry;
                if (r->started && !r->stopping) cache_wake(&r->work);
            }
#endif
            dirty->queue_previous=r->dirty_tail;
            if (r->dirty_tail) r->dirty_tail->queue_next=dirty; else r->dirty_head=dirty;
            r->dirty_tail=dirty;
        }
        if (on_lru) lru_remove(r,entry);
        if (cache_dirty_insert(&dirty->tree,entry)) __builtin_trap();
        entry->dirty_indexed=1;dirty->count++;r->dirty_pages++;
        entry->dirty_begin=begin;
        entry->dirty_end=end;
        publish_cache_page_state(entry);
    }
    dirty_update_range(entry,begin,end);
    kernel_cpu_offer_read_turn();
    return first_dirty;
}
static inline bool dirty_mark_entry(struct kernel_page_cache_entry *entry,
    size_t begin, size_t end, bool account)
{
    struct kernel_page_cache_record *r=entry->cache->record;
    bool first_dirty;
    {
        CACHE_INDEX_SCOPE(index,entry->node);
        first_dirty=dirty_mark_entry_indexed(entry,begin,end,account,true);
    }
    if (account && __builtin_expect(r->force_writeback != 0, 0)) dirty_notify_forced(r);
    return first_dirty;
}
static void dirty_mark(struct kernel_page_cache_entry *entry, size_t begin, size_t end)
{
    dirty_mark_entry(entry, begin, end, true);
}
static inline void dirty_uncharge(struct kernel_page_cache_record *r,
    const struct kernel_vfs_node *node, size_t pages)
{
    struct kernel_writeback_domain *domain=node->instance->writeback.domain;
    if (domain) domain_charge(&domain->dirty_bytes,pages * BOAROS_PAGE_SIZE,0);
    if (r->group) __atomic_fetch_sub(&r->group->dirty,pages,__ATOMIC_RELAXED);
}

static void dirty_remove_indexed(struct kernel_page_cache_entry *entry)
{
    struct kernel_page_cache_record *r=entry->cache->record;
    struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(entry->node);
#if BOAROS_MAX_CPUS > 1
    /* Preserve the instance-queue anchor when clearing the last tree entry. */
    if (entry->dirty_indexed==DIRTY_STAGED || dirty->count==1)
        flush_staged_dirty_indexed(r,dirty);
#endif
    if (!dirty->count || !r->dirty_pages) __builtin_trap();
    cache_dirty_remove(&dirty->tree,entry);
    entry->dirty_indexed=0;dirty->count--;r->dirty_pages--;
    if (!entry_retired(entry)) lru_insert_head(r,entry);
#if BOAROS_PAGE_CACHE_DIRTY_AGE
    if (!r->dirty_pages) {
        r->dirty_deadline=0;
        if (r->started && !r->stopping) cache_wake(&r->work);
    }
#endif
    if (!dirty->count) {
        if (!RB_EMPTY(&dirty->tree)) __builtin_trap();
        if (r->dirty_cursor==dirty) {r->dirty_cursor=dirty->queue_next;r->dirty_scan_index=0;}
        if (dirty->queue_previous) dirty->queue_previous->queue_next=dirty->queue_next;
        else r->dirty_head=dirty->queue_next;
        if (dirty->queue_next) dirty->queue_next->queue_previous=dirty->queue_previous;
        else r->dirty_tail=dirty->queue_previous;
        dirty->queue_next=dirty->queue_previous=NULL;
    }
    entry->dirty_begin=entry->dirty_end=0;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    entry->dirty_blocks=0;
#endif
}

static void dirty_clear(struct kernel_page_cache_entry *entry)
{
    if (!entry->dirty_indexed) {
        if (entry->dirty_end) __builtin_trap();
        return;
    }
    dirty_remove_indexed(entry);
    dirty_uncharge(entry->cache->record,entry->node,1);
    publish_cache_page_state(entry);
}

static void dirty_round_begin(struct kernel_page_cache_record *r)
{
    if (r->dirty_cursor && r->dirty_remaining) return;
    r->dirty_cursor=r->dirty_head;r->dirty_remaining=r->dirty_pages;r->dirty_scan_index=0;
#if BOAROS_MAX_CPUS > 1
    r->dirty_remaining+=__atomic_load_n(&r->staged_dirty_pages,__ATOMIC_RELAXED);
#endif
}
static int node_pressure(const struct kernel_vfs_node *node,struct kernel_page_cache_record *record,int low)
{
    const struct kernel_writeback_domain *domain=node->instance->writeback.domain;
    if (domain && domain_bytes(domain)>=(domain_limit(domain,low))) return 1;
    return __atomic_load_n(&record->group->dirty,__ATOMIC_RELAXED)>=(low?record->dirty_low:record->dirty_high);
}
#if BOAROS_MAX_CPUS > 1
enum { DIRTY_BATCH_OWNED=1, DIRTY_BATCH_REVISIT=2 };
static void dirty_batch_return(struct kernel_page_cache_record *r,struct kernel_vfs_node *node,int result)
{
    struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(node);
    unsigned state=dirty->batch_state;
    if (!(state&DIRTY_BATCH_OWNED)) __builtin_trap();
    dirty->batch_state=0;
    /* An unchanged failed prefix cannot make progress by requeueing itself.
     * Busy aliases and writers publish their own retry when they release. */
    if (!result && (state&DIRTY_BATCH_REVISIT) && dirty->count && !r->stopping) {
        r->requested=1;
        cache_wake(&r->work);
    }
}
#endif
enum { BACKGROUND_SCAN_PAGES = 64 };

static size_t dirty_batch(struct kernel_page_cache_record *r,struct kernel_page_cache_entry **batch,
    int all,uint64_t expire_through, size_t mapped_capacity)
{
    size_t count=0;unsigned scanned=0;
    size_t snapshot_capacity=r->writeback_capacity<BOAROS_PAGE_CACHE_WRITEBACK_PAGES ?
        r->writeback_capacity : BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
    size_t capacity=snapshot_capacity;
    while (r->dirty_cursor && r->dirty_remaining && scanned<BACKGROUND_SCAN_PAGES && count<capacity) {
        struct kernel_page_cache_dirty *dirty=r->dirty_cursor;
        flush_staged_dirty(dirty);
        if (!dirty->count || RB_EMPTY(&dirty->tree)) __builtin_trap();
        struct kernel_page_cache_entry key={.page_index=r->dirty_scan_index};
        struct kernel_page_cache_entry *entry=RB_NFIND(kernel_page_cache_dirty_tree,&dirty->tree,&key);
        if (!entry) {r->dirty_cursor=dirty->queue_next;r->dirty_scan_index=0;continue;}
        if (count && entry->node!=batch[0]->node) break;
        int skip=!all && !(expire_through && dirty->expiry<=expire_through) &&
            !node_pressure(entry->node,r,1);
#if BOAROS_MAX_CPUS > 1
        if (!skip && dirty->batch_state) {
            dirty->batch_state|=DIRTY_BATCH_REVISIT;
            skip=1;
        }
#endif
        if (skip) {
            /* A prefix of this inode may already have used the round budget.
             * Charging its full size again would hide the next dirty inode. */
            if (!r->dirty_scan_index) {
                uint64_t pages=dirty->count<r->dirty_remaining?dirty->count:r->dirty_remaining;
                r->dirty_remaining-=pages;
            }
            r->dirty_cursor=dirty->queue_next;r->dirty_scan_index=0;scanned++;
            continue;
        }
        if (!count) {
            capacity=snapshot_capacity;
            if (mapped_capacity > capacity && entry->node->instance->ops->writeback_mapped) {
                size_t device_pages=2U * (entry->node->instance->writeback_window_bytes / BOAROS_PAGE_SIZE);
                if (device_pages > capacity)
                    capacity=device_pages < mapped_capacity ? device_pages : mapped_capacity;
            }
        }
        while (entry && r->dirty_remaining && scanned<BACKGROUND_SCAN_PAGES && count<capacity) {
            r->dirty_scan_index=entry->page_index+1;
            r->dirty_remaining--;scanned++;r->statistics.worker_scanned++;
            if (!entry_loading(entry) && !entry->writeback) {
                batch[count++]=entry;entry_borrow(entry);
            }
            entry=RB_NEXT(kernel_page_cache_dirty_tree,&dirty->tree,entry);
        }
        if (!entry) {r->dirty_cursor=dirty->queue_next;r->dirty_scan_index=0;}
    }
    return count;
}

static void retire_index_entry(struct kernel_page_cache_entry *entry)
{
    if (entry->node->cache_read_hint == entry) entry->node->cache_read_hint = NULL;
    entry_retire(entry);
    cache_page_remove(&entry->node->cache_pages,entry);
}

static void unpublish_retired_entry(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry)
{
    struct kernel_page_cache_record *record=cache->record;
    if (entry->dirty_indexed) {
        CACHE_INDEX_SCOPE(index,entry->node);
        dirty_clear(entry);
    } else lru_remove(record,entry);
    record->statistics.current_pages--;
    record->statistics.evictions++;
}

static void remove_retired_entry(struct kernel_page_cache *cache,struct kernel_page_cache_entry *entry)
{
    unpublish_retired_entry(cache,entry);
    entry->cleanup_next=cache->record->cleanup_entries;
    cache->record->cleanup_entries=entry;
}

static void remove_entry(struct kernel_page_cache *cache,
                         struct kernel_page_cache_entry *entry)
{
    if (entry->aliases || read_pending(entry_load_status(entry))) __builtin_trap();
    {
        CACHE_INDEX_SCOPE(index,entry->node);
        retire_index_entry(entry);
    }
    remove_retired_entry(cache,entry);
}

static uint32_t *reclaim_depth(void)
{ return &kernel_io_context_current()->reclaim_depth; }

static bool cache_memory_reclaimable(struct kernel_page_cache_entry *entry)
{
    if (entry_retired(entry)) return false;
    uint32_t refs;
    if (physical_page_reference_count(entry->cache->allocator,entry->physical_address,&refs)
            != PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
    return refs == 1 && !entry->aliases && !entry_users(entry) && !entry_loading(entry) &&
        !entry->writeback && !entry_range_writer(entry) && !entry->writeback_error;
}

static void cache_memory_snapshot(void *context, struct kernel_memory_statistics *out)
{
    struct kernel_page_cache *cache = context;
    if (!cache_live(cache)) return;
    KERNEL_LOCK_SCOPE(guard);
    if (kernel_lock_held(&cache->record->metadata.lock,1) ||
        !kernel_mutex_try_lock(&cache->record->metadata,&guard)) return;
    uint64_t reclaimable = 0;
    {
        struct version_pool *pool=cache->record->versions;
        KERNEL_RAW_SCOPE(guard,&pool->lock);
        if (pool->idle_count>pool->reserve) reclaimable+=(pool->idle_count-pool->reserve)*BOAROS_PAGE_SIZE;
    }
    struct kernel_page_cache_record *record=cache->record;
    out->cached+=record->statistics.current_pages*BOAROS_PAGE_SIZE;
    out->dirty+=record->dirty_pages*BOAROS_PAGE_SIZE;
#if BOAROS_MAX_CPUS > 1
    out->dirty+=__atomic_load_n(&record->staged_dirty_pages,__ATOMIC_RELAXED)*BOAROS_PAGE_SIZE;
#endif
    for (struct kernel_page_cache_entry *e=record->lru_head;e;e=e->lru_next) {
        if (e->writeback) out->writeback += BOAROS_PAGE_SIZE;
        if (cache_memory_reclaimable(e)) reclaimable += BOAROS_PAGE_SIZE;
    }
    for (struct kernel_page_cache_dirty *dirty=record->dirty_head;dirty;dirty=dirty->queue_next) {
        struct kernel_page_cache_entry *e;
        RB_FOREACH(e,kernel_page_cache_dirty_tree,&dirty->tree) {
            if (e->writeback) out->writeback += BOAROS_PAGE_SIZE;
            if (cache_memory_reclaimable(e) && kernel_vfs_node_writeback_allowed(e->node))
                reclaimable += BOAROS_PAGE_SIZE;
        }
    }
    out->reclaimable += reclaimable;
}

static void group_snapshot(void *context, struct kernel_memory_statistics *out)
{
    struct page_cache_group *group = context;
    KERNEL_LOCK_SCOPE(walk);
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    if ((held && held->lock->rank>=group->walk.lock.rank) ||
        !kernel_mutex_try_lock(&group->walk,&walk)) return;
    for (struct kernel_page_cache_record *r = group->head; r; r = r->next)
        cache_memory_snapshot(r->owner, out);
    uint64_t reclaimable = out->reclaimable;
    uint64_t low = physical_page_total(group->allocator) / 50;
    if (!low) low = 1;
    low *= BOAROS_PAGE_SIZE;
    uint64_t keep = reclaimable / 2 < low ? reclaimable / 2 : low;
    uint64_t available = out->free > low ? out->free - low : 0;
    available += reclaimable - keep;
    out->available = available < out->total ? available : out->total;
}



static uint64_t reclaim_clean_pages(struct kernel_page_cache *,uint64_t,int,struct kernel_cgroup *,int);

static uint64_t group_reclaim(void *context, uint64_t target)
{
    struct page_cache_group *g=context;
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    /* Directory retirement closes real inodes. Do it before the group walk
     * and only from an allocation caller without lower-level qualifications. */
    uint64_t released=held || kernel_io_context_current()->user_pins ||
        kernel_io_context_current()->cache_writes ? 0 :
        kernel_vfs_reclaim_clean(g->allocator,target);
    if (released>=target) return released;
    KERNEL_LOCK_SCOPE(walk);
    if (held && held->lock->rank>=g->walk.lock.rank) return released;
    kernel_mutex_lock(&g->walk,&walk);
    struct kernel_page_cache_record *first=g->cursor?g->cursor:g->head,*r=first;
    if (!r) return released;
    do {
        released+=kernel_page_cache_reclaim(r->owner,target-released);
        r=r->next?r->next:g->head;
    } while (released<target && r!=first);
    /* Global pressure must exhaust unprotected pages across mounts before
     * taking a protected page from the first mount. */
    if (released<target && kernel_memory_control_active()) {
        do {
            released+=reclaim_clean_pages(r->owner,target-released,1,NULL,1);
            r=r->next?r->next:g->head;
        } while (released<target && r!=first);
    }
    g->cursor=r;
    return released;
}

static void group_put(struct page_cache_group *g)
{
    uint64_t previous=__atomic_fetch_sub(&g->refs,1,__ATOMIC_ACQ_REL);
    if (!previous) __builtin_trap();
    if (previous==1) kernel_heap_release(g->heap,g);
}
static void group_retain(void *context)
{
    struct page_cache_group *g=context;
    uint64_t previous=__atomic_fetch_add(&g->refs,1,__ATOMIC_RELAXED);
    if (!previous || previous==UINT64_MAX) __builtin_trap();
}
static void group_release(void *context) { group_put(context); }

static int group_retire_locked(struct page_cache_group *group)
{
    if (group->head || group->domains || group->closing) return 0;
    group->closing=1;return 1;
}
void kernel_writeback_domain_get(void *context)
{
    struct kernel_writeback_domain *domain=context;
    uint64_t old=__atomic_fetch_add(&domain->references,1,__ATOMIC_RELAXED);
    if (!old || old==UINT64_MAX) __builtin_trap();
}
void kernel_writeback_domain_put(void *context)
{
    struct kernel_writeback_domain *domain=context;
    uint64_t references=__atomic_load_n(&domain->references,__ATOMIC_ACQUIRE);
    while (references>1) {
        if (__atomic_compare_exchange_n(&domain->references,&references,references-1,1,
            __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    }
    if (!references) __builtin_trap();
    struct page_cache_group *group=domain->group;int destroy=0,detach=0;
    {
        /* Registry lookup can add an owner. Only the final put needs to
         * serialize with lookup; ordinary version loans stay local. */
        KERNEL_RAW_SCOPE(guard,&group->metadata);
        uint64_t old=__atomic_fetch_sub(&domain->references,1,__ATOMIC_ACQ_REL);
        if (!old) __builtin_trap();
        if (old==1) {
            if (domain->members || domain_bytes(domain)) __builtin_trap();
            struct kernel_writeback_domain **link=&group->domains;
            while (*link!=domain) {if (!*link) __builtin_trap();link=&(*link)->next;}
            *link=domain->next;
            if (!__atomic_fetch_sub(&group->domain_count,1,__ATOMIC_RELAXED)) __builtin_trap();
            domain_shares_locked(group);detach=group_retire_locked(group);destroy=1;
        }
    }
    if (destroy) {
        if (detach && physical_page_allocator_clear_reclaimer(group->allocator)) __builtin_trap();
        if (domain->device) kernel_block_put(domain->device);
        kernel_heap_release(group->heap,domain);group_put(group);
    }
}
int kernel_page_cache_bind_writeback(struct kernel_page_cache *cache,struct kernel_block_device *block,
    int writable,struct kernel_writeback_owner *owner)
{
    if (!cache_live(cache) || !block || !owner || owner->cache) __builtin_trap();
    struct page_cache_group *group=cache->record->group;
    if (!writable) {
        KERNEL_RAW_SCOPE(guard,&group->metadata);
        if (cache->record->mounts==UINT32_MAX) __builtin_trap();
        cache->record->mounts++;*owner=(struct kernel_writeback_owner){.cache=cache};return 0;
    }
    struct kernel_block_device *device=kernel_block_pressure_device(block);
    struct kernel_writeback_domain *candidate=NULL,*domain;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(cache->heap,1,sizeof(*candidate),(void **)&candidate);
    if (status) {
        if (device) kernel_block_put(device);
        if (status!=KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
        return -KERNEL_ENOMEM;
    }
    {
        KERNEL_RAW_SCOPE(guard,&group->metadata);
        for (domain=group->domains;domain;domain=domain->next) if (domain->device==device) break;
        if (!domain) {
            domain=candidate;candidate=NULL;domain->group=group;domain->device=device;device=NULL;
            domain->next=group->domains;group->domains=domain;group_retain(group);
            __atomic_fetch_add(&group->domain_count,1,__ATOMIC_RELAXED);
            domain->references=1;domain_shares_locked(group);
        } else kernel_writeback_domain_get(domain);
        *owner=(struct kernel_writeback_owner){.domain=domain,.cache=cache,.next=domain->members};
        domain->members=owner;
        if (cache->record->mounts==UINT32_MAX) __builtin_trap();
        cache->record->mounts++;
    }
    if (candidate) kernel_heap_release(cache->heap,candidate);
    if (device) kernel_block_put(device);
    group_notify(group);return 0;
}
void kernel_page_cache_unbind_writeback(struct kernel_writeback_owner *owner)
{
    if (!owner->cache) return;
    struct kernel_writeback_domain *domain=owner->domain;
    struct kernel_page_cache_record *record=owner->cache->record;
    {
        KERNEL_RAW_SCOPE(guard,&record->group->metadata);
        if (!record->mounts) __builtin_trap();
        record->mounts--;
        if (domain) {
            struct kernel_writeback_owner **link=&domain->members;
            while (*link!=owner) {if (!*link) __builtin_trap();link=&(*link)->next;}
            *link=owner->next;
        }
        *owner=(struct kernel_writeback_owner){0};
    }
    if (domain) kernel_writeback_domain_put(domain);
}
void kernel_writeback_domain_snapshot(const struct kernel_writeback_owner *owner,struct kernel_writeback_statistics *out)
{
    const struct kernel_writeback_domain *domain=owner->domain;
    if (!domain || !out) __builtin_trap();
    *out=(struct kernel_writeback_statistics){.physical=domain->device!=NULL,
        .device=domain->device?domain->device->device_number:0,
        .dirty_bytes=__atomic_load_n(&domain->dirty_bytes,__ATOMIC_RELAXED),
        .version_bytes=__atomic_load_n(&domain->version_bytes,__ATOMIC_RELAXED),
        .metadata_bytes=__atomic_load_n(&domain->metadata_bytes,__ATOMIC_RELAXED),
        .high_bytes=domain_limit(domain,0),.low_bytes=domain_limit(domain,1)};
}

static uint64_t group_dirty(struct page_cache_group *g)
{ return __atomic_load_n(&g->dirty,__ATOMIC_RELAXED); }



static void group_complete(struct kernel_page_cache_record *r,int progress)
{
    struct page_cache_group *g=r->group;
    if (!g) return;
    {
        KERNEL_RAW_SCOPE(guard,&g->metadata);
        if (progress) g->progressed++;
        if (r->wait_round && r->wait_round==g->round) {
            if (!g->pending) __builtin_trap();
            g->pending--;
        }
        r->wait_round=0;
    }
    cache_wake(&g->progress);
}

static void group_unregister(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_record *r=cache->record;
    struct page_cache_group *g=r->group;
    int detach;
    {
        KERNEL_LOCK_SCOPE(walk);kernel_mutex_lock(&g->walk,&walk);
        {
            KERNEL_RAW_SCOPE(guard,&g->metadata);
            struct kernel_page_cache_record **link=&g->head;
            while (*link!=r) link=&(*link)->next;
            *link=r->next;
            if (g->cursor==r) g->cursor=r->next?r->next:g->head;
            detach=group_retire_locked(g);
        }
        if (detach && physical_page_allocator_clear_reclaimer(cache->allocator)) __builtin_trap();
        r->group=NULL;
    }
    group_put(g);
}

static enum kernel_page_cache_status cache_init(
    struct kernel_page_cache *cache,
    struct kernel_heap *heap,
    struct physical_page_allocator *allocator)
{
    struct kernel_page_cache_record *record;
    enum kernel_heap_status heap_status;

    if (cache == 0 || heap == 0 || allocator == 0 ||
        cache->state != KERNEL_PAGE_CACHE_EMPTY || cache->heap != 0 ||
        cache->allocator != 0 || cache->record != 0 ||
        !physical_page_allocator_is_finalized(allocator)) {
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    }
    if ((!heap->initialized || heap->page_allocator != allocator))
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*record),
                                              (void **)&record);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY
                   ? KERNEL_PAGE_CACHE_STATUS_NO_MEMORY
                   : KERNEL_PAGE_CACHE_STATUS_STATE;
    }
    record->versions=version_pool_new(heap,allocator);
    if (!record->versions) {
        kernel_heap_release(heap,record);
        return KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
    }
    kernel_wait_queue_init(&record->work);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    record->readahead_slots=READAHEAD_DEFAULT_JOBS;
#if BOAROS_MAX_CPUS > 1
    kernel_mutex_init(&record->readahead_queue,45,(uintptr_t)&record->readahead_queue);
#endif
#endif
    kernel_wait_queue_init(&record->range_progress);
    kernel_wait_queue_init(&record->range_slots);
    record->reads_tail=&record->reads_head;
    record->range_tail=&record->range_head;
    kernel_mutex_init(&record->metadata, 45, (uintptr_t)record);
    cache->heap = heap;
    cache->allocator = allocator;
    cache->record = record;
    cache->state = KERNEL_PAGE_CACHE_LIVE;
    for (;;) {
        struct page_cache_group *group;
        int other;
        {
            KERNEL_RAW_SCOPE(guard,&allocator->lock);
            other=allocator->reclaim_hooks.reclaim && allocator->reclaim_hooks.reclaim!=group_reclaim;
            group=allocator->reclaim_hooks.reclaim==group_reclaim?allocator->reclaim_hooks.context:NULL;
            if (group) group_retain(group);
        }
        if (other) goto failed;
        if (!group) {
            heap_status=kernel_heap_allocate_zeroed(heap,1,sizeof(*group),(void **)&group);
            if (heap_status) goto failed;
            group->allocator=allocator;group->heap=heap;group->refs=1;
            kernel_raw_lock_init(&group->metadata,KERNEL_RAW_RANK_OBJECT);
            /* 聚合遍历只回收clean页，退休node由worker处理；允许后端
             * rank40内的分配先取walk，再取cache45，不递归存储I/O。 */
            kernel_mutex_init(&group->walk,41,(uintptr_t)group);
            kernel_wait_queue_init(&group->progress);
            struct physical_page_reclaim_hooks hooks={.reclaim=group_reclaim,.notify=group_allocation_notify,
                .wants_notification=group_allocation_needs_notify,
                .wait=pressure_wait,.snapshot=group_snapshot,.depth=reclaim_depth,
                .retain=group_retain,.release=group_release,.context=group};
            if (physical_page_allocator_set_reclaimer(allocator,&hooks)) { group_put(group);continue; }
        }
        int installed;
        {
            KERNEL_LOCK_SCOPE(walk);kernel_mutex_lock(&group->walk,&walk);
            { KERNEL_RAW_SCOPE(binding,&allocator->lock);
              installed=allocator->reclaim_hooks.context==group; }
            if (installed) {
                KERNEL_RAW_SCOPE(guard,&group->metadata);
                if (group->closing) installed=0;
                else {
                    record->group=group;record->owner=cache;
                    record->next=group->head;group->head=record;
                }
            }
        }
        if (installed) break;
        group_put(group);
    }
    return KERNEL_PAGE_CACHE_STATUS_OK;
failed:
    version_pool_close(record->versions);
    kernel_heap_release(heap, record);
    *cache = (struct kernel_page_cache){0};
    return heap_status == KERNEL_HEAP_STATUS_EMPTY ? KERNEL_PAGE_CACHE_STATUS_NO_MEMORY
                                                  : KERNEL_PAGE_CACHE_STATUS_STATE;
}

enum kernel_page_cache_status kernel_page_cache_init(
    struct kernel_page_cache *cache, struct kernel_heap *heap,
    struct physical_page_allocator *allocator)
{ return cache_init(cache, heap, allocator); }



int kernel_page_cache_check_domain(const struct kernel_page_cache *cache,
    const struct kernel_heap *heap, const struct physical_page_allocator *allocator)
{
    return cache_live(cache) && cache->record->started && !cache->record->stopping &&
        cache->heap == heap && cache->allocator == allocator;
}

void kernel_page_cache_get_concurrency_state(struct kernel_page_cache *cache,
    struct kernel_page_cache_concurrency_state *out)
{
    if (!cache_live(cache) || !out) __builtin_trap();
    CACHE_SCOPE(guard, cache);
    struct kernel_page_cache_record *r = cache->record;
    int64_t borrows = entry_borrows_total(r);
    *out = (struct kernel_page_cache_concurrency_state){
        .requests_queued = r->requests_queued, .requests_completed = r->requests_completed,
        .entry_borrows = borrows > 0 ? (uint64_t)borrows : 0, .pending = r->read_requests - r->reads_running,
        .deferred_snapshots = r->deferred_snapshots,
        .writeback_rounds = r->completed,
        .running = r->reads_running, .entry_bytes = sizeof(struct kernel_page_cache_entry),
        .record_bytes = sizeof(*r), .request_bytes = sizeof(struct cache_request)+sizeof(struct read_batch_load),
        .execution_request_bytes=sizeof(struct cache_request),
        .index_live=r->statistics.current_pages,
        .executions_queued=r->executions_queued,.executions_completed=r->executions_completed,
        .queue_ns=r->queue_ns,.execute_ns=r->execute_ns,
        .max_queue_ns=r->max_queue_ns,.max_execute_ns=r->max_execute_ns};
}

static enum kernel_page_cache_status lookup_entry(
    struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,
    uint64_t page_index,
    struct kernel_page_cache_entry **entry_out)
{
    if (!cache_live(cache) || !node || !entry_out) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    *entry_out=index_find(node,page_index);
    return *entry_out?KERNEL_PAGE_CACHE_STATUS_OK:KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
}

static void link_alias(struct kernel_page_cache_entry *entry,
                       struct kernel_page_cache_alias *alias)
{
    alias->entry = entry;
    alias->next = entry->aliases;
    alias->previous = &entry->aliases;
    if (alias->next != 0) alias->next->previous = &alias->next;
    __atomic_store_n(&entry->aliases,alias,__ATOMIC_RELEASE);
    __atomic_store_n(&alias->registered,1,__ATOMIC_RELEASE);
}

enum kernel_page_cache_status kernel_page_cache_alias_attach(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t page_index, uint64_t physical_address,
    struct kernel_page_cache_alias *alias, void *owner,
    uint64_t virtual_address,
    int (*rearm)(void *owner, uint64_t virtual_address))
{
    struct kernel_page_cache_entry *entry;
    enum kernel_page_cache_status status;
    if (alias == 0 || alias->entry != 0 || owner == 0 || rearm == 0)
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    CACHE_SCOPE(guard, cache);
    CACHE_INDEX_SCOPE(index,node);
    status = lookup_entry(cache, node, page_index, &entry);
    if (status != KERNEL_PAGE_CACHE_STATUS_OK) return status;
    if (entry->physical_address != physical_address) __builtin_trap();
    alias->owner = owner;
    alias->virtual_address = virtual_address;
    alias->rearm = rearm;
    link_alias(entry, alias);
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

void kernel_page_cache_alias_attach_window(struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file, uint64_t first, unsigned selected,
    const struct kernel_page_cache_alias_binding *bindings)
{
    if (!selected) return;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    CACHE_SCOPE(guard, cache);
    CACHE_INDEX_SCOPE(guard_index,node);
    for (uint64_t index = first; selected; selected >>= 1, index++, bindings++) {
        if (!(selected & 1U)) continue;
        struct kernel_page_cache_entry *entry = bindings->entry;
        if (!entry) entry = index_find(node, index);
        if (!entry || entry->page_index != index || entry_retired(entry) ||
            entry->physical_address != bindings->physical_address) __builtin_trap();
        link_alias(entry, bindings->alias);
    }
}

void kernel_page_cache_alias_clone(struct kernel_page_cache_alias *target,
    const struct kernel_page_cache_alias *source, void *owner)
{
    if (target == 0 || source == 0 || !kernel_page_cache_alias_active(source) ||
        kernel_page_cache_alias_active(target) || owner == 0) __builtin_trap();
    CACHE_SCOPE(guard, source->entry->cache);
    target->owner = owner;
    target->virtual_address = source->virtual_address;
    target->rearm = source->rearm;
    link_alias(source->entry, target);
}

static void alias_borrow(struct kernel_page_cache_alias *alias)
{
    if (!alias) return;
    if (!alias->entry || alias->borrows == UINT32_MAX) __builtin_trap();
    alias->borrows++; entry_borrow(alias->entry);
}
static void alias_return(struct kernel_page_cache_alias *alias)
{
    while (alias) {
        struct kernel_page_cache *cache = alias->entry->cache;
        struct kernel_page_cache_alias *next = 0;
        {
            CACHE_SCOPE(guard, cache);
            if (!alias->borrows) __builtin_trap();
            alias->borrows--; entry_return(alias->entry);
            if (!alias->borrows && !alias->previous) {
                next = alias->retired_next; alias->retired_next = 0;
            }
            cache_wake(&alias->entry->ready);
        }
        alias = next;
    }
}
void kernel_page_cache_alias_hold(struct kernel_page_cache_alias *alias)
{
    if (!alias || !alias->entry) __builtin_trap();
    CACHE_SCOPE(guard,alias->entry->cache); alias_borrow(alias);
}
void kernel_page_cache_alias_put(struct kernel_page_cache_alias *alias)
{ if (!alias || !alias->entry) __builtin_trap(); alias_return(alias); }
void kernel_page_cache_retry_alias(struct kernel_page_cache_alias *alias)
{
    struct kernel_page_cache_entry *entry=alias->entry;
    struct kernel_page_cache *cache=entry->cache;
    CACHE_SCOPE(guard,cache);
    {
        CACHE_INDEX_SCOPE(index,entry->node);
        entry->retry_blocked=0;
    }
    if (cache->record->started && !cache->record->stopping) {
        cache->record->requested=1; cache_wake(&cache->record->work);
    }
}
static void alias_detach_locked(struct kernel_page_cache_alias *alias)
{
    if (!alias->previous || *alias->previous != alias) __builtin_trap();
    __atomic_store_n(alias->previous,alias->next,__ATOMIC_RELEASE);
    if (alias->next) alias->next->previous = alias->previous;
    alias->previous = 0;
    __atomic_store_n(&alias->registered,0,__ATOMIC_RELEASE);
    if (!alias->borrows) {
        alias->entry = 0;
        alias->next = 0;
        return;
    }
    /* Keep the entry and the retired successor live until drain and the
     * outstanding callbacks have finished, respectively. */
    entry_borrow(alias->entry);
    alias->retired_next = alias->next;
    alias_borrow(alias->retired_next);
}

void kernel_page_cache_alias_detach(struct kernel_page_cache_alias *alias)
{
    CACHE_SCOPE(guard, alias->entry->cache);
    alias_detach_locked(alias);
}

void kernel_page_cache_alias_detach_batch(struct kernel_page_cache_alias **aliases,
    unsigned count)
{
    for (unsigned i = 0; i < count;) {
        struct kernel_page_cache *cache = aliases[i]->entry->cache;
        CACHE_SCOPE(guard, cache);
        do {
            alias_detach_locked(aliases[i++]);
        } while (i < count && aliases[i]->entry->cache == cache);
    }
}
void kernel_page_cache_alias_drain(struct kernel_page_cache_alias *alias)
{
    if (!alias) __builtin_trap();
    if (!alias->entry) return;
    struct kernel_page_cache *cache = alias->entry->cache;
    if (kernel_cpu_current()->raw_locks || kernel_lock_held(&alias->entry->node->io_lock,0)) __builtin_trap();
    for (;;) {
        struct kernel_wait_token token = {0};
        {
            CACHE_SCOPE(guard, cache);
            if (alias->previous) __builtin_trap();
            if (!alias->borrows) {
                entry_return(alias->entry);
                *alias = (struct kernel_page_cache_alias){0};
                break;
            }
            if (kernel_wait_prepare(&alias->entry->ready,0,0,&token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
}
/* 调用者在关闭写入的同一保护内取得首个alias借用。 */
static int rearm_aliases(struct kernel_page_cache_entry *entry,struct kernel_page_cache_alias *alias)
{
    struct kernel_page_cache *cache = entry->cache;
    while (alias) {
        int active;
        { CACHE_SCOPE(guard,cache); active = alias->previous != 0; }
        int result=active ? alias->rearm(alias->owner,alias->virtual_address) : 0;
        if (result) {
            if (result!=-KERNEL_EBUSY) __builtin_trap();
            alias_return(alias); return result;
        }
        struct kernel_page_cache_alias *next;
        {
            CACHE_SCOPE(guard,cache);
            next = alias->previous ? alias->next : alias->retired_next;
            alias_borrow(next);
        }
        alias_return(alias); alias = next;
    }
    return 0;
}
void kernel_page_cache_alias_mark_dirty(struct kernel_page_cache_alias *alias)
{
    if (!alias || !alias->entry || !alias->previous) __builtin_trap();
    struct kernel_page_cache_entry *entry = alias->entry;
    struct kernel_page_cache *cache = entry->cache;
    {
        CACHE_SCOPE(guard,cache);
        size_t end = entry_valid_bytes(entry);
        if (!end) __builtin_trap();
        dirty_mark(entry,0,end);
    }
    kernel_page_cache_notify_dirty_node(cache,entry->node);
}
#define CACHE_WRITES_CLOSED (UINT64_C(1)<<63)
#define CACHE_ENTRY_CLOSED  (UINT64_C(1)<<62)
#define CACHE_WRITES_MASK (CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED | UINT32_MAX)
static int writer_begin(struct kernel_page_cache_entry *entry,
    struct kernel_page_cache_write_borrow *borrow)
{
    if (!borrow || borrow->registration) __builtin_trap();
    uint64_t state = __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE);
    for (;;) {
        if (state & ~CACHE_WRITES_MASK || (uint32_t)state == UINT32_MAX) __builtin_trap();
        if (state & (CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED)) return 0;
        if (__atomic_compare_exchange_n(&entry->writes,&state,state+1,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) break;
    }
    struct kernel_io_context *owner = kernel_io_context_current();
    *borrow = (struct kernel_page_cache_write_borrow){.entry=entry,.owner=owner,
        .registration=borrow,.next=owner->cache_writes};
    owner->cache_writes = borrow;
    return 1;
}
enum kernel_page_cache_status kernel_page_cache_alias_write_begin(
    struct kernel_page_cache_alias *alias, struct kernel_page_cache_write_borrow *borrow)
{
    if (!alias || !kernel_page_cache_alias_active(alias) || !alias->entry || !borrow) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    return writer_begin(alias->entry,borrow) ? KERNEL_PAGE_CACHE_STATUS_OK : KERNEL_PAGE_CACHE_STATUS_BUSY;
}
static void writer_end_indexed(struct kernel_page_cache_write_borrow *borrow)
{
    if (!borrow || borrow->registration != borrow || borrow->owner != kernel_io_context_current()) __builtin_trap();
    struct kernel_page_cache_entry *entry = borrow->entry;
    struct kernel_io_context *owner = borrow->owner;
    struct kernel_page_cache_write_borrow **link = &owner->cache_writes;
    while (*link && *link != borrow) link = &(*link)->next;
    if (*link != borrow) __builtin_trap();
    uint64_t state = __atomic_fetch_sub(&entry->writes,1,__ATOMIC_RELEASE);
    if (state & ~CACHE_WRITES_MASK || !(uint32_t)state) __builtin_trap();
    *link = borrow->next; *borrow = (struct kernel_page_cache_write_borrow){0};
    if ((state & (CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED)) && (uint32_t)state == 1) cache_wake(&entry->ready);
    if ((uint32_t)state==1 && entry->retry_blocked) {
        entry->retry_blocked=0;
        if (entry->cache->record->started && !entry->cache->record->stopping) {
            entry->cache->record->requested=1; cache_wake(&entry->cache->record->work);
        }
    }
    if ((uint32_t)state==1 && entry_retired(entry) && entry->cache->record->started) {
        entry->cache->record->requested=1; cache_wake(&entry->cache->record->work);
    }
}
static void writer_end_locked(struct kernel_page_cache_write_borrow *borrow)
{
    CACHE_INDEX_SCOPE(index,borrow->entry->node);
    writer_end_indexed(borrow);
}

#if BOAROS_MAX_CPUS > 1
static bool finish_dirty_write(struct kernel_page_cache_entry *entry,
    struct kernel_page_cache_write_borrow *writer, size_t begin, size_t end)
{
    struct kernel_page_cache_record *record=entry->cache->record;
    CACHE_INDEX_SCOPE(index,entry->node);
    if (!entry->dirty_indexed || entry_retired(entry) || entry->retry_blocked ||
        entry_load_status(entry)!=KERNEL_PAGE_CACHE_STATUS_OK ||
        __atomic_load_n(&record->force_writeback,__ATOMIC_ACQUIRE))
        return false;
    /* A previously captured writeback version can finish after this write.
     * Advancing the generation keeps that completion from cleaning new data. */
    dirty_update_range(entry,begin,end);
    writer_end_indexed(writer);
    entry_return(entry);
    return true;
}
#endif
void kernel_page_cache_write_end(struct kernel_page_cache_write_borrow *borrow)
{
    if (!borrow || !borrow->entry) __builtin_trap();
    CACHE_SCOPE(guard,borrow->entry->cache);
    writer_end_locked(borrow);
}
enum kernel_page_cache_status kernel_page_cache_wait_writable(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,uint64_t index,uint64_t physical)
{
    struct kernel_page_cache_entry *entry;
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    { CACHE_SCOPE(guard,cache);
      CACHE_INDEX_SCOPE(guard_index,node);
      enum kernel_page_cache_status status=lookup_entry(cache,node,index,&entry);
      if (status) return status;
      if (entry->physical_address != physical) return KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
      entry_borrow(entry); }
    for (;;) {
        struct kernel_wait_token token={0};
        {
            CACHE_SCOPE(guard,cache);
            if (entry_retired(entry) || !(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED))) break;
            if (kernel_wait_prepare(&entry->ready,0,0,&token)) __builtin_trap();
            if (!(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED))) {
                if (kernel_wait_finish(&token)) __builtin_trap();
                break;
            }
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
    { CACHE_SCOPE(guard,cache); entry_return(entry); }
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

static size_t entry_valid_bytes(const struct kernel_page_cache_entry *entry)
{
    uint64_t size = kernel_vfs_node_size(entry->node);
    uint64_t start = entry->page_index << BOAROS_PAGE_SHIFT;
    if (start >= size) return 0;
    return size - start < BOAROS_PAGE_SIZE ? (size_t)(size - start)
                                          : BOAROS_PAGE_SIZE;
}

static inline void note_read_access(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry, int no_reuse)
{
#if BOAROS_MAX_CPUS > 1
    (void)cache;
    /* Reclaim clears the reference bit only under this inode's index lock.
     * Readers also protected by cache metadata cannot race that clear. */
    if (!no_reuse && !__atomic_load_n(&entry->accessed,__ATOMIC_RELAXED))
        __atomic_store_n(&entry->accessed,1,__ATOMIC_RELAXED);
#else
    if (!no_reuse && !entry_retired(entry)) lru_touch(cache->record,entry);
#endif
}

static inline void note_read_hits(struct kernel_page_cache *cache,size_t count)
{
#if BOAROS_MAX_CPUS > 1
    unsigned cpu = kernel_cpu_current()->logical_id;
    __atomic_fetch_add(&cache->record->read_stats[cpu].hits,count,__ATOMIC_RELAXED);
#else
    cache->record->statistics.hits+=count;
#endif
}

static inline void note_read_misses(struct kernel_page_cache *cache,size_t count)
{
#if BOAROS_MAX_CPUS > 1
    unsigned cpu=kernel_cpu_current()->logical_id;
    __atomic_fetch_add(&cache->record->read_stats[cpu].misses,count,__ATOMIC_RELAXED);
#else
    cache->record->statistics.misses+=count;
#endif
}

static inline void note_read_hit(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,int no_reuse)
{
    note_read_access(cache,entry,no_reuse);
    note_read_hits(cache,1);
}

/* 在索引保护内把已完成页交给读取者；物理引用接替entry保护，不必再借用一次entry。 */
static inline void take_read_page(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry, uint64_t *address, size_t *valid, size_t bytes,
    int no_reuse)
{
    if (physical_page_acquire(cache->allocator, entry->physical_address)) __builtin_trap();
    *address = entry->physical_address;
    *valid = bytes;
    note_read_access(cache,entry,no_reuse);
}

/* 批量读取中直接借用entry保护物理页，避免频繁进入分配器获取全局自旋锁。 */
static inline void take_read_page_borrow(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry, uint64_t *address, size_t *valid, void **entry_out, size_t bytes, int no_reuse)
{
    entry_borrow(entry);
    *entry_out = entry;
    *address = entry->physical_address;
    *valid = bytes;
    note_read_access(cache,entry,no_reuse);
}

#if BOAROS_PAGE_SIZE > 4096
static inline int read_cache_open(struct kernel_vfs_node *node);

/* The inode read lock fixes the backing mapping. Only the missing ranges
 * are filled, so accepted writes survive both successful and failed reads. */
static enum kernel_page_cache_status load_partial_page(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry)
{
    struct kernel_vfs_node *node=entry->node;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,0);
    if (!read_cache_open(node)) {
        if (io.lock) kernel_lock_release(&io);
        kernel_file_mapping_wait(node);
        return KERNEL_PAGE_CACHE_STATUS_OK;
    }
    uint32_t begin,end;
    {
        CACHE_SCOPE(start,cache);
        if (entry_retired(entry)) return KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
        if (entry_load_status(entry)!=CACHE_LOAD_PARTIAL ||
            (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED))
            return KERNEL_PAGE_CACHE_STATUS_OK;
        begin=entry->valid_begin;
        end=entry->valid_end;
        /* A stable snapshot may still write out the already valid blocks. */
        __atomic_store_n(&entry->load_status,CACHE_LOAD_PARTIAL_BUSY,__ATOMIC_RELAXED);
    }
    uint64_t offset=entry->page_index<<BOAROS_PAGE_SHIFT;
    size_t valid=entry_valid_bytes(entry);
    int error=0;
    const uint32_t starts[]={0,end}, limits[]={begin,BOAROS_PAGE_SIZE};
    for (unsigned i=0;!error && i<2;i++) {
        size_t first=starts[i],last=limits[i];
        if (first==last) continue;
        size_t length=valid>first?(valid<last?valid:last)-first:0;
        if (length) {
            struct file_read_span span={offset+first,entry->data+first,length,0,0};
            error=kernel_vfs_node_pread_batch(node,&span,1,NULL,NULL,NULL);
            if (!error && (span.error || span.completed!=length))
                error=span.error?span.error:-KERNEL_EIO;
        }
        if (!error && length<last-first)
            memset(entry->data+first+length,0,last-first-length);
    }
    {
        CACHE_SCOPE(publish,cache);
        {
            CACHE_INDEX_SCOPE(index,node);
            __atomic_store_n(&entry->load_status,error?CACHE_LOAD_PARTIAL:KERNEL_PAGE_CACHE_STATUS_OK,
                __ATOMIC_RELAXED);
        }
        cache_wake(&entry->ready);
    }
    return error==-KERNEL_ENOMEM?KERNEL_PAGE_CACHE_STATUS_NO_MEMORY:
        error?KERNEL_PAGE_CACHE_STATUS_IO:KERNEL_PAGE_CACHE_STATUS_OK;
}
#endif

static enum kernel_page_cache_status finish_read_page(
    struct kernel_page_cache *cache, struct kernel_page_cache_entry *entry,
    uint64_t *address, size_t *valid, void **entry_out, int no_reuse)
{
    enum kernel_page_cache_status status;
    int clean = 0;
    for (;;) {
        struct kernel_wait_token token = {0};
        int park=0;
#if BOAROS_MAX_CPUS > 1
        {
            CACHE_INDEX_SCOPE(index,entry->node);
            status=entry_load_status(entry);
            if (!entry_retired(entry) &&
                !(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED)) {
                if (!status) {
                    *entry_out=entry;
                    *address=entry->physical_address;
                    *valid=entry_valid_bytes(entry);
                    note_read_hit(cache,entry,no_reuse);
                    return status;
                }
                if (read_pending(status)) {
                    /* The existing entry borrow keeps the queue alive. A
                     * completion can precede registration, so recheck after
                     * linking the waiter before dropping the index lock. */
                    if (kernel_wait_prepare(&entry->ready,0,0,&token)) __builtin_trap();
                    park=read_pending(entry_load_status(entry)) ||
                        (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED);
                }
            }
        }
        if (!token.task)
#endif
        {
            CACHE_SCOPE(guard, cache);
            status = entry_load_status(entry);
            if (!read_pending(status) && !(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED)) {
#if BOAROS_PAGE_SIZE > 4096
                if (status==CACHE_LOAD_PARTIAL) {
                    kernel_lock_release(&guard);
                    status=load_partial_page(cache,entry);
                    if (!status) continue;
                    CACHE_SCOPE(done,cache);
                    entry_return(entry);
                    break;
                }
#endif
                if (!status) {
                    *entry_out = entry;
                    *address = entry->physical_address;
                    *valid = entry_valid_bytes(entry);
                    note_read_hit(cache,entry,no_reuse);
                } else {
                    entry_return(entry);
                    if (!entry_users(entry) && !entry_retired(entry)) { remove_entry(cache, entry); clean = 1; }
                }
                break;
            }
            if (kernel_wait_prepare(&entry->ready, 0, 0, &token)) __builtin_trap();
            park = read_pending(entry_load_status(entry)) ||
                (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED);
        }
        enum kernel_wait_wake_reason reason;
        if (park && kernel_wait_park(&token, &reason)) __builtin_trap();
        if (kernel_wait_finish(&token)) __builtin_trap();
    }
    if (clean) {
        uint64_t released = 0;
        (void)drain_entries(cache, &released);
    }
    return status;
}

/* 取页资格只覆盖取页；physical ref不冻结内容，MM仍须核对自己的来源epoch。
 * resize关闭在cache保护内建立；整inode截断另外由既有mapping关闭代次表达。 */
static inline int read_cache_open(struct kernel_vfs_node *node)
{
    return !(kernel_file_mapping_snapshot(node) & FILE_MAPPING_CLOSED);
}
static inline int read_entry_ready(struct kernel_page_cache_entry *entry)
{
    return entry_load_status(entry) == KERNEL_PAGE_CACHE_STATUS_OK && !entry_retired(entry) &&
        (!(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED));
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
static struct kernel_page_cache_prediction publish_readahead_locked(struct kernel_page_cache *,
    struct kernel_vfs_node *,uint64_t,unsigned,uint64_t,uint64_t,bool,int);
#endif

int kernel_page_cache_resident(struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file, uint64_t index)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!cache_live(cache) || !node) return 0;
#if BOAROS_MAX_CPUS > 1
    CACHE_INDEX_SCOPE(guard,node);
    if (node->cache_index_closed) return 0;
#else
    CACHE_SCOPE(guard, cache);
#endif
    struct kernel_page_cache_entry *entry=index_find(node,index);
    return entry && !entry_retired(entry) &&
        entry_load_status(entry) == KERNEL_PAGE_CACHE_STATUS_OK;
}

/* The MM retains its PTE. Only the same still-clean cache entry may
 * move to the reclaim end of the list. A private copy is unrelated. */
void kernel_page_cache_cold(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    uint64_t index,uint64_t physical)
{
    if(!cache_live(cache) || !node)return;
    CACHE_SCOPE(guard,cache);
    CACHE_INDEX_SCOPE(tree,node);
    struct kernel_page_cache_entry *entry=index_find(node,index);
    if(!entry || !read_entry_ready(entry) || entry->physical_address!=physical ||
       entry->dirty_indexed)return;
#if BOAROS_MAX_CPUS > 1
    __atomic_store_n(&entry->accessed,0,__ATOMIC_RELAXED);
#endif
    struct kernel_page_cache_record *record=cache->record;
    if(record->lru_tail==entry)return;
    lru_remove(record,entry);
    entry->lru_previous=record->lru_tail;
    record->lru_tail->lru_next=entry;
    record->lru_tail=entry;
}

#if BOAROS_MAX_CPUS == 1
struct cache_read_guard {
    struct kernel_lock_guard lock;
    uintptr_t interrupts;
    bool masked;
};

static inline void cache_read_guard_release(struct cache_read_guard *guard)
{
    if (guard->lock.lock) kernel_lock_release(&guard->lock);
    if (guard->masked) {
        guard->masked = false;
        arch_interrupt_restore(guard->interrupts);
    }
}

/* With interrupts masked on the only CPU, a reserved grant cannot turn
 * into an entered critical section. The writer's guard is installed before
 * acquire returns and removed after its last access to the protected state.
 * A short cache update can use that gap without changing the grant or queue. */
static inline bool cache_metadata_entered(const struct kernel_rwlock *lock)
{
    if (lock->readers) return true;
    const struct kernel_io_context *writer = lock->writer;
    if (writer) {
        for (const struct kernel_lock_guard *held = writer->locks; held; held = held->previous) {
            if (held->lock == lock) return true;
            if (held->lock->rank < lock->rank) break;
        }
    }
    return false;
}

static inline void cache_read_guard_acquire(struct cache_read_guard *guard,
    struct kernel_page_cache *cache, bool bounded)
{
    struct kernel_mutex *metadata = &cache->record->metadata;
    if (bounded) {
        guard->interrupts = arch_interrupt_save();
        guard->masked = true;
        if (!cache_metadata_entered(&metadata->lock)) return;
    }
    kernel_mutex_lock(metadata, &guard->lock);
}

#define CACHE_READ_SCOPE(name, cache, bounded) \
    struct cache_read_guard name __attribute__((cleanup(cache_read_guard_release))) = {0}; \
    cache_read_guard_acquire(&(name), (cache), (bounded))
#else
#define CACHE_READ_SCOPE(name, cache, bounded) CACHE_SCOPE(name, cache)
#endif

static __attribute__((always_inline)) inline enum kernel_page_cache_status lookup_ready(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t index, size_t start, uint64_t *address, size_t *valid, int no_reuse, int nowait,
    size_t prefetch,const void **data)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!cache_live(cache) || !address || !valid || !node)
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
#if BOAROS_MAX_CPUS > 1
    (void)nowait;
    CACHE_INDEX_SCOPE(guard,node);
    if (node->cache_index_closed) return KERNEL_PAGE_CACHE_STATUS_BUSY;
#else
    struct cache_read_guard guard __attribute__((cleanup(cache_read_guard_release))) = {0};
    if (nowait) {
        /* The owner of a reserved grant cannot enter on this CPU while
         * interrupts are masked. Only an entered metadata scope conflicts. */
        guard.interrupts=arch_interrupt_save();
        guard.masked=true;
        if (cache_metadata_entered(&cache->record->metadata.lock))
            return KERNEL_PAGE_CACHE_STATUS_BUSY;
    } else cache_read_guard_acquire(&guard,cache,false);
#endif
    if (!read_cache_open(node)) return KERNEL_PAGE_CACHE_STATUS_BUSY;
    struct kernel_page_cache_entry *entry=index_find_scalar(node,index);
    if (!entry) {
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && BOAROS_MAX_CPUS == 1
        if (prefetch) {
            struct kernel_page_cache_prediction queued=
                publish_readahead_locked(cache,node,index,1,0,0,true,0);
            /* When this read crosses a page boundary, let the same disk
             * batch carry its next page instead of waiting for another call. */
            if (queued.cookie && prefetch>BOAROS_PAGE_SIZE-start && node->detached_read &&
                node->instance->ops->pread_independent && !index_find(node,index+1))
                (void)publish_readahead_locked(cache,node,index+1,1,0,0,true,0);
        }
#else
        (void)prefetch;
#endif
        return KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
    }
    size_t bytes;
    if (!read_entry_ready(entry)) {
        enum kernel_page_cache_status status=entry_load_status(entry);
#if BOAROS_PAGE_SIZE > 4096 && BOAROS_MAX_CPUS == 1
        /* The metadata mutex protects the initialized byte range. A cold
         * fragment on either side does not prevent copying this prefix. */
        if (nowait && status==CACHE_LOAD_PARTIAL && !entry_retired(entry) &&
            !(entry->writes&CACHE_ENTRY_CLOSED)) {
            bytes=entry_valid_bytes(entry);
            if (start>=bytes) return KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE;
            size_t end=bytes<entry->valid_end?bytes:entry->valid_end;
            bool ready=start>=entry->valid_begin && start<end;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            if (prefetch && !ready)
                (void)publish_readahead_locked(cache,node,index,1,0,0,true,0);
#endif
            if (ready) {
                bytes=end;
                goto ready_page;
            }
        }
#else
        (void)start;
#endif
        if (!status
#if BOAROS_PAGE_SIZE > 4096
            || status==CACHE_LOAD_PARTIAL || status==CACHE_LOAD_PARTIAL_BUSY
#endif
        ) return KERNEL_PAGE_CACHE_STATUS_BUSY;
        return status;
    }
    bytes=entry_valid_bytes(entry);
    if (!bytes) return KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE;
#if BOAROS_PAGE_SIZE > 4096 && BOAROS_MAX_CPUS == 1
ready_page:
#endif
    take_read_page(cache,entry,address,valid,bytes,no_reuse);
    if (data) *data=entry->data;
    note_read_hits(cache,1);
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

enum kernel_page_cache_status kernel_page_cache_lookup_ready(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t index, uint64_t *address, size_t *valid, int no_reuse)
{ return lookup_ready(cache,file,index,0,address,valid,no_reuse,0,false,NULL); }

enum kernel_page_cache_status kernel_page_cache_lookup_nowait(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t position,uint64_t *address,size_t *valid,int no_reuse,size_t prefetch,const void **data)
{
    uint64_t index=position>>BOAROS_PAGE_SHIFT;
    enum kernel_page_cache_status status=lookup_ready(cache,file,index,position&BOAROS_PAGE_MASK,
        address,valid,no_reuse,1,prefetch,data);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && BOAROS_MAX_CPUS > 1
    if (prefetch && status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND) {
        KERNEL_LOCK_SCOPE(publish);
        if (kernel_mutex_try_lock(&cache->record->readahead_queue,&publish))
            (void)publish_readahead_locked(cache,kernel_vfs_file_node(file),index,1,0,0,true,-1);
    }
#endif
    return status;
}

enum kernel_page_cache_status kernel_page_cache_lookup(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t index, uint64_t *address, size_t *valid)
{ return kernel_page_cache_lookup_ready(cache,file,index,address,valid,0); }

size_t kernel_page_cache_acquire_read_prefix(struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file, uint64_t position, size_t length,
    uint64_t *addresses, int no_reuse)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    size_t offset=position&BOAROS_PAGE_MASK;
    if (!cache_live(cache) || !node || !addresses || !length ||
        length>KERNEL_PAGE_CACHE_READY_WINDOW*BOAROS_PAGE_SIZE-offset) __builtin_trap();
#if BOAROS_LOCK_DEBUG
    if (!kernel_lock_held(&node->io_lock,0)) __builtin_trap();
#endif
#if BOAROS_MAX_CPUS > 1
    CACHE_INDEX_SCOPE(guard,node);
    if (node->cache_index_closed) return 0;
#else
    CACHE_READ_SCOPE(guard,cache,true);
#endif
    uint64_t size=kernel_vfs_node_size(node);
    if (!read_cache_open(node) || position>=size) return 0;
    if (length>size-position) length=(size_t)(size-position);
    unsigned limit=(offset+length+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT;
    uint64_t first=position>>BOAROS_PAGE_SHIFT;
    struct kernel_page_cache_entry *entry=index_at_or_after(node,first);
    unsigned found=0;
    while (entry && entry->page_index==first+found && read_entry_ready(entry)) {
        addresses[found++]=entry->physical_address;
        note_read_access(cache,entry,no_reuse);
        if (found==limit) break;
        entry=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
    }
    if (!found) return 0;
    /* No entry borrows: each physical reference passes directly to a consumer. */
    physical_page_acquire_batch(cache->allocator,addresses,found);
    note_read_hits(cache,found);
    size_t bytes=found*BOAROS_PAGE_SIZE-offset;
    return bytes<length?bytes:length;
}

unsigned kernel_page_cache_acquire_ready(struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file, uint64_t first, unsigned selected,
    uint64_t *addresses, unsigned capacity, unsigned required,
    struct kernel_page_cache_alias_binding *bindings)
{
    _Static_assert(KERNEL_PAGE_CACHE_READY_WINDOW <= PHYSICAL_PAGE_REFERENCE_BATCH_MAX &&
        PHYSICAL_PAGE_REFERENCE_BATCH_MAX < 32, "bounded cache and physical reference batch");
    if (!selected || !capacity) return 0;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if (!cache_live(cache) || !node || !addresses ||
        selected >> PHYSICAL_PAGE_REFERENCE_BATCH_MAX) __builtin_trap();
#if BOAROS_LOCK_DEBUG
    if (bindings && !kernel_lock_held(&node->io_lock,0)) __builtin_trap();
#endif
#if BOAROS_MAX_CPUS > 1
    CACHE_INDEX_SCOPE(guard, node);
    if (node->cache_index_closed) return 0;
#else
    CACHE_SCOPE(guard, cache);
#endif
    if (!read_cache_open(node)) return 0;
    uint64_t size = kernel_vfs_node_size(node);
    if (!size) return 0;
    uint64_t last = (size - 1) >> BOAROS_PAGE_SHIFT;
    unsigned acquired = 0, count = 0;
#if BOAROS_MAX_CPUS == 1
    struct lru_read_run run={0};
#endif
    struct kernel_page_cache_entry *entry = index_at_or_after(node, first);
    while (entry && count < capacity && entry->page_index - first < PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
        unsigned slot = entry->page_index - first;
        unsigned bit = 1U << slot;
        if (bit > selected || entry->page_index > last) break;
        if ((selected & bit) && read_entry_ready(entry)) {
            addresses[count++] = entry->physical_address;
            acquired |= bit;
            /* File I/O qualification excludes replacement; the physical
             * reference excludes clean reclaim until alias publication. */
            if (bindings) bindings[slot].entry = entry;
#if BOAROS_MAX_CPUS == 1
            if (KERNEL_PAGE_CACHE_READY_WINDOW > 4)
                lru_read_run_add(cache->record,&run,entry);
            else
#endif
            note_read_access(cache, entry, 0);
        }
        if (count == capacity) break;
        entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
    }
#if BOAROS_MAX_CPUS == 1
    lru_read_run_finish(cache->record,&run);
#endif
    if ((acquired & required) != required) return 0;
    physical_page_acquire_batch(cache->allocator, addresses, count);
    if (count) note_read_hits(cache, count);
    return acquired;
}

#if defined(__riscv) && BOAROS_MAX_CPUS > 1
bool kernel_page_cache_try_read_exact(const struct kernel_vfs_file *file, uint64_t position,
    struct kernel_mm *mm, const struct kernel_uaccess_iovec *iov, unsigned vectors, size_t length)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || node->memory || node->hugetlb || node->instance->ops->data_file) return false;
    struct kernel_page_cache *cache=node->instance->page_cache;
    if (!cache_live(cache)) return false;
    unsigned pages=length>>BOAROS_PAGE_SHIFT;
    if (!pages || pages>KERNEL_PAGE_CACHE_READ_BATCH_MAX) __builtin_trap();
    uint64_t physical[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
    const void *data[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
    unsigned ready=0;
    {
        KERNEL_LOCK_SCOPE(io);
        if (!kernel_vfs_node_try_read(node,&io)) return false;
        uint64_t size=kernel_vfs_node_size(node);
        if (position>=size || length>size-position) return false;
        while (ready<pages) {
            unsigned batch=pages-ready;
            if (batch>KERNEL_PAGE_CACHE_READY_WINDOW) batch=KERNEL_PAGE_CACHE_READY_WINDOW;
            unsigned mask=(1U<<batch)-1U;
            if (!kernel_page_cache_acquire_ready(cache,file,(position>>BOAROS_PAGE_SHIFT)+ready,
                mask,physical+ready,batch,mask,NULL)) break;
            ready+=batch;
        }
    }
    bool copied=false;
    if (ready==pages) {
        for (unsigned i=0;i<pages;i++) {
            void *page;
            if (physical_page_map_owned(cache->allocator,physical[i],&page)) __builtin_trap();
            data[i]=page;
        }
        copied=kernel_mm_copy_to_ready_user_iov_pages_exact(mm,iov,vectors,data,pages);
    }
    for (unsigned index=0;index<ready;) {
        unsigned batch=ready-index;
        if (batch>KERNEL_PAGE_CACHE_READY_WINDOW) batch=KERNEL_PAGE_CACHE_READY_WINDOW;
        physical_page_release_batch(cache->allocator,physical+index,batch);
        index+=batch;
    }
    return copied;
}
#endif

#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
static void *take_append_header(struct kernel_page_cache *cache)
{
    if (kernel_cpu_get_boot_count()==1) return NULL;
    struct kernel_page_cache_record *record=cache->record;
    {
        KERNEL_IRQ_SCOPE(irq);
        struct append_header_reserve *reserve=&record->append_headers[kernel_cpu_logical_id()];
        if (reserve->count) return reserve->entries[--reserve->count];
    }
    if (physical_page_available(cache->allocator)<=record->high) return NULL;
    void *headers[APPEND_HEADER_BATCH];
    unsigned count=kernel_heap_allocate_zeroed_batch_nosleep(cache->heap,
        APPEND_HEADER_BATCH,sizeof(struct kernel_page_cache_entry),headers);
    if (!count) return NULL;
    if (count > 1) {
        /* The task may have moved during refill. Publish on its current
         * processor and return any objects that do not fit. */
        unsigned leftovers = count - 1;
        {
            KERNEL_IRQ_SCOPE(irq);
            struct append_header_reserve *reserve=&record->append_headers[kernel_cpu_logical_id()];
            while (leftovers && reserve->count<APPEND_HEADER_BATCH)
                reserve->entries[reserve->count++]=headers[leftovers--];
        }
        if (leftovers) kernel_heap_release_small_batch(cache->heap,headers+1,leftovers);
    }
    return headers[0];
}
#endif

/* Headers and data pages have separate preparation. Neither is visible to
 * readers until commit_read_batch publishes a complete loading owner. */
static enum kernel_page_cache_status allocate_entry_header(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t index,struct kernel_page_cache_entry **output,bool append)
{
    struct kernel_page_cache_entry *entry=NULL;
#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
    if (append) entry=take_append_header(cache);
#else
    (void)append;
#endif
    if (!entry && kernel_heap_allocate_zeroed(cache->heap,1,sizeof(*entry),(void **)&entry))
        return KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
    if (kernel_vfs_node_acquire(node)) {
        kernel_heap_release(cache->heap,entry);return KERNEL_PAGE_CACHE_STATUS_STATE;
    }
    entry->cache=cache;entry->node=node;entry->page_index=index;*output=entry;
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

static unsigned allocate_entry_headers(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, unsigned count, void **headers)
{
    unsigned allocated=kernel_heap_allocate_zeroed_batch_nosleep(cache->heap,
        count,sizeof(struct kernel_page_cache_entry),headers);
    if (!allocated || !kernel_vfs_node_acquire_refs(node,allocated)) return allocated;
    kernel_heap_release_small_batch(cache->heap,headers,allocated);
    return 0;
}

/* A loader losing the publication race still owns all of these pages.
 * Its file or readahead job pins the inode through the batch release. */
static void release_unpublished_reads(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,struct kernel_page_cache_entry *discard)
{
    unsigned released=0;
    while (discard) {
        uint64_t pages[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        void *headers[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned count=0;
        do {
            pages[count]=discard->physical_address;
            headers[count++]=discard;
            discard=discard->cleanup_next;
        } while (discard && count<PHYSICAL_PAGE_REFERENCE_BATCH_MAX);
        physical_page_release_batch(cache->allocator,pages,count);
        kernel_heap_release_small_batch(cache->heap,headers,count);
        released+=count;
    }
    if (released) kernel_vfs_node_release_pinned_refs(node,released);
}

enum cache_page_fill {
    CACHE_PAGE_FILL_CONTENT, CACHE_PAGE_FILL_ZERO, CACHE_PAGE_FILL_APPEND, CACHE_PAGE_FILL_SMALL_APPEND,
};

static enum kernel_page_cache_status allocate_entry(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t index,enum cache_page_fill fill,
    struct kernel_page_cache_entry **output,struct kernel_cgroup *memory_owner)
{
    struct kernel_page_cache_entry *entry;
    enum kernel_page_cache_status status=allocate_entry_header(cache,node,index,&entry,fill==CACHE_PAGE_FILL_SMALL_APPEND);
    if (status) return status;
    int supplied=0;
    if (fill==CACHE_PAGE_FILL_APPEND || fill==CACHE_PAGE_FILL_SMALL_APPEND)
        supplied=physical_page_try_base(cache->allocator,&entry->physical_address);
    if (!supplied && physical_page_allocate(cache->allocator,&entry->physical_address))
        return abandon_entry(cache,entry,KERNEL_PAGE_CACHE_STATUS_NO_MEMORY);
    entry->page_references_owned=1;
    if (memory_owner?kernel_cgroup_memory_charge_owner(cache->allocator,&entry->physical_address,1,memory_owner,0):
        kernel_memory_charge_pages(cache->allocator,&entry->physical_address,1,0,CG_MEM_CACHE))
        return abandon_entry(cache,entry,KERNEL_PAGE_CACHE_STATUS_NO_MEMORY);
    if (physical_page_map_owned(cache->allocator,entry->physical_address,(void **)&entry->data))
        return abandon_entry(cache,entry,KERNEL_PAGE_CACHE_STATUS_STATE);
    if (fill==CACHE_PAGE_FILL_ZERO) memset(entry->data,0,BOAROS_PAGE_SIZE);
    *output=entry;
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

static void prepare_entry_publication(struct kernel_page_cache_entry *entry,
    enum kernel_page_cache_status status)
{
    kernel_wait_queue_init(&entry->ready);
    __atomic_store_n(&entry->load_status,status,__ATOMIC_RELAXED);
}

static inline void account_entry_publication(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,bool clean)
{
    struct kernel_page_cache_record *r=cache->record;
    shadow_refill(r, entry->node, entry->page_index);
    if (clean) lru_insert_head(r,entry);
    r->statistics.insertions++;r->statistics.current_pages++;
    if (r->statistics.current_pages>r->statistics.peak_pages) r->statistics.peak_pages=r->statistics.current_pages;
}

struct read_pages_progress {
    struct kernel_page_cache_entry **entries;
    uint32_t completed;
    bool full_pages;
};
enum { READ_INDEX_BATCH = 8 };

/* The array is private until its loading entries enter the inode index. */
static void prepare_loading_entries(struct kernel_page_cache_entry **entries,unsigned count)
{
    for (unsigned i=0;i<count;i++) {
        struct kernel_page_cache_entry *entry=entries[i];
        kernel_wait_queue_init(&entry->ready);
        entry->load_status=KERNEL_PAGE_CACHE_STATUS_BUSY;
        entry->users=1;
#if BOAROS_USER_SMP
        entry->lru_next=i ? entries[i-1] : NULL;
        entry->lru_previous=i+1<count ? entries[i+1] : NULL;
#endif
    }
}

/* The cache lock excludes other publishers. Link only the range still
 * missing after the race with demand reads, trimming both private ends. */
static void publish_prepared_entries(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    struct kernel_page_cache_entry **entries,unsigned count)
{
    struct kernel_page_cache_record *record=cache->record;
    entry_borrows_add(record,count);
    for (unsigned start=0;start<count;start+=READ_INDEX_BATCH) {
        unsigned limit=start+READ_INDEX_BATCH;
        if (limit>count) limit=count;
        CACHE_INDEX_SCOPE(index,node);
        for (unsigned i=start;i<limit;i++)
            if (cache_page_insert(&node->cache_pages,entries[i])) __builtin_trap();
    }
    if (__atomic_load_n(&node->cache_shadow_count,__ATOMIC_RELAXED))
        for (unsigned i=0;i<count;i++) shadow_refill(record,node,entries[i]->page_index);
#if BOAROS_USER_SMP
    struct kernel_page_cache_entry *head=record->lru_head;
    entries[0]->lru_next=head;
    if (head) head->lru_previous=entries[0];
    else record->lru_tail=entries[0];
    entries[count-1]->lru_previous=NULL;
    record->lru_head=entries[count-1];
#else
    for (unsigned i=0;i<count;i++) lru_insert_head(record,entries[i]);
#endif
    record->statistics.insertions+=count;
    record->statistics.current_pages+=count;
    if (record->statistics.current_pages>record->statistics.peak_pages)
        record->statistics.peak_pages=record->statistics.current_pages;
}

static void publish_loading_entries(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    struct kernel_page_cache_entry **entries,unsigned count)
{
    prepare_loading_entries(entries,count);
    publish_prepared_entries(cache,node,entries,count);
}

static inline enum kernel_page_cache_status read_page_result(const struct file_read_span *span,
    size_t valid)
{
    int error = span->error;
    if (span->completed > span->size) __builtin_trap();
    if (!error && span->completed < valid) error = -KERNEL_EIO;
    if (!error && valid < BOAROS_PAGE_SIZE)
        memset((unsigned char *)span->buffer + valid, 0, BOAROS_PAGE_SIZE - valid);
    return error == -KERNEL_ENOMEM ? KERNEL_PAGE_CACHE_STATUS_NO_MEMORY :
        error ? KERNEL_PAGE_CACHE_STATUS_IO : KERNEL_PAGE_CACHE_STATUS_OK;
}
static inline void wake_completed_read(struct kernel_page_cache_entry *entry)
{
#if BOAROS_MAX_CPUS == 1
    /* 同核只有一个执行者。后来登记的读者会在休眠前复查已发布结果。 */
    if (!__atomic_load_n(&entry->ready.registrations,__ATOMIC_RELAXED)) return;
#endif
    cache_wake(&entry->ready);
}
#if BOAROS_MAX_CPUS > 1
static void request_read_retirement(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_record *record=cache->record;
    CACHE_SCOPE(guard,cache);
    if (record->started) { record->requested=1; cache_wake(&record->work); }
}
#endif

static void complete_read_page(void *context, unsigned index, const struct file_read_span *span)
{
    struct read_pages_progress *progress = context;
    struct kernel_page_cache_entry *entry = progress->entries[index];
    size_t valid=progress->full_pages ? BOAROS_PAGE_SIZE : entry_valid_bytes(entry);
    enum kernel_page_cache_status status = read_page_result(span, valid);
    __atomic_store_n(&entry->load_status, (uint32_t)status | CACHE_LOAD_EARLY, __ATOMIC_RELEASE);
    progress->completed |= UINT32_C(1) << index;
    wake_completed_read(entry);
}

/* 单页保持一次同步完成；批量按页发布，生产者借用留到整批DMA排空后归还。 */
static size_t load_read_pages(struct kernel_page_cache *cache, struct kernel_vfs_node *node,
    struct kernel_page_cache_entry **entries, struct file_read_span *spans, size_t count,
    struct kernel_page_cache_read_page **outputs, struct file_read_workspace *workspace,
    struct kernel_file_mapping_state *read_loan)
{
    if (!count) {
        if (read_loan) kernel_file_mapping_return_read(read_loan);
        return 0;
    }
    struct read_pages_progress progress = {.entries=entries,.full_pages=read_loan!=NULL};
    const struct file_read_completion completion = {complete_read_page, &progress};
    int result = kernel_vfs_node_pread_batch(node, spans, count, workspace,
        count > 1 ? &completion : NULL, read_loan), identified = 0;
#if BOAROS_MAX_CPUS > 1
    bool handoff=!result;
    size_t returned=0;
    bool retired=false;
#endif
    for (size_t i = 0; i < count; i++) {
        identified |= spans[i].error != 0;
#if BOAROS_MAX_CPUS > 1
        if (handoff && (spans[i].error || spans[i].completed!=spans[i].size ||
            ((progress.completed & (UINT32_C(1) << i)) && entry_load_status(entries[i]))))
            handoff=false;
#endif
    }
    int clean = 0;
    size_t failed = 0;
    {
#if BOAROS_MAX_CPUS > 1
        KERNEL_LOCK_SCOPE(complete);
        /* Successful reads publish through the inode index. A demand
         * reader takes its pages and the producer returns the rest. */
        if (!handoff)
            kernel_mutex_lock(&cache->record->metadata,&complete);
#else
        CACHE_READ_SCOPE(complete, cache, count <= READ_INDEX_BATCH);
#endif
        note_read_misses(cache,count);
        for (size_t first = 0; first < count; first += READ_INDEX_BATCH) {
            size_t end = count-first>READ_INDEX_BATCH ? first+READ_INDEX_BATCH : count;
            enum kernel_page_cache_status statuses[READ_INDEX_BATCH];
            for (size_t i = first; i < end; i++) {
                struct kernel_page_cache_entry *entry = entries[i];
                struct kernel_page_cache_read_page *output = outputs ? outputs[i] : NULL;
                bool early = (progress.completed & (UINT32_C(1) << i)) != 0;
                size_t valid = progress.full_pages ? BOAROS_PAGE_SIZE :
                    !early || output ? entry_valid_bytes(entry) : 0;
                enum kernel_page_cache_status status;
                /* This producer has finished all callbacks and drained DMA. */
                if (early)
                    status = (enum kernel_page_cache_status)(
                        __atomic_load_n(&entry->load_status, __ATOMIC_RELAXED) & ~CACHE_LOAD_EARLY);
                else {
                    if (result && !identified) spans[i].error = result;
                    status = read_page_result(&spans[i], valid);
                }
                statuses[i-first] = status;
                if (output) {
                    output->status = status;
                    if (!status) {
                        output->entry = entry;
                        output->physical_address = entry->physical_address;
                        output->valid_bytes = valid;
                    }
                }
            }
            {
                /* Final READY clears the early marker. The index lock
                 * publishes the completed bytes to readers as a batch. */
                CACHE_INDEX_SCOPE(index,node);
                for (size_t i = first; i < end; i++)
                    __atomic_store_n(&entries[i]->load_status,statuses[i-first],__ATOMIC_RELAXED);
            }
            for (size_t i = first; i < end; i++) {
                struct kernel_page_cache_entry *entry = entries[i];
                enum kernel_page_cache_status status = statuses[i-first];
#if BOAROS_MAX_CPUS > 1
                if (handoff && (!outputs || !outputs[i])) {
                    if (!(progress.completed & (UINT32_C(1) << i))) wake_completed_read(entry);
                    retired |= entry_drop_borrow(entry);
                    returned++;
                    continue;
                }
#endif
                failed += status != 0;
                if (status || !outputs || !outputs[i]) entry_return(entry);
                if (!(progress.completed & (UINT32_C(1) << i))) wake_completed_read(entry);
                if (status && !entry_users(entry) && !entry_retired(entry)) {
                    remove_entry(cache, entry); clean = 1;
                }
            }
        }
    }
    if (read_loan) kernel_file_mapping_return_read(read_loan);
    if (clean) { uint64_t released = 0; (void)drain_entries(cache, &released); }
#if BOAROS_MAX_CPUS > 1
    if (retired) request_read_retirement(cache);
    if (returned) entry_borrows_sub(cache->record,returned);
#endif
    return failed;
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
/* The cache metadata scope owns the queue. Claimed slots retain their order
 * and stay visible to cancellation until their worker transfers the node pin. */
static struct readahead_job *readahead_next(struct kernel_page_cache_record *r)
{
    for (unsigned slot=r->readahead_head; slot;) {
        struct readahead_job *job=&r->readahead_jobs[slot-1];
        if (!job->active) return job;
        slot=job->next;
    }
    return NULL;
}

static inline bool readahead_job_cancelled(const struct readahead_job *job)
{
    return __atomic_load_n(&job->cancelled,__ATOMIC_RELAXED);
}

static inline void readahead_mark_cancelled(struct readahead_job *job)
{
    __atomic_store_n(&job->cancelled,true,__ATOMIC_RELAXED);
}

/* Called with the cache metadata. A demand read can cover the unclaimed
 * suffix before the worker gets CPU time. Keep the slot live so the worker
 * can still load any remainder after a demand allocation or I/O error. */
static unsigned queued_readahead_pages(struct kernel_page_cache_record *r,
    struct kernel_vfs_node *node, uint64_t first)
{
    for (unsigned slot=r->readahead_head; slot;) {
        struct readahead_job *job=&r->readahead_jobs[slot-1];
        if (job->node==node && !job->active && !readahead_job_cancelled(job) && !job->from_nonblocking_read &&
            first>=job->first && first-job->first<job->pages)
            return job->pages-(unsigned)(first-job->first);
        slot=job->next;
    }
    return 0;
}

static void readahead_remove(struct kernel_page_cache_record *r, struct readahead_job *job)
{
    if (job->previous) r->readahead_jobs[job->previous-1].next=job->next;
    else r->readahead_head=job->next;
    if (job->next) r->readahead_jobs[job->next-1].previous=job->previous;
    else r->readahead_tail=job->previous;
    r->readahead_occupied&=~(UINT32_C(1)<<(job-r->readahead_jobs));
    *job=(struct readahead_job){0};
    r->readahead_pending--;
}

/* Queue slots own one node pin. Callers only mark cancellation; the CPU0
 * worker clears the slot under cache protection and releases its pin outside. */
/* The queue lock serializes cancellation with worker selection. Active
 * jobs check their own cancellation bit. Only a queued job can give a
 * sleeping worker something to retire. */
static void cancel_readahead_locked(struct kernel_page_cache_record *r,
    const struct kernel_vfs_node *node,uint64_t cookie)
{
    bool pending=false;
    for (uint32_t mask=r->readahead_occupied; mask; mask&=mask-1) {
        struct readahead_job *job=&r->readahead_jobs[kernel_first_set_u64(mask)];
        if ((node && job->node!=node) || (cookie && job->cookie!=cookie) ||
            readahead_job_cancelled(job)) continue;
        readahead_mark_cancelled(job);
        if (!job->active) pending=true;
    }
    if (pending && r->readahead_started) cache_wake(&r->readahead_work);
}

static void readahead_cancel_node(struct kernel_page_cache *cache, struct kernel_vfs_node *node)
{
    READAHEAD_SCOPE(cancel, cache);
    cancel_readahead_locked(cache->record,node,0);
}

void kernel_page_cache_cancel_readahead(struct kernel_page_cache *cache, uint64_t cookie)
{
    if (!cache_live(cache) || !cookie) return;
    READAHEAD_SCOPE(cancel, cache);
    cancel_readahead_locked(cache->record,NULL,cookie);
}

static unsigned readahead_resident_prefix(struct kernel_vfs_node *node,uint64_t first,unsigned pages)
{
    CACHE_INDEX_SCOPE(index,node);
    unsigned resident=0;
    struct kernel_page_cache_entry *entry=index_at_or_after(node,first);
    for (;resident<pages;resident++) {
        if (!entry || entry->page_index!=first+resident || entry_loading(entry)) break;
        entry=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
    }
    return resident;
}

static struct kernel_page_cache_prediction publish_readahead_locked(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t first,unsigned pages,uint64_t cookie,uint64_t consumed,
    bool nonblocking,int resident)
{
    const struct kernel_page_cache_prediction none={0};
    struct kernel_page_cache_record *r=cache->record;
    /* Nonblocking callers only want to initiate I/O when a slot is free.
     * The result of rediscovering an existing job would be discarded. */
    if (nonblocking && r->readahead_pending==r->readahead_slots) return none;
    uint64_t size=kernel_vfs_node_size(node);
    if (!r->readahead_started || r->stopping || physical_page_available(cache->allocator)<=r->low) {
        if (cookie) cancel_readahead_locked(r,NULL,cookie);
        return none;
    }
    /* A successor at EOF has no pages. Earlier queued windows still own
     * their valid ranges and can complete for demand readers. */
    if ((first<<BOAROS_PAGE_SHIFT)>=size) return none;
    uint64_t remaining=((size-1)>>BOAROS_PAGE_SHIFT)+1-first;
    if (pages>remaining) pages=(unsigned)remaining;
    struct readahead_job *last=NULL;
    uint64_t covered=0;
    for (uint32_t mask=(nonblocking || cookie)?r->readahead_occupied:0; mask; mask&=mask-1) {
        struct readahead_job *job=&r->readahead_jobs[kernel_first_set_u64(mask)];
        if (nonblocking && job->from_nonblocking_read && job->node==node && !readahead_job_cancelled(job) &&
            first>=job->first && first+pages<=job->first+job->pages)
            return (struct kernel_page_cache_prediction){job->cookie,job->first+job->pages};
        if (cookie && job->cookie==cookie && job->node==node && !readahead_job_cancelled(job)) {
            uint64_t end=job->first+job->pages;
            if (end>covered) {
                covered=end;
                last=job;
            }
        }
    }
    /* A stream may finish reading an entire queued window before the
     * worker claims it. The same slot can then track the next unread range. */
    bool advance_pending=last && !last->active && covered<=consumed && first>=covered;
    if (last && (first<covered || (!last->active && !advance_pending)))
        return (struct kernel_page_cache_prediction){cookie,covered};
    /* Hot scans acknowledge resident coverage without waking a worker that
     * would repeat the same lookups. Publication still rechecks cold entries. */
    if (resident<0) resident=(int)readahead_resident_prefix(node,first,pages);
    if ((unsigned)resident>=pages)
        return (struct kernel_page_cache_prediction){last?cookie:0,first+pages};
    if (advance_pending) {
        last->first=first;
        last->pages=pages;
        return (struct kernel_page_cache_prediction){cookie,first+pages};
    }
    if (r->readahead_pending>=(nonblocking?r->readahead_slots:READAHEAD_DEFAULT_JOBS))
        return last?(struct kernel_page_cache_prediction){cookie,covered}:none;
    uint32_t free=(UINT32_MAX>>(32-r->readahead_slots))&~r->readahead_occupied;
    unsigned slot=kernel_first_set_u64(free);
    struct readahead_job *available=&r->readahead_jobs[slot];
    if (kernel_vfs_node_acquire(node)) __builtin_trap();
    if (!last) {
        if (!++r->readahead_cookie) __builtin_trap();
        cookie=r->readahead_cookie;
    }
    *available=(struct readahead_job){.node=node,.first=first,.pages=pages,
        .memory_owner=kernel_memory_owner_acquire(),
        .cookie=cookie,.from_nonblocking_read=nonblocking,.previous=r->readahead_tail};
    if (r->readahead_tail) r->readahead_jobs[r->readahead_tail-1].next=slot+1;
    else r->readahead_head=slot+1;
    r->readahead_tail=slot+1;
    r->readahead_occupied|=UINT32_C(1)<<slot;
    __atomic_fetch_add(&r->readahead_queued,1,__ATOMIC_RELAXED);
    bool notify=!r->readahead_pending++;
    /* A claimed job can still occupy a slot while its owner waits for I/O.
     * A parked peer can take this newly queued job independently. */
    notify|=r->readahead_overlap;
    if (notify && kernel_wait_queue_registrations(&r->readahead_work)) {
        KERNEL_IRQ_SCOPE(irq);
        if (kernel_wait_queue_wake_one(&r->readahead_work)) __builtin_trap();
    }
    return (struct kernel_page_cache_prediction){available->cookie,first+pages};
}

struct kernel_page_cache_prediction kernel_page_cache_readahead(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t first,unsigned pages,uint64_t cookie,uint64_t consumed)
{
    if (!pages || pages>KERNEL_PAGE_CACHE_STREAM_PAGES) __builtin_trap();
    if (!cache_live(cache) || !node || first>UINT64_MAX>>BOAROS_PAGE_SHIFT)
        return (struct kernel_page_cache_prediction){0};
    int resident=-1;
#if BOAROS_MAX_CPUS > 1
    /* Residency is a hint. Query the inode before serializing readahead
     * queue admission. The loader still validates its range before I/O. */
    uint64_t size=kernel_vfs_node_size(node);
    if ((first<<BOAROS_PAGE_SHIFT)<size) {
        uint64_t available=((size-1)>>BOAROS_PAGE_SHIFT)+1-first;
        unsigned scan=available<pages?(unsigned)available:pages;
        resident=(int)readahead_resident_prefix(node,first,scan);
    } else resident=0;
#endif
    READAHEAD_SCOPE(publish,cache);
    return publish_readahead_locked(cache,node,first,pages,cookie,consumed,false,resident);
}

static int readahead_cancelled(struct kernel_page_cache *cache, struct readahead_job *job)
{
    struct kernel_page_cache_record *r = cache->record;
    if (r->stopping || physical_page_available(cache->allocator) <= r->low) readahead_mark_cancelled(job);
    return readahead_job_cancelled(job);
}

struct stream_completion {
    struct stream_read *work;
    uint64_t first;
    unsigned early;
};

static void complete_stream_span(void *context,unsigned index,const struct file_read_span *span)
{
    struct stream_completion *progress=context;
    unsigned first=(unsigned)((span->offset>>BOAROS_PAGE_SHIFT)-progress->first);
    unsigned pages=(unsigned)(span->completed>>BOAROS_PAGE_SHIFT);
    for (unsigned i=first;i<first+pages;i++) {
        struct kernel_page_cache_entry *entry=progress->work->entries[i];
        __atomic_store_n(&entry->load_status,CACHE_LOAD_EARLY|KERNEL_PAGE_CACHE_STATUS_OK,__ATOMIC_RELEASE);
        wake_completed_read(entry);
    }
    progress->early|=1U<<index;
}

static unsigned finish_stream_span(struct kernel_page_cache *cache,struct stream_read *work,
    uint64_t first,unsigned index,unsigned early)
{
    const struct file_read_span *span=&work->spans[index];
    if (span->completed>span->size) __builtin_trap();
    unsigned start=(unsigned)((span->offset>>BOAROS_PAGE_SHIFT)-first);
    unsigned after=start+(unsigned)(span->size>>BOAROS_PAGE_SHIFT);
    unsigned ready=start+(unsigned)(span->completed>>BOAROS_PAGE_SHIFT);
    struct kernel_vfs_node *node=work->entries[start]->node;
#if BOAROS_MAX_CPUS > 1
    if (ready==after) {
        bool retired=false;
        for (unsigned begin=start;begin<after;begin+=READ_INDEX_BATCH) {
            unsigned end=after-begin>READ_INDEX_BATCH?begin+READ_INDEX_BATCH:after;
            {
                CACHE_INDEX_SCOPE(publish,node);
                for (unsigned i=begin;i<end;i++)
                    __atomic_store_n(&work->entries[i]->load_status,KERNEL_PAGE_CACHE_STATUS_OK,
                        __ATOMIC_RELAXED);
            }
            /* A registered reader either rechecked the loading state before
             * the index publication or now observes the completed page. */
            for (unsigned i=begin;i<end;i++) {
                struct kernel_page_cache_entry *entry=work->entries[i];
                if (kernel_wait_queue_registrations(&entry->ready)) cache_wake(&entry->ready);
                retired|=entry_drop_borrow(entry);
            }
        }
        if (retired) {
            CACHE_SCOPE(notify,cache);
            if (cache->record->started) {
                cache->record->requested=1;
                cache_wake(&cache->record->work);
            }
        }
        entry_borrows_sub(cache->record,after-start);
        return ready-start;
    }
#endif
    for (unsigned begin=start;begin<after;begin+=READ_INDEX_BATCH) {
        CACHE_SCOPE(commit,cache);
        unsigned limit=begin+READ_INDEX_BATCH;
        if (limit>after) limit=after;
        {
            CACHE_INDEX_SCOPE(guard,node);
            for (unsigned i=begin;i<limit;i++)
                __atomic_store_n(&work->entries[i]->load_status,
                    i<ready?KERNEL_PAGE_CACHE_STATUS_OK:KERNEL_PAGE_CACHE_STATUS_NOT_FOUND,
                    __ATOMIC_RELAXED);
        }
        for (unsigned i=begin;i<limit;i++) {
            struct kernel_page_cache_entry *entry=work->entries[i];
            entry_return(entry);
            if (!(early&(1U<<index)) || i>=ready) wake_completed_read(entry);
            if (i>=ready && !entry_retired(entry)) remove_entry(cache,entry);
        }
    }
    return ready-start;
}

/* A logical file run can share one disk submission even when the allocator
 * supplies several separate runs of base pages. */
static unsigned readahead_stream_load(struct kernel_page_cache *cache, struct readahead_job *job,
    uint64_t first, unsigned available, bool fragmented)
{
    struct kernel_vfs_node *node=job->node;
    struct kernel_page_cache_record *record=cache->record;
    const bool mature=fragmented || available>KERNEL_PAGE_CACHE_STREAM_BASE_PAGES/2U;
    unsigned minimum=KERNEL_PAGE_CACHE_READ_BATCH_MAX < KERNEL_PAGE_CACHE_STREAM_BASE_PAGES/2U ?
        KERNEL_PAGE_CACHE_READ_BATCH_MAX : KERNEL_PAGE_CACHE_STREAM_BASE_PAGES/2U;
    if (fragmented && available && available<minimum) minimum=available;
    unsigned skipped=0,pages;
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_vfs_node_try_read(node,&guard) || !read_cache_open(node)) return 0;
    {
#if BOAROS_MAX_CPUS > 1
        CACHE_INDEX_SCOPE(check,node);
        if (node->cache_index_closed) return 0;
#else
        CACHE_SCOPE(check,cache);
#endif
        if (readahead_job_cancelled(job) || record->stopping) return 0;
        uint64_t end=kernel_vfs_node_size(node)>>BOAROS_PAGE_SHIFT;
        if (end>first+available) end=first+available;
        struct kernel_page_cache_entry *next=index_at_or_after(node,first);
        /* Demand may have started the first pages while the job waited.
         * Keep the remaining cold run eligible for one contiguous load. */
        while (first<end && next && next->page_index==first) {
            skipped++;
            first++;
            next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,next);
        }
        if (next && next->page_index<end) end=next->page_index;
        if (end<=first || end-first<minimum) return skipped;
        pages=(unsigned)(end-first);
        if (physical_page_available(cache->allocator)<=record->high+pages) return skipped;
    }

    union foreground_workspace *lease=foreground_workspace_take(cache);
    if (!lease) return skipped;
    struct stream_read *work=&lease->stream;
    unsigned prepared=0,count=0;
    while (prepared<pages && count<READ_STREAM_SPANS) {
        unsigned order=0;
        while ((2U<<order)<=pages-prepared) order++;
        uint64_t physical;
        while (physical_page_try_contiguous(cache->allocator,order,&physical)) {
            if (!mature || !order) goto Prepared;
            order--;
        }
        unsigned run=1U<<order,owned=0;
        void *data;
        if (physical_page_map_owned(cache->allocator,physical,&data)) __builtin_trap();
        if (!job->memory_owner ||
            !kernel_cgroup_memory_charge_owner(cache->allocator,&physical,run,job->memory_owner,1)) {
            while (owned<run) {
                void *headers[PHYSICAL_PAGE_ALLOCATION_BATCH_MAX];
                unsigned batch=run-owned;
                if (batch>PHYSICAL_PAGE_ALLOCATION_BATCH_MAX) batch=PHYSICAL_PAGE_ALLOCATION_BATCH_MAX;
                unsigned allocated=kernel_heap_allocate_zeroed_batch_nosleep(cache->heap,batch,
                    sizeof(struct kernel_page_cache_entry),headers);
                if (!allocated) break;
                for (unsigned i=0;i<allocated;i++,owned++) {
                    struct kernel_page_cache_entry *entry=headers[i];
                    size_t offset=(size_t)owned*BOAROS_PAGE_SIZE;
                    entry->cache=cache;
                    entry->node=node;
                    entry->page_index=first+prepared+owned;
                    entry->data=(unsigned char *)data+offset;
                    entry->physical_address=physical+offset;
                    entry->page_references_owned=1;
                    work->entries[prepared+owned]=entry;
                }
                if (allocated<batch) break;
            }
            if (owned && kernel_vfs_node_acquire_refs(node,owned)) {
                for (unsigned i=0;i<owned;i++) kernel_heap_release(cache->heap,work->entries[prepared+i]);
                owned=0;
            }
        }
        for (unsigned i=owned;i<run;i++)
            (void)physical_page_release(cache->allocator,physical+(uint64_t)i*BOAROS_PAGE_SIZE);
        if (owned) {
            work->spans[count++]=(struct file_read_span){
                (first+prepared)<<BOAROS_PAGE_SHIFT,data,(size_t)owned*BOAROS_PAGE_SIZE,0,0};
            prepared+=owned;
        }
        /* Before the stream grows, leave demand and speculative requests
         * at the original short granularity. */
        if (owned<run || !mature) break;
    }
Prepared:;
    unsigned begin=0,end=0;
    if (prepared>=minimum) {
        prepare_loading_entries(work->entries,prepared);
        CACHE_SCOPE(publish,cache);
        if (!readahead_job_cancelled(job) && !record->stopping &&
            (kernel_vfs_node_size(node)>>BOAROS_PAGE_SHIFT)>=first+prepared) {
            struct kernel_page_cache_entry *next=index_at_or_after(node,first);
            /* A demand load may have won the index race for the head while
             * we were preparing pages. Keep the still-missing range. */
            while (begin<prepared && next && next->page_index==first+begin) {
                begin++;
                next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,next);
            }
            end=prepared;
            if (next && next->page_index-first<end) end=(unsigned)(next->page_index-first);
            if (end-begin<minimum) end=begin;
            if (begin<end)
                publish_prepared_entries(cache,node,work->entries+begin,end-begin);
        }
    }
    struct kernel_page_cache_entry *discard=NULL;
    for (unsigned i=0;i<begin;i++) {
        work->entries[i]->cleanup_next=discard;
        discard=work->entries[i];
    }
    for (unsigned i=end;i<prepared;i++) {
        work->entries[i]->cleanup_next=discard;
        discard=work->entries[i];
    }
    release_unpublished_reads(cache,node,discard);
    if (begin==end) {
        foreground_workspace_put(cache,lease);
        return skipped+begin;
    }
    if (begin || end!=prepared) {
        const uint64_t start=(first+begin)<<BOAROS_PAGE_SHIFT;
        const uint64_t limit=(first+end)<<BOAROS_PAGE_SHIFT;
        unsigned kept=0;
        for (unsigned i=0;i<count;i++) {
            struct file_read_span span=work->spans[i];
            uint64_t span_end=span.offset+span.size;
            if (span_end<=start || span.offset>=limit) continue;
            if (span.offset<start) {
                span.buffer=(unsigned char *)span.buffer+(start-span.offset);
                span.offset=start;
            }
            if (span_end>limit) span_end=limit;
            span.size=(size_t)(span_end-span.offset);
            work->spans[kept++]=span;
        }
        count=kept;
    }

    pages=end-begin;
    struct stream_completion progress={.work=work,.first=first};
    const struct file_read_completion completion={complete_stream_span,&progress};
    (void)kernel_vfs_node_pread_batch(node,work->spans,count,&work->backend,
        (!fragmented && count>1)?&completion:NULL,NULL);
    unsigned complete=0;
    for (unsigned i=0;i<count;i++) complete+=finish_stream_span(cache,work,first,i,progress.early);
    if (complete!=pages) { uint64_t released=0; (void)drain_entries(cache,&released); }
    {
        CACHE_SCOPE(account,cache);
        record->statistics.readahead_batches++;
        note_read_misses(cache,pages);
        record->statistics.readahead_loaded+=complete;
        record->statistics.readahead_failed+=pages-complete;
        if (pages>record->statistics.readahead_peak_pages) record->statistics.readahead_peak_pages=pages;
    }
    foreground_workspace_put(cache,lease);
    return skipped+end;
}

static unsigned prepare_readahead_pages(struct kernel_page_cache *cache,
    const struct readahead_job *plan, struct read_workspace *work,
    uint32_t *missing, unsigned wanted, unsigned first)
{
    uint64_t *pages=work->allocation_pages;
    unsigned owned=physical_page_allocate_batch(cache->allocator,pages,wanted);
    if (!owned) return 0;
    int error=plan->memory_owner ?
        kernel_cgroup_memory_charge_owner(cache->allocator,pages,owned,plan->memory_owner,0) :
        kernel_memory_charge_pages(cache->allocator,pages,owned,0,CG_MEM_CACHE);
    void *headers[READ_INDEX_BATCH];
    unsigned prepared=error ? 0 : allocate_entry_headers(cache,plan->node,owned,headers);
    for (unsigned i=0;i<prepared;i++) {
        uint64_t index=plan->first+kernel_first_set_u64(*missing);
        *missing&=*missing-1;
        struct kernel_page_cache_entry *entry=headers[i];
        entry->cache=cache;
        entry->node=plan->node;
        entry->page_index=index;
        entry->physical_address=pages[i];
        entry->page_references_owned=1;
        if (physical_page_map_owned(cache->allocator,pages[i],(void **)&entry->data)) __builtin_trap();
        work->loads[first+i]=entry;
        work->spans[first+i]=(struct file_read_span){index<<BOAROS_PAGE_SHIFT,entry->data,BOAROS_PAGE_SIZE,0,0};
    }
    if (prepared<owned) physical_page_release_batch(cache->allocator,pages+prepared,owned-prepared);
    return prepared;
}

static void readahead_load(struct kernel_page_cache *cache, struct readahead_job *job,
                            const struct readahead_job *plan)
{
    _Static_assert(KERNEL_PAGE_CACHE_READ_BATCH_MAX<=32U,"readahead window must fit its bitmap");
    KERNEL_LOCK_SCOPE(guard);
    if (!kernel_vfs_node_try_read(plan->node, &guard) || !read_cache_open(plan->node)) {
        readahead_mark_cancelled(job);
        return;
    }
    struct kernel_page_cache_record *r = cache->record;
    union foreground_workspace *lease = foreground_workspace_take(cache);
    if (!lease) return;
    struct kernel_page_cache_entry **entries = lease->read.loads;
    struct file_read_span *spans = lease->read.spans;
    unsigned candidates = 0, count = 0;
    uint32_t missing=0;
#if BOAROS_PAGE_SIZE > 4096 && BOAROS_MAX_CPUS == 1
    struct kernel_page_cache_entry *partial=NULL;
#endif
    {
#if BOAROS_MAX_CPUS > 1
        CACHE_INDEX_SCOPE(lookup,plan->node);
        bool open=!plan->node->cache_index_closed;
#else
        CACHE_SCOPE(lookup,cache);
        bool open=true;
#endif
        if (open && !readahead_job_cancelled(job) && !r->stopping) {
            uint64_t size=kernel_vfs_node_size(plan->node);
            struct kernel_page_cache_entry *next=index_at_or_after(plan->node,plan->first);
            for (unsigned i=0;i<plan->pages;i++) {
                uint64_t index=plan->first+i;
                if (index>UINT64_MAX>>BOAROS_PAGE_SHIFT || (index<<BOAROS_PAGE_SHIFT)>=size)
                    break;
                if (!next || next->page_index>index) {
                    missing|=UINT32_C(1)<<i;
                    continue;
                }
#if BOAROS_PAGE_SIZE > 4096 && BOAROS_MAX_CPUS == 1
                if (plan->from_nonblocking_read && entry_load_status(next)==CACHE_LOAD_PARTIAL) {
                    entry_borrow(next);
                    partial=next;
                    break;
                }
#endif
                next=RB_NEXT(kernel_page_cache_tree,&plan->node->cache_pages,next);
            }
        }
    }
#if BOAROS_PAGE_SIZE > 4096 && BOAROS_MAX_CPUS == 1
    if (partial) {
        kernel_lock_scope_release(&guard);
        foreground_workspace_put(cache,lease);
        (void)load_partial_page(cache,partial);
        CACHE_SCOPE(complete,cache);
        entry_return(partial);
        return;
    }
#endif
    /* Allocation runs outside the cache lock. The commit below checks both
     * the cancellation and any pages published after the snapshot. */
    while (missing) {
        uint64_t free=physical_page_available(cache->allocator);
        if (free<=r->low) break;
        unsigned wanted=0;
        for (uint32_t mask=missing;mask && wanted<READ_INDEX_BATCH && wanted<free-r->low;mask&=mask-1)
            wanted++;
        if (wanted>1) {
            unsigned ready=prepare_readahead_pages(cache,plan,&lease->read,&missing,wanted,candidates);
            if (ready) {
                candidates+=ready;
                continue;
            }
        }
        uint64_t index=plan->first+kernel_first_set_u64(missing);
        struct kernel_page_cache_entry *entry=NULL;
        if (allocate_entry(cache, plan->node, index, CACHE_PAGE_FILL_CONTENT, &entry,plan->memory_owner)) break;
        missing&=missing-1;
        entries[candidates] = entry;
        spans[candidates++] = (struct file_read_span){index << BOAROS_PAGE_SHIFT, entry->data, BOAROS_PAGE_SIZE, 0, 0};
    }
    if (!candidates) {
        foreground_workspace_put(cache,lease);
        return;
    }
    struct kernel_page_cache_entry *discard = NULL;
    {
        CACHE_SCOPE(publish, cache);
        struct kernel_page_cache_entry *next=index_at_or_after(plan->node,entries[0]->page_index);
        for (unsigned i=0;i<candidates;i++) {
            struct kernel_page_cache_entry *entry = entries[i];
            while (next && next->page_index<entry->page_index)
                next=RB_NEXT(kernel_page_cache_tree,&plan->node->cache_pages,next);
            if (readahead_job_cancelled(job) || r->stopping || (next && next->page_index==entry->page_index)) {
                entry->cleanup_next = discard; discard = entry;
            } else {
                entries[count] = entry; spans[count++] = spans[i];
            }
        }
        for (unsigned first=0;first<count;first+=READ_INDEX_BATCH) {
            unsigned batch=count-first>READ_INDEX_BATCH ? READ_INDEX_BATCH : count-first;
            publish_loading_entries(cache,plan->node,entries+first,batch);
        }
    }
    release_unpublished_reads(cache,plan->node,discard);
    /* Demand readers can borrow a loading page under the inode index alone.
     * Check for borrowers and unlink under that same lock. */
    if (readahead_cancelled(cache, job)) {
        unsigned kept = 0;
        {
            CACHE_SCOPE(cancel, cache);
            for (unsigned i = 0; i < count; i++) {
                struct kernel_page_cache_entry *entry = entries[i];
                bool abandon;
                {
                    CACHE_INDEX_SCOPE(index,entry->node);
                    abandon=entry_users(entry)==1;
                    if (abandon) {
                        __atomic_store_n(&entry->load_status,KERNEL_PAGE_CACHE_STATUS_NOT_FOUND,
                            __ATOMIC_RELAXED);
                        entry_return(entry);
                        retire_index_entry(entry);
                    }
                }
                if (abandon) remove_retired_entry(cache,entry);
                else {
                    entries[kept]=entry;
                    spans[kept++]=spans[i];
                }
            }
        }
        count = kept;
        uint64_t released = 0; (void)drain_entries(cache, &released);
    }
    if (!count) { foreground_workspace_put(cache, lease); return; }
    {
        CACHE_SCOPE(submit, cache);
        r->statistics.readahead_batches++;
        if (count > r->statistics.readahead_peak_pages) r->statistics.readahead_peak_pages = count;
    }
    size_t failed = load_read_pages(cache, plan->node, entries, spans, count, NULL, &lease->read.backend, NULL);
    foreground_workspace_put(cache, lease);
    CACHE_SCOPE(complete, cache);
    r->statistics.readahead_failed += failed;
    r->statistics.readahead_loaded += count - failed;
}

static void readahead_run(struct kernel_page_cache *cache,struct readahead_job *job,
    struct readahead_job part)
{
    while (part.pages && !readahead_cancelled(cache,job)) {
        if (part.pages>=KERNEL_PAGE_CACHE_STREAM_BASE_PAGES/2U) {
            unsigned advanced=readahead_stream_load(cache,job,part.first,part.pages,false);
            if (advanced) {
                part.first+=advanced;part.pages-=advanced;
                continue;
            }
        }
        unsigned batch=part.pages>KERNEL_PAGE_CACHE_READ_BATCH_MAX?KERNEL_PAGE_CACHE_READ_BATCH_MAX:part.pages;
        struct readahead_job window=part;window.pages=batch;
        readahead_load(cache,job,&window);
        part.first+=batch;part.pages-=batch;
    }
}

void kernel_page_cache_prefetch_explicit(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t first,unsigned pages)
{
    if (!cache_live(cache) || !pages || pages>KERNEL_PAGE_CACHE_STREAM_PAGES) return;
    if (node->instance->ops->read_execution==KERNEL_VFS_EXECUTION_CPU0 && remote_cache_client()) {
        (void)kernel_page_cache_readahead(cache,node,first,pages,0,0);
        return;
    }
    /* The open file supplies the inode reference. Reuse the bounded loader
     * in the requester, including its mapping exclusion and pressure check. */
    struct readahead_job job={.node=node,.first=first,.pages=pages,.memory_owner=kernel_memory_owner_acquire()};
    readahead_run(cache,&job,job);
    if(job.memory_owner)kernel_cgroup_put(job.memory_owner);
}

static bool retire_readahead_job(struct kernel_page_cache *cache,struct readahead_job *job)
{
    struct kernel_vfs_node *node;
    struct kernel_cgroup *owner;
    struct kernel_page_cache_record *r=cache->record;
    bool more;
    {
        READAHEAD_SCOPE(complete,cache);
        node=job->node;owner=job->memory_owner;
        if (readahead_job_cancelled(job))
            __atomic_fetch_add(&r->readahead_cancelled,1,__ATOMIC_RELAXED);
        more=!job->from_nonblocking_read;
        readahead_remove(r,job);
#if BOAROS_MAX_CPUS == 1
        if (more) more=readahead_next(r)!=NULL;
#else
        more=false;
#endif
    }
    if (kernel_vfs_node_release(&node)) __builtin_trap();
    if(owner) {
        kernel_cgroup_high_readahead(owner);
        kernel_cgroup_put(owner);
    }
    __atomic_fetch_add(&r->readahead_completed,1,__ATOMIC_RELEASE);
    return more;
}

#if BOAROS_MAX_CPUS == 1
static unsigned claim_independent_reads(struct kernel_page_cache *cache,
    struct readahead_job *first,struct kernel_vfs_instance *instance,
    struct readahead_job **jobs,unsigned limit)
{
    CACHE_SCOPE(select,cache);
    struct kernel_page_cache_record *r=cache->record;
    if (r->stopping) return 0;
    unsigned count=0;
    unsigned slot=first?(unsigned)(first-r->readahead_jobs)+1:r->readahead_head;
    while (slot && count<limit) {
        struct readahead_job *job=&r->readahead_jobs[slot-1];
        slot=job->next;
        if (job->active && job!=first) continue;
        if (readahead_job_cancelled(job) || job->memory_owner || !job->from_nonblocking_read || job->pages!=1 ||
            job->node->instance!=instance || !job->node->detached_read ||
            job->first>=kernel_vfs_node_size(job->node)/BOAROS_PAGE_SIZE ||
            index_find(job->node,job->first)) break;
        job->active=true;
        jobs[count++]=job;
    }
    return count;
}

static bool prepare_independent_read(struct kernel_page_cache *cache,
    struct readahead_job *job,struct independent_read *work,unsigned slot,
    struct kernel_page_cache_entry *entry,uint64_t physical)
{
    struct kernel_vfs_node *node=job->node;
    KERNEL_LOCK_SCOPE(inode);
    if (!kernel_vfs_node_try_read(node,&inode) ||
        !read_cache_open(node) || job->first>=kernel_vfs_node_size(node)/BOAROS_PAGE_SIZE)
        return false;
    if (kernel_file_mapping_prepare(node)) return false;
    struct kernel_file_mapping_state *loan=kernel_file_mapping_try_read(node);
    if (loan) {
        void *data;
        if (physical_page_map_owned(cache->allocator,physical,&data)) __builtin_trap();
        CACHE_SCOPE(publish,cache);
        if (!readahead_job_cancelled(job) && !cache->record->stopping && !index_find(node,job->first)) {
            if (kernel_vfs_node_acquire(node)) __builtin_trap();
            entry->cache=cache;
            entry->node=node;
            entry->page_index=job->first;
            entry->physical_address=physical;
            entry->page_references_owned=1;
            entry->data=data;
            publish_loading_entries(cache,node,&entry,1);
            work->nodes[slot]=node;
            work->entries[slot]=entry;
            work->loans[slot]=loan;
            work->spans[slot]=(struct file_read_span){
                job->first<<BOAROS_PAGE_SHIFT,entry->data,BOAROS_PAGE_SIZE,0,0};
            /* Readers now find the loading page in the inode index. The
             * batch takes the original node reference, freeing the queue
             * slot so the next wave can arrive while this I/O runs. */
            readahead_remove(cache->record,job);
            return true;
        }
    }
    if (loan) kernel_file_mapping_return_read(loan);
    return false;
}

static bool readahead_independent(struct kernel_page_cache *cache,struct readahead_job *first)
{
    struct kernel_page_cache_record *r=cache->record;
    uint64_t available=physical_page_available(cache->allocator);
    if (available<=r->low) return false;
    uint64_t limit=available-r->low;
    if (limit>r->readahead_slots) limit=r->readahead_slots;
    struct kernel_vfs_instance *instance=first->node->instance;
    union foreground_workspace *lease=foreground_workspace_take(cache);
    if (!lease) return false;
    struct independent_read *work=&lease->independent;
    unsigned count=0;
    while (count<limit) {
        unsigned wanted=(unsigned)limit-count;
        if (wanted>PHYSICAL_PAGE_ALLOCATION_BATCH_MAX) wanted=PHYSICAL_PAGE_ALLOCATION_BATCH_MAX;
        wanted=claim_independent_reads(cache,count?NULL:first,instance,work->jobs,wanted);
        if (!wanted) break;
        unsigned pages=physical_page_allocate_batch(cache->allocator,work->pages,wanted);
        unsigned headers=pages?kernel_heap_allocate_zeroed_batch_nosleep(cache->heap,pages,
            sizeof(struct kernel_page_cache_entry),work->headers):0;
        unsigned used=0;
        for (;used<headers;used++,count++) {
            if (!prepare_independent_read(cache,work->jobs[used],work,count,
                    work->headers[used],work->pages[used])) break;
        }
        if (used<wanted) {
            CACHE_SCOPE(unclaim,cache);
            /* Keep the original worker's first job claimed for scalar fallback. */
            for (unsigned i=count?used:1;i<wanted;i++) work->jobs[i]->active=false;
        }
        if (used<headers) kernel_heap_release_small_batch(cache->heap,work->headers+used,headers-used);
        if (used<pages) physical_page_release_batch(cache->allocator,work->pages+used,pages-used);
        if (used<wanted) break;
    }
    if (!count) {
        foreground_workspace_put(cache,lease);
        return false;
    }
    struct read_pages_progress progress={.entries=work->entries,.full_pages=true};
    const struct file_read_completion completion={complete_read_page,&progress};
    instance->ops->pread_independent(work->nodes,work->spans,work->loans,count,&work->backend,&completion);
    unsigned failed=0;
    for (unsigned first=0;first<count;first+=READ_INDEX_BATCH) {
        CACHE_READ_SCOPE(complete,cache,true);
        unsigned end=count-first>READ_INDEX_BATCH ? first+READ_INDEX_BATCH : count;
        for (unsigned i=first;i<end;i++) {
            struct kernel_page_cache_entry *entry=work->entries[i];
            enum kernel_page_cache_status status=read_page_result(&work->spans[i],BOAROS_PAGE_SIZE);
            __atomic_store_n(&entry->load_status,status,__ATOMIC_RELAXED);
            entry_return(entry);
            if (!(progress.completed&(UINT32_C(1)<<i))) wake_completed_read(entry);
            if (status && !entry_users(entry) && !entry_retired(entry)) remove_entry(cache,entry);
            failed+=status!=0;
        }
        if (end==count) {
            note_read_misses(cache,count);
            r->statistics.readahead_batches++;
            if (count>r->statistics.readahead_peak_pages) r->statistics.readahead_peak_pages=count;
            r->statistics.readahead_failed+=failed;
            r->statistics.readahead_loaded+=count-failed;
        }
    }
    for (unsigned i=0;i<count;i++) kernel_file_mapping_return_read(work->loans[i]);
    for (unsigned i=0;i<count;i++) if (kernel_vfs_node_release(&work->nodes[i])) __builtin_trap();
    if (failed) { uint64_t released=0; (void)drain_entries(cache,&released); }
    __atomic_fetch_add(&r->readahead_completed,count,__ATOMIC_RELEASE);
    foreground_workspace_put(cache,lease);
    return true;
}
#endif

static void readahead_worker(void *argument)
{
    struct kernel_page_cache *cache = argument;
    struct kernel_page_cache_record *r = cache->record;
#if BOAROS_USER_SMP
    if (!r->readahead_overlap)
        kernel_assert_service_context();
#else
    kernel_assert_service_context();
#endif
    (void)arch_interrupt_save();
    for (;;) {
        struct readahead_job *next = NULL, plan;
        struct kernel_wait_token token = {0};
        int stop, cancelled = 0;
        bool batched=false;
#if BOAROS_MAX_CPUS == 1
        bool can_batch=false;
#endif
        {
            READAHEAD_SCOPE(select, cache);
            stop = r->stopping;
            next=readahead_next(r);
            if (next) {
                if (stop) readahead_mark_cancelled(next);
                next->active = 1;
                plan = *next;
                cancelled = readahead_job_cancelled(next);
#if BOAROS_MAX_CPUS == 1
                can_batch=!cancelled && !plan.memory_owner && plan.from_nonblocking_read && plan.pages==1 &&
                    plan.node->detached_read && r->readahead_pending>1 &&
                    plan.node->instance->ops->pread_independent;
#endif
            } else if (!stop && kernel_wait_prepare(&r->readahead_work, 0, 1, &token)) __builtin_trap();
        }
        if (!next) {
            if (stop) break;
            enum kernel_wait_wake_reason reason;
            if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
            continue;
        }
#if BOAROS_MAX_CPUS == 1
        if (can_batch) batched=readahead_independent(cache,next);
#endif
        bool more=false;
        if (!batched) {
            if (!cancelled) readahead_run(cache,next,plan);
            more=retire_readahead_job(cache,next);
        }
        /* A single-core worker with no queued windows parks at the next
         * check. Also honor an outstanding scheduler preemption request. */
        arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK); (void)arch_interrupt_save();
        if (more || kernel_cpu_schedule_requested(kernel_cpu_current())) {
            if (kernel_scheduler_yield_current() != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
        }
    }
}
#else
static void readahead_cancel_node(struct kernel_page_cache *cache, struct kernel_vfs_node *node)
{ (void)cache; (void)node; }
#endif

int kernel_page_cache_is_executor(const struct kernel_page_cache *cache)
{
    if (!cache_live(cache)) return 0;
    struct kernel_io_context *executor=__atomic_load_n(&cache->record->executor_io,__ATOMIC_ACQUIRE);
    return executor && executor==kernel_io_context_current();
}
int kernel_page_cache_needs_cpu0(const struct kernel_page_cache *cache)
{
    return cache_live(cache) && !kernel_page_cache_is_executor(cache) && remote_cache_client();
}

static inline void request_borrow(struct kernel_page_cache_record *record)
{
    if (__atomic_fetch_add(&record->request_borrows,1,__ATOMIC_RELAXED)==UINT32_MAX) __builtin_trap();
}
static inline void request_return(struct kernel_page_cache_record *record)
{
    /* No record access follows the release: destroy may consume the zero. */
    if (!__atomic_fetch_sub(&record->request_borrows,1,__ATOMIC_RELEASE)) __builtin_trap();
}

static enum kernel_page_cache_status run_request(struct kernel_page_cache *cache,
    void (*execute)(void *),void *argument,unsigned observed,const int *finished)
{
    struct cache_request request = {.execute=execute,.argument=argument,.finished=finished,.observed=observed,
        .queued_at=observed?kernel_time_monotonic_ns():0};
    struct kernel_task *task = kernel_task_current();
    if (kernel_task_has_user_context(task)) request.account_task = task;
    else request.account_task = kernel_io_context_current()->account_task;
    kernel_wait_queue_init(&request.changed);
    struct kernel_page_cache_record *r = cache->record;
    {
        CACHE_SCOPE(publish, cache);
        if (!r->started || r->stopping) return KERNEL_PAGE_CACHE_STATUS_STATE;
        if (r->read_requests == UINT32_MAX) __builtin_trap();
        request_borrow(r);
        if (!r->reads_head) r->reads_tail = &r->reads_head;
        *r->reads_tail = &request; r->reads_tail = &request.next; r->read_requests++;
        r->requests_queued++;
        if (observed) r->executions_queued++;
        cache_wake(&r->work);
    }
    for (;;) {
        struct kernel_wait_token token = {0};
        {
            CACHE_SCOPE(check, cache);
            if (request.done) break;
            if (kernel_wait_prepare(&request.changed, 0, 0, &token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
    if (kernel_wait_queue_close(&request.changed) ||
        kernel_wait_queue_destroy(&request.changed)) __builtin_trap();
    request_return(r);
    return request.status;
}
static enum kernel_page_cache_status run_cpu0_until(struct kernel_page_cache *cache,
    void (*execute)(void *),void *argument,const struct kernel_lock_guard *borrowed,
    const int *finished)
{
    if (!cache_live(cache) || !execute)
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    struct kernel_io_context *io=kernel_io_context_current();
    if (borrowed && (io->locks!=borrowed || borrowed->owner!=io ||
        !borrowed->lock || !borrowed->write || !kernel_lock_held(borrowed->lock,1) ||
        io->user_pins || io->cache_writes || kernel_cpu_current()->raw_locks ||
        !kernel_scheduler_can_sleep() || arch_external_interrupt_active()))
        return KERNEL_PAGE_CACHE_STATUS_STATE;
    /* A blocked writer can retain both its offset and operation guards. The
     * worker starts at inode rank and never acquires either caller guard. */
    if (borrowed) for (const struct kernel_lock_guard *g=borrowed;g;g=g->previous)
        if (g->owner!=io || !g->write || !g->lock ||
            (g->lock->rank!=10 && g->lock->rank!=15)) return KERNEL_PAGE_CACHE_STATUS_STATE;
    if (kernel_page_cache_is_executor(cache)) {
        do { execute(argument); } while (finished && !*finished);
        return KERNEL_PAGE_CACHE_STATUS_OK;
    }
    if ((!borrowed && io->locks) || io->user_pins || io->cache_writes || kernel_cpu_current()->raw_locks ||
        !kernel_scheduler_can_sleep() || arch_external_interrupt_active()) return KERNEL_PAGE_CACHE_STATUS_STATE;
    return run_request(cache,execute,argument,1,finished);
}
enum kernel_page_cache_status kernel_page_cache_run_cpu0_borrowing(struct kernel_page_cache *cache,
    void (*execute)(void *),void *argument,const struct kernel_lock_guard *borrowed)
{
    return run_cpu0_until(cache,execute,argument,borrowed,NULL);
}
enum kernel_page_cache_status kernel_page_cache_run_cpu0(struct kernel_page_cache *cache,
    void (*execute)(void *),void *argument)
{
    return kernel_page_cache_run_cpu0_borrowing(cache,execute,argument,NULL);
}
#if BOAROS_MAX_CPUS == 1
static bool return_live_read_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_read_page *pages, size_t count)
{
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_rwlock_busy_locked(&cache->record->metadata.lock,1)) return false;
    size_t released=0;
    bool pending=false;
    for (size_t i=0;i<count;i++) {
        struct kernel_page_cache_read_page *page=&pages[i];
        if (page->status) continue;
        struct kernel_page_cache_entry *entry=page->entry;
        if (entry && !entry->retired) {
            entry_return_locked(entry);
            page->entry=NULL;
            page->physical_address=0;
            released++;
        } else if (entry || page->physical_address) pending=true;
    }
    if (released) entry_borrows_sub(cache->record,released);
    return !pending;
}
#endif

void kernel_page_cache_put_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_read_page *pages, size_t count)
{
    if (!cache_live(cache) || !pages || !count) return;
#if BOAROS_MAX_CPUS == 1
    /* Live loans need only a bounded update while IRQs are masked. Retired
     * entries and physical references go through the normal release path. */
    if (count<=KERNEL_MM_COPY_READY_PAGES && return_live_read_batch(cache,pages,count))
        return;
    int clean = 0;
    {
        CACHE_READ_SCOPE(guard, cache, count <= READ_INDEX_BATCH);
        size_t released_entries = 0;
        for (size_t i = 0; i < count; i++) {
            if (pages[i].status == KERNEL_PAGE_CACHE_STATUS_OK) {
                struct kernel_page_cache_entry *entry = pages[i].entry;
                if (entry) {
                    clean |= entry_return_locked(entry);
                    released_entries++;
                    pages[i].entry = NULL;
                } else if (pages[i].physical_address) {
                    physical_page_release(cache->allocator, pages[i].physical_address);
                    pages[i].physical_address = 0;
                }
            }
        }
        if (released_entries) entry_borrows_sub(cache->record, released_entries);
    }
    if (clean) {
        uint64_t released = 0;
        (void)drain_entries(cache, &released);
    }
#else
    size_t returned=0;
    bool clean=false;
    for (size_t i=0;i<count;i++) {
        struct kernel_page_cache_read_page *page=&pages[i];
        if (page->status!=KERNEL_PAGE_CACHE_STATUS_OK) continue;
        struct kernel_page_cache_entry *entry=page->entry;
        if (entry) {
            clean|=entry_drop_borrow(entry);
            returned++;
            page->entry=NULL;
        } else if (page->physical_address) {
            physical_page_release(cache->allocator,page->physical_address);
        }
        page->physical_address=0;
    }
    /* The aggregate borrows keep the cache alive through retirement. */
    if (clean) {
        request_read_retirement(cache);
        uint64_t released=0;
        (void)drain_entries(cache,&released);
    }
    if (returned) entry_borrows_sub(cache->record,returned);
#endif
}

const void *kernel_page_cache_read_data(const struct kernel_page_cache_read_page *page)
{
    const struct kernel_page_cache_entry *entry=page->entry;
    return entry->data;
}

const void *kernel_page_cache_read_span(const struct kernel_page_cache_read_page *page,
    size_t count, size_t start, size_t limit, size_t *length, size_t *used)
{
    const unsigned char *data = kernel_page_cache_read_data(page);
    size_t bytes = page->valid_bytes - start;
    size_t covered = 1;
    if (bytes > limit) bytes = limit;
    while (covered < count && page->valid_bytes == BOAROS_PAGE_SIZE && bytes < limit) {
        const struct kernel_page_cache_read_page *next = page + 1;
        if (next->status || !next->valid_bytes ||
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            page->cache_miss || next->cache_miss ||
#endif
            (uintptr_t)kernel_page_cache_read_data(next) != (uintptr_t)data + start + bytes)
            break;
        size_t remaining = limit - bytes;
        bytes += next->valid_bytes < remaining ? next->valid_bytes : remaining;
        covered++;
        page = next;
    }
    *length = bytes;
    *used = covered;
    return data;
}

#if defined(__riscv) || (defined(__loongarch__) && BOAROS_MAX_CPUS > 1)
unsigned kernel_page_cache_read_data_prefix(const struct kernel_page_cache_read_page *pages,
    const void **data, unsigned count)
{
    unsigned prepared = 0;
    while (prepared < count) {
        const struct kernel_page_cache_read_page *page = &pages[prepared];
        if (page->status || page->valid_bytes != BOAROS_PAGE_SIZE) break;
        data[prepared++] = kernel_page_cache_read_data(page);
    }
    return prepared;
}
#endif

static enum kernel_page_cache_status get_batch(struct kernel_page_cache *,
    const struct kernel_vfs_file *,uint64_t,struct kernel_page_cache_read_page *,size_t,int,int,bool,unsigned);

static enum kernel_page_cache_status get_page(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t page_index, uint64_t *physical_address, size_t *valid_bytes,
    int read_window,int no_reuse)
{
    if (!physical_address || !valid_bytes) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    struct kernel_page_cache_read_page page = {0};
    unsigned pages = read_window == KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND ?
        KERNEL_PAGE_CACHE_STREAM_PAGES : 0;
#if BOAROS_PAGE_CACHE_WIDE_READ
    if (read_window == KERNEL_PAGE_CACHE_FAULT_EXEC_AHEAD ||
        read_window == KERNEL_PAGE_CACHE_FAULT_READ_AHEAD ||
        (BOAROS_USER_SMP && pages))
        pages = KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES;
#endif
    enum kernel_page_cache_status status = get_batch(cache,file,page_index,&page,1,no_reuse,read_window,true,pages);
    if (!status) {
        if (page.entry && physical_page_acquire(cache->allocator, page.physical_address)) __builtin_trap();
        *physical_address = page.physical_address;
        *valid_bytes = page.valid_bytes;
        if (page.entry) kernel_page_cache_put_batch(cache, &page, 1);
    }
    return status;
}

enum kernel_page_cache_status kernel_page_cache_get(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,
    uint64_t index,uint64_t *address,size_t *valid)
{ return get_page(cache,file,index,address,valid,0,0); }

enum kernel_page_cache_status kernel_page_cache_get_for_fault(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,
    uint64_t index,uint64_t *address,size_t *valid,int read_window,int no_reuse)
{ return get_page(cache,file,index,address,valid,read_window,no_reuse); }



/* Qualify the backing before publishing any loading entry. A closing
 * epoch cannot wait on a load that has yet to acquire permission to run. */
static void commit_read_batch(void *argument)
{
    struct read_batch_load *request=argument;
    struct kernel_page_cache *cache=request->cache;
    const struct kernel_vfs_file *file=request->file;
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    uint64_t first=request->first;
    struct kernel_page_cache_read_page *pages=request->pages;
    size_t count=request->count;
    struct kernel_page_cache_entry **entries=request->entries,**loads=request->loads;
    struct kernel_page_cache_read_page **outputs=request->outputs;
    struct file_read_span *spans=request->spans;
    enum kernel_page_cache_status allocation=request->allocation;
    KERNEL_LOCK_SCOPE(inode);
    struct kernel_file_mapping_state *read_loan=NULL;
    if (node->detached_read) {
        read_loan=kernel_file_mapping_try_read(node);
        if (read_loan && first+count>kernel_vfs_node_size(node)/BOAROS_PAGE_SIZE) {
            kernel_file_mapping_return_read(read_loan);
            read_loan=NULL;
        }
    }
    while (!read_loan) {
        kernel_vfs_node_lock(node,&inode,0);
        if (read_cache_open(node)) break;
        if (inode.lock) kernel_lock_release(&inode);
        kernel_file_mapping_wait(node);
    }
    struct kernel_page_cache_entry *discard=NULL;
    size_t ready=0;
    {
        CACHE_READ_SCOPE(publish, cache, count <= READ_INDEX_BATCH);
        /* An acquired loan covers only complete pages. Shrinking cannot
         * change the range until publication and completion both finish. */
        uint64_t size=read_loan ? 0 : kernel_vfs_node_size(node);
        struct kernel_page_cache_entry *next=count==1?index_find(node,first):index_at_or_after(node,first);
        for (size_t i=0;i<count;i++) {
            if (pages[i].status!=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND || entries[i]) continue;
            struct kernel_page_cache_entry *candidate=loads[i];
            if (!read_loan && ((first+i)<<BOAROS_PAGE_SHIFT)>=size) {
                if (candidate) { candidate->cleanup_next=discard;discard=candidate; }
                pages[i].status=KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE;
                continue;
            }
            while (next && next->page_index<first+i)
                next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,next);
            struct kernel_page_cache_entry *entry=next && next->page_index==first+i?next:NULL;
            if (entry) {
                if (request->required>=0 && i!=(size_t)request->required) {
                    pages[i].status=KERNEL_PAGE_CACHE_STATUS_BUSY;
                } else if (read_entry_ready(entry)) {
                    size_t valid=read_loan ? BOAROS_PAGE_SIZE : entry_valid_bytes(entry);
                    take_read_page_borrow(cache,entry,&pages[i].physical_address,&pages[i].valid_bytes,&pages[i].entry,valid,request->no_reuse);
                    note_read_hits(cache,1);
                    pages[i].status=KERNEL_PAGE_CACHE_STATUS_OK;
                } else { entry_borrow(entry);entries[i]=entry; }
                if (candidate) { candidate->cleanup_next=discard;discard=candidate; }
            } else if (candidate) {
                loads[ready]=candidate;
                spans[ready]=spans[i];
                /* Speculative neighbors keep the producer borrow through
                 * DMA completion. Only demand results transfer that borrow. */
                outputs[ready]=request->required<0 || i==(size_t)request->required ? &pages[i] : NULL;
                ready++;
            } else {
                if (!allocation) __builtin_trap();
                pages[i].status=allocation;
            }
        }
        /* The cache qualification spans candidate selection and insertion.
         * Readers can see only initialized loading owners. Keep each raw
         * section bounded even for the widest prefetch. */
        for (size_t i=0;i<ready;i+=READ_INDEX_BATCH) {
            unsigned batch=ready-i>READ_INDEX_BATCH ? READ_INDEX_BATCH : ready-i;
            publish_loading_entries(cache,node,loads+i,batch);
        }
    }
    release_unpublished_reads(cache,node,discard);
    /* Whole pages before EOF are fixed by their loading entries and the
     * backing loan. An append can proceed beyond this batch while truncate,
     * direct I/O and orphan retirement still drain it before changing data. */
    if (!read_loan && ready && inode.lock && node->detached_read) {
        uint64_t size=kernel_vfs_node_size(node);
        const struct file_read_span *last=&spans[ready-1];
        if (last->offset<size && last->size<=size-last->offset &&
            !kernel_file_mapping_prepare(node))
            read_loan=kernel_file_mapping_try_read(node);
        if (read_loan) kernel_lock_release(&inode);
    }
    /* 自有加载全部完成后才等待其他producer，反向重叠批次不互等。 */
    (void)load_read_pages(cache,node,loads,spans,ready,outputs,request->backend,read_loan);
}

/* Reserve the demanded page first. Keep indexed spans in file order for
 * extent lookup and block merging even when the window starts before it. */
static size_t read_allocation_slot(size_t step, int required)
{
    if (required<=0) return step;
    if (!step) return (size_t)required;
    if (step<=(size_t)required) return step-1;
    return step;
}

/* 只有缺失批次进入此处；页、描述及容量由调用CPU准备，热命中不租工作区。 */
static unsigned prepare_cold_read_headers(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t first, unsigned count,
    struct kernel_page_cache_entry **loads)
{
    void *headers[READ_INDEX_BATCH];
    unsigned allocated=allocate_entry_headers(cache,node,count,headers);
    for (unsigned i=0;i<allocated;i++) {
        struct kernel_page_cache_entry *entry = headers[i];
        entry->cache = cache;
        entry->node = node;
        entry->page_index = first + i;
        loads[i] = entry;
    }
    return allocated;
}

static void __attribute__((noinline)) read_batch_local(struct kernel_page_cache *cache,const struct kernel_vfs_file *file,
    uint64_t first,struct kernel_page_cache_read_page *pages,size_t count,
    struct kernel_page_cache_entry **entries,struct read_workspace *workspace,int no_reuse,int required,
    bool all_missing)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    struct kernel_page_cache_entry *single_load;
    struct file_read_span single_span;
    struct kernel_page_cache_read_page *single_output;
    struct kernel_page_cache_entry **loads=workspace?workspace->loads:&single_load;
    struct file_read_span *spans=workspace?workspace->spans:&single_span;
    struct kernel_page_cache_read_page **outputs=workspace?workspace->outputs:&single_output;
    bool retry;
Prepare:
    retry=false;
    size_t candidates=0;
    memset(loads,0,count*sizeof(*loads));
    enum kernel_page_cache_status allocation=KERNEL_PAGE_CACHE_STATUS_OK;
    if (all_missing && count>1) {
        while (candidates<count) {
            unsigned batch=count-candidates>READ_INDEX_BATCH ? READ_INDEX_BATCH : count-candidates;
            unsigned ready=prepare_cold_read_headers(cache,node,first+candidates,batch,loads+candidates);
            candidates+=ready;
            if (ready<batch) break;
        }
    }
    for (size_t step=candidates;!allocation && step<count;step++) {
        size_t i=read_allocation_slot(step,required);
        if (pages[i].status!=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND || entries[i]) continue;
        allocation=allocate_entry_header(cache,node,first+i,&loads[i],false);
        if (!allocation) candidates++;
    }
    /* Materialize only this batch's actual misses. Larger buddy blocks are
     * split into independent page owners under the same allocator protection;
     * shortage falls through to the existing one-page reclaim/wait path. */
    size_t prepared=0;
    unsigned owned=0,next=0;
    bool batch_charged=false;
    uint64_t *allocated=workspace?workspace->allocation_pages:NULL;
    for (size_t step=0;step<count;step++) {
        size_t i=read_allocation_slot(step,required);
        struct kernel_page_cache_entry *entry=loads[i];
        if (!entry) continue;
        enum kernel_page_cache_status status=KERNEL_PAGE_CACHE_STATUS_OK;
        uint64_t allowance=UINT64_MAX;
        if (required>=0) {
            /* A prepared page is already charged to the allocator. Read
             * global free space only when issuing another allocation. */
            if (next==owned) {
                uint64_t free=physical_page_available(cache->allocator);
                allowance=free>cache->record->high?free-cache->record->high:0;
            }
            if (i!=(size_t)required && (cache->record->stopping || !allowance))
                status=KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
        }
        if (!status && next==owned && allocated && candidates-prepared>1) {
            unsigned wanted=candidates-prepared>PHYSICAL_PAGE_ALLOCATION_BATCH_MAX?
                PHYSICAL_PAGE_ALLOCATION_BATCH_MAX:(unsigned)(candidates-prepared);
            if (allowance<wanted) wanted=(unsigned)allowance;
            owned=wanted?physical_page_allocate_batch(cache->allocator,allocated,wanted):0;
            next=0;
            /* Retry charging individual pages under a tight cgroup limit
             * so the demand page and any usable prefix can still finish. */
            batch_charged=owned>1 && !kernel_memory_charge_pages(cache->allocator,allocated,owned,0,CG_MEM_CACHE);
        }
        if (!status) {
            bool charged=false;
            if (next<owned) {
                entry->physical_address=allocated[next++];
                charged=batch_charged;
            }
            else if (physical_page_allocate(cache->allocator,&entry->physical_address))
                status=KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
            if (!status) {
                entry->page_references_owned=1;
                if (!charged && kernel_memory_charge_pages(cache->allocator,&entry->physical_address,1,0,CG_MEM_CACHE))
                    status=KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
                else if (physical_page_map_owned(cache->allocator,entry->physical_address,(void **)&entry->data))
                    status=KERNEL_PAGE_CACHE_STATUS_STATE;
            }
        }
        if (status) {
            allocation=status;
            for (;step<count;step++) {
                size_t j=read_allocation_slot(step,required);
                if (loads[j]) {
                    (void)abandon_entry(cache,loads[j],status);loads[j]=NULL;
                }
            }
            break;
        }
        spans[i]=(struct file_read_span){(first+i)<<BOAROS_PAGE_SHIFT,entry->data,BOAROS_PAGE_SIZE,0,0};
        prepared++;
    }
    if (next<owned) physical_page_release_batch(cache->allocator,allocated+next,owned-next);
    candidates=prepared;
    if (candidates || (count==1 && !entries[0] &&
        pages[0].status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND)) {
        struct read_batch_load request={cache,file,first,pages,count,entries,loads,outputs,spans,
            workspace?&workspace->backend:NULL,allocation,no_reuse,required};
        enum kernel_page_cache_status submitted=KERNEL_PAGE_CACHE_STATUS_OK;
        if (node->instance->ops->read_execution==KERNEL_VFS_EXECUTION_CPU0 && remote_cache_client())
            submitted=run_request(cache,commit_read_batch,&request,0,NULL);
        else commit_read_batch(&request);
        if (submitted) {
            for (size_t i=0;i<count;i++) {
                if (loads[i]) (void)abandon_entry(cache,loads[i],submitted);
                if (pages[i].status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND) pages[i].status=submitted;
            }
            CACHE_SCOPE(guard,cache);
            for (size_t i=0;i<count;i++) if (entries[i]) { entry_return(entries[i]); entries[i]=NULL; }
        }
    } else {
        for (size_t i=0;i<count;i++)
            if (pages[i].status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND && !entries[i]) pages[i].status=allocation;
    }
    /* 自有加载已完成，等待其他producer只占用调用者，不堵塞CPU0执行者。 */
    for (size_t i=0;i<count;i++) if (entries[i]) {
        pages[i].status=finish_read_page(cache,entries[i],&pages[i].physical_address,&pages[i].valid_bytes,&pages[i].entry,no_reuse);
        entries[i]=NULL;
        retry|=pages[i].status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
    }
    /* Speculative I/O can fail outside the requested range. Retry the
     * affected demand pages with the normal request and keep other results. */
    if (retry) {
        all_missing = false;
        goto Prepare;
    }
}

struct cache_read_batch_request {
    struct kernel_page_cache *cache;
    const struct kernel_vfs_file *file;
    struct kernel_vfs_node *node;
    uint64_t first;
    struct kernel_page_cache_read_page *pages;
    size_t count;
    int no_reuse,read_window;
    bool all_missing;
#if BOAROS_MAX_CPUS > 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES
    bool empty_index;
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && (BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12)
    uint8_t context_back, context_count;
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    unsigned demand_pages, demand_back;
#endif
};

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && (BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12)
/* Never speculate past either a resident page or an in-flight fill. A
 * second nearby hit justifies widening the gap on a 4 KiB base page. */
static void read_context_window(struct cache_read_batch_request *request,
    struct kernel_page_cache_entry *prev, struct kernel_page_cache_entry *next)
{
    const unsigned span = 65536U / BOAROS_PAGE_SIZE;
    uint64_t index=request->first;
    uint64_t start=index & ~(uint64_t)(span-1U), end=start+span;
    unsigned adjacent=0;
    if (prev && prev->page_index>=start) {
        start=prev->page_index+1;
        adjacent+=read_entry_ready(prev);
    }
    if (next && next->page_index<end) {
        end=next->page_index;
        adjacent+=read_entry_ready(next);
    }
    if (!adjacent) return;
    if (adjacent==1 && end-start>4) {
        uint64_t group=index & ~UINT64_C(3);
        if (start<group) start=group;
        if (end>group+4) end=group+4;
    }
    request->context_back=index-start;
    request->context_count=end-start;
}
#endif

#if BOAROS_MAX_CPUS == 1
struct ready_read_copy {
    void *to;
    uint16_t page, start, size;
};

bool kernel_page_cache_try_read_iov_user(const struct kernel_vfs_file *file, uint64_t position,
    struct kernel_mm *mm, const struct kernel_uaccess_iovec *iov, unsigned count,
    size_t length, int no_reuse)
{
    _Static_assert(BOAROS_PAGE_SIZE<=UINT16_MAX,"inline read fragments must fit");
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || node->memory || node->hugetlb || node->instance->ops->data_file ||
        !cache_live(node->instance->page_cache) || !length || count>8 ||
        length>KERNEL_PAGE_CACHE_INLINE_READ_PAGES*BOAROS_PAGE_SIZE-(position&BOAROS_PAGE_MASK))
        return false;
    struct kernel_page_cache_record *record=node->instance->page_cache->record;
    struct kernel_uaccess_iov_cursor cursor={iov,count,0,0};
    /* Each boundary comes from a source page, a destination page, or the
     * end of a vector. Preflight them all before storing the first byte. */
    struct ready_read_copy copies[2*KERNEL_PAGE_CACHE_INLINE_READ_PAGES+16];
    struct kernel_page_cache_entry *pages[KERNEL_PAGE_CACHE_INLINE_READ_PAGES];
    unsigned used=0, loaded=0;
    {
        KERNEL_IRQ_SCOPE(irq);
        if (kernel_rwlock_busy_locked(&record->metadata.lock,1) || !read_cache_open(node) ||
            position>=node->size || length>node->size-position) return false;
        uint64_t index=position>>BOAROS_PAGE_SHIFT;
        size_t byte=position&BOAROS_PAGE_MASK;
        struct kernel_page_cache_entry *entry=length<=BOAROS_PAGE_SIZE-byte ?
            index_find_scalar(node,index) : index_at_or_after(node,index);
        for (size_t remaining=length;remaining;index++) {
            if (!entry || entry->page_index!=index || !read_entry_ready(entry)) return false;
            pages[loaded++]=entry;
            size_t limit=BOAROS_PAGE_SIZE-byte;
            if (limit>remaining) limit=remaining;
            do {
                uint64_t address;
                size_t bytes=kernel_uaccess_iov_span(&cursor,limit,&address);
                if (!bytes || used==sizeof(copies)/sizeof(copies[0])) return false;
                void *to=kernel_mm_ready_cache_address(mm,address,KERNEL_MM_WRITE,entry->physical_address);
                if (!to) return false;
                copies[used++]=(struct ready_read_copy){to,loaded-1U,byte,bytes};
                cursor.offset+=bytes;
                byte+=bytes;
                limit-=bytes;
                remaining-=bytes;
            } while (limit);
            byte=0;
            if (remaining) entry=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
        }
    }
    /* Neither a task unmapping the destination nor reclaiming the source
     * can run on this CPU until the caller restores preemption. */
    for (unsigned i=0;i<used;i++) {
        const struct ready_read_copy *copy=&copies[i];
        const void *from=pages[copy->page]->data+copy->start;
#if defined(__riscv)
        if (copy->size==BOAROS_PAGE_SIZE) {
            if (copy->to!=from) riscv_copy_page(copy->to,from);
            continue;
        }
#endif
        memmove(copy->to,from,copy->size);
    }
    {
        KERNEL_IRQ_SCOPE(irq);
        for (unsigned i=0;i<loaded;i++) note_read_access(node->instance->page_cache,pages[i],no_reuse);
        record->statistics.hits+=loaded;
    }
    COST_ADD(COPY_TO_USER,length);
    return true;
}

#endif

#if (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1) && ARCH_UACCESS_NATIVE && !BOAROS_COST_DIAGNOSTICS
/* The inode index lock or local interrupt exclusion stabilizes the run.
 * Only the bytes actually copied contribute to the returned prefix. */
static __attribute__((noinline)) size_t copy_resident_run_locked(
    struct kernel_page_cache *cache, struct kernel_vfs_node *node,
    uint64_t position, struct kernel_mm *mm, uint64_t address, size_t length, bool *complete)
{
    if (kernel_file_mapping_has_mappings(node)) return 0;
    size_t start = position & BOAROS_PAGE_MASK;
    /* Even a sub-page limit can straddle two pages at an unaligned offset. */
    enum { max_pages = (KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES + BOAROS_PAGE_MASK) /
                       BOAROS_PAGE_SIZE + 1U };
    uint64_t first = position >> BOAROS_PAGE_SHIFT;
    unsigned npages = (unsigned)((start + length + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
    struct kernel_page_cache_entry *entries[max_pages];
    struct kernel_page_cache_entry *entry = index_find_scalar(node, first);
    if (__builtin_expect(!entry || !read_entry_ready(entry), 0)) return 0;
    entries[0] = entry;
    for (unsigned i = 1U; i < npages; i++) {
        entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
        if (__builtin_expect(!entry || entry->page_index != first + i || !read_entry_ready(entry), 0))
            return 0;
        entries[i] = entry;
    }
    size_t total = 0;
    size_t page_off = start;
    unsigned touched = 0;
    {
        COST_SCOPE(copy, UACCESS_COPY_TICKS);
        for (unsigned i = 0; i < npages; ) {
            const unsigned char *src = entries[i]->data + page_off;
            size_t run = BOAROS_PAGE_SIZE - page_off;
            unsigned end_i = i + 1U;
            while (end_i < npages && run < length - total &&
                   entries[end_i]->data == entries[end_i - 1U]->data + BOAROS_PAGE_SIZE) {
                run += BOAROS_PAGE_SIZE;
                end_i++;
            }
            if (run > length - total) run = length - total;
            size_t part = kernel_copy_to_user_nofault_locked(mm, address + total, src, run);
            COST_ADD(UACCESS_COPY_BYTES, part);
            total += part;
            if (__builtin_expect(part != 0U, 1))
                touched = i + (unsigned)((page_off + part + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
            if (__builtin_expect(part != run, 0)) break;
            page_off = 0;
            i = end_i;
        }
    }
    if (__builtin_expect(!total, 0)) return 0;
    if (complete) *complete = total == length;
    for (unsigned i = 0; i < touched; i++) note_read_access(cache, entries[i], 0);
    note_read_hits(cache, touched);
    COST_ADD(COPY_TO_USER, total);
    return total;
}
#endif

static inline __attribute__((always_inline)) size_t try_read_resident(const struct kernel_vfs_file *backing,
    uint64_t position, struct kernel_mm *mm, uint64_t address, size_t length,bool *complete,bool worker)
{
    (void)worker;
#if BOAROS_MAX_CPUS > 1 && !ARCH_UACCESS_NATIVE && !defined(__loongarch__)
    (void)backing;(void)position;(void)mm;(void)address;(void)length;(void)complete;
    return 0;
#else
    if (__builtin_expect(!backing, 0)) return 0;
    struct kernel_vfs_node *node = backing->private_data;
    if (__builtin_expect((((uint64_t)(backing->state != VFS_FILE_STATE_LIVE) |
                           (uint64_t)(node == NULL)) != 0U), 0))
        return 0;
    struct kernel_page_cache *cache = node->instance->page_cache;
    size_t start = position & BOAROS_PAGE_MASK;
#if (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1) && ARCH_UACCESS_NATIVE && !BOAROS_COST_DIAGNOSTICS
    const size_t max_len = KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES;
    uint64_t bad_arg = (uint64_t)(node->memory != 0) |
                       (uint64_t)(node->hugetlb != 0) |
                       (uint64_t)(cache == NULL) |
                       (uint64_t)(length == 0U) |
                       (uint64_t)(length > max_len);
#else
    uint64_t bad_arg = (uint64_t)(node->memory != 0) |
                       (uint64_t)(node->hugetlb != 0) |
                       (uint64_t)(cache == NULL) |
                       (uint64_t)(length == 0U) |
                       (uint64_t)(length > 4096U) |
                       (uint64_t)(length > BOAROS_PAGE_SIZE - start) |
                       (uint64_t)(length > BOAROS_PAGE_SIZE - (address & BOAROS_PAGE_MASK));
#endif
    if (__builtin_expect(bad_arg != 0U, 0)) return 0;
    struct kernel_page_cache_record *record = cache->record;
    if (__builtin_expect((((uint64_t)(cache->state != KERNEL_PAGE_CACHE_LIVE) |
                           (uint64_t)(record == NULL)) != 0U), 0))
        return 0;
#if BOAROS_MAX_CPUS > 1
    /* The worker runs outside the submitting address space. Hold the
     * writable translation before taking the cache index lock. Both
     * scopes end before a fault, a wait or access notification. */
    struct kernel_raw_read_guard mapping __attribute__((cleanup(kernel_raw_read_scope_release)))={0};
    void *destination=NULL;
    if (worker || !ARCH_UACCESS_NATIVE) {
        if (length>4096 || length>BOAROS_PAGE_SIZE-start ||
            length>BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK)) return 0;
        destination=kernel_mm_borrow_ready_user(mm,address,true,&mapping);
        if (!destination) return 0;
    }
    /* No fault, pin or index mutation below this point. A writer excludes
     * these copies before attaching an alias or retiring a cache entry. */
    KERNEL_RAW_READ_SCOPE(guard,&node->cache_index_lock);
    uint64_t size=kernel_vfs_node_size(node);
    if (node->cache_index_closed || !read_cache_open(node) || position>=size) return 0;
#if BOAROS_USER_SMP && ARCH_UACCESS_NATIVE && !BOAROS_COST_DIAGNOSTICS
    if (length > BOAROS_PAGE_SIZE - start)
        return copy_resident_run_locked(cache, node, position, mm, address,
            length > size-position ? size-position : length, complete);
#endif
    struct kernel_page_cache_entry *entry = index_find_scalar(node, position >> BOAROS_PAGE_SHIFT);
    if (__builtin_expect(!entry, 0)) return 0;
    if (!read_entry_ready(entry)) return 0;
    if (__builtin_expect(length > size - position, 0)) length = size - position;
    size_t copied=length;
#if ARCH_UACCESS_NATIVE
    /* The index lock excludes the first alias attachment to this page.
     * Mappings of unrelated pages do not affect the copy. */
    if (__builtin_expect(__atomic_load_n(&entry->aliases, __ATOMIC_ACQUIRE) != NULL, 0)) return 0;
    if (worker) {
        memmove(destination,entry->data+start,length);
    } else {
        COST_SCOPE(copy,UACCESS_COPY_TICKS);
        copied=kernel_copy_to_user_nofault_locked(mm,address,entry->data+start,length);
        COST_ADD(UACCESS_COPY_BYTES,copied);
    }
#else
    /* The bounded copy uses the current user mapping and the indexed entry. */
    memmove(destination,entry->data+start,length);
    COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
#endif
    if (!copied) return 0;
    if (complete) *complete=copied==length;
    note_read_access(cache,entry,0);
    note_read_hits(cache,1);
    COST_ADD(COPY_TO_USER,copied);
    return copied;
#else
    uint64_t size = node->size;
    uint64_t bad_state = (uint64_t)(kernel_rwlock_busy_locked(&record->metadata.lock, 1) != 0) |
                         (uint64_t)(node->mapping_state != NULL) |
                         (uint64_t)(position >= size);
    if (__builtin_expect(bad_state != 0U, 0)) {
        if (kernel_rwlock_busy_locked(&record->metadata.lock, 1) || !read_cache_open(node) || position >= size)
            return 0;
    }
#if ARCH_UACCESS_NATIVE && !BOAROS_COST_DIAGNOSTICS
    if (length > BOAROS_PAGE_SIZE - start || length > BOAROS_PAGE_SIZE - (address & BOAROS_PAGE_MASK)) {
        if (worker || !complete || address > ARCH_MMU_USER_LIMIT - length) return 0;
        return copy_resident_run_locked(cache, node, position, mm, address,
            length > size-position ? size-position : length, complete);
    }
#endif
    struct kernel_page_cache_entry *entry = index_find_scalar(node, position >> BOAROS_PAGE_SHIFT);
    if (__builtin_expect(!entry, 0)) return 0;
    _Static_assert(KERNEL_PAGE_CACHE_STATUS_OK == 0, "ready status must be zero");
    uint64_t entry_flags = (uint64_t)entry->load_status |
                           (uint64_t)entry->retired |
                           (entry->writes & CACHE_ENTRY_CLOSED);
    if (__builtin_expect(entry_flags != 0U, 0) && !read_entry_ready(entry))
        return 0;
    if (__builtin_expect(length > size - position, 0)) length = size - position;
    size_t copied = 0;
#if defined(__riscv) || defined(BOAROS_ARCH_AARCH64)
    /* Interrupt exclusion keeps both mappings stable. An unaliased source
     * cannot overlap the user page, so local copies can use hardware access
     * checks without walking the page table first. */
    if (!worker && !entry->aliases && address <= ARCH_MMU_USER_LIMIT - length) {
        COST_SCOPE(copy, UACCESS_COPY_TICKS);
        copied = kernel_copy_to_user_nofault_locked(mm, address, entry->data + start, length);
        COST_ADD(UACCESS_COPY_BYTES, copied);
    }
#endif
    if (!copied) {
        void *destination = kernel_mm_ready_cache_address(mm, address, KERNEL_MM_WRITE,
            entry->physical_address);
        if (__builtin_expect(!destination, 0)) return 0;
        memmove(destination, entry->data + start, length);
        COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
        copied = length;
    }
    if (complete) *complete=copied==length;
    lru_touch(record,entry);
    record->statistics.hits++;
    COST_ADD(COPY_TO_USER,copied);
    return copied;
#endif
#endif
}

size_t kernel_page_cache_try_read_user(const struct kernel_vfs_file *file,
    uint64_t position,struct kernel_mm *mm,uint64_t address,size_t length,bool *complete)
{
    return try_read_resident(file,position,mm,address,length,complete,false);
}

size_t kernel_page_cache_try_read_worker(const struct kernel_vfs_file *file,
    uint64_t position,struct kernel_mm *mm,uint64_t address,size_t length)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active()) return 0;
#endif
#if BOAROS_MAX_CPUS == 1
    KERNEL_IRQ_SCOPE(irq);
#endif
    return try_read_resident(file,position,mm,address,length,NULL,true);
}

#if BOAROS_MAX_CPUS == 1
#if defined(__riscv) || defined(__loongarch__)
size_t kernel_page_cache_try_read_pages_user(const struct kernel_vfs_file *backing,
    uint64_t position, struct kernel_mm *mm, uint64_t address, size_t length)
{
    if (__builtin_expect(!backing, 0)) return 0;
    struct kernel_vfs_node *node = backing->private_data;
    if (__builtin_expect((((uint64_t)(backing->state != VFS_FILE_STATE_LIVE) |
                           (uint64_t)(node == NULL)) != 0U), 0))
        return 0;
    if (__builtin_expect(node->instance->ops->data_file != NULL, 0)) {
        backing = node->instance->ops->data_file(node);
        node = kernel_vfs_file_node(backing);
        if (!node) return 0;
    }
    struct kernel_page_cache *cache = node->instance->page_cache;
    unsigned npages = (unsigned)(length >> BOAROS_PAGE_SHIFT);
    uint64_t bad_arg = (uint64_t)(node->memory != 0) |
                       (uint64_t)(node->hugetlb != 0) |
                       (uint64_t)(cache == NULL) |
                       (position & BOAROS_PAGE_MASK) |
                       (length & BOAROS_PAGE_MASK) |
                       (uint64_t)(npages - 1U >= KERNEL_MM_COPY_READY_PAGES);
    if (__builtin_expect(bad_arg != 0U, 0)) return 0;
    struct kernel_page_cache_record *record = cache->record;
    if (__builtin_expect((((uint64_t)(cache->state != KERNEL_PAGE_CACHE_LIVE) |
                           (uint64_t)(record == NULL)) != 0U), 0))
        return 0;

    struct kernel_page_cache_entry *entries[KERNEL_MM_COPY_READY_PAGES];
#if defined(__loongarch__)
    struct kernel_mm_copy_source_page source[KERNEL_MM_COPY_READY_PAGES];
#else
    const void *source[KERNEL_MM_COPY_READY_PAGES];
#endif
    {
        KERNEL_IRQ_SCOPE(irq);
        uint64_t size = node->size;
        uint64_t bad_state = (uint64_t)(kernel_rwlock_busy_locked(&record->metadata.lock, 1) != 0) |
                             (uint64_t)(node->mapping_state != NULL) |
                             (uint64_t)(position >= size);
        if (__builtin_expect(bad_state != 0U, 0)) {
            if (kernel_rwlock_busy_locked(&record->metadata.lock, 1) || !read_cache_open(node) ||
                position >= size)
                return 0;
        }
        if (__builtin_expect(length > size - position, 0)) return 0;
        uint64_t first = position >> BOAROS_PAGE_SHIFT;
        struct kernel_page_cache_entry *entry = npages == 1U
            ? index_find(node, first)
            : index_at_or_after(node, first);
        for (unsigned i = 0; i < npages; i++) {
            if (__builtin_expect(!entry || entry->page_index != first + i, 0))
                return 0;
            uint64_t entry_flags = (uint64_t)entry->load_status |
                                   (uint64_t)entry->retired |
                                   (entry->writes & CACHE_ENTRY_CLOSED);
            if (__builtin_expect(entry_flags != 0U, 0) && !read_entry_ready(entry))
                return 0;
            entries[i] = entry;
#if defined(__loongarch__)
            source[i] = (struct kernel_mm_copy_source_page){entry->data, entry->physical_address};
#else
            source[i] = entry->data;
#endif
            if (i + 1U < npages)
                entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
        }
    }
    /* Preemption remains disabled across the copy so no task can retire the
     * verified cache entries or unmap the destination user pages. */
#if defined(__loongarch__)
    bool copied = kernel_mm_copy_cache_to_ready_user_pages_exact(mm, address, source, npages);
#else
    bool copied = kernel_mm_copy_to_ready_user_pages_exact(mm, address, source, npages);
#endif
    if (__builtin_expect(!copied, 0)) return 0;
    {
        KERNEL_IRQ_SCOPE(irq);
        if (npages >= 4U) {
            struct lru_read_run run = {0};
            for (unsigned i = 0; i < npages; i++)
                lru_read_run_add(record, &run, entries[i]);
            lru_read_run_finish(record, &run);
        } else {
            for (unsigned i = 0; i < npages; i++)
                lru_touch(record, entries[i]);
        }
        record->statistics.hits += npages;
    }
    return length;
}
#endif

static bool read_cached_scalar(struct cache_read_batch_request *request)
{
    struct kernel_page_cache *cache = request->cache;
    struct kernel_vfs_node *node = request->node;
    struct kernel_rwlock *lock = &cache->record->metadata.lock;
    KERNEL_RAW_SCOPE(guard, &lock->metadata);
    if (kernel_rwlock_busy_locked(lock, 1) || !read_cache_open(node)) return false;
    uint64_t offset = request->first << BOAROS_PAGE_SHIFT;
    uint64_t size = kernel_vfs_node_size(node);
    if (offset >= size) return false;
    struct kernel_page_cache_entry *entry = index_find_scalar(node, request->first);
    if (!entry || !read_entry_ready(entry)) return false;

    /* A ready scalar hit needs no sleeping cache owner. Its borrow still
     * keeps the page alive after the short metadata section. */
    struct kernel_page_cache_read_page *page = request->pages;
    size_t valid = size - offset < BOAROS_PAGE_SIZE ? size - offset : BOAROS_PAGE_SIZE;
    take_read_page_borrow(cache, entry, &page->physical_address, &page->valid_bytes,
        &page->entry, valid, request->no_reuse);
    page->status = KERNEL_PAGE_CACHE_STATUS_OK;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    page->cache_miss = 0;
#endif
    note_read_hits(cache, 1);
    return true;
}
#endif

static int read_cached_batch(struct cache_read_batch_request *request, bool take_physical)
{
#if BOAROS_MAX_CPUS == 1
    if (request->count == 1 && !take_physical && read_cached_scalar(request)) return 0;
#endif
    struct kernel_page_cache *cache=request->cache;
    struct kernel_vfs_node *node=request->node;
    int pending=0,retry=0,remote=-1;
    size_t i=0,hits=0;
    {
#if BOAROS_MAX_CPUS > 1
        CACHE_INDEX_SCOPE(guard,node);
        retry=node->cache_index_closed;
#else
        CACHE_READ_SCOPE(guard, cache,
            !take_physical && request->count <= KERNEL_MM_COPY_READY_PAGES);
        struct lru_read_run run={0};
        const bool promote_run=!request->no_reuse && request->count>=4;
#endif
        if (!retry) retry=!read_cache_open(node);
        uint64_t size=retry?0:kernel_vfs_node_size(node);
        uint64_t first=request->first;
        uint64_t offset=first<<BOAROS_PAGE_SHIFT;
        uint64_t bytes=offset<size?size-offset:0;
        uint64_t available=(bytes>>BOAROS_PAGE_SHIFT)+!!(bytes&BOAROS_PAGE_MASK);
        size_t limit=available<request->count?(size_t)available:request->count;
        size_t tail=(size_t)bytes&BOAROS_PAGE_MASK;
        if (available!=limit || !tail) tail=BOAROS_PAGE_SIZE;
        struct kernel_page_cache_entry *next=NULL;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        /* Keep an isolated instruction fault narrow. The same lower-bound
         * lookup identifies a nearby cached range for text and data, so
         * the loader can fetch a contiguous gap without rereading either end. */
        bool mapped = (request->read_window == KERNEL_PAGE_CACHE_FAULT_EXEC_AHEAD ||
            request->read_window == KERNEL_PAGE_CACHE_FAULT_READ_AHEAD) && request->demand_pages &&
            size >= (uint64_t)KERNEL_PAGE_CACHE_STREAM_BASE_PAGES * BOAROS_PAGE_SIZE && node->detached_read;
        if (limit && take_physical && (mapped ||
            request->read_window == KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND)) {
            struct kernel_page_cache_entry *prev = NULL;
            next = index_lower_bound(node,first,&prev);
            if (!next || next->page_index != first) {
                if ((next && next->page_index - first < request->demand_pages) ||
                    (prev && first - prev->page_index <= request->demand_pages)) {
                    request->read_window = KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND;
                    /* A forward-only batch leaves short cold gaps behind
                     * sparse faults. Include the missing prefix back to the
                     * stream boundary, stopping at either indexed neighbour. */
                    unsigned back = first & (request->demand_pages - 1U);
                    if (prev && first - prev->page_index <= back)
                        back = (unsigned)(first - prev->page_index - 1);
                    request->demand_back = back;
                    if (next && next->page_index - first + back < request->demand_pages)
                        request->demand_pages = (unsigned)(next->page_index - first) + back;
                } else if (!mapped) request->read_window = KERNEL_PAGE_CACHE_FAULT_READ_AHEAD;
            }
        }
#if BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12
        else if (limit && request->read_window==KERNEL_PAGE_CACHE_READ_CONTEXT_AHEAD) {
            struct kernel_page_cache_entry *prev = NULL;
            next = index_lower_bound(node,first,&prev);
            if (!next || next->page_index != first)
                read_context_window(request,prev,next);
        }
#endif
        else
#endif
        if (limit)
            next=request->count==1?index_find_scalar(node,first):index_at_or_after(node,first);
        for (;i<limit;i++) {
            struct kernel_page_cache_read_page *page=&request->pages[i];
            uint64_t index=first+i;
            /* One root lookup per batch. A gap leaves the next cached page
             * in place until the loop reaches it. */
            struct kernel_page_cache_entry *entry=next && next->page_index==index?next:NULL;
            if (entry && i+1<limit)
                next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
            if (!entry || !read_entry_ready(entry)) {
                page->status=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                page->cache_miss=0;
#endif
                if (entry && (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_ENTRY_CLOSED)) {
                    retry=1;
                    break;
                }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                page->cache_miss=1;
#endif
                if (!entry && !i && (!next || next->page_index-first>=request->count)) {
                    request->all_missing=true;
#if BOAROS_MAX_CPUS > 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES
                    if (request->read_window)
                        request->empty_index=RB_EMPTY(&node->cache_pages);
#endif
                }
                pending=1;
                if (remote<0) remote=remote_cache_client();
                if (!remote) break;
                continue;
            }
            size_t valid=i+1==limit?tail:BOAROS_PAGE_SIZE;
            /* Scalar mapping readers need a physical reference. READY
             * entries are stable under the index guard until it is taken. */
            if (take_physical)
                take_read_page(cache,entry,&page->physical_address,&page->valid_bytes,valid,request->no_reuse);
            else {
                entry_borrow_indexed(entry);
                page->entry=entry;
                page->physical_address=entry->physical_address;
                page->valid_bytes=valid;
#if BOAROS_MAX_CPUS == 1
                if (promote_run)
                    lru_read_run_add(cache->record,&run,entry);
                else
#endif
                note_read_access(cache,entry,request->no_reuse);
            }
            page->status=KERNEL_PAGE_CACHE_STATUS_OK;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            page->cache_miss=0;
#endif
            hits++;
        }
        /* EOF is a suffix of this batch. A local miss leaves the remaining
         * slots for the caller to recheck against live file size. */
        if (!retry && i==limit) {
            for (;i<request->count;i++)
                request->pages[i]=(struct kernel_page_cache_read_page){
                    .status=KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE,
                };
        }
        if (hits && !take_physical) entry_borrows_add(cache->record,hits);
#if BOAROS_MAX_CPUS == 1
        lru_read_run_finish(cache->record,&run);
        note_read_hits(cache,hits);
#endif
        if (retry) {
            for (size_t j=0;j<i;j++) {
                struct kernel_page_cache_read_page *page=&request->pages[j];
                if (!page->status && page->entry) {
                    entry_return(page->entry);
                    page->entry=NULL;
                }
                page->status=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
            }
        }
        if (pending || retry) {
            /* Private preparation has no indexed entry yet. Retain the same
             * cache lifetime used by queued requests until caller unwind. */
            request_borrow(cache->record);
        }
    }
#if BOAROS_MAX_CPUS > 1
    if (hits) note_read_hits(cache,hits);
#endif
    if (pending || retry) {
        /* A local miss already initialized the slot where the scan stopped. */
        if (!retry && i<request->count) i++;
        for (;i<request->count;i++) {
            request->pages[i].status=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            request->pages[i].cache_miss=0;
#endif
        }
    }
    return pending || retry;
}
static void __attribute__((noinline)) prepare_read_batch(void *argument)
{
    struct cache_read_batch_request *request = argument;
    struct kernel_page_cache *cache = request->cache;
    struct kernel_vfs_node *node=request->node;
    size_t demand_count=request->count;
    size_t window=1;
    int required=-1;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    struct kernel_page_cache_read_page *demand=request->pages;
    uint64_t demand_first=request->first, window_first=demand_first;
    bool empty_window=false;
#if BOAROS_PAGE_CACHE_WIDE_READ
    if (demand_count > 1 &&
        (request->read_window == KERNEL_PAGE_CACHE_READ_WIDE_STREAM_AHEAD ||
            request->read_window == KERNEL_PAGE_CACHE_READ_STREAM_AHEAD) &&
        request->all_missing && node->detached_read) {
        unsigned pages = request->read_window == KERNEL_PAGE_CACHE_READ_WIDE_STREAM_AHEAD ?
            KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES : KERNEL_PAGE_CACHE_STREAM_BASE_PAGES / 2U;
        /* Load an already established stream through the same index. The
         * bounded loader clips at EOF, competing entries and memory pressure. */
        struct readahead_job job = {.node = node, .memory_owner = kernel_memory_owner_acquire()};
        unsigned loaded = readahead_stream_load(cache, &job, demand_first,
            pages, true);
        if (job.memory_owner) kernel_cgroup_put(job.memory_owner);
        if (loaded) request->all_missing = false;
    }
#endif
    if (demand_count==1 && request->read_window && !request->no_reuse && request->all_missing) {
        bool demand_owner=(BOAROS_MAX_CPUS==1 || BOAROS_USER_SMP) &&
            request->read_window==KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND;
        bool initial_stream=BOAROS_USER_SMP && node->detached_read &&
            request->read_window==KERNEL_PAGE_CACHE_READ_INITIAL_AHEAD;
        unsigned maximum=BOAROS_PAGE_CACHE_READAHEAD_PAGES;
        if ((demand_owner || initial_stream || request->read_window==KERNEL_PAGE_CACHE_READ_STREAM_AHEAD) &&
            (node->instance->ops->read_execution!=KERNEL_VFS_EXECUTION_CPU0 || !remote_cache_client())) {
            /* A reader that ran through the preceding window can produce
             * the next disk batch on this CPU. Publication still reconciles
             * the worker and other demand readers under the same index. */
            struct readahead_job job={.node=node,.memory_owner=kernel_memory_owner_acquire()};
#if defined(__loongarch__)
            const unsigned stream_limit = KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES;
            unsigned pages = KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES;
#else
            const unsigned stream_limit = KERNEL_PAGE_CACHE_STREAM_PAGES;
            unsigned pages = demand_owner ? KERNEL_PAGE_CACHE_STREAM_BASE_PAGES :
                KERNEL_PAGE_CACHE_STREAM_BASE_PAGES / 2U;
#endif
            if (initial_stream) {
                pages = 4U;
            } else if (demand_owner && request->demand_pages) {
                pages = request->demand_pages;
                if (pages > stream_limit) pages = stream_limit;
            }
            unsigned loaded=readahead_stream_load(cache,&job,demand_first-request->demand_back,pages,true);
            if (job.memory_owner) kernel_cgroup_put(job.memory_owner);
            if (loaded) {
                request->all_missing=false;
                /* The demand now needs one indexed result from the
                 * completed range, not a fresh speculative window. */
                if (demand_owner || initial_stream) maximum=0;
            }
        }
        /* A short workspace fallback must still contain the demand. Keep
         * its neighbouring pages inside the previously identified gap. */
        if (maximum && request->read_window==KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND &&
            request->demand_back) {
            unsigned back=request->demand_back;
            if (back>=maximum) back=maximum-1;
            window_first-=back;
            unsigned length=request->demand_pages-request->demand_back+back;
            if (maximum>length) maximum=length;
        }
        if (request->read_window==KERNEL_PAGE_CACHE_FAULT_EXEC_AHEAD) {
            maximum*=2U;
            if (maximum>KERNEL_PAGE_CACHE_READ_BATCH_MAX)
                maximum=KERNEL_PAGE_CACHE_READ_BATCH_MAX;
        } else if (request->read_window==KERNEL_PAGE_CACHE_READ_INITIAL_AHEAD) {
            if (maximum>4U) maximum=4U;
        } else if (request->read_window==KERNEL_PAGE_CACHE_READ_INITIAL_TRAINED_AHEAD) {
            maximum=KERNEL_PAGE_CACHE_INITIAL_READ_MAX;
        }
#if BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12
        if (request->read_window==KERNEL_PAGE_CACHE_READ_CONTEXT_AHEAD) {
            if (maximum>request->context_count) maximum=request->context_count;
            if (maximum) {
                unsigned back=request->context_back;
                window_first-=back<maximum?back:maximum-1U;
            }
        }
#endif
#if BOAROS_MAX_CPUS == 1
        CACHE_READ_SCOPE(check,cache,true);
#endif
        if (request->read_window==KERNEL_PAGE_CACHE_READ_QUEUED_AHEAD) {
#if BOAROS_MAX_CPUS > 1
            READAHEAD_SCOPE(check,cache);
#endif
            unsigned queued=queued_readahead_pages(cache->record,node,demand_first);
            if (queued<maximum) maximum=queued;
        }
        uint64_t size=kernel_vfs_node_size(node);
        uint64_t offset=request->first<<BOAROS_PAGE_SHIFT;
        if (maximum>1 && !cache->record->stopping && read_cache_open(node) && offset<size &&
            physical_page_available(cache->allocator)>cache->record->high+maximum+2U) {
            if (request->read_window==KERNEL_PAGE_CACHE_FAULT_EXEC_AHEAD) {
                unsigned back=maximum/2U;
                window_first=demand_first>back?demand_first-back:0;
            }
            uint64_t remaining=((size-1)>>BOAROS_PAGE_SHIFT)+1-window_first;
            window=remaining<maximum?(size_t)remaining:maximum;
#if BOAROS_MAX_CPUS > 1
            empty_window=request->empty_index;
#if BOAROS_USER_SMP
            empty_window |= request->read_window==KERNEL_PAGE_CACHE_READ_CONTEXT_AHEAD;
#endif
#else
            empty_window=RB_EMPTY(&node->cache_pages);
#endif
        }
    }
#endif
    union foreground_workspace *lease=(demand_count>1 || window>1)?foreground_workspace_take(cache):NULL;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (window>1 && lease) {
        required=(int)(demand_first-window_first);
        request->first=window_first;
        request->pages=lease->read.fault_pages;
        request->count=window;
        memset(request->pages,0,window*sizeof(*request->pages));
        for (size_t i=0;i<window;i++) request->pages[i].status=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
        request->pages[required]=*demand;
    } else window=1;
#endif
    if (request->count>1 && !lease) {
        for (size_t i=0;i<request->count;i++)
            if (request->pages[i].status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND)
                request->pages[i].status=KERNEL_PAGE_CACHE_STATUS_NO_MEMORY;
        return;
    }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
scalar:;
#endif
    /* The lease lives only in the existing prepared-read callback. A cold
     * fault may borrow a bounded result table here; callers still own one page. */
    struct kernel_page_cache_entry *single_entry;
    struct kernel_page_cache_entry **entries=lease?lease->read.entries:&single_entry;
    int pending=0;
    bool all_missing = request->all_missing && required<0;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    /* A forward window on an empty index has the same preparation order
     * as a demand batch. Publication still reconciles concurrent loaders. */
    all_missing |= required==0 && empty_window;
#endif
    if (all_missing) {
        /* Publication rechecks the range even if allocation failed. */
        memset(entries,0,request->count*sizeof(*entries));
        pending=1;
    } else for (;;) {
#if BOAROS_MAX_CPUS > 1
        KERNEL_LOCK_SCOPE(lookup);
        CACHE_INDEX_SCOPE(index,node);
        if (node->cache_index_closed) {
            kernel_raw_lock_release(&index);
            kernel_mutex_lock(&cache->record->metadata,&lookup);
            kernel_raw_rwlock_write_acquire(&node->cache_index_lock,&index);
        }
#else
        CACHE_READ_SCOPE(lookup, cache, request->count <= READ_INDEX_BATCH);
#endif
        if (!read_cache_open(node)) {
#if BOAROS_MAX_CPUS > 1
            if (index.lock) kernel_raw_lock_release(&index);
            if (lookup.lock) kernel_lock_release(&lookup);
#else
            cache_read_guard_release(&lookup);
#endif
            kernel_file_mapping_wait(node);
            continue;
        }
        uint64_t size=kernel_vfs_node_size(node);
        struct kernel_page_cache_entry *next=index_at_or_after(node,request->first);
        size_t missing=0;
        for (size_t i = 0; i < request->count; i++) {
            struct kernel_page_cache_read_page *page = &request->pages[i];
            entries[i] = NULL;
            if (page->status != KERNEL_PAGE_CACHE_STATUS_NOT_FOUND) continue;
            uint64_t offset = (request->first + i) << BOAROS_PAGE_SHIFT;
            if (offset >= size) {
                page->status = KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE;
                continue;
            }
            uint64_t index=request->first+i;
            while (next && next->page_index<index)
                next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,next);
            struct kernel_page_cache_entry *entry=next && next->page_index==index?next:NULL;
            if (entry) {
                if (required>=0 && i!=(size_t)required) {
                    page->status=KERNEL_PAGE_CACHE_STATUS_BUSY;
                    continue;
                }
                if (read_entry_ready(entry)) {
                    size_t valid = size - offset < BOAROS_PAGE_SIZE ? size - offset : BOAROS_PAGE_SIZE;
                    take_read_page_borrow(cache, entry, &page->physical_address, &page->valid_bytes, &page->entry, valid,request->no_reuse);
                    note_read_hits(cache,1);
                    page->status = KERNEL_PAGE_CACHE_STATUS_OK;
                    continue;
                }
                entry_borrow(entry); entries[i] = entry;
            } else missing++;
            pending = 1;
        }
        all_missing=required<=0 && missing==request->count;
        /* A racing loader may have filled the demand slot after the fast
         * miss. Keep its real borrow and abandon optional misses before
         * preparing headers or physical pages. */
        if (required >= 0 && (entries[required] ||
            request->pages[required].status != KERNEL_PAGE_CACHE_STATUS_NOT_FOUND)) {
            pending = entries[required] != NULL;
            for (size_t i=0;i<request->count;i++)
                if (i!=(size_t)required)
                    request->pages[i].status=KERNEL_PAGE_CACHE_STATUS_BUSY;
        }
        break;
    }
    if (pending) read_batch_local(cache,request->file,request->first,request->pages,request->count,entries,
        lease?&lease->read:NULL,request->no_reuse,required,all_missing);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (required>=0) {
        *demand=request->pages[required];
        request->first=demand_first;
        request->pages=demand;request->count=demand_count;
        if (demand->status==KERNEL_PAGE_CACHE_STATUS_NO_MEMORY) {
            /* Optional descriptors/pages must not turn a scalar demand into
             * ENOMEM. Drain first, release the lease, then try scalar once. */
            foreground_workspace_put(cache,lease);lease=NULL;
            required=-1;*demand=(struct kernel_page_cache_read_page){.status=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND};
            goto scalar;
        }
    }
#endif
    if (lease) foreground_workspace_put(cache,lease);
}

#if BOAROS_MAX_CPUS > 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES
/* The first miss precedes publication of the loading entries. Share that
 * preparation only for readers of the same file range. A file reference
 * pins the mapping state, even across truncation and failed allocation. */
static struct kernel_file_mapping_state *claim_mapped_fill(
    struct cache_read_batch_request *request)
{
    struct kernel_vfs_node *node=request->node;
    struct kernel_file_mapping_state *state=__atomic_load_n(&node->mapping_state,__ATOMIC_ACQUIRE);
    if (!state) return NULL;
    struct kernel_wait_token token;
    {
        CACHE_INDEX_SCOPE(guard,node);
        if (!state->mapped_fill) {
            state->mapped_fill=request->first+1;
            return state;
        }
        if (state->mapped_fill!=request->first+1) return NULL;
        if (kernel_wait_prepare(&state->changed,0,0,&token)) return NULL;
    }
    enum kernel_wait_wake_reason reason;
    if (kernel_wait_park_and_finish(&token,&reason)) __builtin_trap();
    /* Recheck the demand under the normal index protocol. No speculative
     * page, completion status or backing epoch is lent to another caller. */
    request->all_missing=false;
    request->read_window=KERNEL_PAGE_CACHE_FAULT_SINGLE;
    return NULL;
}
#endif

static enum kernel_page_cache_status get_batch(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file, uint64_t first,
    struct kernel_page_cache_read_page *pages, size_t count, int no_reuse,int read_window,bool take_physical,
    unsigned demand_pages)
{
    /* A direct physical result is valid only for a scalar call. The fast
     * scan can roll back entry borrows when a later slot needs a retry. */
    if (take_physical && count != 1) __builtin_trap();
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!cache_live(cache) || !node || count > KERNEL_PAGE_CACHE_READ_BATCH_MAX ||
        (count && (!pages || first > UINT64_MAX >> BOAROS_PAGE_SHIFT ||
            count - 1 > (UINT64_MAX >> BOAROS_PAGE_SHIFT) - first)))
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    if (!count) return KERNEL_PAGE_CACHE_STATUS_OK;
    struct cache_read_batch_request request = {
        .cache=cache, .file=file, .node=node, .first=first, .pages=pages,
        .count=count, .no_reuse=no_reuse, .read_window=read_window,
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        .demand_pages=demand_pages,
#endif
    };
#if !BOAROS_PAGE_CACHE_READAHEAD_PAGES
    (void)demand_pages;
#endif
    /* local首个缺页后交给inode资格下的重查，不重复预扫整批。remote须先
     * 取出全部热页：尚未执行的CPU0请求被取消时，后部成功项也继续有效。 */
    if (!read_cached_batch(&request,take_physical))
        /* The fast scan only returns hits and a possible EOF suffix. */
        return pages[count-1].status;
#if BOAROS_MAX_CPUS > 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES
    struct kernel_file_mapping_state *producer = take_physical && request.all_missing &&
        request.read_window==KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND ?
        claim_mapped_fill(&request) : NULL;
#endif
    prepare_read_batch(&request);
#if BOAROS_MAX_CPUS > 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (producer) {
        { CACHE_INDEX_SCOPE(guard,node); producer->mapped_fill=0; }
        if (kernel_wait_queue_registrations(&producer->changed)) cache_wake(&producer->changed);
    }
#endif
    request_return(cache->record);
    enum kernel_page_cache_status result = KERNEL_PAGE_CACHE_STATUS_OK;
    for (size_t i = 0; i < count; i++) if (pages[i].status) {
        pages[i].physical_address = 0;
        pages[i].valid_bytes = 0;
        if (!result) result = pages[i].status;
    }
    return result;
}

enum kernel_page_cache_status kernel_page_cache_get_batch(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,uint64_t first,
    struct kernel_page_cache_read_page *pages,size_t count,int no_reuse)
{ return get_batch(cache,file,first,pages,count,no_reuse,0,false,0); }

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
#if BOAROS_PAGE_CACHE_WIDE_READ
enum kernel_page_cache_status kernel_page_cache_get_stream_batch(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file, uint64_t first,
    struct kernel_page_cache_read_page *pages, size_t count, bool wide)
{
    return get_batch(cache, file, first, pages, count, 0, wide ?
        KERNEL_PAGE_CACHE_READ_WIDE_STREAM_AHEAD : KERNEL_PAGE_CACHE_READ_STREAM_AHEAD, false, 0);
}
#endif
enum kernel_page_cache_status kernel_page_cache_get_forward_page(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,uint64_t first,
    struct kernel_page_cache_read_page *page,enum kernel_page_cache_fault_window window)
{
    return get_batch(cache,file,first,page,1,0,window,false,0);
}
enum kernel_page_cache_status kernel_page_cache_get_demand_page(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,uint64_t first,
    struct kernel_page_cache_read_page *page,unsigned pages)
{
    return get_batch(cache,file,first,page,1,0,KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND,false,pages);
}
#endif

static void resize_apply(struct kernel_page_cache_resize *,uint64_t);
static int write_admission(struct kernel_page_cache *cache,struct kernel_vfs_node *node,int space_pressure);

#if BOAROS_PAGE_SIZE > 4096
static bool can_start_partial_write(const struct kernel_vfs_node *node,
    uint64_t offset,size_t count)
{
    const struct kernel_vfs_instance *instance=node->instance;
    size_t block=instance->writeback_block_size;
    uint64_t base=offset&~(uint64_t)BOAROS_PAGE_MASK;
    uint64_t size=kernel_vfs_node_size(node);
    return instance->ops->partial_cache_writes && block && block<BOAROS_PAGE_SIZE &&
        !((offset|count)&(block-1U)) && base<=size && size-base>=BOAROS_PAGE_SIZE;
}

static bool can_extend_partial_write(const struct kernel_page_cache_entry *entry,
    size_t start,size_t end)
{
    size_t begin=entry->valid_begin,limit=entry->valid_end;
    size_t mask=entry->node->instance->writeback_block_size-1U;
    /* Keep the known range contiguous. Any added filesystem blocks must be
     * complete, including when a user copy ended early. */
    return start<=limit && end>=begin &&
        (start>=begin || !(start&mask)) && (end<=limit || !(end&mask));
}
#endif

/* 已发布entry的借用覆盖其数据页，不再另加物理引用；完整冷覆盖只准备私有候选，
 * 用户来源缺页结束后才发布，避免把未初始化数据交给读取者或等待自身加载。 */
static enum kernel_page_cache_status prepare_write_entry(struct kernel_page_cache *cache,
    struct kernel_vfs_file *file, struct kernel_vfs_node *node, uint64_t offset, size_t count,int whole,
    struct kernel_page_cache_entry **entry, struct kernel_page_cache_entry **candidate,
    uint64_t *address)
{
    uint64_t index=offset>>BOAROS_PAGE_SHIFT;
    int missing;
    {
#if BOAROS_MAX_CPUS > 1
        CACHE_INDEX_SCOPE(guard,node);
        *entry = node->cache_index_closed ? NULL : index_find_scalar(node,index);
        missing = !*entry && !node->cache_index_closed;
#else
        CACHE_SCOPE(guard,cache);
        *entry = index_find_scalar(node,index);
        missing = *entry == NULL;
#endif
        enum kernel_page_cache_status status=*entry?entry_load_status(*entry):KERNEL_PAGE_CACHE_STATUS_NOT_FOUND;
        if (status==KERNEL_PAGE_CACHE_STATUS_OK
#if BOAROS_PAGE_SIZE > 4096
            || (status==CACHE_LOAD_PARTIAL &&
                can_extend_partial_write(*entry,offset&BOAROS_PAGE_MASK,(offset&BOAROS_PAGE_MASK)+count))
#endif
        ) {
            entry_borrow(*entry);
            *address=(*entry)->physical_address;
            return KERNEL_PAGE_CACHE_STATUS_OK;
        }
        *entry=NULL;
    }
    if (missing && (whole || (index<<BOAROS_PAGE_SHIFT)>=kernel_vfs_node_size(node))) {
        return allocate_entry(cache,node,index,whole ? CACHE_PAGE_FILL_CONTENT : CACHE_PAGE_FILL_ZERO,candidate,NULL);
    }
#if BOAROS_PAGE_SIZE > 4096
    if (missing && can_start_partial_write(node,offset,count)) {
        enum kernel_page_cache_status status=allocate_entry(cache,node,index,CACHE_PAGE_FILL_CONTENT,candidate,NULL);
        if (!status) (*candidate)->load_status=CACHE_LOAD_PARTIAL;
        return status;
    }
#else
    (void)count;
#endif
    struct kernel_page_cache_read_page page={0};
    enum kernel_page_cache_status status=kernel_page_cache_get_batch(cache,file,index,&page,1, 0);
    if (status) return status;
    /* 装入器已经交出真实entry借用，直接转给写入现场；不先换成物理
     * 引用再查询索引取回同一借用。文件写操作门排除同inode的退休。 */
    if (!page.entry) __builtin_trap();
    *entry=page.entry;*address=page.physical_address;
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

struct prepare_space {
    struct kernel_vfs_node *node;
    uint64_t offset,accepted_end;
    size_t length,ready;
    int mapping,error,complete;
    bool overwrite_mapped;
    struct file_write_reservation *reservation;
};
static void prepare_space_locked(struct prepare_space *request)
{
    struct kernel_vfs_node *node=request->node;
    size_t length=request->length;
    if (request->mapping) {
        uint64_t epoch;
        if (kernel_file_mapping_epoch(node,&epoch)) { request->error=-KERNEL_EBUSY; return; }
        if (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_IMMUTABLE) { request->error=-KERNEL_EPERM; return; }
        if (request->offset>=node->size) { request->error=-KERNEL_EFAULT; return; }
        if (length>node->size-request->offset) length=node->size-request->offset;
    }
    request->error=node->instance->ops->error(node->instance);
    if (!request->error) {
        if (node->instance->ops->reserve_write)
            request->error=node->instance->ops->reserve_write(node,request->offset,length,&request->ready,&request->complete,request->reservation);
        else if (node->instance->ops->prepare_write)
            request->error=node->instance->ops->prepare_write(node,request->offset,length,&request->ready,&request->complete);
        else request->ready=length;
    }
    if (request->ready>length || (!request->error && request->ready!=length)) __builtin_trap();
    if (request->mapping && request->ready!=length && !request->error) __builtin_trap();
}
static void prepare_space(void *argument)
{
    struct prepare_space *request=argument;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(request->node,&io,1);
    prepare_space_locked(request);
}
static void finish_space(void *argument)
{
    struct prepare_space *request=argument;
    struct kernel_vfs_node *node=request->node;
    KERNEL_LOCK_SCOPE(io);kernel_vfs_node_lock(node,&io,1);
    node->instance->ops->finish_reservation(node,request->reservation,request->offset,request->accepted_end);
}
static void complete_space(void *argument)
{
    struct prepare_space *request=argument;
    struct kernel_vfs_node *node=request->node;
    request->error=kernel_page_cache_writeback_range_borrowing(node->instance->page_cache,
        node,0,UINT64_MAX,kernel_io_context_current()->locks,false);
    if (!request->error) request->error=node->instance->ops->complete_write(node);
}
static int prepare_space_request(struct kernel_page_cache *cache,struct prepare_space *request,
    void (*execute)(void *))
{
    if (request->overwrite_mapped) {
        struct kernel_vfs_instance *instance = request->node->instance;
        if (instance->read_only) return -KERNEL_EROFS;
        int error = instance->ops->error(instance);
        if (!error) request->ready = request->length;
        return error;
    }
    /* 来源pin和页写资格在空间准备前归还；write/offset门闩保持同次写互斥。
     * CPU0后端借用这些门闩，CALLER后端直接使用当前任务的事务现场。 */
    struct kernel_io_context *context=kernel_io_context_current();
    if (context->user_pins || context->cache_writes || context->backend_depth || kernel_cpu_current()->raw_locks)
        __builtin_trap();
    for (struct kernel_lock_guard *g=context->locks;g;g=g->previous)
        if (g->lock->rank>15) __builtin_trap();
    if (request->node->instance->ops->file_operation_execution == KERNEL_VFS_EXECUTION_CPU0 &&
        kernel_page_cache_needs_cpu0(cache)) {
        if (run_request(cache,execute,request,1,NULL)) return -KERNEL_EIO;
    } else execute(request);
    return request->error;
}
int kernel_page_cache_try_map_overwrite(struct kernel_vfs_node *node, uint64_t offset,
    struct kernel_page_cache_alias *alias, uint64_t *physical)
{
    struct kernel_vfs_instance *instance = node->instance;
    struct kernel_page_cache *cache = instance->page_cache;
    const struct kernel_vfs_backend *ops = instance->ops;
    size_t length = node->size - offset;
    if (length > BOAROS_PAGE_SIZE) length = BOAROS_PAGE_SIZE;
    if (!ops->overwrite_mapped || instance->read_only ||
        (kernel_vfs_node_attributes(node) & KERNEL_VFS_INODE_IMMUTABLE) ||
        ops->error(instance) || !ops->overwrite_mapped(node, offset, length)) return 0;

    /* A snapshot that closed writers first must finish before this fault.
     * Any later snapshot sees the alias and must take the MM writer to
     * rearm it. The fault holds that writer through writable PTE publication. */
    {
        CACHE_SCOPE(guard, cache);
        {
            CACHE_INDEX_SCOPE(index, node);
#if BOAROS_MAX_CPUS > 1
            if (node->cache_index_closed) return 0;
#endif
            struct kernel_page_cache_entry *entry = index_find(node, offset >> BOAROS_PAGE_SHIFT);
            if (!entry || entry_load_status(entry) != KERNEL_PAGE_CACHE_STATUS_OK ||
                (__atomic_load_n(&entry->writes, __ATOMIC_ACQUIRE) & (CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED)))
                return 0;
            if (physical_page_acquire(cache->allocator, entry->physical_address)) __builtin_trap();
            *physical = entry->physical_address;
            note_read_hits(cache, 1);
            link_alias(entry, alias);
            dirty_mark_entry_indexed(entry, 0, length, true, true);
        }
        if (cache->record->force_writeback) dirty_notify_forced(cache->record);
    }
    kernel_page_cache_notify_dirty_node(cache, node);
    return 1;
}

int kernel_page_cache_prepare_mapping_write(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    uint64_t index,struct kernel_page_cache_reservation *reservation)
{
    struct prepare_space request={.node=node,.offset=index<<BOAROS_PAGE_SHIFT,
        .length=BOAROS_PAGE_SIZE,.mapping=1,.reservation=&reservation->ticket};
    int result=prepare_space_request(cache,&request,prepare_space);
    if (result && reservation->ticket.owner) {
        request.accepted_end=request.offset;
        prepare_space_request(cache,&request,finish_space);
    }
    if (!result) {
        reservation->offset=request.offset;
        reservation->end=request.offset+request.ready;
    }
    return result;
}
void kernel_page_cache_accept_mapping_write(struct kernel_vfs_node *node,
    struct kernel_page_cache_reservation *reservation)
{
    if (reservation->ticket.owner)
        node->instance->ops->accept_reservation(node,&reservation->ticket,reservation->offset,reservation->end);
}
void kernel_page_cache_finish_mapping_write(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    struct kernel_page_cache_reservation *reservation,int accepted)
{
    if (!reservation->ticket.owner)return;
    struct prepare_space request={.node=node,.reservation=&reservation->ticket,.offset=reservation->offset,
        .accepted_end=accepted?reservation->end:reservation->offset};
    prepare_space_request(cache,&request,finish_space);
    *reservation=(struct kernel_page_cache_reservation){0};
}

static inline unsigned cached_user_batch(const struct kernel_vfs_write_source *source,
    uint64_t offset, size_t limit, uint64_t *address)
{
    if (!source->mm || source->user.count != 1 || source->user.index ||
        (offset & BOAROS_PAGE_MASK))
        return 0;
    const struct kernel_uaccess_iovec *iov = source->user.iov;
    *address = iov->base + source->user.offset;
    if (source->user.offset >= iov->length)
        return 0;
    uint64_t available = iov->length - source->user.offset;
    if (limit > available) limit = available;
    size_t pages = limit / BOAROS_PAGE_SIZE;
    unsigned maximum = KERNEL_MM_USER_READ_BATCH;
#if !BOAROS_USER_SMP && !defined(__loongarch__)
    maximum -= !!(*address & BOAROS_PAGE_MASK);
#endif
    return pages > maximum ? maximum : (unsigned)pages;
}

#if BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1
enum { WRITE_INPUT_PAGES = KERNEL_MM_USER_READ_BATCH + BOAROS_USER_SMP };
struct cached_write_workspace {
    struct kernel_mm_user_pin pins[WRITE_INPUT_PAGES];
    union {
        struct kernel_page_cache_write_borrow writers[KERNEL_MM_USER_READ_BATCH];
        void *append[KERNEL_MM_USER_READ_BATCH];
    };
};
_Static_assert(sizeof(struct cached_write_workspace) <= BOAROS_PAGE_SIZE,
    "write descriptors fit in the task I/O page");

/* An unaligned input spans one more page than its full-page output.
 * Keep the ordinary pin bound. If the extra page isn't ready, the original
 * partial prefix and the fault-capable tail are still valid. */
static inline unsigned pin_write_input(struct kernel_mm *mm, uint64_t first,
    unsigned count, struct kernel_mm_user_pin *pins)
{
    unsigned limit = KERNEL_MM_USER_READ_BATCH;
    if (count <= limit) return kernel_mm_try_pin_user_read_batch(mm, first, count, pins);
    unsigned held = kernel_mm_try_pin_user_read_batch(mm, first, limit, pins);
    if (held == limit)
        held += kernel_mm_try_pin_user_read_batch(mm, first + limit * BOAROS_PAGE_SIZE, 1, pins + limit);
    return held;
}

static inline void unpin_write_input(struct kernel_mm_user_pin *pins, unsigned count)
{
    if (count > KERNEL_MM_USER_READ_BATCH) {
        kernel_mm_unpin_user_read_batch(pins + KERNEL_MM_USER_READ_BATCH, 1);
        --count;
    }
    kernel_mm_unpin_user_read_batch(pins, count);
}

/* One offset applies to the entire contiguous source. Consecutive destination
 * pages borrow the shared boundary page once and still copy in file order. */
static inline void copy_cached_user_page(struct kernel_vfs_write_source *source,
    unsigned char *destination, const struct kernel_mm_user_pin *pins, size_t skew)
{
    source->data = (const unsigned char *)pins[0].page + skew;
    kernel_vfs_write_source_copy(source, destination, BOAROS_PAGE_SIZE - skew);
    if (skew) {
        source->data = pins[1].page;
        kernel_vfs_write_source_copy(source, destination + BOAROS_PAGE_SIZE - skew, skew);
        source->chunks++;
    }
    kernel_vfs_write_source_advance(source, BOAROS_PAGE_SIZE);
}

#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
static __attribute__((noinline)) unsigned copy_cached_user_ready(
    struct kernel_vfs_write_source *source, uint64_t address, unsigned count,
    void *const *entries, const struct kernel_page_cache_write_borrow *writers)
{
    struct kernel_mm_copy_target targets[KERNEL_MM_USER_READ_BATCH];
    for (unsigned i = 0; i < count; i++) {
        struct kernel_page_cache_entry *entry = writers ? writers[i].entry : entries[i];
        targets[i] = (struct kernel_mm_copy_target){entry->data, entry->physical_address};
    }
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag = kernel_cost_capture();
    uint64_t start = kernel_cost_clock();
#endif
    unsigned ready = kernel_mm_copy_from_ready_user_pages(source->mm, address, targets, count);
    size_t bytes = (size_t)ready * BOAROS_PAGE_SIZE;
    if (ready) {
#if BOAROS_COST_DIAGNOSTICS
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_TICKS, kernel_cost_clock() - start);
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_BYTES, bytes);
#endif
        COST_ADD(COPY_FROM_USER, bytes);
        COST_IO_ADD(3, bytes);
        source->data = NULL;
        source->user.offset += bytes;
        source->chunks += ready * (1 + !!(address & BOAROS_PAGE_MASK));
    }
    return ready;
}
#endif

/* Only the real writer can insert these pages. An earlier writer or a
 * concurrent reader may have populated the range during preparation. Stop
 * at the first existing page and return every unused candidate. */
static size_t publish_uncached_batch(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset, struct kernel_vfs_write_source *source,
    size_t limit, struct file_write_reservation *ticket, void **entries, unsigned complete)
{
    uint64_t first = offset >> BOAROS_PAGE_SHIFT;
    unsigned extra = !!((source->user.iov->base + source->user.offset) & BOAROS_PAGE_MASK);
    unsigned published = 0;
    if (complete) {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node, &io, 1);
        uint64_t eof = kernel_vfs_node_size(node);
        if (offset == eof || (ticket->owner && !(eof & BOAROS_PAGE_MASK))) {
            {
                CACHE_SCOPE(guard, cache);
                {
                    CACHE_INDEX_SCOPE(index, node);
#if BOAROS_MAX_CPUS > 1
                    if (!node->cache_index_closed)
#endif
                    {
                        struct kernel_page_cache_entry *last = node->cache_pages.last;
                        struct kernel_page_cache_entry *next = last && last->page_index >= first ?
                            index_at_or_after(node, first) : NULL;
                        for (; published < complete; published++) {
                            if (next && next->page_index == first + published) break;
                            struct kernel_page_cache_entry *entry = entries[published];
                            prepare_entry_publication(entry, KERNEL_PAGE_CACHE_STATUS_OK);
                            if (cache_page_insert(&node->cache_pages, entry))
                                __builtin_trap();
                        }
                    }
                }
                for (unsigned i = 0; i < published; i++)
                    account_entry_publication(cache, entries[i],true);
                if (published) {
                    {
                        CACHE_INDEX_SCOPE(index, node);
                        for (unsigned i = 0; i < published; i++)
                            dirty_mark_entry_indexed(entries[i],0,BOAROS_PAGE_SIZE,false,true);
                    }
                    dirty_charge(cache->record, node, published);
                    dirty_notify_forced(cache->record);
                }
            }
            if (published) {
                size_t length = (size_t)published * BOAROS_PAGE_SIZE;
                kernel_vfs_node_written(node, offset + length);
                if (length == limit && ticket->owner && node->instance->ops->finish_full_reservation)
                    node->instance->ops->finish_full_reservation(ticket);
            }
        }
    }
    for (unsigned i = published; i < complete; i++)
        (void)abandon_entry(cache, entries[i], KERNEL_PAGE_CACHE_STATUS_OK);
    size_t bytes = (size_t)published * BOAROS_PAGE_SIZE;
    if (published) source->data = NULL;
    source->user.offset += bytes;
    source->chunks += published * (1 + extra);
    return bytes;
}

/* A NULL ticket requests private preparation only. The caller does not
 * hold the write operation in that case and cannot publish or advance the
 * user cursor. A real ticket follows admission, even for an overwrite. */
static __attribute__((noinline)) size_t copy_uncached_write_batch(
    struct kernel_page_cache *cache, struct kernel_vfs_node *node, uint64_t offset,
    struct kernel_vfs_write_source *source, size_t limit,
    struct file_write_reservation *ticket)
{
    uint64_t address;
    unsigned count = cached_user_batch(source, offset, limit, &address);
    if (count < 2) return 0;
#if CACHE_WRITE_PREFILL
    if (source->prefill && source->prefill->count && ticket) {
        struct kernel_cache_write_batch *batch = source->prefill;
        struct kernel_page_cache_entry *entry = batch->entries[0];
        if (!source->user.offset && entry->node == node &&
            entry->page_index == (offset >> BOAROS_PAGE_SHIFT) && count >= batch->count &&
            !kernel_file_mapping_has_mappings(node) && !kernel_memory_control_active()) {
            unsigned ready = batch->count;
            batch->count = 0;
            return publish_uncached_batch(cache,node,offset,source,limit,ticket,batch->entries,ready);
        }
    }
#endif
#if defined(BOAROS_ARCH_AARCH64) && ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS > 1
    void *entries[KERNEL_MM_USER_READ_BATCH];
#else
    size_t skew = address & BOAROS_PAGE_MASK;
    unsigned extra = skew != 0;
    struct kernel_task_io_buffer scratch = {0};
    struct kernel_mm_user_pin pair_pins[3];
    void *pair_entries[2];
    struct kernel_mm_user_pin *pins = pair_pins;
    void **entries = pair_entries;
    if (count > 2) {
        if (kernel_task_io_buffer_acquire(&scratch, cache->allocator)) return 0;
        struct cached_write_workspace *work = scratch.data;
        pins = work->pins;
        entries = work->append;
    }
#endif
    uint64_t pages[KERNEL_MM_USER_READ_BATCH];
    uint64_t first = offset >> BOAROS_PAGE_SHIFT;
    unsigned owned = physical_page_allocate_batch(cache->allocator, pages, count);
    if (owned && kernel_memory_charge_pages(cache->allocator,pages,owned,0,CG_MEM_CACHE)) {
        physical_page_release_batch(cache->allocator,pages,owned);
        owned=0;
    }
    unsigned headers = owned ? kernel_heap_allocate_zeroed_batch_nosleep(
        cache->heap, owned, sizeof(struct kernel_page_cache_entry), entries) : 0;
    unsigned built = 0;
    for (; built < headers; built++) {
        struct kernel_page_cache_entry *entry = entries[built];
        if (kernel_vfs_node_acquire(node)) break;
        entry->cache = cache;
        entry->node = node;
        entry->page_index = first + built;
        entry->physical_address = pages[built];
        entry->page_references_owned = 1;
        if (physical_page_map_owned(cache->allocator, pages[built], (void **)&entry->data))
            __builtin_trap();
    }
    kernel_heap_release_small_batch(cache->heap, entries + built, headers - built);
    physical_page_release_batch(cache->allocator, pages + built, owned - built);
    unsigned complete = 0;
#if defined(BOAROS_ARCH_AARCH64) && ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS > 1
    if (built) {
        /* Private candidate pages hold no locks yet; native user copy avoids
         * pinning and unpinning user pages through the physical allocator. */
        while (complete < built) {
            struct kernel_page_cache_entry *entry = entries[complete];
            size_t done = 0;
            enum kernel_uaccess_status status = kernel_copy_from_user(
                source->mm, entry->data, address + (uint64_t)complete * BOAROS_PAGE_SIZE,
                BOAROS_PAGE_SIZE, &done);
            if (status != KERNEL_UACCESS_STATUS_OK || done != BOAROS_PAGE_SIZE) break;
            complete++;
        }
    }
#else
    struct kernel_vfs_write_source copy = *source;
#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
    if (built) complete = copy_cached_user_ready(&copy, address, built, entries, NULL);
#endif
    if (built && !complete) {
        unsigned request = built + extra;
        if (request > WRITE_INPUT_PAGES) request = WRITE_INPUT_PAGES;
        memset(pins, 0, request * sizeof(*pins));
        unsigned pinned = pin_write_input(source->mm, address - skew, request, pins);
        complete = pinned > extra ? pinned - extra : 0;
#if CACHE_WRITE_PREFILL
        if (!ticket && kernel_file_mapping_has_mappings(node)) complete = 0;
#endif
        for (unsigned i = 0; i < complete; i++) {
            struct kernel_page_cache_entry *entry = entries[i];
            copy_cached_user_page(&copy, entry->data, pins + i, skew);
        }
        unpin_write_input(pins, pinned);
    }
#endif
    size_t bytes = 0;
    for (unsigned i = complete; i < built; i++)
        (void)abandon_entry(cache, entries[i], KERNEL_PAGE_CACHE_STATUS_OK);

#if CACHE_WRITE_PREFILL
    if (!ticket) {
        source->prefill->count = complete;
        for (unsigned i = 0; i < complete; i++) source->prefill->entries[i] = entries[i];
    } else
#endif
    if (complete) bytes = publish_uncached_batch(cache,node,offset,source,limit,ticket,entries,complete);
#if !defined(BOAROS_ARCH_AARCH64) || !ARCH_UACCESS_NATIVE || BOAROS_MAX_CPUS == 1
    if (scratch.allocator) kernel_task_io_buffer_release(&scratch);
#endif
    return bytes;
}

#if CACHE_WRITE_PREFILL
void kernel_page_cache_prefill(struct kernel_vfs_node *node, uint64_t offset, size_t size,
    struct kernel_vfs_write_source *source, struct kernel_cache_write_batch *batch)
{
    struct kernel_page_cache *cache = node->instance->page_cache;
    unsigned cpus = kernel_cpu_get_boot_count();
    struct kernel_task *task = kernel_task_current();
    if (cpus < 2 || !cache || (task && task->io_buffer) || kernel_memory_control_active() ||
        kernel_file_mapping_has_mappings(node) || node_pressure(node,cache->record,0) ||
        physical_page_available(cache->allocator) <= cache->record->low + KERNEL_MM_USER_READ_BATCH)
        return;
    {
        CACHE_INDEX_SCOPE(index,node);
        if (node->cache_index_closed || index_find(node,offset >> BOAROS_PAGE_SHIFT)) return;
    }
    /* Bound unpublished pages even if many writers queue on one inode.
     * No user pin or scratch page survives the wait for the writer. */
    if (__atomic_fetch_add(&cache->record->prefill_batches, 1, __ATOMIC_RELAXED) >= cpus) {
        __atomic_fetch_sub(&cache->record->prefill_batches, 1, __ATOMIC_RELAXED);
        return;
    }
    batch->cache = cache;
    batch->count = 0;
    source->prefill = batch;
    (void)copy_uncached_write_batch(cache,node,offset,source,size,NULL);
}

void kernel_page_cache_discard_prefill(struct kernel_cache_write_batch *batch)
{
    for (unsigned i = 0; i < batch->count; i++)
        (void)abandon_entry(batch->cache, batch->entries[i], KERNEL_PAGE_CACHE_STATUS_OK);
    if (!__atomic_fetch_sub(&batch->cache->record->prefill_batches, 1, __ATOMIC_RELAXED)) __builtin_trap();
    batch->cache = NULL;
    batch->count = 0;
}
#endif

#if defined(__riscv) && BOAROS_MAX_CPUS == 1
static size_t copy_resident_overwrite_pair(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset,
    struct kernel_vfs_write_source *source, uint64_t address)
{
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node, &io, 1);
    struct kernel_page_cache_record *record = cache->record;
    void *entries[2];
    unsigned complete = 0;
    kernel_preempt_disable();
    {
        KERNEL_IRQ_SCOPE(irq);
        unsigned found = 0;
        if (!kernel_rwlock_busy_locked(&record->metadata.lock, 1) && read_cache_open(node)) {
            uint64_t first = offset >> BOAROS_PAGE_SHIFT;
            struct kernel_page_cache_entry *entry = index_find(node, first);
            for (; found < 2; found++) {
                if (!entry || entry->page_index != first + found || entry->load_status ||
                    entry->retired || entry->writes || entry->writeback || entry->retry_blocked)
                    break;
                entries[found] = entry;
                if (!found) entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
            }
        }
        if (found != 2) goto out;
    }
    /* With the inode writer held and preemption disabled on this CPU, cache
     * retirement and writeback cannot start before the copy is published. */
    complete = copy_cached_user_ready(source, address, 2, entries, NULL);
    if (complete) {
        KERNEL_IRQ_SCOPE(irq);
        unsigned newly_dirty = 0;
        for (unsigned i = 0; i < complete; i++)
            newly_dirty += dirty_mark_entry(entries[i], 0, BOAROS_PAGE_SIZE, false);
        if (newly_dirty) dirty_charge(record, node, newly_dirty);
        dirty_notify_forced(record);
    }
out:
    kernel_preempt_enable();
    return (size_t)complete * BOAROS_PAGE_SIZE;
}
#endif

#if defined(__loongarch__) && BOAROS_USER_SMP
static void end_range_writer(struct kernel_page_cache_record *record,
    struct kernel_vfs_node *node, struct kernel_page_cache_entry *const *entries,
    unsigned count)
{
    __atomic_store_n(&node->cache_write_range, 0, __ATOMIC_RELAXED);
    if (!node->cache_write_waiting) return;
    node->cache_write_waiting = false;
    bool retry = false;
    for (unsigned i = 0; i < count; i++) {
        retry |= entries[i]->retry_blocked;
        entries[i]->retry_blocked = 0;
        cache_wake(&entries[i]->ready);
    }
    if (retry && record->started && !record->stopping) {
        record->requested = 1;
        cache_wake(&record->work);
    }
}
#endif

/* The write-operation guard already excludes competing writes and file
 * extent edits. An in-place copy uses a shared inode I/O guard and borrows
 * each destination under the same cache protection as mapped writeback.
 * On LoongArch SMP each registered writer owns the entry through the copy
 * and dirty publication; cleanup waits for that owner before freeing it. */
static __attribute__((noinline)) size_t copy_cached_overwrite_batch(
    struct kernel_page_cache *cache, struct kernel_vfs_node *node, uint64_t offset,
    struct kernel_vfs_write_source *source, size_t limit)
{
    uint64_t eof = kernel_vfs_node_size(node);
    if (offset >= eof) return 0;
    if (limit > eof - offset) limit = eof - offset;
    uint64_t address;
    unsigned count = cached_user_batch(source, offset, limit, &address);
    if (count < 2) return 0;
#if defined(__riscv) && BOAROS_MAX_CPUS == 1
    if (count == 2) {
        size_t bytes = copy_resident_overwrite_pair(cache, node, offset, source, address);
        if (bytes) return bytes;
    }
#endif
    size_t skew = address & BOAROS_PAGE_MASK;
    unsigned extra = skew != 0;

#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
    bool bounded_copy = !skew && count <= KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES;
    /* The bounded copy needs no user pins. Keep its writer records on the
     * calling stack, where they stay live until indexed release. */
    struct kernel_page_cache_write_borrow short_writers[KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES];
#else
    const bool bounded_copy = false;
#endif
    struct kernel_task_io_buffer scratch = {0};
    if (!bounded_copy && kernel_task_io_buffer_acquire(&scratch, cache->allocator)) return 0;
    struct cached_write_workspace *work = scratch.data;
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
    struct kernel_mm_user_pin *pins = work ? work->pins : NULL;
#else
    struct kernel_mm_user_pin *pins = work->pins;
#endif
#if defined(BOAROS_ARCH_AARCH64) && BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE
    bool native_copy = !kernel_file_mapping_has_mappings(node);
    unsigned pinned = 0;
    if (!native_copy) {
        memset(pins, 0, (count + extra) * sizeof(*pins));
        pinned = pin_write_input(source->mm, address - skew, count + extra, pins);
        if (pinned <= extra) {
            unpin_write_input(pins, pinned);
            kernel_task_io_buffer_release(&scratch);
            return 0;
        }
        count = pinned - extra;
    }
#elif defined(__loongarch__) && BOAROS_MAX_CPUS > 1
    unsigned pinned = 0;
    if (!bounded_copy) {
        memset(pins, 0, (count + extra) * sizeof(*pins));
        pinned = pin_write_input(source->mm, address - skew, count + extra, pins);
        if (pinned <= extra) {
            unpin_write_input(pins, pinned);
            kernel_task_io_buffer_release(&scratch);
            return 0;
        }
        count = pinned - extra;
    }
#elif (!defined(__riscv) && !defined(__loongarch__)) || BOAROS_MAX_CPUS > 1
    memset(pins, 0, (count + extra) * sizeof(*pins));
    unsigned pinned = pin_write_input(source->mm, address - skew, count + extra, pins);
    if (pinned <= extra) {
        unpin_write_input(pins, pinned);
        kernel_task_io_buffer_release(&scratch);
        return 0;
    }
    count = pinned - extra;
#endif
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
    struct kernel_page_cache_write_borrow *writers = bounded_copy ? short_writers : work->writers;
#else
    struct kernel_page_cache_write_borrow *writers = work->writers;
#endif
    memset(writers, 0, count * sizeof(writers[0]));
    unsigned used = 0;
    unsigned complete = 0;
    size_t partial = 0;
    {
        KERNEL_LOCK_SCOPE(io);
#if defined(BOAROS_ARCH_AARCH64) && BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE
        kernel_vfs_node_lock(node, &io, native_copy);
        /* mmap registers under the inode's read lock. Hold write access
         * from the no-alias recheck through the native copy. */
        if (native_copy && kernel_file_mapping_has_mappings(node)) {
            kernel_lock_release(&io);
            kernel_task_io_buffer_release(&scratch);
            return 0;
        }
#else
        kernel_vfs_node_lock(node, &io, BOAROS_MAX_CPUS == 1);
#endif
        {
#if BOAROS_MAX_CPUS > 1
            CACHE_INDEX_SCOPE(index, node);
            if (!node->cache_index_closed && read_cache_open(node)) {
#else
            CACHE_SCOPE(guard, cache);
            if (read_cache_open(node)) {
#endif
                uint64_t first = offset >> BOAROS_PAGE_SHIFT;
                struct kernel_page_cache_entry *entry = index_find(node, first);
                for (; used < count; used++) {
                    if (!entry || entry->page_index != first + used ||
                        !read_entry_ready(entry) || !writer_begin(entry, &writers[used]))
                        break;
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
                    if (used+1<count) entry=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
#else
                    entry_borrow_indexed(entry);
                    entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
#endif
                }
#if !defined(__loongarch__) || BOAROS_MAX_CPUS == 1
                if (used) entry_borrows_add(cache->record, used);
#endif
            }
        }
#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
        complete = used ? copy_cached_user_ready(source, address, used, NULL, writers) : 0;
        if (used && !complete) {
            unsigned request = used + extra;
            if (request > WRITE_INPUT_PAGES) request = WRITE_INPUT_PAGES;
            memset(pins, 0, request * sizeof(*pins));
            unsigned pinned = pin_write_input(source->mm, address - skew, request, pins);
            complete = pinned > extra ? pinned - extra : 0;
            for (unsigned i = 0; i < complete; i++)
                copy_cached_user_page(source, writers[i].entry->data, pins + i, skew);
            unpin_write_input(pins, pinned);
        }
#elif defined(BOAROS_ARCH_AARCH64) && BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE
        if (native_copy) {
            for (; complete < used; complete++) {
                size_t done;
                {
                    COST_SCOPE(copy, UACCESS_COPY_TICKS);
                    done = kernel_copy_from_user_nofault_locked(source->mm,
                        writers[complete].entry->data,
                        address + (uint64_t)complete * BOAROS_PAGE_SIZE, BOAROS_PAGE_SIZE);
                    COST_ADD(UACCESS_COPY_BYTES, done);
                }
                if (done != BOAROS_PAGE_SIZE) {
                    partial = done;
                    break;
                }
            }
            size_t total_copied = (size_t)complete * BOAROS_PAGE_SIZE + partial;
            if (total_copied) {
                COST_ADD(COPY_FROM_USER, total_copied); COST_IO_ADD(3, total_copied);
                source->user.offset += total_copied;
                source->chunks += complete * (1U + extra) + (partial ? 1U : 0U);
            }
        } else {
            complete = used;
            for (unsigned i = 0; i < complete; i++)
                copy_cached_user_page(source, writers[i].entry->data, pins + i, skew);
            unpin_write_input(pins, pinned);
        }
#else
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
        if (bounded_copy) {
            void *target[KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES];
            for (unsigned i = 0; i < used; i++) target[i] = writers[i].entry->data;
            if (used && kernel_mm_copy_from_ready_user_run(source->mm, address, target, used)) {
                complete = used;
                source->data = NULL;
                source->user.offset += (uint64_t)used * BOAROS_PAGE_SIZE;
                source->chunks += used;
            }
        } else
#endif
        {
            complete = used;
            for (unsigned i = 0; i < complete; i++)
                copy_cached_user_page(source, writers[i].entry->data, pins + i, skew);
            unpin_write_input(pins, pinned);
        }
#endif
        if (used) {
            bool finished_indexed = false;
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
            unsigned staged_new=0;
#endif
#if BOAROS_MAX_CPUS > 1
            if (!__atomic_load_n(&cache->record->force_writeback, __ATOMIC_ACQUIRE)) {
                CACHE_INDEX_SCOPE(index, node);
                bool all_hot = !node->cache_index_closed;
                unsigned written_pages = complete + (partial ? 1U : 0U);
#if defined(__loongarch__)
                struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(node);
                unsigned staged=__atomic_load_n(&dirty->staged_count,__ATOMIC_RELAXED);
#endif
                for (unsigned i = 0; i < used && all_hot; i++) {
                    struct kernel_page_cache_entry *entry = writers[i].entry;
                    if (entry_retired(entry) ||
                        (i < written_pages &&
                         (entry->retry_blocked ||
                          entry_load_status(entry) != KERNEL_PAGE_CACHE_STATUS_OK))) {
                        all_hot = false;
                    } else if (i < written_pages && !entry->dirty_indexed) {
#if defined(__loongarch__)
                        /* The instance queue must already own the inode. */
                        if (!dirty->count || staged + ++staged_new > DIRTY_STAGE_MAX)
                            all_hot=false;
#else
                        all_hot=false;
#endif
                    }
                }
                if (all_hot) {
#if defined(__loongarch__)
                    if (staged_new) dirty_charge(cache->record,node,staged_new);
#endif
                    for (unsigned i = used; i > 0; i--) {
                        struct kernel_page_cache_entry *entry = writers[i-1].entry;
                        if (i <= written_pages) {
                            size_t end=i<=complete ? BOAROS_PAGE_SIZE : partial;
#if defined(__loongarch__)
                            if (!entry->dirty_indexed) stage_dirty_link(entry,dirty,0,end);
                            else
#endif
                                dirty_update_range(entry,0,end);
                        }
                        writer_end_indexed(&writers[i-1]);
#if !defined(__loongarch__) || BOAROS_MAX_CPUS == 1
                        /* The index lock still excludes retirement. */
                        (void)entry_drop_borrow(entry);
#endif
                    }
#if defined(__loongarch__)
                    if (staged_new) stage_dirty_charge(cache->record,dirty,staged,staged_new);
#endif
#if !defined(__loongarch__) || BOAROS_MAX_CPUS == 1
                    entry_borrows_sub(cache->record, used);
#endif
                    finished_indexed = true;
                }
            }
#endif
            if (!finished_indexed) {
                CACHE_SCOPE(guard, cache);
                unsigned newly_dirty = 0;
                {
                    CACHE_INDEX_SCOPE(index, node);
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
                    flush_staged_dirty_indexed(cache->record,kernel_vfs_node_dirty_pages(node));
#endif
                    for (unsigned i = used; i > 0; i--) {
                        struct kernel_page_cache_entry *entry = writers[i-1].entry;
                        if (i <= complete) newly_dirty += dirty_mark_entry_indexed(entry,0,BOAROS_PAGE_SIZE,false,true);
                        else if (partial && i == complete + 1U)
                            newly_dirty += dirty_mark_entry_indexed(entry,0,partial,false,true);
                        writer_end_indexed(&writers[i-1]);
#if !defined(__loongarch__) || BOAROS_MAX_CPUS == 1
                        entry_return_locked(entry);
#endif
                    }
                }
#if !defined(__loongarch__) || BOAROS_MAX_CPUS == 1
                entry_borrows_sub(cache->record, used);
#endif
                if (newly_dirty) dirty_charge(cache->record, node, newly_dirty);
                dirty_notify_forced(cache->record);
            }
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
            else if (staged_new)
                dirty_notify_forced(cache->record);
#endif
        }
    }
    if (!bounded_copy) kernel_task_io_buffer_release(&scratch);
    return (size_t)complete * BOAROS_PAGE_SIZE + partial;
}
#endif

#if BOAROS_MAX_CPUS == 1
bool kernel_page_cache_try_write_resident_user_irqs_off(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset, struct kernel_mm *mm,
    uint64_t address, size_t length, bool *notify_dirty)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active()) return false;
#endif
    size_t start = offset & BOAROS_PAGE_MASK;
    size_t first = BOAROS_PAGE_SIZE - (address & BOAROS_PAGE_MASK);
    bool full_block = length==4096U && !(start&4095U);
    uint64_t bad_arg = (uint64_t)(cache == NULL) |
                       (uint64_t)(length == 0U) |
                       (uint64_t)(length > KERNEL_PAGE_CACHE_SHORT_WRITE && !full_block) |
                       (uint64_t)(length > BOAROS_PAGE_SIZE - start);
    if (__builtin_expect(bad_arg != 0U, 0)) return false;

    struct kernel_page_cache_record *record = cache->record;
    if (__builtin_expect((((uint64_t)(cache->state != KERNEL_PAGE_CACHE_LIVE) |
                           (uint64_t)(record == NULL)) != 0U), 0))
        return false;
    uint64_t bad_state = (uint64_t)(record->started == 0) |
                         (uint64_t)(record->stopping != 0) |
                         (uint64_t)(record->force_writeback != 0) |
                         (uint64_t)(kernel_rwlock_busy_locked(&record->metadata.lock, 1) != 0) |
                         (uint64_t)(cache->allocator->available_pages <= record->low) |
                         (uint64_t)(__atomic_load_n(&record->group->dirty, __ATOMIC_RELAXED) >= record->dirty_high);
    if (__builtin_expect(bad_state != 0U, 0)) return false;
    struct kernel_writeback_domain *domain = node->instance->writeback.domain;
    uint64_t usage = domain ? domain_bytes(domain) : 0;
    uint64_t high = domain ? domain_limit(domain, 0) : 0;
    if (__builtin_expect(domain != NULL && usage >= high, 0)) return false;
    struct kernel_page_cache_entry *entry = index_find_scalar(node, offset >> BOAROS_PAGE_SHIFT);
    if (__builtin_expect(!entry, 0)) return false;
    uint64_t entry_busy = (uint64_t)entry->writeback |
                          (uint64_t)entry->retry_blocked |
                          (uint64_t)entry->load_status |
                          (uint64_t)entry->retired |
                          entry->writes;
    if (__builtin_expect(entry_busy != 0U, 0)) return false;

    const void *bytes = kernel_mm_ready_cache_address(mm, address, KERNEL_MM_READ, entry->physical_address);
    if (__builtin_expect(!bytes, 0)) return false;
    const void *tail=NULL;
    if (length>first) {
        if (kernel_file_mapping_has_mappings(node)) return false;
        tail=kernel_mm_ready_cache_address(mm,address+first,KERNEL_MM_READ,entry->physical_address);
        if (!tail) return false;
    }
    /* All pages are ready, so the backend can charge exactly the space
     * consumed by the immediate copy. */
    if (__builtin_expect(!node->instance->ops->prepare_resident_write(node, offset, length), 0))
        return false;
    if (tail) {
        memcpy(entry->data+start,bytes,first);
        memcpy(entry->data+start+first,tail,length-first);
#if defined(__riscv)
    } else if (length==BOAROS_PAGE_SIZE) {
        if (entry->data!=bytes) riscv_copy_page(entry->data,bytes);
#endif
    } else memmove(entry->data + start, bytes, length);
    bool newly_dirty = dirty_mark_entry(entry, start, start + length, true);
    *notify_dirty = !domain || usage + (newly_dirty ? BOAROS_PAGE_SIZE : 0) >= background_limit(high);
    COST_ADD(USER_RESOLUTIONS, 1); COST_IO_ADD(4, 1);
    COST_ADD(COPY_FROM_USER, length);
    return true;
}

size_t kernel_page_cache_try_write_resident(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t offset,struct kernel_vfs_write_source *source,size_t length,
    bool *notify_dirty)
{
    struct kernel_uaccess_iov_cursor *cursor=&source->user;
    uint64_t address=cursor->iov->base+cursor->offset;
    size_t start=offset&BOAROS_PAGE_MASK;
    if (length>cursor->iov->length-cursor->offset ||
        length>BOAROS_PAGE_SIZE-start || length>BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK))
        return 0;

    KERNEL_IRQ_SCOPE(irq);
    struct kernel_page_cache_record *record=cache->record;
    if (!record->started || record->stopping || record->force_writeback ||
        kernel_rwlock_busy_locked(&record->metadata.lock,1) ||
        physical_page_available(cache->allocator)<=record->low ||
        __atomic_load_n(&record->group->dirty,__ATOMIC_RELAXED)>=record->dirty_high ||
        node->instance->ops->error(node->instance)) return 0;
    struct kernel_writeback_domain *domain=node->instance->writeback.domain;
    uint64_t usage=domain ? domain_bytes(domain) : 0;
    uint64_t high=domain ? domain_limit(domain,0) : 0;
    if (domain && usage>=high) return 0;
    struct kernel_page_cache_entry *entry=index_find_scalar(node,offset>>BOAROS_PAGE_SHIFT);
    if (!entry || entry->writeback || entry->retry_blocked ||
        entry_load_status(entry)!=KERNEL_PAGE_CACHE_STATUS_OK || entry_retired(entry) ||
        __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)) return 0;

    const void *bytes=kernel_mm_ready_cache_address(source->mm,address,KERNEL_MM_READ,entry->physical_address);
    if (!bytes) return 0;
    /* The inode writer keeps the mapping or reservation live. This bounded
     * copy publishes its dirty state before either cached page can retire. */
    source->data=bytes;
    kernel_vfs_write_source_copy(source,entry->data+start,length);
    kernel_vfs_write_source_advance(source,length);
    bool newly_dirty=dirty_mark_entry(entry,start,start+length,true);
    /* In this IRQ scope only the first dirty charge changed the domain usage.
     * Allocator pressure and forced writeback use their own notifications. */
    *notify_dirty=!domain || usage+(newly_dirty ? BOAROS_PAGE_SIZE : 0)>=background_limit(high);
    COST_ADD(USER_RESOLUTIONS,1); COST_IO_ADD(4,1);
    return length;
}

static __attribute__((noinline)) bool copy_hot_write(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset, uint64_t old_size,
    struct kernel_vfs_write_source *source, size_t length,
    struct file_write_reservation *ticket, bool last)
{
    struct kernel_uaccess_iov_cursor *cursor = &source->user;
    uint64_t address = cursor->iov->base + cursor->offset;
    if (length > cursor->iov->length - cursor->offset ||
        length > BOAROS_PAGE_SIZE - (address & BOAROS_PAGE_MASK))
        return false;

    /* Space admission already ran. On UP, an idle inode and cache remain
     * available through the bounded, fault-free copy and publication. */
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_rwlock_busy_locked(&node->io_lock, 1) ||
        kernel_rwlock_busy_locked(&cache->record->metadata.lock, 1))
        return false;
    struct kernel_page_cache_entry *entry = index_find_scalar(node, offset >> BOAROS_PAGE_SHIFT);
    if (!entry || entry->writeback || entry->retry_blocked ||
        entry_load_status(entry) != KERNEL_PAGE_CACHE_STATUS_OK ||
        entry_retired(entry) || entry->writes)
        return false;
    const void *bytes = kernel_mm_ready_cache_address(source->mm, address, KERNEL_MM_READ,
        entry->physical_address);
    if (!bytes) return false;
    size_t start = offset & BOAROS_PAGE_MASK;
    source->data = bytes;
    kernel_vfs_write_source_copy(source, entry->data + start, length);
    kernel_vfs_write_source_advance(source, length);
    dirty_mark(entry, start, start + length);
    if (offset + length > old_size) kernel_vfs_node_written(node, offset + length);
    if (last && ticket->owner && node->instance->ops->finish_full_reservation)
        node->instance->ops->finish_full_reservation(ticket);
    COST_ADD(USER_RESOLUTIONS,1); COST_IO_ADD(4,1);
    return true;
}
#else
enum { CROSSING_WRITE_BYTES = 256 };
#if ARCH_UACCESS_NATIVE
/* A second user page may fault. Do not expose a prefix to the cache
 * before the caller knows whether it must hand off the whole write. */
static __attribute__((noinline)) size_t copy_crossing_write(struct kernel_mm *mm,
    void *target, uint64_t address, size_t length)
{
    unsigned char bytes[CROSSING_WRITE_BYTES];
    if (length>sizeof(bytes) ||
        kernel_copy_from_user_nofault_locked(mm,bytes,address,length)!=length) return 0;
    memcpy(target,bytes,length);
    return length;
}
#endif

#if BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE
/* The worker does not execute with the submitter's page table installed.
 * Hold its translation across the bounded copy only. The inode writer and
 * cache index exclude writeback, replacement and alias publication. */
static size_t copy_worker_overwrite(struct kernel_vfs_node *node,
    struct kernel_mm *mm,uint64_t address,uint64_t offset,size_t length)
{
    if (length>BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK) ||
        length>BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK)) return 0;
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active()) return 0;
#endif
    struct kernel_raw_read_guard mapping __attribute__((cleanup(kernel_raw_read_scope_release)))={0};
    const void *data=kernel_mm_borrow_ready_user(mm,address,false,&mapping);
    if (!data) return 0;
    CACHE_INDEX_SCOPE(index,node);
    if (node->cache_index_closed) return 0;
    struct kernel_page_cache_entry *entry=index_find_scalar(node,offset>>BOAROS_PAGE_SHIFT);
    if (!entry || !entry->dirty_indexed || entry->aliases || entry->writeback ||
        entry->retry_blocked || __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE) || entry_retired(entry) ||
        entry_load_status(entry)!=KERNEL_PAGE_CACHE_STATUS_OK) return 0;
    size_t start=offset&BOAROS_PAGE_MASK;
    memmove(entry->data+start,data,length);
    dirty_update_range(entry,start,start+length);
    COST_ADD(USER_RESOLUTIONS,1);
    COST_ADD(COPY_FROM_USER,length);
    COST_IO_ADD(3,length);
    return length;
}
#endif

static size_t try_cached_user_write(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset, struct kernel_vfs_write_source *source,
    size_t length, bool *notify_dirty, bool space_admitted)
{
#if !ARCH_UACCESS_NATIVE && !defined(__loongarch__)
    (void)cache; (void)node; (void)offset; (void)source; (void)length;
    (void)notify_dirty; (void)space_admitted;
    return 0;
#else
    if (!cache_live(cache)) return 0;
    struct kernel_uaccess_iov_cursor *cursor = &source->user;
    uint64_t address = cursor->iov->base + cursor->offset;
    size_t start = offset & BOAROS_PAGE_MASK;
    bool crossing=length>BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK);
#if defined(__loongarch__) && BOAROS_USER_SMP && ARCH_UACCESS_NATIVE
    if (source->overwrite_mapped) crossing=false; /* Multi-page copy below. */
#endif
    if (crossing && (!ARCH_UACCESS_NATIVE || space_admitted || length>CROSSING_WRITE_BYTES)) return 0;
#if defined(__loongarch__) && BOAROS_USER_SMP && ARCH_UACCESS_NATIVE
    const size_t max_len = source->overwrite_mapped
        ? (size_t)KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES * BOAROS_PAGE_SIZE
        : 4096U;
    if (!length || length > max_len || length > cursor->iov->length - cursor->offset)
        return 0;
    if (!source->overwrite_mapped && length > BOAROS_PAGE_SIZE - start)
        return 0;
#else
    if (!length || length > 4096U || length > cursor->iov->length - cursor->offset ||
        length > BOAROS_PAGE_SIZE - start)
        return 0;
#endif
    bool file_mapped = kernel_file_mapping_has_mappings(node) != 0;
#if ARCH_UACCESS_NATIVE
    /* Keep MAP_SHARED self-overlapping writes on the memmove path. */
    if (file_mapped) return 0;
#endif
    struct kernel_page_cache_record *record = cache->record;
    if (!space_admitted && (!__atomic_load_n(&record->started, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&record->stopping, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&record->force_writeback, __ATOMIC_ACQUIRE) ||
        physical_page_available(cache->allocator) <= record->low ||
        __atomic_load_n(&record->group->dirty, __ATOMIC_RELAXED) >= record->dirty_high ||
        node->instance->ops->error(node->instance)))
        return 0;
    struct kernel_writeback_domain *domain = notify_dirty ? node->instance->writeback.domain : NULL;
    uint64_t usage = domain ? domain_bytes(domain) : 0;
    uint64_t high = domain ? domain_limit(domain, 0) : 0;
    if (domain && usage >= high) return 0;
#if BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE
    if (__builtin_expect(source->worker_copy,0)) {
        size_t copied=copy_worker_overwrite(node,source->mm,address,offset,length);
        if (copied) {
            source->user.offset+=copied;
            source->chunks++;
            if (notify_dirty) *notify_dirty=!domain || usage>=background_limit(high);
        }
        return copied;
    }
#endif

#if defined(__loongarch__) && BOAROS_USER_SMP && ARCH_UACCESS_NATIVE
    enum { max_pages = KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES + 1U };
    _Static_assert((unsigned)max_pages <= (unsigned)WRITE_RANGE_COUNT, "range owner count fits in three bits");
    uint64_t first = offset >> BOAROS_PAGE_SHIFT;
    unsigned npages = (unsigned)((start + length + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
    struct kernel_page_cache_entry *entries[max_pages];
    struct kernel_page_cache_dirty *dirty = kernel_vfs_node_dirty_pages(node);
    size_t total = 0;
    unsigned touched = 0;
    unsigned actual_new = 0;
    bool staged_ok = false;
    {
        CACHE_INDEX_SCOPE(index, node);
        if (__builtin_expect(node->cache_index_closed, 0)) return 0;
        struct kernel_page_cache_entry *entry = index_find_scalar(node, first);
        unsigned newly_dirty = 0;
        for (unsigned i = 0; i < npages; i++) {
            if (__builtin_expect(!entry || entry->page_index != first + i || entry->aliases ||
                entry->writeback || entry->retry_blocked ||
                entry_load_status(entry) != KERNEL_PAGE_CACHE_STATUS_OK ||
                entry_retired(entry) ||
                __atomic_load_n(&entry->writes, __ATOMIC_ACQUIRE), 0))
                return 0;
            entries[i] = entry;
            newly_dirty += !entry->dirty_indexed;
            if (i + 1U < npages)
                entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
        }
        unsigned staged = __atomic_load_n(&dirty->staged_count, __ATOMIC_RELAXED);
        bool can_stage = !newly_dirty || (dirty->count && staged + newly_dirty <= DIRTY_STAGE_MAX);
        if (__builtin_expect(!can_stage && first > (UINT32_MAX >> WRITE_RANGE_SHIFT), 0))
            return 0;

        size_t page_off = start;
        {
            COST_SCOPE(copy, UACCESS_COPY_TICKS);
            for (unsigned i = 0; i < npages; ) {
                unsigned char *dst = entries[i]->data + page_off;
                size_t run = BOAROS_PAGE_SIZE - page_off;
                unsigned end_i = i + 1U;
                while (end_i < npages && run < length - total &&
                       entries[end_i]->data == entries[end_i - 1U]->data + BOAROS_PAGE_SIZE) {
                    run += BOAROS_PAGE_SIZE;
                    end_i++;
                }
                if (run > length - total) run = length - total;
                size_t part = crossing ?
                    copy_crossing_write(source->mm,dst,address,run) :
                    kernel_copy_from_user_nofault_locked(source->mm, dst, address + total, run);
                COST_ADD(UACCESS_COPY_BYTES, part);
                total += part;
                if (__builtin_expect(part != run, 0)) break;
                page_off = 0;
                i = end_i;
            }
        }
        if (__builtin_expect(!total, 0)) return 0;
        touched = (unsigned)((start + total + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
        if (__builtin_expect(total == length, 1)) {
            actual_new = newly_dirty;
        } else {
            for (unsigned i = 0; i < touched; i++)
                actual_new += !entries[i]->dirty_indexed;
            can_stage = !actual_new || (dirty->count && staged + actual_new <= DIRTY_STAGE_MAX);
        }
        if (__builtin_expect(can_stage, 1)) {
            for (unsigned i = 0; i < touched; i++) {
                size_t pstart = i == 0 ? start : 0;
                size_t pend = (i + 1U == touched)
                    ? ((start + total - 1U) & BOAROS_PAGE_MASK) + 1U
                    : BOAROS_PAGE_SIZE;
                if (entries[i]->dirty_indexed)
                    dirty_update_range(entries[i], pstart, pend);
                else
                    stage_dirty_link(entries[i], dirty, pstart, pend);
            }
            if (actual_new) {
                dirty_charge(record, node, actual_new);
                stage_dirty_charge(record, dirty, staged, actual_new);
            }
            staged_ok = true;
        } else {
            __atomic_store_n(&node->cache_write_range,
                ((uint32_t)first << WRITE_RANGE_SHIFT) | touched, __ATOMIC_RELAXED);
        }
    }
    if (__builtin_expect(!staged_ok, 0)) {
        CACHE_SCOPE(guard, cache);
        CACHE_INDEX_SCOPE(index, node);
        flush_staged_dirty_indexed(record, dirty);
        actual_new = 0;
        for (unsigned i = 0; i < touched; i++) {
            size_t pstart = i == 0 ? start : 0;
            size_t pend = (i + 1U == touched)
                ? ((start + total - 1U) & BOAROS_PAGE_MASK) + 1U
                : BOAROS_PAGE_SIZE;
            actual_new += dirty_mark_entry_indexed(entries[i], pstart, pend, false, true);
        }
        if (actual_new) dirty_charge(record, node, actual_new);
        end_range_writer(record, node, entries, touched);
    }
    COST_ADD(COPY_FROM_USER, total); COST_IO_ADD(3, total);
    source->user.offset += total;
    source->chunks += touched;
    if (actual_new && __builtin_expect(record->force_writeback != 0, 0))
        dirty_notify_forced(record);
    if (notify_dirty)
        *notify_dirty = !domain || usage + (size_t)actual_new * BOAROS_PAGE_SIZE >= background_limit(high);
    return total;
#else
    struct kernel_page_cache_entry *clean_entry = NULL;
    struct kernel_page_cache_write_borrow writer = {0};
    size_t copied = length;
    bool newly_dirty = false;
    {
#if defined(__loongarch__) && !ARCH_UACCESS_NATIVE
        struct kernel_raw_read_guard mapping __attribute__((cleanup(kernel_raw_read_scope_release))) = {0};
        const void *bytes = kernel_mm_borrow_ready_user(source->mm, address, false, &mapping);
        if (!bytes) return 0;
#endif
        CACHE_INDEX_SCOPE(index, node);
        if (node->cache_index_closed) return 0;
        struct kernel_page_cache_entry *entry = index_find_scalar(node, offset >> BOAROS_PAGE_SHIFT);
        if (!entry || entry->writeback || entry->retry_blocked ||
            entry_load_status(entry) != KERNEL_PAGE_CACHE_STATUS_OK || entry_retired(entry))
            return 0;
        struct kernel_page_cache_dirty *dirty=NULL;
        unsigned staged=0;
        if (!entry->dirty_indexed) {
            dirty=kernel_vfs_node_dirty_pages(node);
            staged=__atomic_load_n(&dirty->staged_count,__ATOMIC_RELAXED);
            if (!dirty->count || staged==DIRTY_STAGE_MAX) dirty=NULL;
        }
        /* The inode writer excludes mapped writeback and new aliases. The
         * index covers the copy and dirty publication and excludes a new
         * snapshot or retirement. A writer that leaves this scope needs
         * the usual registered borrow. */
        bool inline_copy=!file_mapped && (entry->dirty_indexed || dirty) &&
            !__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE);
        if (!inline_copy && !writer_begin(entry, &writer)) return 0;
#if ARCH_UACCESS_NATIVE
        {
            COST_SCOPE(copy, UACCESS_COPY_TICKS);
            copied = crossing ? copy_crossing_write(source->mm,entry->data+start,address,length) :
                kernel_copy_from_user_nofault_locked(source->mm, entry->data + start, address, length);
            COST_ADD(UACCESS_COPY_BYTES, copied);
        }
        if (copied) {
            COST_ADD(COPY_FROM_USER, copied); COST_IO_ADD(3, copied);
            source->user.offset += copied;
            source->chunks++;
        }
#else
        source->data = bytes;
        kernel_vfs_write_source_copy(source, entry->data + start, length);
        kernel_vfs_write_source_advance(source, length);
        COST_ADD(USER_RESOLUTIONS, 1); COST_IO_ADD(4, 1);
#endif
        if (!copied) {
            if (!inline_copy) writer_end_indexed(&writer);
            return 0;
        }
        if (entry->dirty_indexed) {
            dirty_update_range(entry, start, start + copied);
            if (!inline_copy) writer_end_indexed(&writer);
        } else if (dirty) {
            stage_dirty_indexed(entry,dirty,staged,start,start+copied);
            newly_dirty=true;
            if (!inline_copy) writer_end_indexed(&writer);
        } else {
            /* The registered writer already keeps this entry alive until
             * dirty-tree publication under the cache lock. */
            clean_entry = entry;
        }
    }
    if (clean_entry) {
        CACHE_SCOPE(guard, cache);
        {
            CACHE_INDEX_SCOPE(index, node);
            flush_staged_dirty_indexed(record,kernel_vfs_node_dirty_pages(node));
            newly_dirty = dirty_mark_entry_indexed(clean_entry,start,start+copied,true,true);
            writer_end_indexed(&writer);
        }
    }
    if (newly_dirty && __builtin_expect(record->force_writeback != 0, 0))
        dirty_notify_forced(record);
    if (notify_dirty)
        *notify_dirty = !domain || usage + (newly_dirty ? BOAROS_PAGE_SIZE : 0) >= background_limit(high);
    return copied;
#endif
#endif
}
size_t kernel_page_cache_try_write_resident(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t offset, struct kernel_vfs_write_source *source,
    size_t length, bool *notify_dirty)
{
    if (__builtin_expect(source->worker_copy && length>KERNEL_PAGE_CACHE_WORKER_COPY,0)) {
        /* Each step ends on a request boundary. Releasing the page-table
         * and index guards between steps bounds IRQ-off time; the inode
         * writer still owns the whole range. Only report the copied prefix. */
        size_t done=0;
        while (done<length) {
            size_t step=length-done;
            if (step>KERNEL_PAGE_CACHE_WORKER_COPY) step=KERNEL_PAGE_CACHE_WORKER_COPY;
            bool notify=false;
            size_t moved=try_cached_user_write(cache,node,offset+done,source,step,&notify,false);
            if (notify && notify_dirty) *notify_dirty=true;
            done+=moved;
            if (moved!=step) break;
        }
        return done;
    }
    return try_cached_user_write(cache,node,offset,source,length,notify_dirty,false);
}

#if defined(__loongarch__)
static size_t copy_hot_append_locked(struct kernel_page_cache *cache, struct kernel_vfs_node *node,
    uint64_t offset, struct kernel_vfs_write_source *source, size_t count,
    struct file_write_reservation *ticket, bool last)
{
    /* The caller has already reserved these bytes. A resident destination
     * and a ready user page only need the bounded copy and publication. */
    size_t copied = try_cached_user_write(cache,node,offset,source,count,NULL,true);
    if (!copied) return 0;
    kernel_vfs_node_written(node, offset + copied);
    if (copied == count && last && ticket->owner && node->instance->ops->finish_full_reservation)
        node->instance->ops->finish_full_reservation(ticket);
    return copied;
}
#endif
#endif

#if defined(BOAROS_ARCH_AARCH64) && ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
static void clear_private_page_tail(unsigned char *page, size_t length)
{
    unsigned long dczid;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(dczid));
    if ((dczid & 31U) == 4U && !aarch64_mte_storage_active()) {
        const size_t block = 64;
        size_t aligned = (length + block - 1U) & ~(block - 1U);
        memset(page + length, 0, aligned - length);
        /* Both endpoints belong to this private direct-mapped RAM page. */
        for (size_t start = aligned; start < BOAROS_PAGE_SIZE; start += block)
            __asm__ volatile("dc zva, %0" :: "r"(page + start) : "memory");
    } else {
        memset(page + length, 0, BOAROS_PAGE_SIZE - length);
    }
}
#endif

/* Release the page-copy frame before a legacy mapping completes synchronous writeback. */
static __attribute__((noinline)) int copy_cached_source(struct kernel_page_cache *cache,struct kernel_vfs_file *file,
    uint64_t offset,struct kernel_vfs_write_source *source,size_t size,size_t *written,int *complete,
    struct prepare_space *reservation,struct kernel_lock_guard *admission)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    *written=0;
    size_t ready=0;
    int space_error=0;
    int retried_space=0;
    struct kernel_vfs_write_view view={0};
    struct file_write_reservation *ticket=reservation->reservation;
#if BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1
    bool batch_write = true;
    const bool batch_overwrite = true;
#endif
    while (*written<size) {
        if (!ready) {
            int retry_space=space_error==-KERNEL_ENOSPC && ticket->space_pressure && !retried_space;
            if (ticket->owner) {
                reservation->accepted_end=offset;
                prepare_space_request(cache,reservation,finish_space);
            }
            if (space_error && !retry_space) return space_error;
            bool reuse_admission=admission && admission->lock;
            if (reuse_admission && (physical_page_available(cache->allocator)<=cache->record->low ||
                                    node_pressure(node,cache->record,0))) {
                kernel_lock_release(admission);
                reuse_admission=false;
            }
            if (!reuse_admission) {
#if CACHE_WRITE_PREFILL
                if (source->prefill && source->prefill->count &&
                    (physical_page_available(cache->allocator) <= cache->record->low ||
                     node_pressure(node,cache->record,0)))
                    kernel_page_cache_discard_prefill(source->prefill);
#endif
                int error=write_admission(cache,node,retry_space);
                if (error) return error;
            }
            retried_space=retry_space;
            size_t length=BOAROS_PAGE_CACHE_WRITEBACK_PAGES*BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK);
            if (length>size-*written) length=size-*written;
            *reservation=(struct prepare_space){.node=node,.offset=offset,.length=length,
                .overwrite_mapped=source->overwrite_mapped,.reservation=ticket};
            ticket->space_pressure=0;
            if (reuse_admission) {
                prepare_space_locked(reservation);
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
                /* VFS passes a held writer for aligned appends. Keep it
                 * through a bounded no-fault copy into an existing page.
                 * A short copy leaves the unconsumed reservation live. */
                if ((offset & BOAROS_PAGE_MASK) && reservation->ready == 4096U) {
                    size_t copied = copy_hot_append_locked(cache, node, offset, source,
                        reservation->ready, ticket, true);
                    offset += copied;
                    *written += copied;
                    reservation->ready -= copied;
                }
#endif
                /* Release before allocation or a user fault can reenter the inode. */
                kernel_lock_release(admission);
                space_error=reservation->error;
            } else {
                space_error=prepare_space_request(cache,reservation,prepare_space);
            }
            ready=reservation->ready;
            *complete|=reservation->complete;
            if (*written == size) break;
            if (!ready) {
                if (space_error!=-KERNEL_ENOSPC || !ticket->space_pressure || retried_space)
                    return space_error;
                continue;
            }
        }
#if BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1
        if (batch_write && ready >= 2 * BOAROS_PAGE_SIZE) {
            size_t copied = 0;
            uint64_t eof = kernel_vfs_node_size(node);
            if (offset == eof || (ticket->owner && !(eof & BOAROS_PAGE_MASK)))
                copied = copy_uncached_write_batch(cache, node, offset, source, ready, ticket);
            else if (batch_overwrite && !ticket->owner)
                copied = copy_cached_overwrite_batch(cache, node, offset, source, ready);
            if (copied) {
                offset += copied;
                *written += copied;
                ready -= copied;
                retried_space = 0;
                continue;
            }
            batch_write = 0;
        }
#endif
        size_t start=offset&BOAROS_PAGE_MASK;
        size_t count=BOAROS_PAGE_SIZE-start;
        if (count>size-*written) count=size-*written;
        if (count>ready) count=ready;
        KERNEL_LOCK_SCOPE(io);
        /* 外层文件写操作门固定逻辑尺寸，取得写入来源前不重复占用inode。 */
        uint64_t old_size=kernel_vfs_node_size(node);
        bool in_page_append = BOAROS_PAGE_SIZE > 4096U && count == 4096U &&
            offset == old_size && start && !(start & (4096U - 1U));
#if BOAROS_MAX_CPUS == 1
        if ((count <= KERNEL_PAGE_CACHE_SHORT_WRITE || in_page_append) && source->mm &&
            source->user.count == 1 && !source->user.index &&
            offset <= old_size && (start || offset < old_size) &&
            copy_hot_write(cache, node, offset, old_size, source, count, ticket, count == ready)) {
            offset += count;
            *written += count;
            ready -= count;
            retried_space = 0;
            continue;
        }
#elif defined(__loongarch__)
        if (in_page_append && !admission && source->mm &&
            source->user.count == 1 && !source->user.index) {
            kernel_vfs_node_lock(node, &io, 1);
            size_t copied = copy_hot_append_locked(cache, node, offset, source, count,
                ticket, count == ready);
            kernel_lock_release(&io);
            if (copied) {
                offset += copied;
                *written += copied;
                ready -= copied;
                retried_space = 0;
                continue;
            }
        }
#else
        (void)in_page_append;
#endif
        struct kernel_page_cache_resize resize={0};
        uint64_t address=0;
        struct kernel_page_cache_entry *entry=NULL,*candidate=NULL;
        int whole=!start && count==BOAROS_PAGE_SIZE;
        enum kernel_page_cache_status status;
        bool copied_direct;
        size_t skew = 0;
#if ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
        bool small_append = (count <= 1024U ||
            (BOAROS_MAX_CPUS == 1 && count < KERNEL_PAGE_CACHE_SHORT_WRITE) ||
            (BOAROS_USER_SMP && BOAROS_PAGE_SIZE > 4096U && count == 4096U)) &&
            !start && offset == old_size &&
            !source->direct && source->mm && source->user.count == 1 && !source->user.index;
#endif
PrepareTarget:
        copied_direct = false;
        enum cache_page_fill fill = whole && offset == old_size
            ? CACHE_PAGE_FILL_APPEND : CACHE_PAGE_FILL_CONTENT;
#if ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
        if (small_append) fill = CACHE_PAGE_FILL_SMALL_APPEND;
#endif
        if (fill != CACHE_PAGE_FILL_CONTENT) {
            /* Fill a private EOF page and check the index at publication. */
            status=allocate_entry(cache,node,offset>>BOAROS_PAGE_SHIFT,fill,&candidate,NULL);
        } else
            status=prepare_write_entry(cache,file,node,offset,count,
                whole,&entry,&candidate,&address);
        if (status) {
            kernel_page_cache_resize_finish(&resize,old_size);
            if (status==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND) continue;
            return status==KERNEL_PAGE_CACHE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        }
        struct kernel_page_cache_write_borrow writer={0};
#if defined(__riscv) || (defined(BOAROS_ARCH_AARCH64) && ARCH_UACCESS_NATIVE)
        if (candidate && whole && offset == old_size) {
            uint64_t user;
            if (cached_user_batch(source, offset, count, &user)) {
#if defined(__riscv)
                if (kernel_mm_copy_ready_to_private_page(source->mm, user, candidate->data)) {
                    copied_direct = true;
                    skew = user & BOAROS_PAGE_MASK;
                    view.size = count;
                }
#else
                if (kernel_copy_from_user_nofault_locked(source->mm, candidate->data, user, count) == count) {
                    copied_direct = true;
                    skew = user & BOAROS_PAGE_MASK;
                    view.size = count;
                }
#endif
            }
        }
#endif
#if ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
        if (small_append) {
            uint64_t user = source->user.iov->base + source->user.offset;
            {
                COST_SCOPE(copy, UACCESS_COPY_TICKS);
                copied_direct = kernel_copy_from_user_nofault(source->mm, candidate->data, user, count) == count;
            }
            /* Clear bytes beyond EOF before this page becomes visible. */
            if (copied_direct) {
                view.size = count;
                skew = user & BOAROS_PAGE_MASK;
#if defined(BOAROS_ARCH_AARCH64)
                clear_private_page_tail(candidate->data, count);
#else
                memset(candidate->data + count, 0, BOAROS_PAGE_SIZE - count);
#endif
                COST_ADD(UACCESS_COPY_BYTES, count);
            } else {
                memset(candidate->data,0,BOAROS_PAGE_SIZE);
            }
        }
#endif
        if (!copied_direct && !kernel_vfs_write_source_prepare(source,count,&view)) {
            if (candidate) (void)abandon_entry(cache,candidate,KERNEL_PAGE_CACHE_STATUS_OK);
            kernel_page_cache_resize_finish(&resize,old_size);
            if (entry) {
                { CACHE_SCOPE(guard,cache); entry_return(entry); }
            }
            return source->staging_error;
        }
        bool rebuild_candidate=candidate && whole;
#if BOAROS_PAGE_SIZE > 4096
        rebuild_candidate|=candidate && entry_load_status(candidate)==CACHE_LOAD_PARTIAL;
        bool needs_fill=false;
        if (entry && entry_load_status(entry)==CACHE_LOAD_PARTIAL) {
            CACHE_INDEX_SCOPE(index,node);
            needs_fill=entry_load_status(entry)==CACHE_LOAD_PARTIAL &&
                !can_extend_partial_write(entry,start,start+view.size);
        }
#else
        const bool needs_fill=false;
#endif
        if ((rebuild_candidate && view.size<count) || needs_fill) {
            /* 第二来源页尚不可用时仍须接纳真实前缀；私有完整覆盖候选
             * 没有旧尾，先结束来源借用，再按部分覆盖装入旧内容或零页。 */
            count=view.size;
            kernel_vfs_write_source_finish(source,&view);
            if (candidate) (void)abandon_entry(cache,candidate,KERNEL_PAGE_CACHE_STATUS_OK);
            if (entry) {
                CACHE_SCOPE(returned,cache);
                entry_return(entry);
                entry=NULL;
            }
            candidate=NULL;whole=0;
            goto PrepareTarget;
        }
        count=view.size;
        /* 连续写覆盖全部新字节，普通写借用已隔离稳定快照；只有空洞需要
         * 关闭旧EOF页并撤销别名写权限，清零旧EOF到本次起点之间的范围。 */
        if (offset>old_size) {
            int error=kernel_page_cache_resize_prepare(cache,node,old_size,offset,&resize);
            if (error==-KERNEL_EBUSY && source->mm) {
                /* MM编辑可正在排空来源借用。无pin推进撤权后先结束EOF
                 * 资格，再从共同入口重新取得来源，避免持关闭页去缺页。 */
                kernel_vfs_write_source_finish(source,&view);
                error=kernel_page_cache_resize_prepare(cache,node,old_size,offset,&resize);
                kernel_page_cache_resize_finish(&resize,old_size);
                if (candidate) (void)abandon_entry(cache,candidate,KERNEL_PAGE_CACHE_STATUS_OK);
                if (entry) {
                    CACHE_SCOPE(guard,cache);entry_return(entry);
                }
                if (error) return error;
                continue;
            }
            if (error) {
                kernel_vfs_write_source_finish(source,&view);
                kernel_page_cache_resize_finish(&resize,old_size);
                if (candidate) (void)abandon_entry(cache,candidate,KERNEL_PAGE_CACHE_STATUS_OK);
                if (entry) {
                    { CACHE_SCOPE(guard,cache); entry_return(entry); }
                }
                return error;
            }
        }
        struct kernel_vfs_write_source copied_source;
        if (candidate) {
            /* 私有页尚无读取者；先填入，再一次发布ready和dirty。
             * 竞胜页或写资格关闭时，原来源游标仍可重试。 */
            copied_source=*source;
            if (copied_direct) {
                kernel_vfs_write_source_advance(&copied_source, count);
                copied_source.chunks += count > BOAROS_PAGE_SIZE - skew;
            } else kernel_vfs_write_source_copy_view(&copied_source,candidate->data+start,&view);
        }
        kernel_vfs_node_lock(node,&io,1);
        int admitted=0,published=0;
        if (candidate) {
            CACHE_SCOPE(guard,cache);
            struct kernel_page_cache_entry *last = node->cache_pages.last;
            struct kernel_page_cache_entry *current = last && candidate->page_index <= last->page_index ?
                index_find(node, candidate->page_index) : NULL;
            if (current) {
                if (!copied_direct && entry_load_status(current) == KERNEL_PAGE_CACHE_STATUS_OK) {
                    entry=current;entry_borrow(entry);address=entry->physical_address;
                    admitted=resize.entry==entry || writer_begin(entry,&writer);
                }
            } else {
                enum kernel_page_cache_status published_status=KERNEL_PAGE_CACHE_STATUS_OK;
#if BOAROS_PAGE_SIZE > 4096
                if (entry_load_status(candidate)==CACHE_LOAD_PARTIAL) {
                    candidate->valid_begin=start;
                    candidate->valid_end=start+count;
                    published_status=CACHE_LOAD_PARTIAL;
                }
#endif
                /* The private page already contains the accepted bytes.
                 * Publish both indexes together and skip the clean list. */
                prepare_entry_publication(candidate,published_status);
                account_entry_publication(cache,candidate,false);
                {
                    CACHE_INDEX_SCOPE(index,node);
#if BOAROS_MAX_CPUS > 1
                    flush_staged_dirty_indexed(cache->record, kernel_vfs_node_dirty_pages(node));
#endif
                    if (cache_page_insert(&node->cache_pages,candidate)) __builtin_trap();
                    dirty_mark_entry_indexed(candidate,start,start+count,true,false);
                }
                if (__builtin_expect(cache->record->force_writeback != 0, 0))
                    dirty_notify_forced(cache->record);
                candidate=NULL;*source=copied_source;admitted=published=1;
            }
        } else if (entry) {
            admitted=resize.entry==entry || writer_begin(entry,&writer);
        }
        if (candidate) (void)abandon_entry(cache,candidate,KERNEL_PAGE_CACHE_STATUS_OK);
        if (!admitted) {
            kernel_lock_release(&io);
            if (copied_direct) {
                /* Another loader published the target. Retry against that
                 * page with the ordinary source and destination borrows. */
                candidate = NULL;
                whole = 0;
#if ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
                small_append = false;
#endif
                goto PrepareTarget;
            }
            kernel_vfs_write_source_finish(source,&view);
            kernel_page_cache_resize_finish(&resize,old_size);
            if (entry) {
                (void)kernel_page_cache_wait_writable(cache,file,offset>>BOAROS_PAGE_SHIFT,address);
                { CACHE_SCOPE(guard,cache); entry_return(entry); }
            }
            continue;
        }
        if (!published) {
            kernel_vfs_write_source_copy_view(source,entry->data+start,&view);
        }
        resize_apply(&resize,offset>old_size?offset:old_size);
        if (!published
#if BOAROS_MAX_CPUS > 1
            && !(writer.registration && finish_dirty_write(entry,&writer,start,start+count))
#endif
        ) {
            CACHE_SCOPE(guard,cache);
#if BOAROS_PAGE_SIZE > 4096
            if (entry_load_status(entry)==CACHE_LOAD_PARTIAL) {
                CACHE_INDEX_SCOPE(index,node);
                if (start<entry->valid_begin) entry->valid_begin=start;
                if (start+count>entry->valid_end) entry->valid_end=start+count;
                if (!entry->valid_begin && entry->valid_end==BOAROS_PAGE_SIZE) {
                    __atomic_store_n(&entry->load_status,KERNEL_PAGE_CACHE_STATUS_OK,__ATOMIC_RELAXED);
                }
            }
#endif
            dirty_mark(entry,start,start+count);
            if (writer.registration) writer_end_locked(&writer);
            entry_return(entry);
        }
        if (offset+count>old_size) kernel_vfs_node_written(node,offset+count);
        if (count==ready && ticket->owner && node->instance->ops->finish_full_reservation)
            node->instance->ops->finish_full_reservation(ticket);
        kernel_lock_release(&io);
        kernel_vfs_write_source_finish(source,&view);
        kernel_page_cache_resize_finish(&resize,old_size);
        offset+=count; *written+=count; ready-=count;
        retried_space=0;
    }
    return 0;
}
static int write_cached_source(struct kernel_page_cache *cache,struct kernel_vfs_file *file,
    uint64_t offset,struct kernel_vfs_write_source *source,size_t size,size_t *written,
    struct kernel_lock_guard *admission)
{
    int complete=0;
    struct file_write_reservation ticket={0};
    struct prepare_space reservation={.reservation=&ticket};
    int error=copy_cached_source(cache,file,offset,source,size,written,&complete,&reservation,admission);
    if (ticket.owner) {
        reservation.accepted_end=offset+*written;
        prepare_space_request(cache,&reservation,finish_space);
    }
    if (complete) {
        struct kernel_vfs_node *node=kernel_vfs_file_node(file);
        const struct kernel_vfs_backend *backend=node->instance->ops;
        if (error || *written!=size || !backend->accept_prepared_append ||
            !backend->accept_prepared_append(node)) {
            struct prepare_space request={.node=node};
            int result=prepare_space_request(cache,&request,complete_space);
            if (!error) error=result;
        }
    }
    return error;
}

int kernel_page_cache_write_source(struct kernel_page_cache *cache,
    struct kernel_vfs_file *file,uint64_t offset,
    struct kernel_vfs_write_source *source,size_t size,size_t *written,
    struct kernel_lock_guard *admission)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    /* The optional writer is released before a user fault can reenter this inode. */
    if (!admission && kernel_lock_held(&node->io_lock,0)) __builtin_trap();
    int result=write_cached_source(cache,file,offset,source,size,written,admission);
    /* 按实际接纳的范围发布一次脏工作，部分成功后出错也必须通知。 */
    if (*written) kernel_page_cache_notify_dirty_node(cache,node);
    return result;
}

static int complete_writeback(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,const struct prepared_writeback *prepared,int result)
{
    size_t begin=prepared->begin,end=prepared->end;
    bool still_dirty;
    COST_ADD(WRITEBACK_ACCEPTED,prepared->written);
    if (prepared->written>end-begin) __builtin_trap();
    {
        CACHE_INDEX_SCOPE(index,entry->node);
        if (!result && !entry_retired(entry) && prepared->generation==entry->generation) {
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
            if (prepared->blocks) {
                size_t block=dirty_block_size(entry);
                uint64_t covered=prepared->blocks;
                /* 部分范围同步只清除已覆盖的脏块；边界外修改继续保留。 */
                if (end<entry->dirty_end && end%block)
                    covered&=~(UINT64_C(1)<<(end/block));
                entry->dirty_blocks&=dirty_block_range(block,entry->dirty_begin,entry->dirty_end);
                entry->dirty_blocks&=~covered;
                if (!entry->dirty_blocks) dirty_clear(entry);
                else {
                    uint64_t mask=entry->dirty_blocks;
                    size_t first=0;
                    while (!(mask&1)) { first+=block;mask>>=1; }
                    size_t last=first;
                    do { last+=block; } while ((mask>>=1));
                    if (entry->dirty_begin<first) entry->dirty_begin=first;
                    if (entry->dirty_end>last) entry->dirty_end=last;
                }
            } else
#endif
            if (end==entry->dirty_end) dirty_clear(entry);
            else entry->dirty_begin=end;
        }
        if (!entry->writeback || !cache->record->writeback_active) __builtin_trap();
        entry->writeback_error=result;entry->writeback=0;cache->record->writeback_active--;
        publish_cache_page_state(entry);
        still_dirty=!entry_retired(entry) && entry->dirty_indexed;
    }
    /* All entry-ready queues register against the state under this mutex. */
    if (__atomic_load_n(&entry->ready.registrations, __ATOMIC_RELAXED))
        cache_wake(&entry->ready);
    /* 旧版本完成后只通知真实剩余工作；错误仍由原owner保留。 */
    if (!result && cache->record->started && !cache->record->stopping &&
        cache->record->force_writeback && still_dirty) {
        cache->record->requested=1;cache_wake(&cache->record->work);
    }
    return result;
}
_Static_assert(BOAROS_PAGE_SIZE <= UINT32_MAX && BOAROS_PAGE_CACHE_WRITEBACK_PAGES <= UINT8_MAX,
    "writeback page offsets and span indices must fit their stored representation");
_Static_assert(BOAROS_PAGE_CACHE_WRITEBACK_PAGES * (sizeof(struct prepared_writeback) +
    sizeof(struct file_write_span) + sizeof(struct kernel_page_cache_entry *) + sizeof(uint8_t)) <= 2U*BOAROS_PAGE_SIZE,
    "a complete writeback workspace must fit two physical pages");

struct writeback_workspace {
    struct prepared_writeback *prepared;
    struct file_write_span *spans;
    struct kernel_page_cache_entry **selected;
    uint8_t *owners;
    size_t capacity;
};

/* Mapped writeback borrows the original pages. A batch can populate more
 * than one device request without reserving more private versions. */
enum {
    FOREGROUND_GROWTH_WRITEBACK_BYTES = 512U * 1024U,
    BACKGROUND_DEVICE_PAGES = (1024U * 1024U) / BOAROS_PAGE_SIZE,
    BACKGROUND_MAPPED_PAGES = BACKGROUND_DEVICE_PAGES < BACKGROUND_SCAN_PAGES ?
        BACKGROUND_DEVICE_PAGES : BACKGROUND_SCAN_PAGES,
};

static struct writeback_workspace writeback_storage_view(struct writeback_storage *storage)
{
    return (struct writeback_workspace){.prepared=storage->prepared, .spans=storage->spans,
        .selected=storage->selected, .owners=storage->owners,
        .capacity=BOAROS_PAGE_CACHE_WRITEBACK_PAGES};
}

#if BOAROS_USER_SMP
/* count publishes both the selected entry loans and exclusive use of the
 * workspace. Only the consuming thread returns the loans, including on stop. */
struct writeback_lane {
    struct kernel_page_cache *cache;
    struct kernel_thread_join worker;
    struct kernel_wait_queue work;
    struct writeback_workspace workspace;
    uint64_t round_start_pages;
    int round_waiting;
    struct kernel_page_cache_entry *batch[BOAROS_PAGE_CACHE_WRITEBACK_PAGES];
    size_t count;
};
#endif
static int writeback_workspace_init(struct kernel_page_cache *cache,struct writeback_workspace *work,
    size_t count)
{
    size_t bytes=count*(sizeof(*work->prepared)+sizeof(*work->spans)+sizeof(*work->selected)+sizeof(*work->owners));
    if (kernel_heap_allocate(cache->heap,bytes,(void **)&work->prepared)) return -KERNEL_ENOMEM;
    work->spans=(void *)(work->prepared+count);
    work->selected=(void *)(work->spans+count);
    work->owners=(void *)(work->selected+count);
    work->capacity=count;
    return 0;
}
static void writeback_workspace_release(struct kernel_page_cache *cache,struct writeback_workspace *work)
{
    kernel_heap_release(cache->heap,work->prepared);
}

static void writeback_unprepare(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,struct prepared_writeback *prepared)
{
    if (prepared->version) version_release(prepared->version);
    prepared->version=NULL;
    { CACHE_SCOPE(guard,cache);
      if (prepared->closed) {
          uint64_t previous=__atomic_fetch_and(&entry->writes,~CACHE_WRITES_CLOSED,__ATOMIC_RELEASE);
          if (!(previous&CACHE_WRITES_CLOSED)) __builtin_trap();
      }
      entry->writeback=0; cache->record->writeback_active--;
      publish_cache_page_state(entry);
      cache_wake(&entry->ready); }
}

struct writeback_qualification {
    struct kernel_wait_token wait;
    struct kernel_page_cache_alias *aliases;
    int writing;
};
enum { WRITEBACK_NEEDS_SLOW = 1 };

static int owns_writeback_input(struct kernel_page_cache_entry *entry)
{
    for (struct kernel_page_cache_write_borrow *b=kernel_io_context_current()->cache_writes;b;b=b->next)
        if (b->entry==entry) return 1;
    return 0;
}

static int qualify_writeback_locked(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,uint64_t limit,int background,
    struct prepared_writeback *prepared,struct writeback_qualification *slow)
{
    CACHE_INDEX_SCOPE(index,entry->node);
    uint64_t start=entry->page_index<<BOAROS_PAGE_SHIFT;
    /* 选择后已变干净或退休，不再取得写回资格。 */
    if (entry_retired(entry) || !entry->dirty_end || limit<=start || limit-start<=entry->dirty_begin)
        return 0;
    if (entry_loading(entry) || !kernel_vfs_node_writeback_allowed(entry->node)) return -KERNEL_EBUSY;
#if defined(__loongarch__) && BOAROS_USER_SMP
    if (entry_range_writer(entry)) {
        if (!slow) return WRITEBACK_NEEDS_SLOW;
        entry->node->cache_write_waiting = true;
        if (background) {
            entry->retry_blocked = 1;
            return -KERNEL_EBUSY;
        }
        if (kernel_wait_prepare(&entry->ready, 0, 0, &slow->wait)) __builtin_trap();
        return 0;
    }
#endif
    if (entry->writeback || (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&CACHE_WRITES_CLOSED)) {
        if (!slow) return WRITEBACK_NEEDS_SLOW;
        if (background) { entry->retry_blocked=1; return -KERNEL_EBUSY; }
        if (kernel_wait_prepare(&entry->ready,0,0,&slow->wait)) __builtin_trap();
        return 0;
    }
    if (!prepared->version) return -KERNEL_ENOMEM;
    if (!slow || background) {
        if (!slow && entry->aliases) return WRITEBACK_NEEDS_SLOW;
        uint64_t expected=0;
        if (!__atomic_compare_exchange_n(&entry->writes,&expected,CACHE_WRITES_CLOSED,0,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            if (!slow) return WRITEBACK_NEEDS_SLOW;
            entry->retry_blocked=1;cache->record->deferred_snapshots++;
            return -KERNEL_EBUSY;
        }
    } else {
        uint64_t previous=__atomic_fetch_or(&entry->writes,CACHE_WRITES_CLOSED,__ATOMIC_ACQ_REL);
        if (previous&CACHE_WRITES_CLOSED || previous&~CACHE_WRITES_MASK) __builtin_trap();
        slow->writing=(uint32_t)previous!=0;
    }
    if (background) entry->retry_blocked=1;
    prepared->closed=1;entry->writeback=1;cache->record->writeback_active++;
    publish_cache_page_state(entry);
    if (slow) { slow->aliases=entry->aliases; alias_borrow(slow->aliases); }
    return 0;
}

static int prepare_writeback(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry *entry,uint64_t limit,int wait_version,
    int background,struct prepared_writeback *prepared)
{
    if (owns_writeback_input(entry)) return -KERNEL_EBUSY;
Retry:
    /* 选页借用已固定entry；先取得版本，在同一次保护内取得写回资格并关闭
     * 写者。等待其他owner前归还未使用版本，不把池额度留在等待者手中。 */
    prepared->version=version_take(cache,entry->node);
    int result;
    struct writeback_qualification slow={0};
    {
        CACHE_SCOPE(guard,cache);
        result=qualify_writeback_locked(cache,entry,limit,background,prepared,&slow);
    }
    if (!prepared->closed) {
        if (prepared->version) version_release(prepared->version);
        prepared->version=NULL;
        if (slow.wait.task) {
            enum kernel_wait_wake_reason reason;
            if (kernel_wait_park(&slow.wait,&reason) || kernel_wait_finish(&slow.wait)) __builtin_trap();
            goto Retry;
        }
        if (result==-KERNEL_ENOMEM && wait_version && background && cache->record->started &&
            version_wait(cache)) goto Retry;
        return result;
    }
    result=rearm_aliases(entry,slow.aliases);
    while (!result && slow.writing) {
        struct kernel_wait_token token={0};
        {
            CACHE_SCOPE(guard,cache);
            if (!(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&UINT32_MAX)) break;
            if (kernel_wait_prepare(&entry->ready,0,0,&token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
    if (result) {
        if (background) {
            CACHE_SCOPE(guard,cache);
            cache->record->deferred_snapshots++;
        }
        writeback_unprepare(cache,entry,prepared);
        return result;
    }
    return 0;
}

static void return_prepared_versions(struct kernel_page_cache *cache,
    struct prepared_writeback *prepared,size_t count,int unused_only)
{
    struct cache_version *idle=NULL;
    int returned=0;
    while (count) {
        struct prepared_writeback *p=&prepared[--count];
        if (!p->version || (unused_only && p->closed)) continue;
        returned|=version_drop(p->version,0,&idle);
        p->version=NULL;
    }
    version_idle_return(cache->record->versions,idle);
    if (returned) group_returned(cache->record->group);
}

/* Versions belong to this caller before qualification; never close a later
 * writer gate or keep its unused version while resolving this boundary. */
static int prepare_writeback_prefix(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,size_t count,uint64_t limit,
    int background,struct prepared_writeback *prepared,size_t *done)
{
    size_t available=0,candidates=0;
    while (available<count && !owns_writeback_input(entries[available])) available++;
    struct version_pool *pool=cache->record->versions;
    struct cache_version *idle=version_idle_take(pool,available);
#if BOAROS_MAX_CPUS > 1
    bool batch = true;
#endif
    while (candidates<available) {
#if BOAROS_MAX_CPUS > 1
        if (!idle && batch && available - candidates > 1) {
            idle = version_prepare_pages(pool, available - candidates);
            batch = idle != NULL;
        }
#endif
        struct kernel_page_cache_entry *entry=entries[candidates];
        struct prepared_writeback *p=&prepared[candidates++];
        p->version=version_take_from(pool,&idle,entry->node);
        if (!p->version) break;
    }
    int result=0;
    *done=0;
    if (candidates) {
        CACHE_SCOPE(guard,cache);
        for (;*done<candidates;(*done)++) {
            result=qualify_writeback_locked(cache,entries[*done],limit,background,&prepared[*done],NULL);
            if (result) break;
        }
    }
    return_prepared_versions(cache,prepared,candidates,1);
    return result?result:available<count && candidates==available?-KERNEL_EBUSY:0;
}

static int prepare_writeback_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,size_t count,uint64_t limit,
    int background,struct prepared_writeback *prepared,size_t *done)
{
    *done=0;
    size_t possible=0;
    if (count>1) {
        CACHE_SCOPE(guard,cache);
        /* Don't speculatively fill the pool beyond an observed slow page.
         * Only qualification after allocation owns a page or its gate. */
        for (;possible<count;possible++) {
            struct kernel_page_cache_entry *entry=entries[possible];
            if (entry->aliases || entry->writeback ||
                __atomic_load_n(&entry->writes,__ATOMIC_RELAXED)) break;
        }
    }
    if (possible>1) {
        int result=prepare_writeback_prefix(cache,entries,possible,limit,background,prepared,done);
        if (result<0 && (result!=-KERNEL_ENOMEM || *done || !background)) return result;
    }
    /* The existing prefix may remain closed, as with sequential preparation.
     * In particular, aliases don't split an otherwise complete backend batch. */
    for (;*done<count;(*done)++) {
        int result=prepare_writeback(cache,entries[*done],limit,!*done,background,&prepared[*done]);
        if (result) return result;
    }
    return 0;
}

static int next_writeback_range(struct kernel_page_cache_entry *entry,
    struct prepared_writeback *prepared,size_t *cursor,size_t *begin,size_t *end)
{
    *begin=*cursor;*end=prepared->end;
    if (*begin>=*end) return 0;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    if (prepared->blocks) {
        size_t block=dirty_block_size(entry);
        unsigned bit=*begin/block,last=(*end+block-1)/block;
        while (bit<last && !(prepared->blocks&(UINT64_C(1)<<bit))) bit++;
        if (bit==last) { *cursor=*end;return 0; }
        if (*begin<bit*block) *begin=bit*block;
        while (bit<last && (prepared->blocks&(UINT64_C(1)<<bit))) bit++;
        if (*end>bit*block) *end=bit*block;
    }
#else
    (void)entry;
#endif
    *cursor=*end;return 1;
}
static size_t writeback_block_size(const struct kernel_page_cache_entry *entry)
{
    size_t block=entry->node->instance->writeback_block_size;
    if (!block) block=1;
    if (block>BOAROS_PAGE_SIZE) block=BOAROS_PAGE_SIZE;
    if (block&(block-1)) __builtin_trap();
    return block;
}

static size_t seek_cached_page(const struct kernel_page_cache_entry *entry,
    size_t start, size_t end, bool seek_hole, bool unwritten)
{
    if (unwritten && entry_load_status(entry)==KERNEL_PAGE_CACHE_STATUS_OK)
        return seek_hole ? end : start;
    if (!entry->dirty_end) return seek_hole ? start : end;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    size_t block = dirty_block_size(entry);
    if (block) {
        uint64_t mask = seek_hole ? ~entry->dirty_blocks : entry->dirty_blocks;
        mask &= dirty_block_range(block, start, end);
        if (!mask) return end;
        size_t match = (size_t)__builtin_ctzll(mask) * block;
        return match > start ? match : start;
    }
#endif
    size_t quantum = writeback_block_size(entry);
    size_t first = entry->dirty_begin & ~(quantum - 1);
    size_t last = (entry->dirty_end + quantum - 1) & ~(quantum - 1);
    size_t match;
    if (seek_hole) match = start < first || start >= last ? start : last;
    else match = start >= last ? end : start > first ? start : first;
    return match < end ? match : end;
}

uint64_t kernel_page_cache_seek_sparse(struct kernel_page_cache *cache, struct kernel_vfs_node *node,
    uint64_t start, uint64_t end, bool seek_hole, bool unwritten)
{
    while (start < end) {
        CACHE_SCOPE(guard, cache);
        CACHE_INDEX_SCOPE(index,node);
        struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(node);
#if BOAROS_MAX_CPUS > 1
        if (!unwritten) flush_staged_dirty_indexed(cache->record,dirty);
#endif
        struct kernel_page_cache_entry *entry = unwritten ?
            index_at_or_after(node, start >> BOAROS_PAGE_SHIFT) :
            dirty_tree_at_or_after(dirty, start >> BOAROS_PAGE_SHIFT);
        /* Long runs use bounded batches and don't block other inodes. */
        for (unsigned checked = 0; checked < 16U && start < end; checked++) {
            if (!entry || entry->page_index > (end - 1) >> BOAROS_PAGE_SHIFT)
                return seek_hole ? start : end;
            uint64_t base = entry->page_index << BOAROS_PAGE_SHIFT;
            if (start < base) {
                if (seek_hole) return start;
                start = base;
            }
            size_t limit = end - base < BOAROS_PAGE_SIZE ? end - base : BOAROS_PAGE_SIZE;
            size_t match = seek_cached_page(entry, start - base, limit, seek_hole, unwritten);
            if (match < limit) return base + match;
            start = base + limit;
            entry = unwritten ? RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry) :
                RB_NEXT(kernel_page_cache_dirty_tree, &dirty->tree, entry);
        }
    }
    return end;
}

static int next_writeback_span(struct kernel_page_cache_entry *entry,
    struct prepared_writeback *prepared,size_t *cursor,struct file_write_span *span)
{
    size_t begin,end;
    if (!next_writeback_range(entry,prepared,cursor,&begin,&end)) return 0;
    size_t block=writeback_block_size(entry);
    size_t first=begin&~(block-1),last=(end+block-1)&~(block-1);
    void *stable=(unsigned char *)version_data(prepared->version)+first;
    *span=(struct file_write_span){
        .offset=(entry->page_index<<BOAROS_PAGE_SHIFT)+begin,
        .buffer=(unsigned char *)stable+begin-first,.size=end-begin,
        .source={.context=prepared->version,.retain=version_retain,.release=version_release,.bytes=version_bytes()},
        .source_buffer=stable,.source_size=last-first};
    return 1;
}
static void capture_writeback(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,struct prepared_writeback *prepared,size_t count,uint64_t limit)
{
    size_t first=0;
    while (first<count && !prepared[first].version) first++;
    if (first==count) return;
    {
        CACHE_SCOPE(capture,cache);
        struct kernel_vfs_node *node=NULL;
        uint64_t size=0;
        for (size_t i=first;i<count;i++) {
            struct prepared_writeback *p=&prepared[i];
            if (!p->version) continue;
            struct kernel_page_cache_entry *entry=entries[i];
            if (node!=entry->node) {
                node=entry->node;
                size=kernel_vfs_node_size(node);
            }
            p->begin=entry->dirty_begin;p->end=entry->dirty_end;
            p->generation=entry->generation;
            uint64_t start=entry->page_index<<BOAROS_PAGE_SHIFT;
            uint64_t remaining=start<size?size-start:0;
            p->valid=remaining<BOAROS_PAGE_SIZE?(uint32_t)remaining:BOAROS_PAGE_SIZE;
            if (p->end>p->valid) p->end=p->valid;
            if (limit>start && p->end>limit-start) p->end=(uint32_t)(limit-start);
            if (entry_retired(entry)) p->begin=p->end=0;
            if (p->end<p->begin) p->end=p->begin;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
            size_t block=dirty_block_size(entry);
            if (block) p->blocks=entry->dirty_blocks&dirty_block_range(block,p->begin,p->end);
#endif
        }
    }
    /* 本批entry借用固定存储；关闭的写资格及已撤销映射排除写者，
     * 同一inode读资格固定EOF并排除范围变化。复制不占用共享索引mutex。 */
    for (size_t i=first;i<count;i++) {
        struct prepared_writeback *p=&prepared[i];
        if (!p->version) continue;
        struct kernel_page_cache_entry *entry=entries[i];
        size_t cursor=p->begin,begin,end;
        size_t copy_block=writeback_block_size(entry);
        unsigned char *stable=version_data(p->version);
        while (next_writeback_range(entry,p,&cursor,&begin,&end)) {
            size_t first=begin&~(copy_block-1),last=(end+copy_block-1)&~(copy_block-1);
            size_t copy_end=last<p->valid?last:p->valid;
            COST_ADD(SNAPSHOT_COPY,copy_end-first);COST_ADD(WRITEBACK_REQUESTED,end-begin);
            memcpy(stable+first,entry->data+first,copy_end-first);
            memset(stable+copy_end,0,last-copy_end);
        }
        p->written=0;
    }
    {
        CACHE_SCOPE(publish,cache);
        for (size_t i=first;i<count;i++) {
            struct prepared_writeback *p=&prepared[i];
            if (!p->version) continue;
            struct kernel_page_cache_entry *entry=entries[i];
            if (!p->closed) __builtin_trap();
            entry->retry_blocked=0;p->closed=0;
            uint64_t previous=__atomic_fetch_and(&entry->writes,~CACHE_WRITES_CLOSED,__ATOMIC_RELEASE);
            if (previous!=CACHE_WRITES_CLOSED) __builtin_trap();
        }
    }
    /* 整批资格已发布；选择时取得的借用覆盖锁外通知及后续提交。 */
    for (size_t i=first;i<count;i++)
        if (prepared[i].version &&
            __atomic_load_n(&entries[i]->ready.registrations,__ATOMIC_ACQUIRE))
            cache_wake(&entries[i]->ready);
}

static int submit_writeback_spans(struct kernel_vfs_node *node,struct file_write_span *spans,
    const uint8_t *owners,size_t count,struct prepared_writeback *prepared,struct file_writeback_wait *wait)
{
    int result=kernel_vfs_node_writeback(node,spans,count,wait);
    for (size_t i=0;i<count;i++) {
        if (spans[i].written>spans[i].size || (!result && spans[i].written!=spans[i].size)) __builtin_trap();
        prepared[owners[i]].written+=spans[i].written;
    }
    return result;
}

static void reclaim_window_memory(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_record *r=cache->record;
    uint64_t available=physical_page_available(cache->allocator);
    /* 每批在取得inode/后端及稳定版本之前回收干净页，归还本批借用后
     * 也恢复余量，避免连续窗口只累积元数据与稳定版本的分配压力。 */
    if (available<r->high) (void)kernel_page_cache_reclaim(cache,r->high-available);
}

/* Candidates are already pinned. Each selected page supplies a separate stable
 * version, so the batch never requires physically contiguous snapshot storage. */
static int writeback_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,size_t count,uint64_t limit,size_t *used,
    struct writeback_workspace *workspace,size_t minimum_spans,int background)
{
    enum { max_pages = KERNEL_VFS_GROWTH_WRITEBACK_MAX };
    _Static_assert(max_pages <= UINT8_MAX, "span owners must fit in one byte");
    if (!count || count>max_pages) __builtin_trap();
    reclaim_window_memory(cache);
    /* Progress I/O (including loop) is exempt from admission throttling, but
     * that says nothing about ownership of this cache worker's workspace. */
    if (workspace==cache->record->writeback_workspace) {
        if (!kernel_page_cache_is_executor(cache)) __builtin_trap();
        if (count>cache->record->writeback_capacity) count=cache->record->writeback_capacity;
    }
    size_t span_capacity = count > minimum_spans ? count : minimum_spans;
    uint8_t *span_owners=workspace->owners;
    struct prepared_writeback *prepared=workspace->prepared;
    struct file_write_span *spans=workspace->spans;
    for (size_t first=0;first<count;) {
        memset(prepared,0,(count-first)*sizeof(*prepared));
        size_t ready=0,done=0;
        int result=prepare_writeback_batch(cache,entries+first,count-first,limit,background,
            prepared,&done);
        int prepare_error=result;
        KERNEL_LOCK_SCOPE(io);
        if (done) kernel_vfs_node_lock(entries[first]->node,&io,0);
        capture_writeback(cache,entries+first,prepared,done,limit);
        struct file_writeback_wait wait = {0};
        struct file_writeback_wait *defer = background ||
            kernel_io_context_current()->defer_range_data ? &wait : NULL;
        int submitted=0;
        for (size_t i=0;i<done && !submitted;i++) {
            if (!prepared[i].version) continue;
            size_t cursor=prepared[i].begin;
            while (next_writeback_span(entries[first+i],&prepared[i],&cursor,&spans[ready])) {
                span_owners[ready++]=(uint8_t)i;
                if (ready==span_capacity) {
                    submitted=submit_writeback_spans(entries[first]->node,spans,span_owners,ready,prepared,defer);
                    defer=NULL;
                    ready=0;
                    if (submitted) break;
                }
            }
        }
        if (ready && !submitted)
            submitted=submit_writeback_spans(entries[first]->node,spans,span_owners,ready,prepared,defer);
        if (submitted) result=submitted;
        /* 后端已结束实际访问；完成发布只依赖entry借用和缓存保护。 */
        if (io.lock) kernel_lock_release(&io);
        if (file_writeback_wait_pending(&wait)) {
            /* No span was accepted. Release the snapshot before waiting and
             * qualify the current cache pages again after backend progress. */
            for (size_t i=0;i<done;i++)
                if (prepared[i].version) writeback_unprepare(cache,entries[first+i],&prepared[i]);
            struct kernel_vfs_node *node=entries[first]->node;
            result=node->instance->ops->wait_writeback(node->instance,&wait);
            if (!result) continue;
            kernel_vfs_record_writeback_error(node,result);
            *used=first+done;
            return result;
        }
        {
            CACHE_SCOPE(guard,cache);
            for (size_t i=done;i>0;i--) {
                struct prepared_writeback *p=&prepared[i-1];
                if (!p->version) continue;
                int r=complete_writeback(cache,entries[first+i-1],p,submitted);
                if (r && !result) result=r;
            }
        }
        /* 完成状态和entry借用按批发布；稳定版本的实际归还仍在保护外。 */
        return_prepared_versions(cache,prepared,done,0);
        /* Publish a prepared prefix before waiting for another stable owner.
         * This ends its entry qualifications, allowing a foreground writer
         * that borrowed the last version to finish and return that version. */
        if (prepare_error==-KERNEL_ENOMEM && done && !submitted && result==prepare_error) {
            first+=done;continue;
        }
        *used=first+(done?done:1);
        return result;
    }
    __builtin_unreachable();
}


/* Only a scalar caller supplies its own snapshot and span descriptors on the stack. */
static __attribute__((noinline)) int writeback_single(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,uint64_t limit,size_t *used,int background)
{
    struct prepared_writeback prepared;
    struct file_write_span span;
    uint8_t owner;
    struct writeback_workspace single = {.prepared=&prepared, .spans=&span, .owners=&owner};
    return writeback_batch(cache,entries,1,limit,used,&single,1,background);
}

static int writeback_run(struct kernel_page_cache *cache,struct kernel_page_cache_entry **entries,
    size_t count,uint64_t limit,size_t *used,struct writeback_workspace *workspace,int background)
{
    if (!workspace) {
        if (count!=1) __builtin_trap();
        return writeback_single(cache,entries,limit,used,background);
    }
    return writeback_batch(cache,entries,count,limit,used,workspace,BOAROS_PAGE_CACHE_WRITEBACK_PAGES,background);
}

struct write_admission_request {
    struct kernel_page_cache *cache;
    struct kernel_vfs_node *node;
#if BOAROS_PAGE_CACHE_BACKGROUND_PERCENT < 100
    struct kernel_vfs_node *progress;
#endif
    struct writeback_workspace *workspace;
    int caller_writeback, independent_batch, advanced, space_pressure;
    int result;
};
static int writeback_resident_pages(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries, size_t count, struct file_write_span *spans);

static void write_admission_window(void *argument)
{
    struct write_admission_request *request=argument;
    struct kernel_page_cache *cache=request->cache;
    struct kernel_page_cache_record *r=cache->record;
    if (!request->caller_writeback && !kernel_page_cache_is_executor(cache)) __builtin_trap();
    struct writeback_workspace *workspace=request->caller_writeback?
        request->workspace:r->writeback_workspace;
    struct kernel_page_cache_entry *single;
    struct kernel_page_cache_entry **selected=workspace?workspace->selected:&single;
    size_t capacity=request->caller_writeback?
        (workspace?workspace->capacity:1):r->writeback_capacity;
    if (capacity>KERNEL_VFS_GROWTH_WRITEBACK_MAX) __builtin_trap();
    size_t count=0;
    {
        CACHE_SCOPE(guard,cache);
        if (request->caller_writeback && r->stopping) {request->result=-KERNEL_EIO;return;}
        struct kernel_page_cache_dirty *dirty;
        struct kernel_page_cache_entry *entry;
#if BOAROS_MAX_CPUS > 1
        if (request->independent_batch) {
            /* First try the caller's inode. When it is clean or busy, claim a
             * bounded window of another idle inode on the same device. */
            struct kernel_page_cache_dirty *own=kernel_vfs_node_dirty_pages(request->node);
            dirty=own;
            for (unsigned checked=0;dirty && checked<16;checked++) {
                flush_staged_dirty(dirty);
                entry=RB_MIN(kernel_page_cache_dirty_tree,&dirty->tree);
                if (entry && !dirty->batch_state && !entry_loading(entry) && !entry->writeback &&
                    !__atomic_load_n(&entry->writes,__ATOMIC_RELAXED) &&
                    entry->node->instance->writeback.domain==request->node->instance->writeback.domain &&
                    entry->node->instance->ops->file_operation_execution==KERNEL_VFS_EXECUTION_CALLER) break;
                dirty=checked ? dirty->queue_next : r->dirty_head;
                entry=NULL;
            }
        } else
#endif
        for (dirty=r->dirty_head;dirty;dirty=dirty->queue_next) {
            flush_staged_dirty(dirty);
            entry=RB_MIN(kernel_page_cache_dirty_tree,&dirty->tree);
            if (entry && entry->node->instance->writeback.domain==request->node->instance->writeback.domain &&
                (!request->space_pressure || entry->node->instance==request->node->instance) &&
                (!request->caller_writeback ||
                 entry->node->instance->ops->file_operation_execution==KERNEL_VFS_EXECUTION_CALLER)) break;
        }
        if (dirty) {
            while (entry && count<capacity) {
                if (request->independent_batch && (entry_loading(entry) || entry->writeback ||
                    __atomic_load_n(&entry->writes,__ATOMIC_RELAXED))) break;
                selected[count++]=entry;entry_borrow(entry);
                entry=RB_NEXT(kernel_page_cache_dirty_tree,&dirty->tree,entry);
            }
#if BOAROS_MAX_CPUS > 1
            if (count && request->independent_batch) dirty->batch_state=DIRTY_BATCH_OWNED;
#endif
        }
    }
    if (count) {
        size_t used=count;
        int error=-KERNEL_EOPNOTSUPP;
        if (workspace && request->space_pressure)
            error=writeback_resident_pages(cache,selected,count,workspace->spans);
        if (error==-KERNEL_EOPNOTSUPP)
            error=writeback_run(cache,selected,count,UINT64_MAX,&used,workspace,0);
        request->advanced=!error && used!=0;
        /* 写回已把错误记在实际inode；不能把A的空间/I/O错误归给B的覆盖写。
         * 失败队首仍保留脏owner，但移到队尾，让后面的可回收数据取得进展。 */
        if (selected[0]->node==request->node && error!=-KERNEL_EBUSY && error!=-KERNEL_ENOMEM)
            request->result=error;
#if BOAROS_PAGE_CACHE_BACKGROUND_PERCENT < 100
        if (!error && selected[0]->node->instance->ops->writeback_reclaim) {
            request->progress=selected[0]->node;
            if (kernel_vfs_node_acquire(request->progress)) __builtin_trap();
        }
#endif
        CACHE_SCOPE(guard,cache);
        struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(selected[0]->node);
#if BOAROS_MAX_CPUS > 1
        if (request->independent_batch) dirty_batch_return(r,selected[0]->node,error);
#endif
        if (error && dirty->queue_next) {
            if (dirty->queue_previous) dirty->queue_previous->queue_next=dirty->queue_next;
            else r->dirty_head=dirty->queue_next;
            dirty->queue_next->queue_previous=dirty->queue_previous;
            dirty->queue_previous=r->dirty_tail;dirty->queue_next=NULL;
            r->dirty_tail->queue_next=dirty;r->dirty_tail=dirty;
        }
        for (size_t i=0;i<count;i++) entry_return(selected[i]);
    }
    reclaim_window_memory(cache);
}

static void write_admission_local(struct write_admission_request *request)
{
    struct kernel_page_cache *cache=request->cache;
    const struct kernel_vfs_instance *instance=request->node->instance;
    size_t bytes=instance->writeback_window_bytes;
    if (bytes>FOREGROUND_GROWTH_WRITEBACK_BYTES) bytes=FOREGROUND_GROWTH_WRITEBACK_BYTES;
    size_t pages=bytes/BOAROS_PAGE_SIZE;
    bool wide=false;
    if (request->space_pressure && pages>BOAROS_PAGE_CACHE_WRITEBACK_PAGES) {
        CACHE_SCOPE(guard,cache);
        wide=kernel_vfs_node_dirty_pages(request->node)->count>=pages;
    }
    struct writeback_workspace work;
    /* Reuse the device-sized growth window when the mount has enough dirty
     * data to release several delayed-allocation reservations together. */
    if (wide && writeback_workspace_init(cache,&work,pages)) wide=false;
    union foreground_workspace *lease=wide?NULL:foreground_workspace_take(cache);
    if (lease)
        work=writeback_storage_view(&lease->writeback);
    if (wide || lease)
        request->workspace=&work;
    write_admission_window(request);
    request->workspace=NULL;
    if (wide) writeback_workspace_release(cache,&work);
    if (lease) foreground_workspace_put(cache,lease);
}
static int write_admission(struct kernel_page_cache *cache,struct kernel_vfs_node *node,int space_pressure)
{
    struct kernel_page_cache_record *r=cache->record;
    if (!r->started || r->stopping) return 0;
    uint64_t available=physical_page_available(cache->allocator);
    if (!space_pressure && available>r->low && !node_pressure(node,r,0)) return 0;
    /* 写入接纳处尚无inode锁、来源pin或cache写借用。不能等到分配器
     * 持有重入保护才等待脏页；executor也不能排队等待自己的后台工作。 */
    struct kernel_io_context *io=kernel_io_context_current();
    if (io->allocation_depth || io->backend_depth || io->reclaim_depth ||
        io->background_reclaim || io->user_pins || io->cache_writes ||
        kernel_cpu_current()->raw_locks) return 0;
    for (struct kernel_lock_guard *guard=io->locks;guard;guard=guard->previous)
        if (guard->lock->rank>15) return 0;
    if (available<r->high) (void)kernel_page_cache_reclaim(cache,r->high-available);
    int executor=kernel_page_cache_is_executor(cache);
    struct kernel_writeback_domain *domain=node->instance->writeback.domain;
    int can_help=!executor && domain && domain->device &&
        physical_page_available(cache->allocator)>=r->high &&
        node->instance->ops->file_operation_execution==KERNEL_VFS_EXECUTION_CALLER;
    int caller_writeback=can_help && (space_pressure ||
        (domain_bytes(domain)>=domain_limit(domain,0) &&
         __atomic_load_n(&r->group->domain_count,__ATOMIC_RELAXED)>1));
    struct write_admission_request request={.cache=cache,.node=node,.caller_writeback=caller_writeback,
        .space_pressure=space_pressure};
#if BOAROS_MAX_CPUS > 1
    /* Only dirty-data pressure warrants helping here. If pinned versions or
     * journal metadata consume the budget, wait for their actual owner. */
    if (!space_pressure && can_help && !caller_writeback && kernel_cpu_get_boot_count()>1 &&
        __atomic_load_n(&domain->dirty_bytes,__ATOMIC_RELAXED)>=domain_limit(domain,0)) {
        request.caller_writeback=request.independent_batch=1;
        write_admission_local(&request);
        if (request.advanced || request.result) goto completed;
        request.caller_writeback=request.independent_batch=0;
    }
#endif
    if (!space_pressure && !executor && !caller_writeback &&
        physical_page_available(cache->allocator)>=r->high && node_pressure(node,r,0)) {
        /* 额度归还由跨cache的共同owner通知；dirty转为借出的版本不算归还。
         * 后台轮次结束仍不足时保留原有界推进及错误处理。 */
        uint64_t round=0;
        int joined=0;
        for (;;) {
            struct kernel_wait_token token={0};
            int park;
            {
                CACHE_SCOPE(guard,cache);
                if (!r->started || r->stopping || !node_pressure(node,r,0) ||
                    (joined && r->completed!=round)) break;
                if (kernel_wait_prepare(&r->group->progress,0,0,&token)) __builtin_trap();
                if (!joined) {
                    joined=1;round=r->completed;r->requested=1;cache_wake(&r->work);
                }
                /* release不取cache mutex；与归还侧的空队列查询排序后复查。 */
#if BOAROS_MAX_CPUS > 1
                __atomic_thread_fence(__ATOMIC_SEQ_CST);
#else
                __asm__ volatile("" ::: "memory");
#endif
                park=r->started && !r->stopping && node_pressure(node,r,0) && r->completed==round;
            }
            enum kernel_wait_wake_reason reason;
            if ((park && kernel_wait_park(&token,&reason)) || kernel_wait_finish(&token)) __builtin_trap();
        }
        if (physical_page_available(cache->allocator)>r->low && !node_pressure(node,r,0)) return 0;
    }
    /* 这里只借用缓存owner与调用栈；worker不取得调用者的OFD/写操作锁。
     * 保留整次write互斥，仍允许独立worker取得inode后推进一批写回。 */
    if (caller_writeback) write_admission_local(&request);
    else if (!executor) {
        if (run_request(cache,write_admission_window,&request,1,NULL)) request.result=-KERNEL_EIO;
    } else write_admission_window(&request);
#if BOAROS_MAX_CPUS > 1
completed:
#endif
#if BOAROS_PAGE_CACHE_BACKGROUND_PERCENT < 100
    /* quota先等已有提交归还版本；健康running组继续合并。物理余量低于
     * 回收目标线时允许结束running组，避免空等不可回收的版本。
     * 来源pin、entry和inode资格已归还，进度执行者不进入此等待。 */
    struct kernel_vfs_node *progress=request.progress?request.progress:node;
    available=physical_page_available(cache->allocator);
    int memory_pressure=available<r->high;
    if (!request.result && (memory_pressure || node_pressure(node,r,0)) && progress->instance->ops->writeback_reclaim) {
        int error=progress->instance->ops->writeback_reclaim(progress->instance,memory_pressure);
        /* 共享物理额度不把另一挂载的日志错误转嫁给本次调用者。 */
        if (progress->instance==node->instance) request.result=error;
    }
    if (request.progress && kernel_vfs_node_release(&request.progress)) __builtin_trap();
#endif
    available=physical_page_available(cache->allocator);
    if (available<r->high) (void)kernel_page_cache_reclaim(cache,r->high-available);
    return request.result;
}



struct foreground_writeback {
    struct kernel_page_cache *cache;
    struct kernel_vfs_node *node;
    uint64_t cursor,last,end;
    struct kernel_page_cache_entry **selected;
    struct writeback_workspace *workspace;
    size_t capacity;
    bool mapped_candidate, fresh_candidate, wide_phase;
    int result,done;
};

enum { RANGE_WRITEBACK_SLOTS = 32, RANGE_COLLECT_REQUESTS = 4 };
#define RANGE_COLLECT_NS UINT64_C(200000)
struct range_writeback {
    struct range_writeback *next;
    struct foreground_writeback window;
    uint64_t first, sequence, next_bypass_page;
    bool collect, promoted;
};

/* The caller holds cache metadata and either an inode I/O read guard or the
 * inode index guard, excluding in-place changes to the dirty interval. */
static bool can_writeback_mapped(struct kernel_page_cache_entry *entry, uint64_t limit)
{
    if (entry->aliases || entry->writeback || entry_loading(entry) ||
        __atomic_load_n(&entry->writes, __ATOMIC_RELAXED)) return false;
    size_t block = entry->node->instance->writeback_block_size;
    uint64_t start = entry->page_index << BOAROS_PAGE_SHIFT;
    if (!block || start >= limit || entry->dirty_begin % block || entry->dirty_end % block ||
        entry->dirty_end > limit - start) return false;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    if (dirty_block_size(entry) &&
        entry->dirty_blocks != dirty_block_range(block, entry->dirty_begin, entry->dirty_end))
        return false;
#endif
    return true;
}

static void close_mapped_writers(struct kernel_page_cache_record *record,
    struct kernel_page_cache_entry **entries, size_t count)
{
    for (size_t i = 0; i < count; i++) {
        struct kernel_page_cache_entry *entry = entries[i];
        __atomic_store_n(&entry->writes, CACHE_WRITES_CLOSED, __ATOMIC_RELEASE);
        entry->writeback = 1;
        publish_cache_page_state(entry);
    }
    record->writeback_active += count;
}

static int submit_mapped_writeback(struct kernel_vfs_node *node,
    struct kernel_page_cache_entry **entries, struct file_write_span *spans, size_t count,
    bool try_only)
{
    for (size_t i = 0; i < count; i++) {
        struct kernel_page_cache_entry *entry = entries[i];
        size_t begin = entry->dirty_begin;
        spans[i] = (struct file_write_span){
            .offset = (entry->page_index << BOAROS_PAGE_SHIFT) + begin,
            .buffer = entry->data + begin, .size = entry->dirty_end - begin};
    }
    int result = node->instance->ops->writeback_mapped(node, spans, count, try_only);
    if (!result) {
        for (size_t i = 0; i < count; i++)
            if (spans[i].written != spans[i].size) {
                result = -KERNEL_EIO;
                break;
            }
    }
    if (result && result != -KERNEL_EOPNOTSUPP && (!try_only || result != -KERNEL_EAGAIN))
        kernel_vfs_record_writeback_error(node, result);
    return result;
}

/* A successful mapped submission has completed every selected span of
 * one inode. The I/O reader and the closed write gates still pin these
 * versions. Publish clean and not-in-writeback together before reopening. */
static void complete_mapped_batch(struct kernel_page_cache_record *record,
    struct kernel_page_cache_entry **entries, const struct file_write_span *spans,
    size_t count, bool keep_borrows)
{
    struct kernel_vfs_node *node = entries[0]->node;
    (void)spans; /* Used only by writeback accounting diagnostics. */
    size_t cleaned = 0;
    if (record->writeback_active < count) __builtin_trap();
    record->writeback_active -= count;
    for (size_t first = 0; first < count;) {
        size_t end = first + PHYSICAL_PAGE_REFERENCE_BATCH_MAX;
        if (end > count) end = count;
        {
            CACHE_INDEX_SCOPE(index, node);
            for (size_t i = first; i < end; i++) {
                struct kernel_page_cache_entry *entry = entries[i];
                if (!entry->writeback) __builtin_trap();
                if (!entry_retired(entry) && entry->dirty_indexed) {
                    dirty_remove_indexed(entry);
                    cleaned++;
                }
                entry->retry_blocked = 0;
                entry->writeback_error = 0;
                entry->writeback = 0;
                publish_cache_page_state(entry);
                __atomic_store_n(&entry->writes, 0, __ATOMIC_RELEASE);
            }
        }
        for (size_t i = first; i < end; i++) {
            struct kernel_page_cache_entry *entry = entries[i];
            COST_ADD(WRITEBACK_ACCEPTED, spans[i].written);
            if (__atomic_load_n(&entry->ready.registrations, __ATOMIC_RELAXED))
                cache_wake(&entry->ready);
            if (!keep_borrows) entry_return_locked(entry);
        }
        first = end;
    }
    if (cleaned) dirty_uncharge(record, node, cleaned);
    if (!keep_borrows) entry_borrows_sub(record, count);
}

static void finish_mapped_writeback(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries, const struct file_write_span *spans,
    size_t count, int result, bool not_submitted, bool keep_borrows)
{
    if (!result) {
        complete_mapped_batch(cache->record, entries, spans, count, keep_borrows);
        return;
    }
    for (size_t i = 0; i < count; i++) {
        struct kernel_page_cache_entry *entry = entries[i];
        entry->retry_blocked = 0;
        const struct prepared_writeback done = {.begin=entry->dirty_begin,.end=entry->dirty_end,
            .generation=entry->generation,.written=spans[i].written};
        __atomic_store_n(&entry->writes, 0, __ATOMIC_RELEASE);
        if (not_submitted) {
            entry->writeback = 0;
            cache->record->writeback_active--;
            publish_cache_page_state(entry);
            if (__atomic_load_n(&entry->ready.registrations, __ATOMIC_RELAXED))
                cache_wake(&entry->ready);
        } else (void)complete_writeback(cache, entry, &done, result);
        if (!keep_borrows) entry_return(entry);
    }
}

static size_t select_writeback_window(struct foreground_writeback *request, bool *mapped)
{
    struct kernel_page_cache_record *record = request->cache->record;
    struct kernel_page_cache_entry *entry = dirty_at_or_after(request->node, request->cursor);
    uint64_t limit = *mapped && request->fresh_candidate ?
        kernel_vfs_node_size(request->node) : request->end;
    size_t count = 0;
    while (entry && entry->page_index <= request->last && count < request->capacity) {
        request->selected[count++] = entry;
        entry_borrow_indexed(entry);
        COST_ADD(WRITEBACK_VISITS,1);
        if (*mapped && !can_writeback_mapped(entry, limit)) *mapped = false;
        entry = RB_NEXT(kernel_page_cache_dirty_tree,
            &kernel_vfs_node_dirty_pages(request->node)->tree, entry);
    }
    if (count) {
        entry_borrows_add(record, count);
        request->cursor = request->selected[count-1]->page_index + 1;
    }
    if (request->fresh_candidate && count == 1) *mapped = false;
    if (*mapped) close_mapped_writers(record, request->selected, count);
    return count;
}

static void writeback_window(void *argument)
{
    struct foreground_writeback *request = argument;
    struct kernel_page_cache *cache = request->cache;
    size_t count, used;
    KERNEL_LOCK_SCOPE(io);
    /* Growth uses the same stable entries as mapped overwrites. Qualify
     * them during selection and return the borrows at completion. Only a
     * device conflict requires dropping the inode and trying again. */
    const struct kernel_vfs_backend *ops = request->node->instance->ops;
    bool fresh = request->fresh_candidate && ops->writeback_mapped && ops->wait_writeback;
    bool mapped = (request->mapped_candidate || fresh) &&
        kernel_vfs_node_writeback_allowed(request->node);
    if (mapped) kernel_vfs_node_lock(request->node, &io, 0);
    {
        CACHE_SCOPE(guard,cache);
        count = select_writeback_window(request, &mapped);
    }
    if (!count) { request->done=1; return; }
    int result = -KERNEL_EOPNOTSUPP;
    unsigned submitted = 0;
    unsigned mapped_windows = request->capacity > BOAROS_PAGE_CACHE_WRITEBACK_PAGES ? 1U : 4U;
    struct file_write_span single_span;
    while (mapped && count) {
        struct file_write_span *spans = request->workspace ? request->workspace->spans : &single_span;
        result = submit_mapped_writeback(request->node, request->selected, spans, count, fresh);
        bool completed_batch = !result;
        {
            CACHE_SCOPE(guard,cache);
            bool fallback = result == -KERNEL_EOPNOTSUPP || (fresh && result == -KERNEL_EAGAIN);
            finish_mapped_writeback(cache, request->selected, spans, count, result, fallback, fallback);
            /* Finish the current batch and qualify the next with one
             * acquisition. Keep the inode borrow bounded to four batches. */
            if (!result && ++submitted < mapped_windows && request->cursor <= request->last) {
                count = select_writeback_window(request, &mapped);
                if (count && !mapped) result = -KERNEL_EOPNOTSUPP;
                if (!count) request->done = 1;
            } else mapped = false;
        }
        if (completed_batch) group_returned(cache->record->group);
    }
    kernel_lock_scope_release(&io);
    if (result == -KERNEL_EOPNOTSUPP || (fresh && result == -KERNEL_EAGAIN)) {
        size_t limit = count;
        if (request->mapped_candidate && !request->wide_phase) {
            limit = BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
            request->capacity = limit;
        }
        request->mapped_candidate = false;
        if (result == -KERNEL_EAGAIN) {
            struct file_writeback_wait wait = {.device_phase = true};
            result = ops->wait_writeback(request->node->instance, &wait);
            if (result) kernel_vfs_record_writeback_error(request->node, result);
            else result = writeback_resident_pages(cache, request->selected, count,
                request->workspace->spans);
        }
        if (result == -KERNEL_EOPNOTSUPP) {
            result = 0;
            for (size_t first = 0; first < count && !result; first += limit) {
                size_t window = count - first;
                if (window > limit) window = limit;
                result=writeback_run(cache,request->selected+first,window,request->end,&used,request->workspace,0);
            }
        }
        {
            CACHE_SCOPE(guard,cache);
            for (size_t i=0;i<count;i++) entry_return(request->selected[i]);
        }
        reclaim_window_memory(cache);
    }
    request->result=result;
    request->done=request->done || request->result || request->cursor>request->last;
}

static void cache_yield(void);
static __attribute__((noinline)) void writeback_mount_pause(void);

#if BOAROS_MAX_CPUS > 1
enum { SYNC_SCAN_IDLE, SYNC_SCAN_ACTIVE, SYNC_SCAN_WAITING };
static void wait_range_progress(struct kernel_wait_token *token);
/* One full-file scan owns the dirty cursor. A waiter selects pages again
 * after the scan, including any redirtied pages. Metadata sync and error
 * reporting still belong to each caller. */
static void finish_sync_scan(struct kernel_page_cache *cache,struct kernel_page_cache_dirty *owner)
{
    if (!owner) return;
    CACHE_SCOPE(guard,cache);
    unsigned state=owner->sync_active;
    owner->sync_active=SYNC_SCAN_IDLE;
    if (state==SYNC_SCAN_WAITING) cache_wake(&cache->record->range_progress);
}
#endif

int kernel_page_cache_writeback_range_borrowing(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t start,uint64_t end,
    const struct kernel_lock_guard *borrowed, bool prefer_mapped_for_sync)
{
    if (!cache_live(cache) || !node || start>=end) return -KERNEL_EINVAL;
    if (kernel_lock_held(&node->io_lock,0)) __builtin_trap();
    struct kernel_page_cache_record *r=cache->record;
    uint64_t cursor=start>>BOAROS_PAGE_SHIFT,last=(end-1)>>BOAROS_PAGE_SHIFT;
    uint64_t first, dirty_end = 0;
    size_t dirty;
    struct kernel_page_cache_entry *single=NULL;
    int multiple=0;
    bool prefer_mapped = node->instance->ops->writeback_mapped &&
        node->instance->writeback_block_size &&
        (prefer_mapped_for_sync || node->instance->writeback_block_size < BOAROS_PAGE_SIZE);
    int dispatch=node->instance->ops->file_operation_execution==KERNEL_VFS_EXECUTION_CPU0 &&
        kernel_page_cache_needs_cpu0(cache);
#if BOAROS_MAX_CPUS == 1
    bool several_dirty_files;
#else
    struct kernel_page_cache_dirty *scan=NULL;
    /* A caller with an outer lock must never wait for another scan. */
    bool join=prefer_mapped_for_sync && !start && end==UINT64_MAX &&
        !dispatch && !borrowed && !kernel_io_context_current()->locks;
retry_sync:
#endif
    {
        CACHE_SCOPE(guard,cache);
#if BOAROS_MAX_CPUS > 1
        if (join) {
            struct kernel_page_cache_dirty *pages=kernel_vfs_node_dirty_pages(node);
            if (pages->sync_active) {
                struct kernel_wait_token token={0};
                pages->sync_active=SYNC_SCAN_WAITING;
                if (kernel_wait_prepare(&r->range_progress,0,0,&token)) __builtin_trap();
                kernel_lock_scope_release(&guard);
                wait_range_progress(&token);
                goto retry_sync;
            }
        }
#endif
        struct kernel_page_cache_entry *entry=dirty_at_or_after(node,cursor);
        if (!entry || entry->page_index>last) return 0;
        struct kernel_page_cache_entry *tail=kernel_vfs_node_dirty_pages(node)->tree.last;
        if (last>tail->page_index) last=tail->page_index;
        struct kernel_page_cache_entry *next=RB_NEXT(kernel_page_cache_dirty_tree,&kernel_vfs_node_dirty_pages(node)->tree,entry);
        multiple=next && next->page_index<=last;
        first=entry->page_index;
        dirty=kernel_vfs_node_dirty_pages(node)->count;
        if (prefer_mapped_for_sync && end==UINT64_MAX && multiple) {
            CACHE_INDEX_SCOPE(index,node);
            dirty_end = (tail->page_index << BOAROS_PAGE_SHIFT) + tail->dirty_end;
        }
        if (!multiple && !dispatch) {
            CACHE_INDEX_SCOPE(index,node);
            if (!prefer_mapped || !can_writeback_mapped(entry, end)) {
                /* Transfer the selection's borrow to the scalar consumer. */
                entry_borrow(entry);
                single=entry;
                COST_ADD(WRITEBACK_VISITS,1);
            }
        }
#if BOAROS_MAX_CPUS == 1
        several_dirty_files=r->dirty_head!=r->dirty_tail;
#else
        if (join && multiple) {
            scan=kernel_vfs_node_dirty_pages(node);
            scan->sync_active=SYNC_SCAN_ACTIVE;
        }
#endif
        request_borrow(r);
    }
    if (single) {
        size_t used;
        int result=writeback_run(cache,&single,1,end,&used,NULL,0);
        {
            CACHE_SCOPE(guard,cache);
            entry_return(single);
        }
        reclaim_window_memory(cache);
        request_return(r);
        return result;
    }
    reclaim_window_memory(cache);
    size_t large_capacity=FOREGROUND_GROWTH_WRITEBACK_BYTES / BOAROS_PAGE_SIZE;
    _Static_assert(FOREGROUND_GROWTH_WRITEBACK_BYTES / BOAROS_PAGE_SIZE <= KERNEL_VFS_GROWTH_WRITEBACK_MAX,
        "a growth window must fit the backend span array");
    struct writeback_workspace work={0};
    size_t capacity=multiple?BOAROS_PAGE_CACHE_WRITEBACK_PAGES:1;
    bool growth=false, join_sync=false;
    bool large=false;
    size_t device_pages=node->instance->writeback_window_bytes/BOAROS_PAGE_SIZE;
    bool wide_phase=!dispatch && multiple && end==UINT64_MAX &&
        device_pages>BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
    if (wide_phase && device_pages<large_capacity) large_capacity=device_pages;
#if BOAROS_MAX_CPUS == 1
    bool mapped=several_dirty_files && multiple && end==UINT64_MAX &&
        node->instance->ops->writeback_mapped;
#else
    bool mapped=BOAROS_MAX_CPUS > 1 && multiple && end==UINT64_MAX &&
        node->instance->ops->writeback_mapped && kernel_cpu_get_boot_count()>1;
#endif
    /* A forwarded job must yield the executor after its normal window.
     * A larger selection could run two backend batches before queued closes. */
    bool can_large = !dispatch && (mapped || wide_phase) && large_capacity > capacity &&
        dirty >= large_capacity && last - first >= large_capacity - 1;
    if (node->instance->ops->writeback_size && (can_large || dirty_end)) {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node, &io, 0);
        uint64_t stored_size = node->instance->ops->writeback_size(node);
        growth = (first << BOAROS_PAGE_SHIFT) >= stored_size;
        join_sync = dirty_end > stored_size && node->instance->ops->sync_file_data;
    }
    if (can_large && node->instance->ops->writeback_size &&
        (wide_phase || growth || node->instance->writeback_block_size == BOAROS_PAGE_SIZE)) {
        /* Fresh extent writeback can submit two device requests before
         * waiting. Use one reservation and metadata update when both fit. */
        if (prefer_mapped_for_sync && growth && wide_phase &&
            node->instance->ops->writeback_small_candidate &&
            node->instance->ops->writeback_small_candidate(node) &&
            large_capacity <= KERNEL_VFS_GROWTH_WRITEBACK_MAX / 2 &&
            dirty >= 2 * large_capacity && last - first >= 2 * large_capacity - 1)
            large_capacity *= 2;
        large = !writeback_workspace_init(cache, &work, large_capacity);
        if (large) capacity = large_capacity;
    }
    mapped |= prefer_mapped;
    union foreground_workspace *lease=NULL;
    if (multiple && !large) {
        lease=foreground_workspace_take(cache);
        if (!lease) {
#if BOAROS_MAX_CPUS > 1
            finish_sync_scan(cache,scan);
#endif
            request_return(r);
            return -KERNEL_ENOMEM;
        }
        work=writeback_storage_view(&lease->writeback);
    }
    struct foreground_writeback request={.cache=cache,.node=node,.cursor=cursor,.last=last,
        .end=end,.selected=multiple?work.selected:&single,.workspace=multiple?&work:NULL,
        .capacity=capacity,
        .mapped_candidate=mapped && !growth,
        .fresh_candidate=prefer_mapped_for_sync && growth && wide_phase && large &&
            node->instance->ops->writeback_small_candidate &&
            node->instance->ops->writeback_small_candidate(node),
        .wide_phase=wide_phase && large};
    /* A dirty tail beyond the stored EOF will publish metadata, even if
     * earlier pages can complete as mapped overwrites. */
    if (join_sync) node->instance->ops->sync_file_data(node->instance, true);
    /* 前台批次使用调用者的描述符和稳定版本，可与同一 cache 上另一设备的
     * 后台写回并行。只在后端要求 CPU0 时借用执行队列。 */
    if (dispatch) {
        if (run_cpu0_until(cache,writeback_window,&request,borrowed,&request.done))
            request.result=-KERNEL_EIO;
    } else {
        while (!request.done) {
            writeback_window(&request);
            if (!request.done) writeback_mount_pause();
        }
    }
    if (join_sync) node->instance->ops->sync_file_data(node->instance, false);
    if (lease) foreground_workspace_put(cache,lease);
    if (large) writeback_workspace_release(cache,&work);
#if BOAROS_MAX_CPUS > 1
    finish_sync_scan(cache,scan);
#endif
    request_return(r);
    return request.result;
}

int kernel_page_cache_writeback_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t start,uint64_t end)
{ return kernel_page_cache_writeback_range_borrowing(cache,node,start,end,NULL,false); }

int kernel_page_cache_writeback(struct kernel_page_cache *cache, struct kernel_vfs_node *node)
{ return kernel_page_cache_writeback_range(cache, node, 0, UINT64_MAX); }

enum { SMALL_FILE_WRITEBACK_MAX=8 };

static size_t writeback_files(struct kernel_page_cache *cache,
    struct kernel_vfs_node **nodes, struct range_writeback *const *ranges,
    size_t limit, struct writeback_workspace *work, size_t capacity, size_t *attempted,
    int *data_result)
{
    if (limit>SMALL_FILE_WRITEBACK_MAX) limit=SMALL_FILE_WRITEBACK_MAX;
    size_t count=0,pages=0,prepared_count=0,locked=0,accepted=0;
    struct kernel_page_cache_entry **entries=work->selected;
    struct prepared_writeback *prepared=work->prepared;
    struct file_write_set sets[SMALL_FILE_WRITEBACK_MAX];
    struct kernel_lock_guard guards[SMALL_FILE_WRITEBACK_MAX]={0};
    unsigned order[SMALL_FILE_WRITEBACK_MAX];
    {
        CACHE_SCOPE(select,cache);
        for (;count<limit;count++) {
            struct kernel_vfs_node *node=nodes[count];
            struct kernel_page_cache_dirty *dirty=kernel_vfs_node_dirty_pages(node);
            uint64_t first=0, last=0;
            if (ranges) {
                first=ranges[count]->window.cursor;
                last=ranges[count]->window.last;
                /* The capture shares one limit across all files. A finite
                 * range with a partial last page keeps the scalar path. */
                if (ranges[count]->window.end <= (last << BOAROS_PAGE_SHIFT) ||
                    ranges[count]->window.end-(last << BOAROS_PAGE_SHIFT)<BOAROS_PAGE_SIZE) break;
            } else {
                /* Keep a complete fresh file together. A multi-page file
                 * must fit beside another file in this writeback window. */
                if (!dirty->count || dirty->count>capacity-pages ||
                    (!count && dirty->count==capacity) ||
                    kernel_vfs_node_size(node)>(dirty->count<<BOAROS_PAGE_SHIFT) ||
                    !node->instance->ops->writeback_small_candidate(node)) break;
                last=dirty->count-1;
            }
            struct kernel_page_cache_entry *entry=dirty_at_or_after(node,first);
            if (!ranges && entry) {
                CACHE_INDEX_SCOPE(index,node);
                if (entry->dirty_begin) break;
            }
            size_t end=pages;
            for (;entry && entry->page_index<=last;
                 entry=RB_NEXT(kernel_page_cache_dirty_tree,&dirty->tree,entry)) {
                if (end==capacity || entry->aliases || entry->writeback ||
                    __atomic_load_n(&entry->writes,__ATOMIC_RELAXED)) break;
                entries[end++]=entry;
            }
            if (end==pages || (entry && entry->page_index<=last) ||
                (!ranges && end-pages!=dirty->count)) break;
            sets[count]=(struct file_write_set){work->spans+pages,(unsigned)(end-pages)};
            for (;pages<end;pages++) entry_borrow_indexed(entries[pages]);
        }
        entry_borrows_add(cache->record,pages);
    }
    if (count<2) goto Release;
    if (attempted) *attempted=count;
    COST_ADD(WRITEBACK_VISITS,pages);
    reclaim_window_memory(cache);
    memset(prepared,0,pages*sizeof(*prepared));
    if (prepare_writeback_prefix(cache,entries,pages,UINT64_MAX,0,prepared,&prepared_count) ||
        prepared_count!=pages) goto Release;
    for (size_t i=0;i<pages;i++)
        if (!prepared[i].version) goto Release;
    for (unsigned i=0;i<count;i++) {
        unsigned j=i;
        while (j && nodes[order[j-1]]->io_lock.key>nodes[i]->io_lock.key) {
            order[j]=order[j-1];
            j--;
        }
        order[j]=i;
    }
    for (;locked<count;locked++) {
        struct kernel_vfs_node *node=nodes[order[locked]];
        /* Serialize size and delayed-allocation changes for this small set
         * only. Never wait for a second writer with cache pages borrowed. */
        if (node->instance->namespace_parallel) {
            if (!kernel_rwlock_try_write(&node->io_lock,&guards[locked])) goto Release;
        } else if (!kernel_vfs_node_try_read(node,&guards[locked])) goto Release;
    }
    capture_writeback(cache,entries,prepared,pages,UINT64_MAX);
    struct file_write_span *spans=work->spans;
    for (size_t i=0;i<pages;i++) {
        size_t cursor=prepared[i].begin,begin,end;
        if (!next_writeback_span(entries[i],&prepared[i],&cursor,&spans[i]) ||
            next_writeback_range(entries[i],&prepared[i],&cursor,&begin,&end)) goto Release;
    }
    if (!ranges) for (unsigned i=0;i<count;i++) {
        const struct file_write_set *set=&sets[i];
        const struct file_write_span *tail=&set->spans[set->count-1];
        if (tail->offset+tail->size!=kernel_vfs_node_size(nodes[i])) goto Release;
    }
    if (nodes[0]->instance->ops->writeback_files(nodes,sets,(unsigned)count,data_result)) goto Release;
    accepted=count;
    for (size_t i=0;i<pages;i++) {
        if (spans[i].written!=spans[i].size) __builtin_trap();
        prepared[i].written=spans[i].written;
    }
Release:
    while (locked) kernel_lock_release(&guards[--locked]);
    if (!accepted) {
        for (size_t i=0;i<prepared_count;i++)
            if (prepared[i].version) writeback_unprepare(cache,entries[i],&prepared[i]);
    }
    {
        CACHE_SCOPE(complete,cache);
        for (size_t i=0;i<pages;i++) {
            if (accepted) (void)complete_writeback(cache,entries[i],&prepared[i],0);
            entry_return(entries[i]);
        }
    }
    if (accepted) return_prepared_versions(cache,prepared,pages,0);
    return accepted;
}

static __attribute__((noinline)) void writeback_mount_pause(void)
{
    if (!kernel_scheduler_can_sleep()) return;
    KERNEL_IRQ_SCOPE(irq);
    /* The batch has returned its inode and cache guards. Deliver pending
     * completions before checking whether the local CPU should yield. */
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    (void)arch_interrupt_save();
    if (kernel_cpu_schedule_requested(kernel_cpu_current()) &&
        kernel_scheduler_yield_current()) __builtin_trap();
}

int kernel_page_cache_writeback_mount(struct kernel_page_cache *cache,
    struct kernel_vfs_node **nodes,size_t count)
{
    int result=0;
    union foreground_workspace *lease=NULL;
    struct writeback_workspace work;
    bool batch=count>1 && nodes[0]->instance->ops->writeback_files &&
        (nodes[0]->instance->ops->file_operation_execution!=KERNEL_VFS_EXECUTION_CPU0 ||
         !kernel_page_cache_needs_cpu0(cache));
    for (size_t i=0;i<count;) {
        size_t attempted=1;
        if (batch && !lease && count-i>1) {
            lease=foreground_workspace_take(cache);
            if (!lease) batch=false;
            else work=writeback_storage_view(&lease->writeback);
        }
        size_t accepted=lease?writeback_files(cache,nodes+i,NULL,count-i,&work,
            BOAROS_PAGE_CACHE_WRITEBACK_PAGES,&attempted,NULL):0;
        if (accepted) i+=accepted;
        else {
            if (lease) {
                foreground_workspace_put(cache,lease);
                lease=NULL;
            }
            for (size_t end=i+attempted;i<end;i++) {
                int error=kernel_page_cache_writeback(cache,nodes[i]);
                if (error && !result) result=error;
            }
        }
        if (i<count) writeback_mount_pause();
    }
    if (lease) foreground_workspace_put(cache,lease);
    return result;
}

static bool range_needs_submit(struct kernel_page_cache_record *record,
    struct kernel_vfs_node *node, uint64_t first, uint64_t last, uint64_t end, bool hint)
{
    struct kernel_page_cache_entry *entry = dirty_at_or_after(node, first);
    if (!entry || entry->page_index > last) return false;
    if (!hint) return true;
    if (record->range_count == RANGE_WRITEBACK_SLOTS) return false;

    struct kernel_page_cache_entry *tail =
        kernel_vfs_node_dirty_pages(node)->tree.last;
    if (last > tail->page_index) last = tail->page_index;
    /* Reuse a queued owner only while its remaining range covers the dirty
     * pages. New dirt behind the worker's published cursor needs a new hint. */
    for (struct range_writeback *item = record->range_head; item; item = item->next) {
        if (item->window.node == node && item->first <= entry->page_index &&
            item->window.last >= last &&
            (item->window.end >= end || (item->window.end >> BOAROS_PAGE_SHIFT) > last))
            return false;
    }
    return true;
}

static void wait_range_progress(struct kernel_wait_token *token)
{
    enum kernel_wait_wake_reason reason;
    if (kernel_wait_park(token, &reason) || kernel_wait_finish(token))
        __builtin_trap();
}

static int submit_range(struct kernel_page_cache *cache, struct kernel_vfs_node *node,
    uint64_t start, uint64_t end, bool collect, bool hint)
{
    struct kernel_page_cache_record *record = cache->record;
    uint64_t first = start >> BOAROS_PAGE_SHIFT;
    uint64_t last = (end - 1) >> BOAROS_PAGE_SHIFT;
    {
        CACHE_SCOPE(check, cache);
        if (!range_needs_submit(record, node, first, last, end, hint))
            return 0;
    }
    struct range_writeback *request = NULL;
    if (kernel_heap_allocate_zeroed(cache->heap, 1, sizeof(*request), (void **)&request))
        return -KERNEL_ENOMEM;
    int result = 0;
    for (;;) {
        struct kernel_wait_token token = {0};
        {
            CACHE_SCOPE(admit, cache);
            if (!record->started || record->stopping) {
                result = -KERNEL_EIO;
                break;
            }
            if (!range_needs_submit(record, node, first, last, end, hint))
                break;
            if (record->range_count < RANGE_WRITEBACK_SLOTS) {
                if (kernel_vfs_node_acquire(node))
                    __builtin_trap();
                struct kernel_page_cache_entry *tail =
                    kernel_vfs_node_dirty_pages(node)->tree.last;
                if (last > tail->page_index)
                    last = tail->page_index;
                struct writeback_workspace *work = record->writeback_workspace;
                request->window = (struct foreground_writeback){
                    .cache = cache, .node = node, .cursor = first, .last = last,
                    .end = end, .selected = work->selected, .workspace = work,
                    .capacity = record->writeback_capacity,
                    .mapped_candidate = node->instance->ops->writeback_mapped != NULL,
                };
                request->first = first;
                request->collect = collect;
                request->sequence = ++record->range_sequence;
                if (!request->sequence) __builtin_trap();
                bool starts_queue = !record->range_head;
                if (starts_queue && collect && request->window.mapped_candidate &&
                    node->instance->writeback_block_size < BOAROS_PAGE_SIZE &&
                    kernel_vfs_node_dirty_pages(node)->count > last - first + 1) {
                    /* A series of asynchronous hints can publish before the
                     * worker takes the inode and starts a device batch. */
                    record->range_collect_until = kernel_time_monotonic_ns() + RANGE_COLLECT_NS;
                }
                *record->range_tail = request;
                record->range_tail = &request->next;
                record->range_count++;
                if (record->range_collect_until && (!collect || record->range_head->window.node != node ||
                    record->range_count >= RANGE_COLLECT_REQUESTS))
                    record->range_collect_until = 0;
                if (starts_queue || !record->range_collect_until) cache_wake(&record->work);
                return 0;
            }
            if (kernel_wait_prepare(&record->range_slots, 0, 0, &token))
                __builtin_trap();
        }
        wait_range_progress(&token);
    }
    kernel_heap_release(cache->heap, request);
    return result;
}

int kernel_page_cache_submit_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end, bool collect)
{
    return submit_range(cache, node, start, end, collect, false);
}

void kernel_page_cache_hint_writeback(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end)
{
    (void)submit_range(cache, node, start, end, true, true);
}

void kernel_page_cache_wait_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end)
{
    struct kernel_page_cache_record *record = cache->record;
    uint64_t first = start >> BOAROS_PAGE_SHIFT;
    uint64_t last = (end - 1) >> BOAROS_PAGE_SHIFT;
    uint64_t sequence = 0;
    int sampled = 0;
    for (;;) {
        struct kernel_wait_token token = {0};
        struct kernel_page_cache_entry *inflight = NULL;
        {
            CACHE_SCOPE(check, cache);
            if (!sampled) {
                sequence = record->range_sequence;
                sampled = 1;
            }
            struct range_writeback *item = record->range_head;
            /* Service order may differ from admission order. The snapshot
             * still covers every older overlapping request in this queue. */
            for (; item; item = item->next)
                if (item->sequence <= sequence && item->window.node == node &&
                    item->first <= last && item->window.last >= first)
                    break;
            if (item) {
                if (record->range_collect_until) {
                    record->range_collect_until = 0;
                    cache_wake(&record->work);
                }
                if (kernel_wait_prepare(&record->range_progress, 0, 0, &token))
                    __builtin_trap();
            } else {
                if (!record->writeback_active)
                    return;
                struct kernel_page_cache_entry *entry = dirty_at_or_after(node, first);
                unsigned inspected = 0;
                while (entry && entry->page_index <= last && !entry->writeback &&
                       inspected++ < BOAROS_PAGE_CACHE_WRITEBACK_PAGES)
                    entry = RB_NEXT(kernel_page_cache_dirty_tree, &kernel_vfs_node_dirty_pages(node)->tree, entry);
                if (!entry || entry->page_index > last)
                    return;
                if (!entry->writeback) {
                    first = entry->page_index;
                    continue;
                }
                inflight = entry;
                entry_borrow(inflight);
                if (kernel_wait_prepare(&entry->ready, 0, 0, &token))
                    __builtin_trap();
            }
        }
        wait_range_progress(&token);
        if (inflight) {
            CACHE_SCOPE(release, cache);
            first = inflight->page_index;
            entry_return(inflight);
        }
    }
}

static void advance_range_request(struct kernel_page_cache *cache,
    struct range_writeback *request, bool notify)
{
    struct kernel_page_cache_record *record = cache->record;
    CACHE_SCOPE(progress, cache);
    request->first = request->window.cursor;
    /* A completed prefix will publish this progress when it retires. */
    if (!notify) return;
    if (record->range_head != request) __builtin_trap();
    if (request->collect && request->first >= request->next_bypass_page &&
        !record->stopping && record->range_count == RANGE_WRITEBACK_SLOTS &&
        __atomic_load_n(&record->range_slots.registrations, __ATOMIC_ACQUIRE)) {
        /* A skipped file keeps the order of all its remaining requests.
         * Pay back each promoted slot with one head window before the next
         * promotion, so newly arriving work cannot repeatedly split a run. */
        struct kernel_vfs_node *skipped[RANGE_WRITEBACK_SLOTS];
        skipped[0] = request->window.node;
        struct kernel_vfs_instance *instance = request->window.node->instance;
        struct range_writeback **source = &request->next;
        struct range_writeback **destination = &record->range_head;
        unsigned skipped_count = 1, picked = 0;
        size_t pages = record->writeback_capacity;
        while (*source && pages && picked < SMALL_FILE_WRITEBACK_MAX) {
            struct range_writeback *next = *source;
            struct kernel_vfs_node *node = next->window.node;
            if (!next->collect || node->instance != instance) break;
            unsigned i = 0;
            while (i < skipped_count && skipped[i] != node) i++;
            uint64_t needed = next->window.last - next->window.cursor + 1;
            if (i < skipped_count || needed > pages) {
                if (i == skipped_count) skipped[skipped_count++] = node;
                source = &next->next;
                continue;
            }
            *source = next->next;
            if (!next->next) record->range_tail = source;
            next->next = request;
            *destination = next;
            destination = &next->next;
            pages -= needed;
            picked++;
        }
        if (picked) {
            record->range_head->promoted=true;
            request->next_bypass_page = request->first + picked * record->writeback_capacity;
        }
    }
    cache_wake(&record->range_progress);
}

static void retire_range_requests(struct kernel_page_cache *cache,
    struct range_writeback *first, struct range_writeback *last, unsigned count)
{
    struct kernel_page_cache_record *record = cache->record;
    {
        CACHE_SCOPE(complete, cache);
        if (record->range_head != first || record->range_count < count)
            __builtin_trap();
        record->range_head = last->next;
        if (!record->range_head) record->range_tail = &record->range_head;
        last->next = NULL;
        record->range_count -= count;
        cache_wake(&record->range_progress);
        if (__atomic_load_n(&record->range_slots.registrations, __ATOMIC_ACQUIRE))
            cache_wake(&record->range_slots);
    }
    while (first) {
        struct range_writeback *next = first->next;
        if (kernel_vfs_node_release(&first->window.node)) __builtin_trap();
        kernel_heap_release(cache->heap, first);
        first = next;
    }
}

static struct range_writeback *run_mapped_range_batch(struct kernel_page_cache *cache,
    struct range_writeback *first, unsigned *completed)
{
    struct kernel_vfs_node *node = first->window.node;
    if (!kernel_vfs_node_writeback_allowed(node)) return NULL;
    struct kernel_page_cache_record *record = cache->record;
    struct writeback_workspace *work = record->writeback_workspace;
    struct range_writeback *last = NULL;
    unsigned requests = 0;
    size_t pages = 0;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node, &io, 0);
    {
        CACHE_SCOPE(select, cache);
        /* Admit only complete requests from the head, retaining the exact
         * range boundaries. A page already selected by another request or
         * a page needing the journal ends this device batch. */
        for (struct range_writeback *item = first; item && item->window.node == node &&
            item->window.mapped_candidate && requests < BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
            item = item->next) {
            size_t selected = pages;
            struct kernel_page_cache_entry *entry = dirty_at_or_after(node, item->window.cursor);
            while (entry && entry->page_index <= item->window.last) {
                if (selected == record->writeback_capacity ||
                    (selected && work->selected[selected-1]->page_index >= entry->page_index) ||
                    !can_writeback_mapped(entry, item->window.end)) break;
                work->selected[selected++] = entry;
                entry = RB_NEXT(kernel_page_cache_dirty_tree,
                    &kernel_vfs_node_dirty_pages(node)->tree, entry);
            }
            if (entry && entry->page_index <= item->window.last) break;
            pages = selected;
            last = item;
            requests++;
        }
        if (requests < 2) return NULL;
        for (size_t i = 0; i < pages; i++) entry_borrow_indexed(work->selected[i]);
        if (pages) {
            COST_ADD(WRITEBACK_VISITS, pages);
            entry_borrows_add(record, pages);
            close_mapped_writers(record, work->selected, pages);
        }
    }
    int result = 0;
    if (pages) {
        result = submit_mapped_writeback(node, work->selected, work->spans, pages, false);
        {
            CACHE_SCOPE(complete, cache);
            finish_mapped_writeback(cache, work->selected, work->spans, pages, result,
                result == -KERNEL_EOPNOTSUPP, false);
        }
        if (!result) group_returned(record->group);
    }
    if (result == -KERNEL_EOPNOTSUPP) return NULL;
    *completed = requests;
    return last;
}

static int complete_range_batch(const struct kernel_vfs_data_range *ranges, unsigned count)
{
    struct kernel_vfs_instance *instance = ranges[0].node->instance;
    if (count < 2 || !instance->ops->complete_data_batch) return -KERNEL_EOPNOTSUPP;
    struct kernel_lock_guard guards[SMALL_FILE_WRITEBACK_MAX] = {0};
    unsigned order[SMALL_FILE_WRITEBACK_MAX];
    for (unsigned i = 0; i < count; i++) {
        unsigned j = i;
        while (j && ranges[order[j - 1]].node->io_lock.key > ranges[i].node->io_lock.key) {
            order[j] = order[j - 1];
            j--;
        }
        order[j] = i;
    }
    unsigned locked = 0;
    for (; locked < count; locked++)
        if (!kernel_vfs_node_try_read(ranges[order[locked]].node, &guards[locked])) break;
    int result = locked == count ? instance->ops->complete_data_batch(ranges, count) : -KERNEL_EOPNOTSUPP;
    while (locked) kernel_lock_release(&guards[--locked]);
    return result;
}

static bool writeback_range_window(struct range_writeback *request,
    struct kernel_vfs_data_range *range)
{
    struct foreground_writeback *window = &request->window;
    uint64_t first = window->cursor;
    writeback_window(window);
    if (window->result || window->mapped_candidate || window->cursor == first) return false;
    uint64_t end = window->cursor << BOAROS_PAGE_SHIFT;
    if (end > window->end) end = window->end;
    *range = (struct kernel_vfs_data_range){window->node, first << BOAROS_PAGE_SHIFT, end};
    return true;
}

static void report_range_window_error(struct range_writeback *request)
{
    /* Only failures before backend submission need a completion error here. */
    if (request->window.result == -KERNEL_ENOMEM || request->window.result == -KERNEL_EBUSY)
        kernel_vfs_record_writeback_error(request->window.node, request->window.result);
}

static bool run_queued_range_batch(struct kernel_page_cache *cache, struct range_writeback *first)
{
    struct kernel_vfs_instance *instance = first->window.node->instance;
    if (!first->collect || !instance->ops->complete_data_batch || instance->namespace_parallel)
        return false;
    struct range_writeback *items[SMALL_FILE_WRITEBACK_MAX];
    struct kernel_vfs_node *nodes[SMALL_FILE_WRITEBACK_MAX];
    struct kernel_vfs_data_range ranges[SMALL_FILE_WRITEBACK_MAX];
    struct range_writeback *owners[SMALL_FILE_WRITEBACK_MAX];
    unsigned count = 0;
    size_t pages = 0;
    {
        CACHE_SCOPE(select, cache);
        for (struct range_writeback *item = first; item && count < SMALL_FILE_WRITEBACK_MAX;
             item = item->next) {
            if (!item->collect || item->window.node->instance != instance) break;
            uint64_t windows = item->window.last - item->window.cursor + 1;
            if (windows > cache->record->writeback_capacity - pages) break;
            unsigned i = 0;
            while (i < count && nodes[i] != item->window.node) i++;
            if (i < count) break;
            nodes[count] = item->window.node;
            items[count++] = item;
            pages += windows;
        }
    }
    if (count < 2) return false;

    /* Cache acceptance and home data completion are distinct. Leave every
     * accepted request visible to matching range waiters until device I/O. */
    unsigned processed = 0, ready = 0;
    int data_result = -KERNEL_EOPNOTSUPP;
    if (instance->ops->writeback_files)
        processed = (unsigned)writeback_files(cache, nodes, items, count,
            cache->record->writeback_workspace, cache->record->writeback_capacity, NULL,
            &data_result);
    if (processed && data_result != -KERNEL_EOPNOTSUPP) {
        if (data_result)
            for (unsigned i = 0; i < processed; i++)
                kernel_vfs_record_writeback_error(nodes[i], data_result);
        retire_range_requests(cache, first, items[processed - 1], processed);
        return true;
    }
    while (ready < processed) {
        struct range_writeback *item = items[ready];
        struct foreground_writeback *window = &item->window;
        ranges[ready] = (struct kernel_vfs_data_range){window->node,
            window->cursor << BOAROS_PAGE_SHIFT, (window->last + 1) << BOAROS_PAGE_SHIFT};
        owners[ready++] = item;
        window->done = 1;
    }
    /* An accepted transaction can leave the next file on the ordinary
     * path. Finish the accepted prefix first and return its queue slots. */
    if (processed) count = processed;
    while (processed < count) {
        struct range_writeback *item = items[processed++];
        if (writeback_range_window(item, &ranges[ready])) owners[ready++] = item;
        report_range_window_error(item);
        if (!item->window.done) break;
    }
    if (ready) {
        int batch_result = complete_range_batch(ranges, ready);
        for (unsigned i = 0; i < ready; i++) {
            struct kernel_vfs_data_range *range = &ranges[i];
            int result = batch_result;
            if (result == -KERNEL_EOPNOTSUPP)
                result = kernel_vfs_node_complete_data_range(range->node, range->start, range->end);
            else if (result) kernel_vfs_record_writeback_error(range->node, result);
            if (result) {
                owners[i]->window.result = result;
                owners[i]->window.done = 1;
            }
        }
    }
    struct range_writeback *last = items[processed - 1];
    if (!last->window.done) advance_range_request(cache, last, --processed == 0);
    if (processed) retire_range_requests(cache, first, items[processed - 1], processed);
    return true;
}

static void run_range_writeback(struct kernel_page_cache *cache,
    struct range_writeback *request, int stopping, bool batch)
{
    if (!stopping) {
        struct kernel_io_context *io = kernel_io_context_current();
        unsigned previous = io->background_reclaim;
        io->background_reclaim = 1;
        if (batch) {
            unsigned completed = 0;
            struct range_writeback *last = run_mapped_range_batch(cache, request, &completed);
            if (last) {
                io->background_reclaim = previous;
                retire_range_requests(cache, request, last, completed);
                return;
            }
        }
        if (run_queued_range_batch(cache, request)) {
            io->background_reclaim = previous;
            return;
        }
        struct kernel_vfs_data_range range;
        struct foreground_writeback *window = &request->window;
        struct kernel_vfs_instance *instance = window->node->instance;
        bool defer = request->collect && !instance->namespace_parallel &&
            instance->ops->complete_data_detached && instance->ops->writeback_size &&
            window->last - window->cursor >= BOAROS_PAGE_CACHE_WRITEBACK_PAGES &&
            (window->cursor << BOAROS_PAGE_SHIFT) >= instance->ops->writeback_size(window->node);
        if (defer) window->mapped_candidate = false;
        bool previous_defer = io->defer_range_data;
        io->defer_range_data = defer;
        bool complete = writeback_range_window(request, &range);
        io->defer_range_data = previous_defer;
        if (complete) {
            int result = defer ? instance->ops->complete_data_detached(range.node, range.start, range.end) :
                -KERNEL_EOPNOTSUPP;
            if (result == -KERNEL_EOPNOTSUPP)
                result = kernel_vfs_node_complete_data_range(range.node, range.start, range.end);
            else if (result)
                kernel_vfs_record_writeback_error(range.node, result);
            if (result) {
                window->result = result;
                window->done = 1;
            }
        }
        io->background_reclaim = previous;
    } else {
        request->window.result = -KERNEL_EIO;
        request->window.done = 1;
    }
    if (!request->window.done) {
        advance_range_request(cache, request, true);
        return;
    }
    /* Backend failures already have a publication in kernel_vfs_node_writeback.
     * Failures before a submission still need a completion for a later wait. */
    if (stopping || request->window.result == -KERNEL_ENOMEM ||
        request->window.result == -KERNEL_EBUSY)
        kernel_vfs_record_writeback_error(request->window.node, request->window.result);
    retire_range_requests(cache, request, request, 1);
}

int kernel_page_cache_pin_dirty_nodes(struct kernel_page_cache *cache,
    const struct kernel_vfs_instance *instance, struct kernel_vfs_node **nodes,
    size_t capacity, size_t *count, size_t *required)
{
    if (!cache_live(cache)) return -KERNEL_EINVAL;
    CACHE_SCOPE(guard, cache);
    for (struct kernel_page_cache_dirty *dirty = cache->record->dirty_head;
         dirty; dirty = dirty->queue_next) {
        /* A queued inode owns at least one dirty entry and that entry pins
         * the inode. An in-flight write stays dirty through backend acceptance. */
        struct kernel_vfs_node *node = RB_MIN(kernel_page_cache_dirty_tree, &dirty->tree)->node;
        if (node->instance != instance) continue;
        (*required)++;
        if (*count == capacity) continue;
        int result = kernel_vfs_node_acquire(node);
        if (result) return result;
        nodes[(*count)++] = node;
    }
    return *required > capacity;
}

int kernel_page_cache_resize_prepare(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    uint64_t old_size,uint64_t target,struct kernel_page_cache_resize *token)
{
    if (!token || token->entry || !cache_live(cache)) return -KERNEL_EINVAL;
    uint64_t boundary=old_size<target?old_size:target;
    if (old_size==target || !(boundary&BOAROS_PAGE_MASK)) return 0;
    if (kernel_lock_held(&node->io_lock,0) || kernel_cpu_current()->raw_locks) __builtin_trap();
    struct kernel_page_cache_entry *entry;
    {
        CACHE_SCOPE(guard,cache);
        CACHE_INDEX_SCOPE(index,node);
        entry=index_find(node,boundary>>BOAROS_PAGE_SHIFT);
        if (!entry) return 0;
        entry_borrow(entry);
    }
    for (struct kernel_page_cache_write_borrow *b=kernel_io_context_current()->cache_writes;b;b=b->next)
        if (b->entry==entry) { CACHE_SCOPE(guard,cache); entry_return(entry); return -KERNEL_EBUSY; }
    struct kernel_page_cache_alias *aliases=NULL;
    for (;;) {
        struct kernel_wait_token wait={0};
        int park;
        {
            CACHE_SCOPE(guard,cache);
            {
                CACHE_INDEX_SCOPE(index,node);
                if (!entry->writeback && !read_pending(entry_load_status(entry)) &&
                    !(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED))) {
                    __atomic_fetch_or(&entry->writes,CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED,__ATOMIC_ACQ_REL);
                    aliases=entry->aliases;alias_borrow(aliases);break;
                }
            }
            if (kernel_io_context_current()->user_pins) {
                entry_return(entry);return -KERNEL_EBUSY;
            }
            if (kernel_wait_prepare(&entry->ready,0,0,&wait)) __builtin_trap();
            park = entry->writeback || read_pending(entry_load_status(entry)) ||
                (__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED));
        }
        enum kernel_wait_wake_reason reason;
        if (park && kernel_wait_park(&wait,&reason)) __builtin_trap();
        if (kernel_wait_finish(&wait)) __builtin_trap();
    }
    int result=rearm_aliases(entry,aliases);
    if (result) {
        CACHE_SCOPE(guard,cache);
        __atomic_fetch_and(&entry->writes,~(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED),__ATOMIC_RELEASE);
        entry_return(entry); cache_wake(&entry->ready); return result;
    }
    for (;;) {
        struct kernel_wait_token wait={0};
        {
            CACHE_SCOPE(guard,cache);
            if (!(__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)&UINT32_MAX)) break;
            if (kernel_io_context_current()->user_pins) {
                __atomic_fetch_and(&entry->writes,~(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED),__ATOMIC_RELEASE);
                entry_return(entry);cache_wake(&entry->ready);return -KERNEL_EBUSY;
            }
            if (kernel_wait_prepare(&entry->ready,0,0,&wait)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&wait,&reason) || kernel_wait_finish(&wait)) __builtin_trap();
    }
    token->entry=entry; token->old_size=old_size;
    return 0;
}
static void resize_apply(struct kernel_page_cache_resize *token,uint64_t actual)
{
    if (!token || !token->entry) return;
    struct kernel_page_cache_entry *entry=token->entry;
    struct kernel_page_cache *cache=entry->cache;
    uint64_t boundary=token->old_size<actual?token->old_size:actual;
    if (actual!=token->old_size && entry->page_index==(boundary>>BOAROS_PAGE_SHIFT)) {
        size_t begin=boundary&BOAROS_PAGE_MASK;
        size_t end=actual<token->old_size?BOAROS_PAGE_SIZE:
            actual-boundary<BOAROS_PAGE_SIZE-begin?begin+(size_t)(actual-boundary):BOAROS_PAGE_SIZE;
        memset(entry->data+begin,0,end-begin);
        CACHE_SCOPE(guard,cache);
        CACHE_INDEX_SCOPE(index,entry->node);
        if (actual<token->old_size && entry->dirty_end>begin) entry->dirty_end=begin;
        if (entry->dirty_end && entry->dirty_begin>=entry->dirty_end) dirty_clear(entry);
        entry->generation++;
    }
}
void kernel_page_cache_resize_finish(struct kernel_page_cache_resize *token,uint64_t actual)
{
    if (!token || !token->entry) return;
    resize_apply(token,actual);
    struct kernel_page_cache_entry *entry=token->entry;
    struct kernel_page_cache *cache=entry->cache;
    {
        CACHE_SCOPE(guard,cache);
        if (entry->retry_blocked) { entry->retry_blocked=0; cache->record->requested=1; cache_wake(&cache->record->work); }
        if (__atomic_exchange_n(&entry->writes,0,__ATOMIC_RELEASE)!=(CACHE_WRITES_CLOSED | CACHE_ENTRY_CLOSED)) __builtin_trap();
        entry_return(entry); cache_wake(&entry->ready);
    }
    *token=(struct kernel_page_cache_resize){0};
}





/* The inode writer excludes new writes and writeback capture. Hold cache
 * metadata until the caller has compared node references with cache and
 * timestamp owners. Even clean pages cannot be evicted during this check. */
unsigned kernel_page_cache_unlink_pins(struct kernel_vfs_node *node, struct kernel_lock_guard *guard)
{
    kernel_mutex_lock(&node->instance->page_cache->record->metadata,guard);
    CACHE_INDEX_SCOPE(index,node);
    unsigned count = 0;
    struct kernel_page_cache_entry *entry;
    RB_FOREACH(entry,kernel_page_cache_tree,&node->cache_pages) {
        if (count == BOAROS_PAGE_CACHE_WRITEBACK_PAGES ||
            entry->writeback || entry_users(entry) || entry->aliases || entry_loading(entry) ||
            __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)) return 0;
        count++;
    }
    return count;
}

/* Every entry in the private batch owns one page reference. The caller
 * has an independent file or dentry pin, so releasing these cache pins
 * cannot close the backend. */
static __attribute__((noinline)) void release_detached_pages(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, void **retired,unsigned count)
{
    enum { reference_batch=PHYSICAL_PAGE_REFERENCE_BATCH_MAX };
    for (unsigned start=0;start<count;start+=reference_batch) {
        uint64_t pages[reference_batch];
        unsigned limit=count-start;
        if (limit>reference_batch) limit=reference_batch;
        for (unsigned i=0;i<limit;i++) {
            const struct kernel_page_cache_entry *entry=retired[start+i];
            pages[i]=entry->physical_address;
        }
        physical_page_release_batch(cache->allocator,pages,limit);
        kernel_heap_release_small_batch(cache->heap,retired+start,limit);
    }
    kernel_vfs_node_release_pinned_refs(node,count);
}

void kernel_page_cache_detach(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t size,struct kernel_page_cache_disposal *batch)
{
    if (cache_live(cache)) readahead_cancel_node(cache, node);
    uint64_t cancelled = 0;
    unsigned count=0;
    batch->node=node;
    {
        CACHE_SCOPE(guard,cache);
        uint64_t first=(size>>BOAROS_PAGE_SHIFT)+!!(size&BOAROS_PAGE_MASK);
        shadow_forget_range(cache->record, node, size >> BOAROS_PAGE_SHIFT, UINT64_MAX);
        struct kernel_page_cache_entry *entry=index_at_or_after(node,first);
        while (entry) {
            struct kernel_page_cache_entry *next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
            /* The old writeback borrower observes retirement before capture. */
            if (entry->dirty_indexed) cancelled += BOAROS_PAGE_SIZE;
            remove_entry(cache,entry);
            if (kernel_wait_queue_registrations(&entry->ready)) cache_wake(&entry->ready);
            if (count<PHYSICAL_PAGE_REFERENCE_BATCH_MAX &&
                entry->page_references_owned==1 && entry_cleanup_ready(entry)) {
                cache->record->cleanup_entries=entry->cleanup_next;
                batch->entries[count++]=entry;
            }
            entry=next;
        }
        batch->drain=cache->record->cleanup_entries!=NULL;
    }
    batch->count=count;
    if (cancelled) kernel_task_account_cancelled_write(cancelled);
}

void kernel_page_cache_dispose(struct kernel_page_cache_disposal *batch)
{
    struct kernel_page_cache *cache=batch->node->instance->page_cache;
    if (batch->count) release_detached_pages(cache,batch->node,batch->entries,batch->count);
    if (batch->drain) {
        uint64_t released=0;
        (void)drain_entries(cache,&released);
    }
}

void kernel_page_cache_truncate(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t size)
{
    struct kernel_page_cache_disposal batch;
    kernel_page_cache_detach(cache,node,size,&batch);
    kernel_page_cache_dispose(&batch);
}

void kernel_page_cache_invalidate_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end)
{
    if (!cache_live(cache) || start >= end || !kernel_lock_held(&node->io_lock,1)) __builtin_trap();
    readahead_cancel_node(cache,node);
    uint64_t first = start >> BOAROS_PAGE_SHIFT, last = (end - 1) >> BOAROS_PAGE_SHIFT;
    {
        CACHE_SCOPE(guard,cache);
        shadow_forget_range(cache->record, node, first, last);
        struct kernel_page_cache_entry *entry=index_at_or_after(node,first);
        while (entry && entry->page_index<=last) {
            struct kernel_page_cache_entry *next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
            if (entry->dirty_indexed) __builtin_trap();
            remove_entry(cache,entry);cache_wake(&entry->ready);
            entry=next;
        }
    }
    uint64_t released = 0;
    (void)drain_entries(cache,&released);
}

/* After unlink, new lookups cannot claim the page or its control block. */
static int clean_page_idle(const struct kernel_page_cache_entry *entry)
{
    return !entry_retired(entry) && !entry->dirty_indexed && !entry_loading(entry) &&
        !entry->writeback && !entry_users(entry) &&
        !__atomic_load_n(&entry->aliases,__ATOMIC_ACQUIRE) && !entry_range_writer(entry) &&
        !__atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE);
}

/* Unlink transferred sole custody of the entries to this batch. Return the
 * pages and headers without a second pass through the shared retired list.
 * A last inode reference can require backend work; hand that one to cleanup. */
static void release_reclaimed_pages(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries,unsigned count)
{
    uint64_t pages[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
    void *headers[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
    for (unsigned i=0;i<count;i++) {
        if (entries[i]->page_references_owned!=1) __builtin_trap();
        pages[i]=entries[i]->physical_address;
    }
    physical_page_release_batch(cache->allocator,pages,count);
    unsigned released=0;
    struct kernel_page_cache_entry *retired=NULL;
    for (unsigned first=0;first<count;) {
        struct kernel_vfs_node *node=entries[first]->node;
        unsigned end=first+1;
        while (end<count && entries[end]->node==node) end++;
        unsigned refs=kernel_vfs_node_release_nonfinal_refs(node,end-first);
        for (unsigned i=first;i<first+refs;i++) headers[released++]=entries[i];
        if (refs<end-first) {
            struct kernel_page_cache_entry *entry=entries[end-1];
            entry->physical_address=0;
            entry->data=NULL;
            entry->page_references_owned=0;
            entry->cleanup_next=retired;
            retired=entry;
        }
        first=end;
    }
    kernel_heap_release_small_batch(cache->heap,headers,released);
    if (retired) {
        CACHE_SCOPE(guard,cache);
        while (retired) {
            struct kernel_page_cache_entry *entry=retired;
            retired=entry->cleanup_next;
            entry->cleanup_next=cache->record->cleanup_entries;
            cache->record->cleanup_entries=entry;
        }
    }
    entry_borrows_sub(cache->record,count);
}
void kernel_page_cache_dontneed(struct kernel_page_cache *cache,struct kernel_vfs_node *node,
    uint64_t first,uint64_t last)
{
    if (!cache_live(cache) || !node || first>last) return;
    enum {
        reference_batch = PHYSICAL_PAGE_REFERENCE_BATCH_MAX,
        retire_window = BOAROS_MAX_CPUS == 1 ? reference_batch : 4 * reference_batch,
    };
    uint64_t cursor=first,released=0;
    for (;;) {
        void *retired[retire_window];
        unsigned count=0;
        bool done=false;
        {
            KERNEL_LOCK_SCOPE(guard);
            KERNEL_LOCK_SCOPE(inode);
#if BOAROS_MAX_CPUS > 1
            /* An inode without a mapping epoch has no detached reader.
             * Its I/O writer excludes all cache tree users that rely on
             * that qualification. Unmapped, independent files can then
             * detach their pages without holding cache metadata. */
            if (!__atomic_load_n(&node->mapping_state,__ATOMIC_ACQUIRE) &&
                kernel_rwlock_try_write(&node->io_lock,&inode) && node->mapping_state)
                kernel_lock_release(&inode);
#endif
            if (!inode.lock) kernel_mutex_lock(&cache->record->metadata,&guard);
            for (unsigned start=0;start<retire_window && !done;start+=reference_batch) {
                struct kernel_page_cache_entry *candidates[reference_batch];
                uint64_t pages[reference_batch];
                unsigned scanned=0,selected=0;
                {
                    CACHE_INDEX_SCOPE(index,node);
                    struct kernel_page_cache_entry *entry=index_at_or_after(node,cursor);
                    while (entry && entry->page_index<=last && scanned++<reference_batch) {
                        struct kernel_page_cache_entry *next=RB_NEXT(kernel_page_cache_tree,&node->cache_pages,entry);
                        cursor=entry->page_index+1;
                        if (clean_page_idle(entry)) {
                            pages[selected]=entry->physical_address;
                            candidates[selected++]=entry;
                        }
                        entry=next;
                    }
                    done=!entry || entry->page_index>last;
                    /* The index excludes new borrowers until the sole-owner
                     * pages have been removed. Check references in one batch. */
                    unsigned mask=physical_page_owned_exclusive_mask(cache->allocator,pages,selected);
                    for (;mask;mask&=mask-1) {
                        struct kernel_page_cache_entry *entry=candidates[kernel_first_set_u64(mask)];
                        if (entry->page_references_owned!=1) __builtin_trap();
                        retire_index_entry(entry);
                        retired[count++]=entry;
                    }
                }
            }
            if (inode.lock) {
                kernel_lock_release(&inode);
                if (count) kernel_mutex_lock(&cache->record->metadata,&guard);
            }
            for (unsigned i=0;i<count;i++) unpublish_retired_entry(cache,retired[i]);
        }
        if (count) {
            release_detached_pages(cache,node,retired,count);
            released+=count;
        }
        if (done) break;
    }
    { CACHE_SCOPE(guard,cache);
      cache->record->statistics.pages_reclaimed+=released;
      if (cache->record->started && cache->record->cleanup_entries) {
          cache->record->requested=1;cache_wake(&cache->record->work);
      }
    }
    if (!remote_cache_client()) { uint64_t extra=0;(void)drain_entries(cache,&extra); }
}

static uint64_t reclaim_clean_pages(struct kernel_page_cache *cache,uint64_t target_pages,
    int second_chance,struct kernel_cgroup *scope,int fallback)
{
    struct kernel_page_cache_record *r=cache->record;
    struct kernel_memory_scan scan={.root=scope,.target=target_pages,.fallback=fallback,.type=CG_MEM_CACHE};
    int controlled=scope || (second_chance && kernel_memory_control_active());
    uint64_t released=0,scanned=0,limit;
#if BOAROS_MAX_CPUS > 1
    const unsigned window_limit = 32;
    /* Only a page postponed by second chance needs a second pass. */
    uint64_t first_pass;
    bool postponed=false;
#else
    const unsigned window_limit = READ_INDEX_BATCH;
#endif
    {
        CACHE_READ_SCOPE(guard, cache, true);
        r->statistics.reclaim_calls++;
        limit=r->statistics.current_pages-r->dirty_pages;
#if BOAROS_MAX_CPUS > 1
        /* A referenced page gets one chance; if all pages were used, reclaim
         * may still complete a full round on the next pass. */
        first_pass=limit;
        if (second_chance) limit*=2;
#endif
    }
    while (scanned<limit && released<target_pages) {
        struct kernel_page_cache_entry *retired[PHYSICAL_PAGE_REFERENCE_BATCH_MAX];
        unsigned selected=0;
        {
            CACHE_READ_SCOPE(guard, cache, true);
            if (!r->reclaim_cursor) {
                /* Dirty pages join the clean LRU only after writeback.
                 * Include them in the same protection snapshot. */
                if (!r->sweep_dirty) r->protection.id=0;
                r->sweep_dirty=false;
                r->reclaim_cursor=r->lru_tail;
            }
            if (controlled && r->dirty_pages) r->sweep_dirty=true;
            unsigned window=0;
            struct kernel_cgroup *last=NULL;
            uint64_t allowance=0;
            while (r->reclaim_cursor && released+selected<target_pages && scanned<limit &&
                   window<window_limit && selected<PHYSICAL_PAGE_REFERENCE_BATCH_MAX) {
                struct kernel_vfs_node *node=r->reclaim_cursor->node;
                uint64_t addresses[PHYSICAL_PAGE_BASE_BATCH];
                struct kernel_page_cache_entry *candidates[PHYSICAL_PAGE_BASE_BATCH];
                unsigned count=0,first=selected;
                unsigned visits=window_limit-window;
                if (visits>limit-scanned) visits=(unsigned)(limit-scanned);
                if (visits>PHYSICAL_PAGE_BASE_BATCH) visits=PHYSICAL_PAGE_BASE_BATCH;
                unsigned capacity=PHYSICAL_PAGE_REFERENCE_BATCH_MAX-selected;
                if (capacity>target_pages-released-selected) capacity=(unsigned)(target_pages-released-selected);
                {
                    CACHE_INDEX_SCOPE(index,node);
                    for (unsigned i=0;i<visits && count<capacity;i++) {
                        struct kernel_page_cache_entry *entry=r->reclaim_cursor;
                        if (!entry || entry->node!=node) break;
                        r->reclaim_cursor=entry->lru_previous;
                        scanned++;window++;
                        if (!clean_page_idle(entry)) continue;
                        addresses[count]=entry->physical_address;
                        candidates[count++]=entry;
                    }
                    /* As in DONTNEED, the cache index excludes new borrowers
                     * until retirement. Sample the owned base pages in one pass. */
                    unsigned mask=physical_page_owned_exclusive_mask(cache->allocator,addresses,count);
                    for (unsigned i=0;mask;i++,mask>>=1) {
                        if (!(mask&1U)) continue;
                        struct kernel_page_cache_entry *entry=candidates[i];
#if BOAROS_MAX_CPUS > 1
                        if (second_chance && __atomic_exchange_n(&entry->accessed,0,__ATOMIC_RELAXED)) {
                            postponed=true;
                            continue;
                        }
#endif
                        if (controlled) {
                            struct kernel_cgroup *owner=physical_page_charge_owner(cache->allocator,entry->physical_address);
                            if (!owner && scope) continue;
                            if (owner && last!=owner) {
                                last=owner;
                                allowance=kernel_cgroup_reclaim_budget(owner,&r->protection,&scan);
                                allowance=allowance>selected?allowance-selected:0;
                            }
                            if (owner) {
                                if (!allowance) continue;
                                --allowance;
                            }
                        }
                        retire_index_entry(entry);
                        retired[selected++]=entry;
                    }
                }
                for (unsigned i=first;i<selected;i++) {
                    struct kernel_page_cache_entry *entry=retired[i];
                    unpublish_retired_entry(cache,entry);
                    if (second_chance) shadow_record_reclaim(r,entry->node,entry->page_index);
                }
            }
            if (!window) break;
            if (selected) entry_borrows_add(r,selected);
#if BOAROS_MAX_CPUS > 1
            if (scanned>=first_pass && !postponed) limit=scanned;
#endif
        }
        if (selected) {
            release_reclaimed_pages(cache,retired,selected);
            released+=selected;
        }
    }
    { CACHE_READ_SCOPE(guard, cache, true);
      cache->record->statistics.pages_reclaimed+=released;
      if (cache->record->started && cache->record->cleanup_entries) {
          cache->record->requested=1;cache_wake(&cache->record->work);
      }
    }
    if (!remote_cache_client() && !kernel_lock_held(&cache->record->group->walk.lock,1)) { uint64_t extra=0;(void)drain_entries(cache,&extra); }
    return released;
}

static void wait_pressure_round(struct page_cache_group *,uint64_t,uint64_t,int);

/* Ask the owning workers to launder dirty cache pages before falling back
 * to memory.low. Never sleep behind a filesystem lock needed by a worker. */
static void reclaim_writeback(struct page_cache_group *g,struct kernel_cgroup *scope)
{
    struct kernel_io_context *io=kernel_io_context_current();
    if(io->background_reclaim || io->backend_depth || io->cache_writes ||
       io->user_pins || !kernel_scheduler_can_sleep())return;
    for(struct kernel_lock_guard *held=io->locks;held;held=held->previous)
        if(held->lock->rank>=40)return;
    uint64_t round;
    {
        KERNEL_LOCK_SCOPE(walk);
        kernel_mutex_lock(&g->walk,&walk);
        for(struct kernel_page_cache_record *r=g->head;r;r=r->next) {
            CACHE_SCOPE(cache_guard,r->owner);
            r->reclaim_writeback=false;
            for(struct kernel_page_cache_dirty *d=r->dirty_head;d;d=d->queue_next) {
                flush_staged_dirty(d);
                struct kernel_page_cache_entry *e;
                RB_FOREACH(e,kernel_page_cache_dirty_tree,&d->tree) {
                    struct kernel_cgroup *owner=physical_page_charge_owner(g->allocator,e->physical_address);
                    if(kernel_cgroup_memory_contains(scope,owner)) {
                        r->reclaim_writeback=true;
                        break;
                    }
                }
                if(r->reclaim_writeback)break;
            }
        }
        KERNEL_RAW_SCOPE(guard,&g->metadata);
        if(!g->pending && !++g->round)__builtin_trap();
        round=g->round;
        for(struct kernel_page_cache_record *r=g->head;r;r=r->next) {
            if(!r->reclaim_writeback || !r->started || r->stopping)continue;
            if(!r->wait_round) {r->wait_round=round;g->pending++;}
            __atomic_store_n(&r->force_writeback,1,__ATOMIC_RELEASE);
            r->requested=1;cache_wake(&r->work);
        }
    }
    wait_pressure_round(g,round,0,1);
}

uint64_t kernel_page_cache_reclaim_group(struct physical_page_allocator *allocator,
    struct kernel_cgroup *scope,uint64_t target)
{
    struct kernel_io_context *io=kernel_io_context_current();
    if (kernel_cpu_current()->raw_locks || kernel_cpu_current()->preempt_depth ||
        io->reclaim_depth || (io->locks && io->locks->lock->rank>=41))return 0;
    struct page_cache_group *group;
    {
        KERNEL_RAW_SCOPE(binding,&allocator->lock);
        if (allocator->reclaim_hooks.reclaim!=group_reclaim)return 0;
        group=allocator->reclaim_hooks.context;
        group_retain(group);
    }
    uint64_t freed=0;
    io->reclaim_depth++;
    for(int pass=0;pass<3 && !freed;pass++) {
        if(pass==1) {
            if(!kernel_cgroup_has_dirty(scope))continue;
            reclaim_writeback(group,scope);
        }
        KERNEL_LOCK_SCOPE(walk);
        kernel_mutex_lock(&group->walk,&walk);
        for(struct kernel_page_cache_record *r=group->head;r && freed<target;r=r->next)
            freed+=reclaim_clean_pages(r->owner,target-freed,1,scope,pass==2);
    }
    io->reclaim_depth--;
    group_put(group);
    return freed;
}

uint64_t kernel_page_cache_reclaim(struct kernel_page_cache *cache,uint64_t target_pages)
{
    if (!cache_live(cache) || !target_pages) return 0;
    uint64_t released=version_pool_reclaim(cache->record->versions,target_pages);
    if (released>=target_pages) return released;
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    if (held && held->lock->rank>=cache->record->metadata.lock.rank) return released;
    released+=reclaim_clean_pages(cache,target_pages-released,1,NULL,0);
    if (released<target_pages)
        released+=kernel_vfs_reclaim_clean(cache->allocator,target_pages-released);
    return released;
}

void kernel_page_cache_drop_clean(struct kernel_page_cache *cache)
{
    if (cache_live(cache)) (void)reclaim_clean_pages(cache,UINT64_MAX,0,NULL,0);
}

static uint64_t cache_low_watermark(const struct physical_page_allocator *allocator)
{
    uint64_t low=physical_page_total(allocator)/50;
    return low?low:1;
}

/* Group publishers hold the group lock. On one CPU the worker can consume
 * this request only after the publisher restores interrupts. */
static inline void request_background_writeback(struct kernel_page_cache_record *record)
{
#if BOAROS_MAX_CPUS == 1
    if (record->requested) return;
#endif
    record->requested=1;
    cache_wake(&record->work);
}

static void group_notify_available(struct page_cache_group *g,uint64_t available)
{
    uint64_t dirty=group_dirty(g);
    /* All started members use this physical low watermark. A clean group
     * above it cannot request work in either loop. A concurrent new dirty
     * publisher sends its own notification after publishing the counters. */
    if (!dirty && available>cache_low_watermark(g->allocator)) return;
    KERNEL_RAW_SCOPE(guard,&g->metadata);
    for (struct kernel_page_cache_record *r=g->head;r;r=r->next) {
        if (!r->started || r->stopping || (available>r->low && (g->domains || dirty<background_limit(r->dirty_high)))) continue;
        request_background_writeback(r);
    }
    for (struct kernel_writeback_domain *domain=g->domains;domain;domain=domain->next) {
        if (!__atomic_load_n(&domain->dirty_bytes,__ATOMIC_RELAXED) ||
            domain_bytes(domain)<background_limit(domain_limit(domain,0))) continue;
        for (struct kernel_writeback_owner *owner=domain->members;owner;owner=owner->next) {
            struct kernel_page_cache_record *r=owner->cache->record;
            if (!r->started || r->stopping) continue;
            request_background_writeback(r);
        }
    }
}

static void group_notify(void *context)
{
    struct page_cache_group *g=context;
    if (kernel_io_context_current()->background_reclaim) return;
    group_notify_available(g,physical_page_available(g->allocator));
}

static void group_allocation_notify(void *context, uint64_t available)
{
    if (!kernel_io_context_current()->background_reclaim)
        group_notify_available(context, available);
}

static int group_allocation_needs_notify(void *context, uint64_t available)
{
    struct page_cache_group *group = context;
    return available <= cache_low_watermark(group->allocator) || group_dirty(group);
}

void kernel_page_cache_notify_dirty_node(struct kernel_page_cache *cache,struct kernel_vfs_node *node)
{
    if (kernel_io_context_current()->background_reclaim) return;
    struct kernel_page_cache_record *r=cache->record;
    struct page_cache_group *g=r->group;
    struct kernel_writeback_domain *domain=node->instance->writeback.domain;
    uint64_t available=physical_page_available(g->allocator);
    if (!domain || !r->started || available<=r->low) {
        group_notify_available(g,available);
        return;
    }
    /* 文件引用保活所属domain。此次标脏只增加该后备域；正常水位无需
     * 取得全组锁或遍历无关挂载。低内存仍由全组共同推进。 */
    if (!__atomic_load_n(&domain->dirty_bytes,__ATOMIC_RELAXED) ||
        domain_bytes(domain)<background_limit(domain_limit(domain,0))) return;
    KERNEL_RAW_SCOPE(guard,&g->metadata);
    for (struct kernel_writeback_owner *owner=domain->members;owner;owner=owner->next) {
        struct kernel_page_cache_record *member=owner->cache->record;
        if (!member->started || member->stopping) continue;
        request_background_writeback(member);
    }
}

void kernel_page_cache_notify_pressure(struct kernel_page_cache *cache)
{
    if (cache_live(cache) && cache->record->group) group_notify(cache->record->group);
}
enum kernel_page_cache_status kernel_page_cache_request_writeback(struct kernel_page_cache *cache)
{
    kernel_assert_service_context();
    if (!cache_live(cache)) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    CACHE_SCOPE(guard,cache);
    if (!cache->record->started || cache->record->stopping) return KERNEL_PAGE_CACHE_STATUS_STATE;
    cache->record->requested=1;
    __atomic_store_n(&cache->record->force_writeback,1,__ATOMIC_RELEASE);
    cache_wake(&cache->record->work);
    return KERNEL_PAGE_CACHE_STATUS_OK;
}

static void pressure_wait(void *context)
{
    struct page_cache_group *g=context;
    struct kernel_io_context *io=kernel_io_context_current();
    if (io->locks || io->allocation_depth || io->backend_depth || io->reclaim_depth ||
        io->background_reclaim || !kernel_scheduler_can_sleep() || arch_external_interrupt_active()) return;
    uint64_t round,progressed;
    {
        KERNEL_RAW_SCOPE(guard,&g->metadata);
        progressed=g->progressed;
        if (!g->pending) {
            if (!++g->round) __builtin_trap();
            for (struct kernel_page_cache_record *r=g->head;r;r=r->next) {
                if (!r->started || r->stopping) continue;
                r->wait_round=g->round;g->pending++;r->requested=1;cache_wake(&r->work);
            }
        }
        round=g->round;
    }
    wait_pressure_round(g,round,progressed,0);
}

static void wait_pressure_round(struct page_cache_group *g,uint64_t round,uint64_t progressed,int all)
{
    for (;;) {
        struct kernel_wait_token token={0};
        {
            KERNEL_RAW_SCOPE(guard,&g->metadata);
            if (!g->pending || round!=g->round || (!all && progressed!=g->progressed)) break;
            if (kernel_wait_prepare(&g->progress,0,0,&token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
}

static int writeback_resident_pages(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **entries, size_t count, struct file_write_span *spans)
{
    struct kernel_vfs_node *node = entries[0]->node;
    const struct kernel_vfs_backend *ops = node->instance->ops;
    if (!ops->writeback_mapped || !ops->wait_writeback || !kernel_vfs_node_writeback_allowed(node))
        return -KERNEL_EOPNOTSUPP;
    for (;;) {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node, &io, 0);
        {
            CACHE_SCOPE(select, cache);
            uint64_t end = kernel_vfs_node_size(node);
            for (size_t i = 0; i < count; i++)
                if (entry_retired(entries[i]) || !entries[i]->dirty_indexed ||
                    !can_writeback_mapped(entries[i], end))
                    return -KERNEL_EOPNOTSUPP;
            /* The cache entries stay borrowed and their write gates closed
             * until the device stops reading. The inode guards the mapping. */
            close_mapped_writers(cache->record, entries, count);
        }
        int result = submit_mapped_writeback(node, entries, spans, count, true);
        {
            CACHE_SCOPE(complete, cache);
            finish_mapped_writeback(cache, entries, spans, count, result,
                result == -KERNEL_EOPNOTSUPP || result == -KERNEL_EAGAIN, true);
        }
        kernel_lock_release(&io);
        if (!result) group_returned(cache->record->group);
        if (result != -KERNEL_EAGAIN) return result;
        struct file_writeback_wait wait = {.device_phase = true};
        result = ops->wait_writeback(node->instance, &wait);
        if (result) {
            kernel_vfs_record_writeback_error(node, result);
            return result;
        }
    }
}

static void write_dirty_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_entry **batch,size_t count,struct writeback_workspace *workspace)
{
    struct kernel_page_cache_record *r=cache->record;
    size_t used=count;
    int result=writeback_resident_pages(cache,batch,count,workspace->spans);
    if (result == -KERNEL_EOPNOTSUPP) {
        size_t capacity=r->writeback_capacity<BOAROS_PAGE_CACHE_WRITEBACK_PAGES ?
            r->writeback_capacity : BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
        result=0;
        used=0;
        while (used<count && !result) {
            size_t remaining=count-used, completed;
            size_t chunk=remaining<capacity ? remaining : capacity;
            result=writeback_run(cache,batch+used,chunk,UINT64_MAX,&completed,workspace,1);
            used+=completed;
        }
    }
    {
        CACHE_SCOPE(guard,cache);
        if (!result) r->statistics.worker_written+=used;
        else if (result!=-KERNEL_EBUSY && result!=-KERNEL_ENOMEM) r->statistics.worker_failed+=used;
#if BOAROS_MAX_CPUS > 1
        dirty_batch_return(r,batch[0]->node,result);
#endif
        for (size_t i=0;i<count;i++) entry_return(batch[i]);
    }
    reclaim_window_memory(cache);
}

/* The main worker accounts for both writebacks and wakes pressure waiters
 * only after every batch in this round has returned its entry loans. */
static void complete_writeback_round(struct kernel_page_cache *cache,uint64_t before)
{
    struct kernel_page_cache_record *r=cache->record;
    if (!r->dirty_pages) __atomic_store_n(&r->force_writeback,0,__ATOMIC_RELEASE);
    r->completed++;
    group_complete(r,physical_page_available(cache->allocator)>before);
}

#if BOAROS_USER_SMP
static void independent_writeback_worker(void *argument)
{
    struct writeback_lane *lane=argument;
    struct kernel_page_cache *cache=lane->cache;
    struct kernel_io_context *io=kernel_io_context_current();
    io->background_reclaim=1;
    for (;;) {
        struct kernel_wait_token token={0};
        size_t count;
        {
            CACHE_SCOPE(guard,cache);
            count=lane->count;
            if (!count) {
                if (cache->record->stopping) break;
                if (kernel_wait_prepare(&lane->work,0,0,&token)) __builtin_trap();
            }
        }
        if (!count) {
            enum kernel_wait_wake_reason reason;
            if (kernel_wait_park(&token,&reason) || kernel_wait_finish(&token)) __builtin_trap();
            continue;
        }
        write_dirty_batch(cache,lane->batch,count,&lane->workspace);
        {
            CACHE_SCOPE(guard,cache);
            lane->count=0;
            if (lane->round_waiting) cache_wake(&cache->record->work);
        }
    }
    io->background_reclaim=0;
}
#endif

/* 单个worker不能等待自己尚未执行的冷读；忙写回由真实结束事件重试。 */
static void cache_yield(void)
{
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_scheduler_yield_current()!=KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
}
static void cache_background(struct kernel_page_cache *cache)
{
    struct kernel_page_cache_record *r=cache->record;
    unsigned force;
    uint64_t expire_through=0;
    { CACHE_SCOPE(guard,cache); force=r->force_writeback;
#if BOAROS_PAGE_CACHE_DIRTY_AGE
      expire_through=r->expire_through;
#endif
    }
    struct kernel_io_context *io=kernel_io_context_current();
    io->background_reclaim=1;
    uint64_t before=physical_page_available(cache->allocator);
    if (before<r->high) (void)kernel_page_cache_reclaim(cache,r->high-before);
    { CACHE_SCOPE(guard,cache); dirty_round_begin(r); }
    int interrupted = 0;
    for (;;) {
        struct kernel_page_cache_entry **batch=r->writeback_workspace->selected;
        size_t count;
        {
            CACHE_SCOPE(guard,cache);
            if (r->stopping) break;
            count = dirty_batch(r,batch,force || physical_page_available(cache->allocator)<=r->low,
                expire_through,r->writeback_workspace->capacity);
#if BOAROS_MAX_CPUS > 1
            if (count) kernel_vfs_node_dirty_pages(batch[0]->node)->batch_state=DIRTY_BATCH_OWNED;
#endif
            if (!count && (!r->dirty_cursor || !r->dirty_remaining)) break;
#if BOAROS_USER_SMP
            if (count && r->lane && !r->lane->count && r->dirty_head!=r->dirty_tail &&
                batch[0]->node->instance->ops->file_operation_execution==KERNEL_VFS_EXECUTION_CALLER) {
                memcpy(r->lane->batch,batch,count*sizeof(*batch));
                r->lane->count=count;
                cache_wake(&r->lane->work);
                count=0;
            }
#endif
        }
        if (count) write_dirty_batch(cache,batch,count,r->writeback_workspace);
        {
            CACHE_SCOPE(guard,cache);
            r->statistics.worker_batches++;
            if (r->reads_head || r->range_head) {
                r->requested=1;interrupted=1;
                break;
            }
        }
        writeback_mount_pause();
    }
    uint64_t available=physical_page_available(cache->allocator);
    if (available<r->high) (void)kernel_page_cache_reclaim(cache,r->high-available);
    io->background_reclaim=0;
    {
        CACHE_SCOPE(guard,cache);
        if (!interrupted) {
            r->dirty_cursor=NULL;r->dirty_remaining=0;
#if BOAROS_PAGE_CACHE_DIRTY_AGE
            if (expire_through) {
                /* Retry an unchanged expired inode after one interval. The
                 * ordinary case arms the next inode's original deadline. */
                r->expire_through=0;
                r->dirty_deadline=!r->dirty_head?0:r->dirty_head->expiry;
                if (r->dirty_deadline && r->dirty_deadline<=expire_through)
                    r->dirty_deadline=dirty_deadline_after(DIRTY_DATA_RETRY_NS);
            }
#endif
        }
#if BOAROS_USER_SMP
        if (r->lane && r->lane->count) {
            r->lane->round_start_pages=before;
            r->lane->round_waiting=1;
            return;
        }
#endif
        complete_writeback_round(cache,before);
    }
}
static void page_cache_worker(void *argument)
{
    struct kernel_page_cache *cache=argument;
    struct kernel_page_cache_record *r = cache->record;
    __atomic_store_n(&r->executor_io,kernel_io_context_current(),__ATOMIC_RELEASE);
    unsigned reads=0;
    int prefer_range=1;
    struct kernel_page_cache_entry *cleanup_entries=NULL;
    for (;;) {
        struct cache_request *request = 0;
        struct range_writeback *range = NULL;
        bool batch_range = false;
        struct kernel_wait_token token = {0};
        int cleanup = 0, stopping=0, park=1, waiting_batch=0;
        uint64_t deadline = 0;
        {
            CACHE_SCOPE(check, cache);
            stopping=r->stopping;
#if BOAROS_USER_SMP
            /* Only this worker finishes rounds. While the dispatched batch
             * owns its loans, continue serving queued foreground requests. */
            if (r->lane && r->lane->round_waiting) {
                if (r->lane->count) waiting_batch=1;
                else {
                    r->lane->round_waiting=0;
                    complete_writeback_round(cache,r->lane->round_start_pages);
                }
            }
#endif
#if BOAROS_PAGE_CACHE_DIRTY_AGE
            if (!stopping && r->dirty_deadline) {
                uint64_t now=kernel_time_monotonic_ns();
                if (now>=r->dirty_deadline) {
                    r->dirty_deadline=0;r->expire_through=now;r->requested=1;
                }
            }
#endif
            if (r->range_collect_until && !stopping && !r->requested &&
                kernel_time_deadline_from_monotonic(r->range_collect_until, &deadline) != KERNEL_TIME_STATUS_OK)
                r->range_collect_until = deadline = 0;
            /* An idle queue owes no background turn. When a full queue has
             * moved a short request ahead of a long write, let that request
             * return its slot before background writeback revisits the file. */
            if (!r->range_head) prefer_range=1;
            if (r->range_head && !deadline &&
                (prefer_range || !r->requested || waiting_batch || r->range_head->promoted) &&
                (!r->reads_head || reads >= 16)) {
                range = r->range_head;
                range->promoted = false;
                r->range_collect_until = 0;
                batch_range = range->window.mapped_candidate && range->next &&
                    range->next->window.node == range->window.node;
                reads = 0;
            } else if (r->requested && !waiting_batch && (reads>=16 || !r->reads_head)) {
                r->requested=0; cleanup=1; reads=0;
            } else if (r->reads_head) {
                request = r->reads_head; r->reads_head = request->next;
                if (!r->reads_head) r->reads_tail = &r->reads_head;
                r->reads_running++; reads++;
            } else if (cleanup_entries) cleanup=2;
            else if (r->stopping && !waiting_batch) break;
            else {
#if BOAROS_PAGE_CACHE_DIRTY_AGE
                if (r->dirty_deadline) {
                    uint64_t dirtied;
                    enum kernel_time_status status=kernel_time_deadline_from_monotonic(r->dirty_deadline,&dirtied);
                    if (status==KERNEL_TIME_STATUS_DEADLINE_PASSED) {
                        r->expire_through=r->dirty_deadline;
                        r->dirty_deadline=0;r->requested=1;continue;
                    }
                    if (status!=KERNEL_TIME_STATUS_OK) __builtin_trap();
                    if (!deadline || dirtied < deadline) deadline = dirtied;
                }
#endif
                if (kernel_wait_prepare(&r->work,deadline,0,&token)) __builtin_trap();
                /* Pressure publishers do not take the cache mutex. With the
                 * group lock, either we see their request or they see the
                 * registration before testing for an empty wait queue. */
#if BOAROS_MAX_CPUS > 1
                KERNEL_RAW_SCOPE(group,&r->group->metadata);
#endif
                park=waiting_batch || !r->requested;
            }
        }
        if (range) {
            prefer_range=0;
            run_range_writeback(cache, range, stopping, batch_range);
            cache_yield();
            continue;
        }
        if (!request) {
            if (cleanup) {
                if (!cleanup_entries) take_cleanup_entries(cache,&cleanup_entries);
                uint64_t released=0;
                (void)drain_cleanup_entries(cache,&cleanup_entries,16,&released);
                if (cleanup==1 && !stopping) {
                    prefer_range=1;
                    cache_background(cache);
                }
                cache_yield();
                continue;
            }
            enum kernel_wait_wake_reason reason;
            if ((park && kernel_wait_park(&token, &reason)) || kernel_wait_finish(&token)) __builtin_trap();
            continue;
        }
        enum kernel_page_cache_status result = KERNEL_PAGE_CACHE_STATUS_STATE;
        uint64_t started=request->observed?kernel_time_monotonic_ns():0;
        if (!stopping) {
            kernel_assert_service_context();
            struct kernel_io_context *io = kernel_io_context_current();
            if (io->account_task) __builtin_trap();
            io->account_task = request->account_task;
            request->execute(request->argument);
            io->account_task = NULL;
            result=KERNEL_PAGE_CACHE_STATUS_OK;
        }
        uint64_t finished=request->observed?kernel_time_monotonic_ns():0;
        {
            CACHE_SCOPE(complete, cache);
            if (!r->read_requests || !r->reads_running || request->done) __builtin_trap();
            r->reads_running--;
            if (request->observed) {
                uint64_t queued=started-request->queued_at,elapsed=finished-started;
                r->queue_ns+=queued; r->execute_ns+=elapsed;
                if (queued>r->max_queue_ns) r->max_queue_ns=queued;
                if (elapsed>r->max_execute_ns) r->max_execute_ns=elapsed;
                COST_SAMPLE(CACHE_QUEUE_NS,queued);
                COST_SAMPLE(CACHE_EXECUTE_NS,elapsed);
            }
            if (!stopping && !r->stopping && request->finished && !*request->finished) {
                /* 同一请求只推进一个窗口；续批排到现有队尾，不唤醒caller重提。 */
                request->next=NULL;
                request->queued_at=finished;
                if (!r->reads_head) r->reads_tail=&r->reads_head;
                *r->reads_tail=request; r->reads_tail=&request->next;
            } else {
                if (r->stopping && request->finished && !*request->finished)
                    result=KERNEL_PAGE_CACHE_STATUS_STATE;
                r->read_requests--; r->requests_completed++;
                if (request->observed) r->executions_completed++;
                request->status = result; request->done = 1;
                cache_wake(&request->changed);
            }
        }
        /* 剩余退休owner随worker存活；每次最多释放16项，再接下一条前景请求。
         * 尚有借用的失败项归还缓存，等实际归还事件，不在本轮反复重试。 */
        if (!cleanup_entries) take_cleanup_entries(cache,&cleanup_entries);
        uint64_t released=0;
        (void)drain_cleanup_entries(cache,&cleanup_entries,16,&released);
        cache_yield();
    }
    group_complete(r,0);
    __atomic_store_n(&r->executor_io,0,__ATOMIC_RELEASE);
}



int kernel_page_cache_start_executor(struct kernel_page_cache *cache)
{
    if (!cache_live(cache) || cache->record->started) return -KERNEL_EINVAL;
    struct kernel_page_cache_record *r = cache->record;
    if (kernel_heap_allocate(cache->heap,sizeof(*r->writeback_workspace),
        (void **)&r->writeback_workspace)) return -KERNEL_ENOMEM;
    size_t workspace_pages=BOAROS_PAGE_CACHE_WRITEBACK_PAGES;
#if !BOAROS_USER_SMP
    if (workspace_pages < BACKGROUND_MAPPED_PAGES) workspace_pages=BACKGROUND_MAPPED_PAGES;
#endif
    int workspace_error=writeback_workspace_init(cache,r->writeback_workspace,workspace_pages);
    if (workspace_error && workspace_pages > BOAROS_PAGE_CACHE_WRITEBACK_PAGES)
        workspace_error=writeback_workspace_init(cache,r->writeback_workspace,
            BOAROS_PAGE_CACHE_WRITEBACK_PAGES);
    if (workspace_error) {
        kernel_heap_release(cache->heap,r->writeback_workspace);
        r->writeback_workspace=NULL; return -KERNEL_ENOMEM;
    }
    r->writeback_capacity=version_pool_reserve(r->versions);
    if (!r->writeback_capacity) {
        version_pool_unreserve(r->versions);
        writeback_workspace_release(cache,r->writeback_workspace);
        kernel_heap_release(cache->heap,r->writeback_workspace);
        r->writeback_workspace=NULL; return -KERNEL_ENOMEM;
    }
    uint64_t total = physical_page_total(cache->allocator);
    r->low=cache_low_watermark(cache->allocator);
    r->high = total / 25 > r->low ? total / 25 : r->low + 1;
    r->dirty_low = total / 20 ? total / 20 : 1;
    r->dirty_high = total / 8 > r->dirty_low ? total / 8 : r->dirty_low + 1;
    r->stopping = 0;
#if BOAROS_PAGE_CACHE_DIRTY_AGE
    if (r->expire_through) {
        r->expire_through=0;
        r->dirty_deadline=r->dirty_head?r->dirty_head->expiry:0;
    }
#endif
    enum kernel_scheduler_status result = kernel_thread_create_joinable(page_cache_worker, cache, &r->worker);
    if (result != KERNEL_SCHEDULER_STATUS_OK) {
        version_pool_unreserve(r->versions);r->writeback_capacity=0;
        writeback_workspace_release(cache,r->writeback_workspace);
        kernel_heap_release(cache->heap,r->writeback_workspace);
        r->writeback_workspace=NULL;
        return result == KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EINVAL;
    }
    { CACHE_SCOPE(publish,cache); r->dirty_cursor=NULL; r->dirty_remaining=0; r->started = 1; }
    kernel_page_cache_notify_pressure(cache);
    return 0;
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
void kernel_page_cache_enable_read_overlap(struct kernel_page_cache *cache)
{
    if (!cache_live(cache)) return;
    cache->record->readahead_overlap=true;
    cache->record->readahead_slots=READAHEAD_JOBS;
}

static enum kernel_scheduler_status start_readahead_worker(struct kernel_page_cache *cache,
    struct kernel_thread_join *join)
{
#if BOAROS_USER_SMP
    unsigned cores=kernel_cpu_get_boot_count();
    if (cache->record->readahead_overlap && cores>1) {
        enum kernel_scheduler_status status=kernel_thread_create_joinable_mask(
            readahead_worker,cache,join,(1U<<cores)-1U);
        if (status!=KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT &&
            status!=KERNEL_SCHEDULER_STATUS_INVALID_STATE) return status;
    }
#endif
    return kernel_thread_create_joinable(readahead_worker,cache,join);
}
#endif

/* The caller owns mount startup. Its task can join the published threads on
 * failure, and a secondary target has already entered the scheduler. */
int kernel_page_cache_start_background(struct kernel_page_cache *cache)
{
    if (!cache_live(cache) || !cache->record->started || cache->record->stopping)
        return -KERNEL_EINVAL;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES || BOAROS_USER_SMP
    struct kernel_page_cache_record *r=cache->record;
    enum kernel_scheduler_status result;
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (r->readahead_started) return -KERNEL_EINVAL;
    kernel_wait_queue_init(&r->readahead_work);
    result=start_readahead_worker(cache,&r->readahead_worker);
    if (result != KERNEL_SCHEDULER_STATUS_OK) {
        kernel_page_cache_stop_worker(cache);
        return result == KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EINVAL;
    }
    { READAHEAD_SCOPE(publish, cache); r->readahead_started = 1; }
    /* A device wait can park the primary after it has freed its queued slots.
     * Keep peers available to take queued jobs while I/O is in flight. */
    if (r->readahead_overlap) {
        unsigned target = 1U;
#if BOAROS_USER_SMP
        unsigned online = kernel_cpu_get_boot_count();
        if (online > 1U) {
            target = online - 1U;
            if (target > READAHEAD_COMPANIONS_MAX) target = READAHEAD_COMPANIONS_MAX;
        }
#endif
        for (unsigned i = 0; i < target; i++)
            (void)start_readahead_worker(cache, &r->readahead_companions[i]);
    }
#endif
#if BOAROS_USER_SMP
    unsigned cpus=kernel_cpu_get_boot_count();
    if (cpus>1) {
        if (r->lane) return -KERNEL_EINVAL;
        struct writeback_lane *lane=NULL;
        if (kernel_heap_allocate_zeroed(cache->heap,1,sizeof(*lane),(void **)&lane) ||
            writeback_workspace_init(cache,&lane->workspace,BOAROS_PAGE_CACHE_WRITEBACK_PAGES)) {
            if (lane) kernel_heap_release(cache->heap,lane);
            kernel_page_cache_stop_worker(cache);
            return -KERNEL_ENOMEM;
        }
        lane->cache=cache;
        kernel_wait_queue_init(&lane->work);
        result=kernel_thread_create_joinable_worker(independent_writeback_worker,lane,&lane->worker,cpus-1);
        if (result) {
            writeback_workspace_release(cache,&lane->workspace);
            kernel_heap_release(cache->heap,lane);
            kernel_page_cache_stop_worker(cache);
            return result==KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        }
        CACHE_SCOPE(publish,cache);
        r->lane=lane;
    }
#endif
    return 0;
}

int kernel_page_cache_start_worker(struct kernel_page_cache *cache)
{
    int error=kernel_page_cache_start_executor(cache);
    return error ? error : kernel_page_cache_start_background(cache);
}

void kernel_page_cache_stop_worker(struct kernel_page_cache *cache)
{
    if (!cache_live(cache) || !cache->record->started) return;
    struct kernel_page_cache_record *r = cache->record;
    {
        CACHE_SCOPE(stop, cache);
        r->stopping = 1; r->dirty_cursor=NULL; r->dirty_remaining=0;
        if (__atomic_load_n(&r->range_slots.registrations, __ATOMIC_ACQUIRE))
            cache_wake(&r->range_slots);
    }
    cache_wake(&r->group->progress);
    version_pool_stop(r->versions);
    {
        for (;;) {
            CACHE_SCOPE(cancel,cache);
            for (unsigned count=0;r->reads_head && count<16;count++) {
                struct cache_request *request=r->reads_head;
                r->reads_head=request->next;
                if (!r->reads_head) r->reads_tail=&r->reads_head;
                if (!r->read_requests || request->done) __builtin_trap();
                r->read_requests--; r->requests_completed++;
                if (request->observed) r->executions_completed++;
                request->status=KERNEL_PAGE_CACHE_STATUS_STATE; request->done=1;
                cache_wake(&request->changed);
            }
            if (!r->reads_head) break;
        }
    }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    readahead_cancel_node(cache, 0);
    if (r->readahead_started) {
        cache_wake(&r->readahead_work);
        kernel_thread_join(&r->readahead_worker);
        for (unsigned i = 0; i < READAHEAD_COMPANIONS_MAX; i++)
            kernel_thread_join(&r->readahead_companions[i]);
        READAHEAD_SCOPE(stop, cache);
        r->readahead_started = 0;
    }
#endif
    cache_wake(&r->work);
#if BOAROS_USER_SMP
    if (r->lane) cache_wake(&r->lane->work);
#endif
    kernel_thread_join(&r->worker);
#if BOAROS_USER_SMP
    if (r->lane) {
        kernel_thread_join(&r->lane->worker);
        if (r->lane->count) __builtin_trap();
        writeback_workspace_release(cache,&r->lane->workspace);
        kernel_heap_release(cache->heap,r->lane);
        r->lane=NULL;
    }
#endif
    version_pool_unreserve(r->versions);r->writeback_capacity=0;
    writeback_workspace_release(cache,r->writeback_workspace);
    kernel_heap_release(cache->heap,r->writeback_workspace);
    r->writeback_workspace=NULL;
    r->started = 0;
}

static int flush_cache_mount(struct kernel_page_cache *cache,const struct kernel_vfs_mount *mount)
{
    for (;;) {
        struct kernel_vfs_node *node=NULL;
        {
            CACHE_SCOPE(guard,cache);
            for (struct kernel_page_cache_dirty *dirty=cache->record->dirty_head;dirty;dirty=dirty->queue_next) {
                struct kernel_page_cache_entry *entry=RB_MIN(kernel_page_cache_dirty_tree,&dirty->tree);
                if (!entry || (mount && kernel_vfs_node_mount(entry->node)->private_data!=mount->private_data)) continue;
                node=entry->node;
                if (kernel_vfs_node_acquire(node)) __builtin_trap();
                break;
            }
        }
        if (!node) return 0;
        int result=kernel_page_cache_writeback(cache,node);
        if (kernel_vfs_node_release(&node)) __builtin_trap();
        if (result) return result;
    }
}
enum kernel_page_cache_status kernel_page_cache_purge_mount(
    struct kernel_page_cache *cache,const struct kernel_vfs_mount *mount)
{
    if (!cache_live(cache) || !mount) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    if (flush_cache_mount(cache,mount)) return KERNEL_PAGE_CACHE_STATUS_IO;
    int pinned=0;
    {
        CACHE_SCOPE(guard,cache);
        for (struct kernel_page_cache_dirty *dirty=cache->record->dirty_head;dirty;
             dirty=dirty->queue_next) {
            struct kernel_page_cache_entry *entry=RB_MIN(kernel_page_cache_dirty_tree,&dirty->tree);
            if (entry && kernel_vfs_node_mount(entry->node)->private_data==mount->private_data) {
                pinned=1;
                break;
            }
        }
        struct kernel_page_cache_entry *entry=cache->record->lru_tail;
        while (entry) {
            struct kernel_page_cache_entry *previous=entry->lru_previous;
            if (kernel_vfs_node_mount(entry->node)->private_data==mount->private_data) {
                int busy;
                {
                    CACHE_INDEX_SCOPE(index,entry->node);
                    uint32_t references;
                    if (physical_page_reference_count(cache->allocator,entry->physical_address,&references)) __builtin_trap();
                    busy=entry_retired(entry) || references!=1 || entry_users(entry) || entry_loading(entry) || entry->writeback ||
                        entry->aliases || entry->dirty_indexed || entry_range_writer(entry) ||
                        __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE);
                    if (!busy) retire_index_entry(entry);
                }
                if (busy) pinned=1;
                else remove_retired_entry(cache,entry);
            }
            entry=previous;
        }
    }
    uint64_t released=0;
    int complete=drain_entries(cache,&released);
    { CACHE_SCOPE(guard,cache);cache->record->statistics.pages_reclaimed+=released; }
    if (!complete) return KERNEL_PAGE_CACHE_STATUS_CLEANUP_REQUIRED;
    return pinned?KERNEL_PAGE_CACHE_STATUS_STATE:KERNEL_PAGE_CACHE_STATUS_OK;
}

enum kernel_page_cache_status kernel_page_cache_invalidate_node(
    struct kernel_page_cache *cache,
    struct kernel_vfs_node *node)
{
    struct kernel_page_cache_entry *entry;
    uint64_t released = 0U;

    if (!cache_live(cache) || node == 0) {
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    readahead_cancel_node(cache, node);
    {
        kernel_assert_service_context();
        {
            CACHE_SCOPE(guard,cache);
#if BOAROS_MAX_CPUS > 1
            {
                CACHE_INDEX_SCOPE(index,node);
                node->cache_index_closed=1;
            }
#endif
            int busy=0;
            RB_FOREACH(entry,kernel_page_cache_tree,&node->cache_pages) {
                if (entry_loading(entry) || entry->writeback || entry_users(entry) || entry->aliases ||
                    __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)) { busy=1;break; }
            }
            if (!busy) {
                shadow_forget_range(cache->record, node, 0, UINT64_MAX);
                while ((entry=RB_MIN(kernel_page_cache_tree,&node->cache_pages)))
                    remove_entry(cache,entry);
            }
#if BOAROS_MAX_CPUS > 1
            {
                CACHE_INDEX_SCOPE(index,node);
                node->cache_index_closed=0;
            }
#endif
            if (busy) return KERNEL_PAGE_CACHE_STATUS_STATE;
        }
        kernel_lock_scope_release(&node_guard);
        int complete=drain_entries(cache,&released);
        { CACHE_SCOPE(guard,cache); cache->record->statistics.pages_reclaimed+=released; }
        return complete?KERNEL_PAGE_CACHE_STATUS_OK:KERNEL_PAGE_CACHE_STATUS_CLEANUP_REQUIRED;
    }
}

void kernel_page_cache_get_statistics(
    const struct kernel_page_cache *cache,
    struct kernel_page_cache_statistics *statistics)
{
    if (cache_live(cache) && statistics != 0) {
        CACHE_SCOPE(guard, (struct kernel_page_cache *)cache);
        *statistics = cache->record->statistics;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        statistics->readahead_queued=
            __atomic_load_n(&cache->record->readahead_queued,__ATOMIC_RELAXED);
        statistics->readahead_cancelled=
            __atomic_load_n(&cache->record->readahead_cancelled,__ATOMIC_RELAXED);
        statistics->readahead_completed=
            __atomic_load_n(&cache->record->readahead_completed,__ATOMIC_ACQUIRE);
#endif
#if BOAROS_MAX_CPUS > 1
        for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++) {
            statistics->hits += __atomic_load_n(&cache->record->read_stats[i].hits,__ATOMIC_RELAXED);
            statistics->misses += __atomic_load_n(&cache->record->read_stats[i].misses,__ATOMIC_RELAXED);
        }
#endif
    }
}

void kernel_page_cache_range_statistics(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t first, uint64_t last,
    struct kernel_page_cache_range_statistics *stats)
{
    *stats = (struct kernel_page_cache_range_statistics){0};
    if (first > last) return;
    struct kernel_page_cache_record *record = cache->record;
    uint64_t query_generation;
    {
        CACHE_SCOPE(guard, cache);
        query_generation = record->reclaim_generation;
    }
    uint64_t index = first;
    for (;;) {
        CACHE_SCOPE(guard, cache);
        CACHE_INDEX_SCOPE(lookup,node);
        struct kernel_page_cache_entry *entry = index_at_or_after(node, index);
        for (unsigned scanned = 0; entry && entry->page_index <= last; ) {
            stats->cached++;
            stats->dirty += entry->dirty_indexed != 0;
            stats->writeback += entry->writeback != 0;
            entry = RB_NEXT(kernel_page_cache_tree, &node->cache_pages, entry);
            if (++scanned == 64) break;
        }
        if (!entry || entry->page_index > last) break;
        index = entry->page_index;
    }
    {
        CACHE_SCOPE(guard, cache);
        if (!__atomic_load_n(&node->cache_shadow_count, __ATOMIC_RELAXED)) return;
        uint64_t capacity = record->statistics.current_pages;
        if (!capacity) capacity = 1;
        for (unsigned i = 0; i < CACHE_SHADOW_LIMIT; i++) {
            const struct cache_shadow *shadow = &record->shadows->slots[i];
            if (shadow->node != node || shadow->index < first || shadow->index > last ||
                shadow->generation > query_generation) continue;
            stats->evicted++;
            stats->recently_evicted += record->reclaim_generation - shadow->generation < capacity;
        }
    }
}

enum kernel_page_cache_status kernel_page_cache_destroy(struct kernel_page_cache *cache)
{
    if (!cache || (cache->state!=KERNEL_PAGE_CACHE_LIVE && cache->state!=KERNEL_PAGE_CACHE_CLEANUP) ||
        !cache->record || !cache->allocator || !cache->heap) return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    if (cache->state==KERNEL_PAGE_CACHE_LIVE) {
        KERNEL_RAW_SCOPE(guard,&cache->record->group->metadata);
        if (cache->record->mounts) return KERNEL_PAGE_CACHE_STATUS_STATE;
    }
    kernel_page_cache_stop_worker(cache);
    if (cache->state==KERNEL_PAGE_CACHE_LIVE) {
        if (flush_cache_mount(cache,NULL)) return KERNEL_PAGE_CACHE_STATUS_IO;
        {
            CACHE_SCOPE(guard,cache);
            if (cache->record->dirty_pages ||
                __atomic_load_n(&cache->record->request_borrows,__ATOMIC_ACQUIRE) ||
                (BOAROS_MAX_CPUS>1 && entry_borrows_total(cache->record) != 0))
                return KERNEL_PAGE_CACHE_STATUS_STATE;
            for (struct kernel_page_cache_entry *entry=cache->record->lru_tail;entry;entry=entry->lru_previous) {
                uint32_t references;
                if (physical_page_reference_count(cache->allocator,entry->physical_address,&references)) __builtin_trap();
                if (entry_retired(entry) || references!=1 || entry_users(entry) || entry_loading(entry) || entry->writeback || entry->aliases ||
                    __atomic_load_n(&entry->writes,__ATOMIC_ACQUIRE)) return KERNEL_PAGE_CACHE_STATUS_STATE;
            }
            while (cache->record->lru_tail) remove_entry(cache,cache->record->lru_tail);
        }
        group_unregister(cache);
        cache->state=KERNEL_PAGE_CACHE_CLEANUP;
    }
    uint64_t released=0;
    if (!drain_entries(cache,&released)) return KERNEL_PAGE_CACHE_STATUS_CLEANUP_REQUIRED;
    for (unsigned cpu=0;cpu<BOAROS_MAX_CPUS;cpu++) {
        union foreground_workspace *workspace=__atomic_exchange_n(
            &cache->record->foreground_workspace[cpu],NULL,__ATOMIC_ACQUIRE);
        if (workspace) kernel_heap_release(cache->heap,workspace);
#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
        struct append_header_reserve *reserve=&cache->record->append_headers[cpu];
        if (reserve->count) kernel_heap_release_small_batch(cache->heap,reserve->entries,reserve->count);
#endif
    }
    version_pool_close(cache->record->versions);
    if (cache->record->shadows) kernel_heap_release(cache->heap,cache->record->shadows);
    kernel_heap_release(cache->heap,cache->record);
    cache->heap=NULL;cache->allocator=NULL;cache->record=NULL;cache->state=KERNEL_PAGE_CACHE_RELEASED;
    return KERNEL_PAGE_CACHE_STATUS_OK;
}
