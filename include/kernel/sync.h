#ifndef BOAROS_KERNEL_SYNC_H
#define BOAROS_KERNEL_SYNC_H

#include <kernel/cost.h>
#include <kernel/scheduler.h>
#include <kernel/raw_lock.h>
#include <stdint.h>

struct kernel_io_context;
struct kernel_lock_guard;
struct kernel_lock_waiter;
struct kernel_lock_offer;
struct kernel_mm_user_pin;
struct kernel_page_cache_write_borrow;
struct kernel_task;
struct kernel_pid;
struct ext4_operation;
struct ext4_fs;
struct boaros_lwext4_resource;
/* 任务级可睡眠对象锁；独立rank30 raw保护内部资格，登记时嵌套rank40调度锁。
 * rank/key、不可递归和guard owner随任务保留。释放内部raw后park，先授资格再wake；
 * 尚未运行的获得者也计入占用。读者批次保留handoff owner及原边界，每段最多16项，
 * 后来的读者不越过已排writer。对象存活到全部guard/等待者/handoff结束。
 * 等待不可中断；没有timed/interruptible rwlock。初始化/移动仅允许未发布实例。 */
struct kernel_rwlock {
    struct kernel_raw_lock metadata;
#if BOAROS_MAX_CPUS > 1
    bool short_reads; /* Readers normally finish without sleeping. */
    bool pipeline_writers; /* Prepare only the next FIFO writer on an idle peer. */
#endif
    struct kernel_wait_queue waiters;
    struct kernel_io_context *handoff_owner;
    struct kernel_lock_waiter *pending_head, *pending_tail;
    struct kernel_io_context *writer;
#if BOAROS_MAX_CPUS > 1
    /* The granted writer's pending wait keeps its task alive until it enters. */
    struct kernel_task *woken_writer;
#endif
    uint32_t readers;
    uint32_t rank;
    uintptr_t key;
    struct kernel_raw_lock *shared_metadata;
};
struct kernel_lock_guard {
    struct kernel_rwlock *lock;
    struct kernel_io_context *owner;
    struct kernel_lock_guard *previous;
    int write;
#if BOAROS_COST_DIAGNOSTICS
    bool cost_registered;
    uint64_t cost_start;
#endif
};
#define BOAROS_LWEXT4_INLINE_RESOURCES 4U
struct boaros_lwext4_resource_request {
    struct boaros_lwext4_resource_request *next, *previous;
    struct boaros_lwext4_resource *resource;
    struct kernel_lock_guard guard;
    bool private_inode;
    /* Requested mode survives abort/replay; guard records the held mode. */
    bool shared;
    bool borrowed; /* The live inode pins this resource for the whole call. */
};
struct boaros_lwext4_resource_set {
    struct ext4_operation *operation;
    struct boaros_lwext4_resource_request *head, *tail, *held_last;
    unsigned retry, request_count;
    struct boaros_lwext4_resource_request requests[BOAROS_LWEXT4_INLINE_RESOURCES];
};
struct kernel_file_io_actor {
    struct kernel_task *task;
    const struct kernel_fs_paths *paths;
    uint64_t fsize_limit;
    struct kernel_pid *pid, *tid;
    const unsigned *stopping;
};
struct kernel_io_context {
    struct kernel_lock_guard *locks;
    struct kernel_mm_user_pin *user_pins;
    struct kernel_page_cache_write_borrow *cache_writes;
    /* 同步执行请求借用被阻塞的原调用者，磁盘读记账随实际I/O归属。 */
    struct kernel_task *account_task;
    const struct kernel_file_io_actor *file_actor;
    unsigned allocation_depth;
    uint32_t reclaim_depth;
    unsigned backend_depth;
    /* Accepted progress I/O avoids admission recursion; this is not a
     * cache-worker identity or permission to reuse its workspace. */
    unsigned background_reclaim;
    bool defer_range_data;
    /* Scoped to the native AIO direct read's backend data operation. */
    uint16_t block_read_ioprio;
    int backend_read;
    struct kernel_lock_guard backend_guard;
    struct ext4_operation *ext4_operations;
    struct ext4_fs *ext4_last_fs;
    unsigned ext4_last_aborted;
    unsigned ext4_last_log_reservation_failed, ext4_last_memory_reservation_failed;
    void *backend_domain;
    unsigned backend_state_depth;
    /* 默认UP可借用同domain的实际backend写guard；此时state guard为空。
     * 独立state调用者持有serial写guard，读者及SMP/观测构建持state mutex。 */
    struct kernel_lock_guard backend_state_guard;
    /* 操作请求随 owner 保留；共享 mutex 仍由最后一个请求归还，不缓存 inode。 */
    struct boaros_lwext4_resource_set backend_resources;
#if BOAROS_USER_SMP
    struct socket_tcp_owner *socket_tcp_owner;
#endif
};
struct kernel_mutex { struct kernel_rwlock lock; };

/* Caller holds metadata. A pending handoff still owns its place in the queue. */
static inline int kernel_rwlock_busy_locked(const struct kernel_rwlock *lock, int write)
{
    return lock->writer || lock->pending_head || lock->handoff_owner || (write && lock->readers);
}

/* I/O owner of the executing task, or the bootstrap context before scheduling. */
struct kernel_io_context *kernel_io_context_current(void);
/* The enclosing allocation has already cleared links, counts and lock words. */
static inline void kernel_rwlock_init_zeroed(struct kernel_rwlock *lock, uint32_t rank,
    uintptr_t key)
{
    lock->metadata.rank = KERNEL_RAW_RANK_OBJECT;
    lock->metadata.initialized = KERNEL_RAW_INITIALIZED;
    lock->waiters.initialized = KERNEL_WAIT_QUEUE_INITIALIZED;
    lock->waiters.lock.rank = KERNEL_RAW_RANK_WAIT_QUEUE;
    lock->waiters.lock.initialized = KERNEL_RAW_INITIALIZED;
    lock->rank = rank;
    lock->key = key;
}
void kernel_rwlock_init(struct kernel_rwlock *lock, uint32_t rank, uintptr_t key);
int kernel_rwlock_try_read(struct kernel_rwlock *lock, struct kernel_lock_guard *guard);
/* 不登记等待者，不越过pending/handoff；忙时guard及IRQ状态不变。
 * 上下文、rank/key、递归与owner检查仍与阻塞取得相同。 */
int kernel_rwlock_try_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard);
/* Convert the current top read guard only when it is the sole reader and
 * there is no queued or in-progress grant. Failure leaves it held for read. */
int kernel_rwlock_try_upgrade(struct kernel_lock_guard *guard);
void kernel_rwlock_read(struct kernel_rwlock *lock, struct kernel_lock_guard *guard);
void kernel_rwlock_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard);
#if BOAROS_USER_SMP
/* Only offers at the head of the writer queue may be completed on behalf
 * of their callers. The holder must finish borrowing them before release.
 * A completed caller resumes without a guard. */
struct kernel_lock_offer { bool queued, completed; };
void kernel_rwlock_write_offer(struct kernel_rwlock *,struct kernel_lock_guard *,struct kernel_lock_offer *);
unsigned kernel_rwlock_peek_offers(struct kernel_lock_guard *,struct kernel_lock_offer **,unsigned);
/* When the prefix is committed, overlap the next writer's dispatch with
 * the remaining cleanup. Neither a grant nor removal from the FIFO. */
void kernel_rwlock_prepare_successor(struct kernel_lock_guard *,unsigned);
void kernel_rwlock_complete_offers(struct kernel_lock_guard *,struct kernel_lock_offer **,unsigned);
#endif
void kernel_lock_release(struct kernel_lock_guard *guard);
int kernel_lock_held(const struct kernel_rwlock *lock, int write);
static inline struct kernel_io_context *kernel_no_reclaim_io_begin(void)
{
    struct kernel_io_context *context = kernel_io_context_current();
    if (context->allocation_depth == UINT32_MAX) __builtin_trap();
    context->allocation_depth++;
    return context;
}
static inline void kernel_no_reclaim_io_end(struct kernel_io_context **context)
{
    if (*context != kernel_io_context_current() || !(*context)->allocation_depth) __builtin_trap();
    (*context)->allocation_depth--;
}
#define KERNEL_NO_RECLAIM_IO struct kernel_io_context *reclaim_context __attribute__((cleanup(kernel_no_reclaim_io_end))) = kernel_no_reclaim_io_begin()

static inline void kernel_lock_scope_release(struct kernel_lock_guard *guard)
{ if (guard->lock) kernel_lock_release(guard); }
#define KERNEL_LOCK_SCOPE(name) struct kernel_lock_guard name __attribute__((cleanup(kernel_lock_scope_release))) = {0}
static inline void kernel_mutex_init(struct kernel_mutex *lock, uint32_t rank, uintptr_t key)
{ kernel_rwlock_init(&lock->lock, rank, key); }
/* Distinct sleepable grants can use one raw lock within a stable object. */
static inline void kernel_mutex_init_shared(struct kernel_mutex *lock, uint32_t rank,
    uintptr_t key, struct kernel_raw_lock *metadata)
{
    kernel_mutex_init(lock, rank, key);
    lock->lock.shared_metadata = metadata;
}
static inline void kernel_mutex_lock(struct kernel_mutex *lock, struct kernel_lock_guard *guard)
{ kernel_rwlock_write(&lock->lock, guard); }
static inline int kernel_mutex_try_lock(struct kernel_mutex *lock, struct kernel_lock_guard *guard)
{ return kernel_rwlock_try_write(&lock->lock, guard); }
#if !BOAROS_COST_DIAGNOSTICS
/* A successful try-read leaves the lock's short metadata guard held. */
int kernel_rwlock_try_read_metadata(struct kernel_rwlock *, struct kernel_lock_guard *,
    struct kernel_raw_guard *);
/* Grant the mutex and retain its metadata guard for a short object update.
 * Drop the raw guard before copying, waiting or releasing a page. */
/* Accept an empty metadata guard or the caller's already-held outermost guard. */
void kernel_mutex_lock_metadata(struct kernel_mutex *, struct kernel_lock_guard *,
    struct kernel_raw_guard *);
/* Drop a grant while its metadata is held if no waiter needs handoff. */
int kernel_mutex_try_release_metadata(struct kernel_lock_guard *, const struct kernel_raw_guard *);
#endif
#endif
