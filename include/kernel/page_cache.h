#ifndef BOAROS_KERNEL_PAGE_CACHE_H
#define BOAROS_KERNEL_PAGE_CACHE_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include <common/file_io.h>
#include <kernel/page.h>

#ifndef BOAROS_PAGE_CACHE_WRITEBACK_PAGES
#define BOAROS_PAGE_CACHE_WRITEBACK_PAGES (262144U / BOAROS_PAGE_SIZE)
#endif
#if BOAROS_PAGE_CACHE_WRITEBACK_PAGES < 1 || BOAROS_PAGE_CACHE_WRITEBACK_PAGES > (262144U / BOAROS_PAGE_SIZE)
#error "BOAROS_PAGE_CACHE_WRITEBACK_PAGES must fit the 256 KiB window"
#endif

#ifndef BOAROS_PAGE_CACHE_DIRTY_AGE
#define BOAROS_PAGE_CACHE_DIRTY_AGE 1
#endif

#ifndef BOAROS_PAGE_CACHE_DIRTY_BLOCKS
#define BOAROS_PAGE_CACHE_DIRTY_BLOCKS 0
#endif

#ifndef BOAROS_PAGE_CACHE_BACKGROUND_PERCENT
#define BOAROS_PAGE_CACHE_BACKGROUND_PERCENT 75
#endif
#if BOAROS_PAGE_CACHE_BACKGROUND_PERCENT < 50 || BOAROS_PAGE_CACHE_BACKGROUND_PERCENT > 100
#error "background writeback must start between the low and high watermarks"
#endif

#ifndef BOAROS_PAGE_CACHE_READAHEAD_PAGES
#define BOAROS_PAGE_CACHE_READAHEAD_PAGES (65536U / BOAROS_PAGE_SIZE)
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES < 0 || BOAROS_PAGE_CACHE_READAHEAD_PAGES > (131072U / BOAROS_PAGE_SIZE)
#error "BOAROS_PAGE_CACHE_READAHEAD_PAGES must fit the 128 KiB window"
#endif
#define KERNEL_PAGE_CACHE_STREAM_BASE_PAGES ((512U * 1024U) / BOAROS_PAGE_SIZE)
#if BOAROS_USER_SMP
#define KERNEL_PAGE_CACHE_STREAM_PAGES (2U * KERNEL_PAGE_CACHE_STREAM_BASE_PAGES)
#else
#define KERNEL_PAGE_CACHE_STREAM_PAGES KERNEL_PAGE_CACHE_STREAM_BASE_PAGES
#endif
#if defined(__loongarch__)
#define KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES \
    ((BOAROS_USER_SMP ? 2U : 1U) * 1024U * 1024U / BOAROS_PAGE_SIZE)
#define BOAROS_PAGE_CACHE_WIDE_READ 1
#elif BOAROS_USER_SMP || (BOAROS_MAX_CPUS == 1 && (defined(BOAROS_ARCH_AARCH64) || defined(__riscv)))
#define KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES KERNEL_PAGE_CACHE_STREAM_PAGES
#define BOAROS_PAGE_CACHE_WIDE_READ 1
#else
#define BOAROS_PAGE_CACHE_WIDE_READ 0
#endif
#define KERNEL_PAGE_CACHE_INITIAL_READ_MAX \
    (BOAROS_PAGE_CACHE_READAHEAD_PAGES < 8U ? BOAROS_PAGE_CACHE_READAHEAD_PAGES : 8U)

struct kernel_heap;
struct kernel_page_cache_record;
struct kernel_page_cache_entry;
struct kernel_mm;
struct kernel_uaccess_iovec;
/* Owned by one MM resident; the cache borrows it while attached. */
struct kernel_page_cache_alias {
    struct kernel_page_cache_entry *entry;
    struct kernel_page_cache_alias *next;
    struct kernel_page_cache_alias **previous;
    void *owner;
    uint64_t virtual_address;
    int (*rearm)(void *owner, uint64_t virtual_address);
    struct kernel_page_cache_alias *retired_next;
    uint32_t borrows, registered;
};
static inline int kernel_page_cache_alias_active(const struct kernel_page_cache_alias *alias)
{ return __atomic_load_n(&alias->registered,__ATOMIC_ACQUIRE) != 0; }
struct kernel_vfs_file;
struct kernel_vfs_mount;
struct kernel_vfs_node;
struct physical_page_allocator;

enum kernel_page_cache_status {
    KERNEL_PAGE_CACHE_STATUS_OK = 0,
    KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT,
    KERNEL_PAGE_CACHE_STATUS_NOT_FOUND,
    KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE,
    KERNEL_PAGE_CACHE_STATUS_NO_MEMORY,
    KERNEL_PAGE_CACHE_STATUS_IO,
    KERNEL_PAGE_CACHE_STATUS_CLEANUP_REQUIRED,
    KERNEL_PAGE_CACHE_STATUS_STATE,
    KERNEL_PAGE_CACHE_STATUS_BUSY,
};

enum kernel_page_cache_state {
    KERNEL_PAGE_CACHE_EMPTY = 0,
    KERNEL_PAGE_CACHE_LIVE,
    KERNEL_PAGE_CACHE_CLEANUP,
    KERNEL_PAGE_CACHE_RELEASED,
};

struct kernel_page_cache_statistics {
    uint64_t hits;
    uint64_t misses;
    uint64_t insertions;
    uint64_t evictions;
    uint64_t reclaim_calls;
    uint64_t pages_reclaimed;
    uint64_t current_pages;
    uint64_t peak_pages;
    uint64_t worker_scanned, worker_written, worker_failed, worker_batches;
    uint64_t readahead_queued, readahead_cancelled, readahead_loaded, readahead_failed;
    uint64_t readahead_batches, readahead_peak_pages;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    uint64_t readahead_completed;
#endif
};

struct kernel_page_cache {
    struct kernel_heap *heap;
    struct physical_page_allocator *allocator;
    struct kernel_page_cache_record *record;
    enum kernel_page_cache_state state;
};

struct kernel_block_device;
struct kernel_writeback_domain;
/* Embedded in a live mount. Read-only owners retain the cache without taking
 * a dirty-memory share. A cache may serve multiple registrations/devices. */
struct kernel_writeback_owner {
    struct kernel_writeback_domain *domain;
    struct kernel_page_cache *cache;
    struct kernel_writeback_owner *next;
};
int kernel_page_cache_bind_writeback(struct kernel_page_cache *,struct kernel_block_device *,
    int writable,struct kernel_writeback_owner *);
void kernel_page_cache_unbind_writeback(struct kernel_writeback_owner *);
void kernel_writeback_domain_get(void *);
void kernel_writeback_domain_put(void *);
void kernel_writeback_domain_memory(void *,size_t,bool acquiring);
struct kernel_writeback_statistics {
    uint64_t device,dirty_bytes,version_bytes,metadata_bytes,high_bytes,low_bytes;
    unsigned physical;
};
void kernel_writeback_domain_snapshot(const struct kernel_writeback_owner *,struct kernel_writeback_statistics *);

/* 一个 allocator 可注册多个独立缓存。统计/水位全局汇总，worker 与快照页各自拥有。
 * 元数据统一由对象mutex保护；实例、等待者和回调归还引用后释放聚合owner。 */
enum kernel_page_cache_status kernel_page_cache_init(
    struct kernel_page_cache *cache,
    struct kernel_heap *heap,
    struct physical_page_allocator *allocator);

/* 检查实际heap/allocator与worker绑定。调用者持有cache至
 * 全部MM/请求/别名结束并stop/join，末次后端清理仍由CPU0完成。 */
int kernel_page_cache_check_domain(const struct kernel_page_cache *cache,
    const struct kernel_heap *heap, const struct physical_page_allocator *allocator);
struct kernel_page_cache_concurrency_state {
    uint64_t requests_queued, requests_completed, entry_borrows;
    uint64_t deferred_snapshots, writeback_rounds;
    uint32_t pending, running;
    size_t entry_bytes, record_bytes, request_bytes;
    size_t execution_request_bytes;
    size_t index_live;
    uint64_t executions_queued, executions_completed;
    uint64_t queue_ns, execute_ns, max_queue_ns, max_execute_ns;
};
/* 已有cache owner下的值快照；不固定业务状态，不扫描缓存或取得新引用。 */
void kernel_page_cache_get_concurrency_state(struct kernel_page_cache *,
    struct kernel_page_cache_concurrency_state *);
/* 内部同步CPU0执行。cache及argument的真实owner由可恢复的调用现场持有，
 * DONE及worker借用结束前不得退栈。无锁/用户pin/写入借用时提交；callback
 * 在普通CPU0任务、缓存保护外执行。关闭取消未执行者，执行者等实际结束。 */
enum kernel_page_cache_status kernel_page_cache_run_cpu0(struct kernel_page_cache *,
    void (*execute)(void *),void *argument);
struct kernel_lock_guard;
/* OFD位置操作的caller持唯一指定互斥资格至callback完成；executor只借用，
 * 不取得、转移或归还该锁。其他锁、user pin和cache写借用仍禁止排队。 */
enum kernel_page_cache_status kernel_page_cache_run_cpu0_borrowing(
    struct kernel_page_cache *,void (*execute)(void *),void *argument,
    const struct kernel_lock_guard *borrowed);
int kernel_page_cache_needs_cpu0(const struct kernel_page_cache *);
int kernel_page_cache_is_executor(const struct kernel_page_cache *);

/* Returns an owned physical-page reference that the caller must release. */
enum kernel_page_cache_status kernel_page_cache_get(
    struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes);
/* A cold demand may synchronously fill bounded neighbours. Only the target
 * page result is returned; hot/loading pages retain the scalar path. */
enum kernel_page_cache_fault_window {
    KERNEL_PAGE_CACHE_FAULT_SINGLE,
    KERNEL_PAGE_CACHE_FAULT_READ_AHEAD,
    KERNEL_PAGE_CACHE_FAULT_EXEC_AHEAD,
    KERNEL_PAGE_CACHE_READ_INITIAL_AHEAD,
    KERNEL_PAGE_CACHE_READ_INITIAL_TRAINED_AHEAD,
    KERNEL_PAGE_CACHE_READ_STREAM_AHEAD,
    KERNEL_PAGE_CACHE_READ_QUEUED_AHEAD,
    KERNEL_PAGE_CACHE_READ_CONTEXT_AHEAD,
    KERNEL_PAGE_CACHE_READ_WIDE_STREAM_AHEAD,
    KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND,
};
enum kernel_page_cache_status kernel_page_cache_get_for_fault(
    struct kernel_page_cache *,const struct kernel_vfs_file *,uint64_t,
    uint64_t *,size_t *,int read_window,int no_reuse);

#define KERNEL_PAGE_CACHE_READ_BATCH_MAX FILE_READ_BATCH_MAX
struct kernel_page_cache_read_page {
    uint64_t physical_address;
    size_t valid_bytes;
    enum kernel_page_cache_status status;
    void *entry;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    unsigned cache_miss; /* Demand observed an absent or loading page. */
#endif
};
/* 只装入本次请求覆盖的连续页。每项独立返回；持有页保护借用，
 * 调用者须归还全部成功项（通过 kernel_page_cache_put_batch），包括首个错误之后的项。
 * 自有加载先一起完成、发布，再等待他人的loading，避免重叠批次互等。 */
enum kernel_page_cache_status kernel_page_cache_get_batch(
    struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t first,
    struct kernel_page_cache_read_page *pages, size_t count, int no_reuse);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && BOAROS_PAGE_CACHE_WIDE_READ
/* A confirmed stream may fill forward from a miss, returning only demanded pages. */
enum kernel_page_cache_status kernel_page_cache_get_stream_batch(
    struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t first,
    struct kernel_page_cache_read_page *pages, size_t count, bool wide);
#endif
#if BOAROS_MAX_CPUS == 1
#if defined(__riscv)
/* Fit one ordinary file-read batch, including callers using more than 64 KiB. */
#define KERNEL_PAGE_CACHE_INLINE_READ_PAGES KERNEL_PAGE_CACHE_READ_BATCH_MAX
#else
#define KERNEL_PAGE_CACHE_INLINE_READ_PAGES 16U
#endif
/* Caller disables preemption. Copy the complete range or leave user bytes untouched. */
bool kernel_page_cache_try_read_iov_user(const struct kernel_vfs_file *, uint64_t,
    struct kernel_mm *, const struct kernel_uaccess_iovec *, unsigned, size_t, int);
#if defined(__riscv) || defined(__loongarch__)
/* The caller keeps preemption disabled on UP across the full page-aligned copy. */
size_t kernel_page_cache_try_read_pages_user(const struct kernel_vfs_file *backing,
    uint64_t position, struct kernel_mm *, uint64_t address,
    size_t length);
#endif
#endif
/* Limit the time spent copying under the inode index lock. A partial
 * native copy leaves the faultable tail and offset ownership to the caller. */
#if BOAROS_MAX_CPUS == 1 && defined(__riscv) && !BOAROS_COST_DIAGNOSTICS
/* A short record plus its header may straddle three cache pages. */
#define KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES (2U * BOAROS_PAGE_SIZE)
#elif BOAROS_MAX_CPUS == 1
#define KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES 4096U
#else
#define KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES (64U * 1024U)
#endif
/* Maximum bytes copied before releasing a remote address-space borrow. */
#define KERNEL_PAGE_CACHE_WORKER_COPY 4096U
#define KERNEL_PAGE_CACHE_SHORT_WRITE (BOAROS_PAGE_SIZE == 4096U ? 4096U : 1024U)
size_t kernel_page_cache_try_read_worker(const struct kernel_vfs_file *,
    uint64_t position, struct kernel_mm *, uint64_t address, size_t length);
size_t kernel_page_cache_try_read_user(const struct kernel_vfs_file *backing,
    uint64_t position, struct kernel_mm *, uint64_t address,
    size_t length, bool *complete);
#if defined(__riscv) && BOAROS_MAX_CPUS > 1
bool kernel_page_cache_try_read_exact(const struct kernel_vfs_file *, uint64_t position,
    struct kernel_mm *, const struct kernel_uaccess_iovec *, unsigned vectors, size_t length);
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
/* Borrow only the demand page. Optional neighbours share its disk submission. */
enum kernel_page_cache_status kernel_page_cache_get_forward_page(
    struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t,
    struct kernel_page_cache_read_page *, enum kernel_page_cache_fault_window);
enum kernel_page_cache_status kernel_page_cache_get_demand_page(
    struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t,
    struct kernel_page_cache_read_page *, unsigned pages);
#endif
void kernel_page_cache_put_batch(
    struct kernel_page_cache *cache,
    struct kernel_page_cache_read_page *pages,
    size_t count);

struct kernel_page_cache_range_statistics {
    uint64_t cached, dirty, writeback, evicted, recently_evicted;
};
void kernel_page_cache_range_statistics(struct kernel_page_cache *,
    struct kernel_vfs_node *, uint64_t first, uint64_t last,
    struct kernel_page_cache_range_statistics *);
int kernel_page_cache_enable_shadows(struct kernel_page_cache *);
/* The VFS calls this before a node address can be reused. */
void kernel_page_cache_forget_node(struct kernel_page_cache *,
    struct kernel_vfs_node *);
/* The successful batch entry keeps the mapped payload alive until put. */
const void *kernel_page_cache_read_data(const struct kernel_page_cache_read_page *);
/* The caller holds the batch borrows and starts inside its first valid page. */
const void *kernel_page_cache_read_span(const struct kernel_page_cache_read_page *,
    size_t count, size_t start, size_t limit, size_t *length, size_t *used);
#if defined(__riscv) || (defined(__loongarch__) && BOAROS_MAX_CPUS > 1)
/* Collect the full-page prefix while the caller holds the cache borrows. */
unsigned kernel_page_cache_read_data_prefix(const struct kernel_page_cache_read_page *,
    const void **data, unsigned count);
#endif

/* The returned data is valid for the lifetime of the physical-page reference. */
enum kernel_page_cache_status kernel_page_cache_lookup_nowait(
    struct kernel_page_cache *, const struct kernel_vfs_file *,
    uint64_t position,uint64_t *address,size_t *valid,int no_reuse,size_t prefetch,const void **data);
/* 只借用当前已完成页；装入、resize或截断中的条目返回BUSY。 */
int kernel_page_cache_resident(struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t index);
void kernel_page_cache_cold(struct kernel_page_cache *,struct kernel_vfs_node *,uint64_t index,uint64_t physical);
/* Search a backend hole or unwritten run without loading pages. End is the
 * no-match sentinel. Caller excludes concurrent mapping writeback. */
uint64_t kernel_page_cache_seek_sparse(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t start, uint64_t end, bool seek_hole, bool unwritten);
enum kernel_page_cache_status kernel_page_cache_lookup(
    struct kernel_page_cache *cache,
    const struct kernel_vfs_file *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes);
enum kernel_page_cache_status kernel_page_cache_lookup_ready(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t page_index, uint64_t *physical_address, size_t *valid_bytes,
    int no_reuse);

/* Take physical references to a contiguous resident prefix, clipped to EOF.
 * The caller holds the inode read qualification and provides space for
 * ceil((page_offset + length) / PAGE_SIZE) addresses (bounded by READY_WINDOW).
 * A zero return takes no references and submits no read. */
size_t kernel_page_cache_acquire_read_prefix(struct kernel_page_cache *,
    const struct kernel_vfs_file *, uint64_t position, size_t length,
    uint64_t *addresses, int no_reuse);

/* Selected bits are offsets from first. Return READY pages with one physical
 * reference per bit, in index order. Return no owners if required bits miss.
 * Optional bindings record entries by bit index, valid while the caller
 * keeps both the file I/O qualification and each acquired page reference. */
#define KERNEL_PAGE_CACHE_READY_WINDOW (65536U / BOAROS_PAGE_SIZE)
struct kernel_page_cache_alias_binding;
unsigned kernel_page_cache_acquire_ready(struct kernel_page_cache *,
    const struct kernel_vfs_file *, uint64_t first, unsigned selected,
    uint64_t *addresses, unsigned capacity, unsigned required,
    struct kernel_page_cache_alias_binding *);

enum kernel_page_cache_status kernel_page_cache_alias_attach(
    struct kernel_page_cache *cache, const struct kernel_vfs_file *file,
    uint64_t page_index, uint64_t physical_address,
    struct kernel_page_cache_alias *alias, void *owner,
    uint64_t virtual_address,
    int (*rearm)(void *owner, uint64_t virtual_address));
struct kernel_page_cache_alias_binding {
    struct kernel_page_cache_entry *entry;
    struct kernel_page_cache_alias *alias;
    uint64_t physical_address;
};
/* Each selected bit indexes its binding. An entry captured during READY
 * acquisition can be reused; an uncaptured demand page uses an index lookup. */
void kernel_page_cache_alias_attach_window(struct kernel_page_cache *,
    const struct kernel_vfs_file *, uint64_t first, unsigned selected,
    const struct kernel_page_cache_alias_binding *);
/* 已有alias owner/借用下使用；额外借用覆盖锁外通知，不能从裸指针复活。 */
void kernel_page_cache_alias_hold(struct kernel_page_cache_alias *);
void kernel_page_cache_alias_put(struct kernel_page_cache_alias *);
void kernel_page_cache_retry_alias(struct kernel_page_cache_alias *);
/* Recheck thresholds after a progress-only caller releases backing locks. */
void kernel_page_cache_notify_pressure(struct kernel_page_cache *cache);
enum kernel_page_cache_status kernel_page_cache_request_writeback(struct kernel_page_cache *);
struct kernel_page_cache_resize { struct kernel_page_cache_entry *entry; uint64_t old_size; };
/* CPU0、文件操作门owner；prepare不持inode I/O，finish在关闭代次下收敛实际尺寸。
 * 未改变尺寸时只开放许可，不能清除旧内容。token不可复制，须覆盖后端结果。 */
int kernel_page_cache_resize_prepare(struct kernel_page_cache *,struct kernel_vfs_node *,
    uint64_t old_size,uint64_t target,struct kernel_page_cache_resize *);
void kernel_page_cache_resize_finish(struct kernel_page_cache_resize *,uint64_t actual);
void kernel_page_cache_alias_clone(struct kernel_page_cache_alias *target,
    const struct kernel_page_cache_alias *source, void *owner);
void kernel_page_cache_alias_detach(struct kernel_page_cache_alias *alias);
void kernel_page_cache_alias_detach_batch(struct kernel_page_cache_alias **, unsigned count);
/* 有借用时 detach 保留 entry 直到锁外 drain，MM 存储也须保持存活。
 * drain不持MM gate、inode I/O或raw，不能由当前在途回调等待自己。 */
void kernel_page_cache_alias_drain(struct kernel_page_cache_alias *alias);
void kernel_page_cache_alias_mark_dirty(struct kernel_page_cache_alias *alias);
/* The MM writer owns an empty leaf and its prepared tables. The inode
 * writer keeps the file extent and mapping epoch stable until publication. */
int kernel_page_cache_try_map_overwrite(struct kernel_vfs_node *, uint64_t offset,
    struct kernel_page_cache_alias *, uint64_t *physical);
/* Shared write faults reserve every valid EOF block before writable PTE
 * publication. An incomplete reservation is returned without granting writes. */
struct kernel_page_cache_reservation { struct file_write_reservation ticket;uint64_t offset,end; };
int kernel_page_cache_prepare_mapping_write(struct kernel_page_cache *,struct kernel_vfs_node *,
    uint64_t page_index,struct kernel_page_cache_reservation *);
/* Actual dirty publication holds the inode qualification; accept only marks
 * the borrowed range, without freeing or doing I/O. Finish later drops it. */
void kernel_page_cache_accept_mapping_write(struct kernel_vfs_node *,
    struct kernel_page_cache_reservation *);
/* Finish outside MM/inode qualifications, after actual writable publication. */
void kernel_page_cache_finish_mapping_write(struct kernel_page_cache *,struct kernel_vfs_node *,
    struct kernel_page_cache_reservation *,int accepted);
struct kernel_io_context;
/* 最终地址初始化，不能复制或跨任务归还；存活至end，覆盖entry及数据页。 */
struct kernel_page_cache_write_borrow {
    struct kernel_page_cache_entry *entry;
    struct kernel_io_context *owner;
    struct kernel_page_cache_write_borrow *registration, *next;
};
enum kernel_page_cache_status kernel_page_cache_alias_write_begin(
    struct kernel_page_cache_alias *, struct kernel_page_cache_write_borrow *);
void kernel_page_cache_write_end(struct kernel_page_cache_write_borrow *);
enum kernel_page_cache_status kernel_page_cache_wait_writable(
    struct kernel_page_cache *, const struct kernel_vfs_file *, uint64_t index, uint64_t physical);

int kernel_page_cache_writeback(struct kernel_page_cache *cache,
                                 struct kernel_vfs_node *node);
int kernel_page_cache_writeback_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end);
int kernel_page_cache_submit_range(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t start, uint64_t end, bool collect);
/* Best-effort writeback without waiting for data I/O or a range queue slot. */
void kernel_page_cache_hint_writeback(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t start, uint64_t end);
void kernel_page_cache_wait_range(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t start, uint64_t end);
/* 调用者保活 node/OFD，按后端策略就地处理或把请求交给 CPU0 队列。
 * 每个窗口最多 128 KiB；需要排队时 worker 借用实际 offset/写操作 guard，
 * 调用者持有这些资格并等待所有窗口结束。 */
int kernel_page_cache_writeback_range_borrowing(struct kernel_page_cache *,
    struct kernel_vfs_node *, uint64_t start, uint64_t end,
    const struct kernel_lock_guard *borrowed, bool prefer_mapped_for_sync);
/* Caller owns the inode mutation lock. Growth only touches the cached old
 * EOF tail; shrink follows mapping invalidation and removes out-of-range pages. */
void kernel_page_cache_truncate(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t new_size);

/* Inode write owner excludes writeback capture; caller first drains dirty
 * bytes in every intersecting page and closes its mmap publication epoch. */
/* Hint eviction: only clean, unmapped, unborrowed pages in this inode. */
/* The caller retains its file or inode throughout range eviction. */
void kernel_page_cache_dontneed(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t first, uint64_t last);
void kernel_page_cache_invalidate_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node, uint64_t start, uint64_t end);

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
/* A queue slot pins only the inode. The opaque cookie cancels unsubmitted
 * work; a published read retains its owners through completion/reset. */
struct kernel_page_cache_prediction { uint64_t cookie,end; };
/* end is the acknowledged page boundary (including already resident pages).
 * consumed is the first page not fully read by this sequential stream. */
struct kernel_page_cache_prediction kernel_page_cache_readahead(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t first,unsigned pages,uint64_t cookie,uint64_t consumed);
void kernel_page_cache_prefetch_explicit(struct kernel_page_cache *,
    struct kernel_vfs_node *,uint64_t first,unsigned pages);
void kernel_page_cache_cancel_readahead(struct kernel_page_cache *cache, uint64_t cookie);
#endif

/* RV boot publishes the CPU0 executor before secondary CPUs are online.
 * Its cleanup task starts the background threads once joining is possible. */
int kernel_page_cache_start_executor(struct kernel_page_cache *cache);
int kernel_page_cache_start_background(struct kernel_page_cache *cache);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
/* Mount owner opts in for a backend that can read on the executing CPU. */
void kernel_page_cache_enable_read_overlap(struct kernel_page_cache *cache);
#endif
int kernel_page_cache_start_worker(struct kernel_page_cache *cache);
void kernel_page_cache_stop_worker(struct kernel_page_cache *cache);

uint64_t kernel_page_cache_reclaim(struct kernel_page_cache *cache,
                                   uint64_t target_pages);
void kernel_page_cache_drop_clean(struct kernel_page_cache *cache);

enum kernel_page_cache_status kernel_page_cache_purge_mount(
    struct kernel_page_cache *cache,
    const struct kernel_vfs_mount *mount);

enum kernel_page_cache_status kernel_page_cache_invalidate_node(
    struct kernel_page_cache *cache,
    struct kernel_vfs_node *node);

void kernel_page_cache_get_statistics(
    const struct kernel_page_cache *cache,
    struct kernel_page_cache_statistics *statistics);

enum kernel_page_cache_status kernel_page_cache_destroy(
    struct kernel_page_cache *cache);
/* purge/destroy由CPU0独占生命周期owner调用：先结束外部来源/MM/别名/请求，
 * stop/join只结束worker，不替代这些调用者的存活保证。失败保留cache owner。 */

#endif
