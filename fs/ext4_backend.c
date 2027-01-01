#include <ext4_operation.h>
#include "lwext4_port.h"
#include "ext4_backend.h"
#include "fanotify_internal.h"
#include "vfs_internal.h"
#include "record_lock.h"

#include <kernel/cost.h>
#include <kernel/cpu.h>
#include <kernel/block.h>
#include <kernel/errno.h>
#include <kernel/file_mapping.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/page_cache.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/credentials.h>
#include <kernel/posix_acl.h>
#include <kernel/vfs.h>
#include <kernel/time.h>
#include <arch/context.h>

#include <ext4.h>
#include <ext4_bcache.h>
#include <ext4_blockdev.h>
#include <ext4_inode.h>
#include <ext4_fs.h>
#include <ext4_extent.h>
#include <ext4_journal.h>
#include <ext4_journal_memory.h>
#include <ext4_orphan.h>
#include <ext4_misc.h>
#include <ext4_super.h>
#include <ext4_types.h>
#include <ext4_xattr.h>
#include <string.h>

#include <stddef.h>
#include <stdint.h>

static struct lwext4_mount_adapter *adapters;
static uintptr_t adapter_serial;

/* lwext4 内部前缀不暴露给 VFS；路径缓冲随本次操作释放。 */
struct backend_path { struct kernel_heap *heap; char *value; };
static void backend_path_release(struct backend_path *path)
{
    if (path->value) kernel_heap_release(path->heap, path->value);
}
static int backend_path_make(struct lwext4_mount_adapter *adapter,
                            const char *path, struct backend_path *out)
{
    if (!path) return 0;
    size_t prefix = strlen(adapter->mount_point), length = strlen(path);
    if (length > SIZE_MAX - prefix) return -KERNEL_ENAMETOOLONG;
    out->heap = adapter->instance.heap;
    if (kernel_heap_allocate(out->heap, prefix + length, (void **)&out->value)
            != KERNEL_HEAP_STATUS_OK) return -KERNEL_ENOMEM;
    memcpy(out->value, adapter->mount_point, prefix);
    memcpy(out->value + prefix, path + 1, length);
    return 0;
}
#define BACKEND_PATH(adapter, path) \
    struct backend_path translated __attribute__((cleanup(backend_path_release))) = {0}; \
    int translated_status = backend_path_make(adapter, path, &translated); \
    if (translated_status) return translated_status; \
    path = translated.value

static void adapter_names(struct lwext4_mount_adapter *adapter)
{
    static const char digits[] = "0123456789abcdef";
    uintptr_t serial = ++adapter_serial;
    if (!serial) __builtin_trap();
    memcpy(adapter->device_name, "ext4-", 5);
    for (unsigned i = 0; i < sizeof(serial) * 2; i++)
        adapter->device_name[5 + i] = digits[(serial >> ((sizeof(serial) * 2 - 1 - i) * 4)) & 15];
    adapter->mount_point[0] = '/';
    size_t length = strlen(adapter->device_name);
    memcpy(adapter->mount_point + 1, adapter->device_name, length);
    adapter->mount_point[length + 1] = '/';
}

static int mount_error(const struct lwext4_mount_adapter *adapter);
static int prepare_journal_mount(struct lwext4_mount_adapter *adapter);
static void complete_sync_waiters(struct lwext4_mount_adapter *adapter);
static bool vfs_realtime(struct ext4_timestamp *now);
static int lwext4_error(int error);
static int ext4_acl_read(struct kernel_vfs_node *,const char *,void **,size_t *);
static bool ext4_access_acl_absent(const struct lwext4_node *,uint64_t *);
static int block_open(struct ext4_blockdev *device);
static int block_read(struct ext4_blockdev *device,
                      void *buffer,
                      uint64_t block,
                      uint32_t count);
static int block_write(struct ext4_blockdev *device,
                       const void *buffer,
                       uint64_t block,
                       uint32_t count);
static int block_write_batch(struct ext4_blockdev *device,
                            const struct kernel_block_span *spans, unsigned count);
static int block_close(struct ext4_blockdev *device);
static int block_flush(struct ext4_blockdev *device);
static int release_mount_storage(struct kernel_vfs_mount *mount);
static void queue_orphan(struct lwext4_mount_adapter *adapter,
                         struct lwext4_orphan *orphan);
static void release_orphan(struct lwext4_mount_adapter *adapter,
                           struct lwext4_orphan *orphan);
static int reserve_orphan(struct lwext4_mount_adapter *adapter,
                          struct lwext4_orphan **owner);
static int close_node_file(struct kernel_vfs_node *node);
static int cleanup_mount(struct kernel_vfs_mount *mount);
int kernel_vfs_mount_root(struct kernel_vfs_mount *mount,
                          struct kernel_block_device *block,
                          struct kernel_heap *heap,
                          struct kernel_page_cache *page_cache);
static int valid_utime_nsec(int64_t value);
static unsigned fill_stat(struct kernel_vfs_mount *mount,
                      struct ext4_sblock *superblock,
                      uint32_t inode_number,
                      struct ext4_inode *inode,
                      struct kernel_vfs_stat *stat);
static uint8_t dirent_type_from_ext4(uint8_t inode_type);
static int ext4_backend_unmount(struct kernel_vfs_mount *mount);
static int ext4_backend_statfs(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_statfs *stat);
static int ext4_backend_set_times(struct kernel_vfs_file *file,
                              const struct kernel_vfs_timespec times[2]);
static int ext4_backend_set_mode(struct kernel_vfs_file *file, uint32_t mode);
static int ext4_backend_set_owner(struct kernel_vfs_file *file, uint32_t uid, uint32_t gid);

static int ext4_backend_open(struct kernel_vfs_mount *mount,
                        const char *path, uint64_t inode_number,
                        uint32_t inode_mode,
                        struct kernel_vfs_file *file);
static int ext4_backend_create(struct kernel_vfs_mount *mount,
                          struct kernel_vfs_node *parent, const char *path,
                          uint32_t mode,
                          struct kernel_vfs_file *file,uint32_t umask);
static void ext4_backend_accessed(struct kernel_vfs_file *file);
static int ext4_backend_modified(struct kernel_vfs_file *file,
                              uint64_t offset, int append);
static int ext4_backend_stat(const struct kernel_vfs_file *file,
                     struct kernel_vfs_stat *stat);
static int ext4_backend_mkdir(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path,
                         uint32_t mode,uint32_t umask);
/* The namespace lock holds names, not cache-only registry ancestors. Pin the
 * indexed target before reclaim can rotate the tree or retire its last owner. */
static struct kernel_vfs_node *pin_linked_node(struct lwext4_mount_adapter *adapter, uint32_t inode)
{
    struct kernel_vfs_node *node = kernel_vfs_node_pin(&adapter->instance, inode);
    if (node && node->unlinked && kernel_vfs_node_release(&node)) __builtin_trap();
    return node;
}

static int ext4_backend_unlink(struct kernel_vfs_mount *mount,
                          uint64_t parent_inode, const char *path);
static int ext4_backend_rmdir(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path);
static void ext4_backend_release_unlinked(struct kernel_vfs_node *node);
static int ext4_backend_read_directory(struct kernel_vfs_file *, struct kernel_vfs_dir_batch *);
static int ext4_backend_pread(struct kernel_vfs_node *node,
                          uint64_t offset,
                          void *buffer,
                          size_t size,
                          size_t *bytes_read);
static int ext4_backend_writeback(struct kernel_vfs_node *node,
    struct file_write_span *spans, size_t count, struct file_writeback_wait *);

static struct kernel_vfs_backend ext4_backend, ext2_backend, ext3_backend;
static int ext4_check_domain(const struct kernel_vfs_node *node,
    const struct kernel_heap *heap, const struct physical_page_allocator *allocator)
{
    if (!node || !node->instance || !node->mount ||
        node->closed || node->retired || (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG ||
        (node->instance->ops != &ext4_backend && node->instance->ops != &ext2_backend &&
         node->instance->ops != &ext3_backend) ||
        node->mount->private_data != node->instance ||
        !kernel_page_cache_check_domain(node->instance->page_cache,heap,allocator)) return -KERNEL_EINVAL;
    return 0;
}

static void initialize_backend(void);
static int mount_error(const struct lwext4_mount_adapter *adapter)
{
    int error=__atomic_load_n(&adapter->mount_error,__ATOMIC_ACQUIRE);
    if (error) return error;
    struct ext4_fs *fs = adapter->device.fs;
    return !fs ? EOK : fs->jbd_journal ? __atomic_load_n(&fs->jbd_journal->error,__ATOMIC_ACQUIRE) :
        __atomic_load_n(&fs->nojournal_error,__ATOMIC_ACQUIRE);
}

static void journal_wake(struct kernel_wait_queue *queue)
{
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_wait_queue_wake_all(queue)) __builtin_trap();
}

static bool journal_progress_current(const struct lwext4_mount_adapter *adapter,
    const struct jbd_journal *journal, int error)
{
    return __atomic_load_n(&adapter->published_sealed, __ATOMIC_RELAXED) ==
            __atomic_load_n(&journal->sealed_sequence, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&adapter->published_durable, __ATOMIC_RELAXED) ==
            __atomic_load_n(&journal->durable_sequence, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&adapter->published_checkpoint, __ATOMIC_RELAXED) ==
            __atomic_load_n(&journal->checkpoint_sequence, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&adapter->published_ordered_release, __ATOMIC_RELAXED) ==
            __atomic_load_n(&journal->ordered_release_sequence, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&adapter->published_error, __ATOMIC_RELAXED) == error;
}

/* The journal state lock keeps the source snapshot stable. Unchanged
 * progress needs no waiter lock; concurrent publishers recheck there. */
static int journal_publish_locked(struct lwext4_mount_adapter *adapter)
{
    struct ext4_fs *fs = adapter->device.fs;
    struct jbd_journal *journal = fs ? fs->jbd_journal : NULL;
    if (!journal || !journal->grouped) return 0;
    int prior = __atomic_load_n(&adapter->published_error, __ATOMIC_RELAXED);
    int error = prior ? prior : mount_error(adapter);
    if (journal_progress_current(adapter, journal, error)) return 0;

    /* An already durable group needs no separate timer. Checkpoint the
     * prefix when its owner requests space, reaches the retention budget
     * or drains the mount. Evaluate pressure before taking the waiter lock. */
    bool ready = __atomic_load_n(&adapter->published_durable, __ATOMIC_RELAXED) !=
        journal->durable_sequence && jbd_journal_checkpoint_ready(journal);
    int wake_commit = 0, wake_checkpoint = 0, complete;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        if (adapter->published_error) error = adapter->published_error;
        if (journal_progress_current(adapter, journal, error)) return 0;
        int committed = adapter->published_durable != journal->durable_sequence;
        int reclaimed = adapter->published_checkpoint != journal->checkpoint_sequence;
        int failed = adapter->published_error != error;
        __atomic_store_n(&adapter->published_sealed, journal->sealed_sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&adapter->published_durable, journal->durable_sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&adapter->published_checkpoint, journal->checkpoint_sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&adapter->published_ordered_release, journal->ordered_release_sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&adapter->published_error, error, __ATOMIC_RELAXED);
        complete = committed || failed;
        if (failed || (committed && ready)) {
            wake_checkpoint = !adapter->checkpoint_requested;
            adapter->checkpoint_requested = 1;
        }
        if (reclaimed || failed) {
            wake_commit = !adapter->journal_requested;
            adapter->journal_requested |= EXT4_JOURNAL_WORK_COMMIT;
        }
    }
    journal_wake(&adapter->journal_progress);
    if (wake_checkpoint) journal_wake(&adapter->checkpoint_work);
    if (wake_commit) journal_wake(&adapter->journal_work);
    return complete;
}

static void backend_unlock(void *lock)
{
    struct lwext4_mount_adapter *adapter = (void *)((char *)lock -
        offsetof(struct lwext4_mount_adapter, backend_lock));
    struct kernel_io_context *context = kernel_io_context_current();
    int changed=0;
    if (context->backend_depth==1 && !context->backend_read) {
        /* An ordinary metadata edit advances no completion sequence. Each
         * progress owner checks its own publication before leaving the
         * backend. Only a change needs the coherent journal snapshot. */
        struct ext4_fs *fs = adapter->device.fs;
        struct jbd_journal *journal = fs ? fs->jbd_journal : NULL;
        if (journal && !journal_progress_current(adapter, journal, mount_error(adapter))) {
            boaros_lwext4_state_read_lock(lock);
            changed=journal_publish_locked(adapter);
            boaros_lwext4_state_unlock(lock);
        }
    }
    boaros_lwext4_unlock(lock);
    if (changed) complete_sync_waiters(adapter);
}

static void journal_request_flags(struct lwext4_mount_adapter *adapter, unsigned work)
{
    int wake_commit = 0, wake_checkpoint = 0;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        if (work & EXT4_JOURNAL_WORK_COMMIT) {
            wake_commit = !adapter->journal_requested;
            adapter->journal_requested |= work &
                (EXT4_JOURNAL_WORK_COMMIT | EXT4_JOURNAL_WORK_JOIN_TIMES);
        }
        if (work & EXT4_JOURNAL_WORK_CHECKPOINT) {
            wake_checkpoint = !adapter->checkpoint_requested;
            adapter->checkpoint_requested = 1;
        }
    }
    if (wake_commit) journal_wake(&adapter->journal_work);
    if (wake_checkpoint) journal_wake(&adapter->checkpoint_work);
}

static void journal_stop_workers(struct lwext4_mount_adapter *adapter)
{
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        adapter->journal_stopping = 1;
    }
    journal_wake(&adapter->journal_work);
    journal_wake(&adapter->checkpoint_work);
    journal_wake(&adapter->journal_progress);
}

static void journal_idle(struct lwext4_mount_adapter *adapter, int checkpoint, uint64_t deadline)
{
    struct kernel_wait_token token;
    int needed;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        needed = !adapter->journal_stopping &&
            !(checkpoint ? adapter->checkpoint_requested : adapter->journal_requested);
        if (needed && kernel_wait_prepare(checkpoint ? &adapter->checkpoint_work :
            &adapter->journal_work, deadline, 0, &token)) __builtin_trap();
    }
    if (needed) {
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
}

static int journal_await_start(struct lwext4_mount_adapter *adapter,int checkpoint)
{
    for(;;) {
        struct kernel_wait_token token;
        {
            KERNEL_TASK_LOCK_SCOPE(guard,&adapter->journal_control);
            if(adapter->journal_stopping)return 0;
            if(adapter->journal_started)return 1;
            if(kernel_wait_prepare(checkpoint?&adapter->checkpoint_work:&adapter->journal_work,
                0,0,&token))__builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if(kernel_wait_park(&token,&reason) || kernel_wait_finish(&token))__builtin_trap();
    }
}
static void retire_freed_inode(struct lwext4_mount_adapter *adapter, uint32_t inode,
    struct kernel_vfs_node *live)
{
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    if (live) live->unlinked = live->retired = 1;
    /* 失败 close 的旧 handle 不再进入 inode 索引。真正释放 inode 时
     * 同时退休它的待清理状态，不能在该 inode 复用后再截断新所有者。 */
    for (struct kernel_vfs_node *node = adapter->instance.cleanup_nodes; node; node = node->next) {
        if (node->inode == inode) {
            ((struct lwext4_node *)node)->write_completion = 0;
            node->retired = 1;
        }
    }
}

static int free_orphan_inode(struct lwext4_mount_adapter *adapter,uint32_t inode)
{
    int result=ext4_orphan_free(adapter->mount_point,inode);
    if (!result) retire_freed_inode(adapter, inode, NULL);
    return result;
}

static int prepare_journal_mount(struct lwext4_mount_adapter *adapter)
{
    struct ext4_fs *fs = adapter->device.fs;
    int result = EOK;
    if (!fs->jbd_journal) {
        if (fs->jbd_fs)
            result = ext4_journal_stop(adapter->mount_point);
        if (result == EOK) result = ext4_recover(adapter->mount_point);
        if (result == EOK) result = ext4_orphan_validate(fs);
        if (result == EOK) {
            result = !adapter->instance.read_only && kernel_cpu_get_boot_count() == 1 ?
                ext4_journal_start_clean(adapter->mount_point) : ext4_journal_start(adapter->mount_point);
            /* A failed start may retain recovery storage. Its physical owner
             * exists before the first I/O and stays charged through cleanup. */
            if (fs->jbd_journal && fs->jbd_journal->memory) {
                struct jbd_memory_account account={adapter->instance.writeback.domain,
                    kernel_writeback_domain_get,kernel_writeback_domain_put,kernel_writeback_domain_memory};
                jbd_memory_set_account(fs->jbd_journal->memory,&account);
            }
        }
    }
    if (result == EOK) result = ext4_orphan_recover(adapter->mount_point);
    if (result == EOK)
        adapter->recovery_pending = 0U;
    else if (result != ENOMEM && result != ENOSPC)
        __atomic_store_n(&adapter->mount_error,result,__ATOMIC_RELEASE);
    return result;
}

static bool vfs_realtime(struct ext4_timestamp *now)
{
    uint64_t nanoseconds;
    if (!kernel_time_is_initialized()) return false;
    nanoseconds = kernel_time_realtime_ns();
    now->seconds = (int64_t)(nanoseconds / UINT64_C(1000000000));
    now->nanoseconds = (uint32_t)(nanoseconds % UINT64_C(1000000000));
    return true;
}

/* SMP readers share the mount lock; a single-hart build only needs IRQ
 * exclusion for these nonblocking updates. Final node releases stay outside. */
#if BOAROS_MAX_CPUS > 1
#define TIMESTAMP_SCOPE(name, adapter) KERNEL_RAW_SCOPE(name, &(adapter)->timestamp_lock)
#else
#define TIMESTAMP_SCOPE(name, adapter) KERNEL_IRQ_SCOPE(name); (void)(adapter)
#endif

enum { EXT4_NAME_CHUNKS=128, EXT4_NAME_SETS=64, EXT4_NAME_WAYS=4, EXT4_NAME_EPOCHS=256 };
struct ext4_cached_name {
    uint64_t epoch;
    uint32_t parent, inode, hash;
    uint8_t length;
    char name[43];
};
union ext4_name_chunk {
    struct ext4_cached_name sets[EXT4_NAME_SETS][EXT4_NAME_WAYS];
    union ext4_name_chunk *next;
};
struct ext4_name_cache {
    uint64_t epochs[EXT4_NAME_EPOCHS];
    unsigned chunks, allocated, victim;
    union ext4_name_chunk *table[EXT4_NAME_CHUNKS];
};
_Static_assert(sizeof(union ext4_name_chunk)==16384,"ext4 name cache allocation unit");

static void ext4_name_cache_init(struct lwext4_mount_adapter *adapter)
{
    struct kernel_heap *heap=adapter->instance.heap;
    uint64_t budget=physical_page_total(heap->page_allocator)*BOAROS_PAGE_SIZE/256U;
    uint64_t chunks=budget/sizeof(union ext4_name_chunk);
    if (!chunks) return;
    if (chunks>EXT4_NAME_CHUNKS) chunks=EXT4_NAME_CHUNKS;
    struct ext4_name_cache *cache=NULL;
    if (!kernel_heap_allocate_zeroed_nosleep(heap,1,sizeof(*cache),(void **)&cache)) {
        cache->chunks=chunks;
        adapter->name_cache=cache;
    }
}

static void ext4_name_cache_reclaim(struct lwext4_mount_adapter *adapter)
{
    struct ext4_name_cache *cache=adapter->name_cache;
    if (!cache) return;
    union ext4_name_chunk *discard=NULL;
    {
        TIMESTAMP_SCOPE(guard,adapter);
        for (unsigned i=0;i<cache->chunks && cache->allocated;i++) {
            union ext4_name_chunk *chunk=cache->table[i];
            if (!chunk) continue;
            cache->table[i]=NULL;
            cache->allocated--;
            chunk->next=discard;
            discard=chunk;
        }
    }
    while (discard) {
        union ext4_name_chunk *next=discard->next;
        kernel_heap_release(adapter->instance.heap,discard);
        discard=next;
    }
}

static uint32_t ext4_name_hash(uint32_t parent,const char *name,size_t length)
{
    uint32_t hash=UINT32_C(2166136261)^parent;
    for (size_t i=0;i<length;i++) hash=(hash^(uint8_t)name[i])*UINT32_C(16777619);
    return hash^(hash>>16);
}

static uint64_t ext4_name_epoch(const struct ext4_name_cache *cache,uint32_t parent)
{ return __atomic_load_n(&cache->epochs[parent%EXT4_NAME_EPOCHS],__ATOMIC_ACQUIRE); }

static inline unsigned ext4_name_bucket(const struct ext4_name_cache *cache,uint32_t hash)
{
    /* Map the full hash uniformly into the budgeted number of sets. */
    return ((uint64_t)hash*(cache->chunks*EXT4_NAME_SETS))>>32;
}

static bool ext4_name_matches(const struct ext4_cached_name *entry,uint32_t parent,
    uint64_t epoch,uint32_t hash,const char *name,size_t length)
{
    return entry->hash==hash && entry->parent==parent && entry->epoch==epoch &&
        entry->length==length && !memcmp(entry->name,name,length);
}

static uint32_t ext4_name_cached(const struct ext4_name_cache *cache,uint32_t parent,
    uint64_t epoch,uint32_t hash,const char *name,size_t length)
{
    unsigned bucket=ext4_name_bucket(cache,hash);
    union ext4_name_chunk *chunk=cache->table[bucket/EXT4_NAME_SETS];
    if (!chunk) return 0;
    const struct ext4_cached_name *set=chunk->sets[bucket%EXT4_NAME_SETS];
    for (unsigned i=0;i<EXT4_NAME_WAYS;i++)
        if (ext4_name_matches(&set[i],parent,epoch,hash,name,length)) return set[i].inode;
    return 0;
}

static void ext4_name_remember(struct lwext4_mount_adapter *adapter,uint32_t parent,
    uint64_t epoch,uint32_t hash,const char *name,size_t length,uint32_t inode)
{
    struct ext4_name_cache *cache=adapter->name_cache;
    unsigned bucket=ext4_name_bucket(cache,hash);
    union ext4_name_chunk **slot=&cache->table[bucket/EXT4_NAME_SETS],*candidate=NULL;
    for (;;) {
        {
            TIMESTAMP_SCOPE(guard,adapter);
            if (epoch!=ext4_name_epoch(cache,parent)) break;
            if (!*slot && candidate) {
                *slot=candidate;
                candidate=NULL;
                cache->allocated++;
            }
            if (*slot) {
                struct ext4_cached_name *set=(*slot)->sets[bucket%EXT4_NAME_SETS];
                struct ext4_cached_name *entry=NULL;
                for (unsigned i=0;i<EXT4_NAME_WAYS;i++) {
                    if (ext4_name_matches(&set[i],parent,epoch,hash,name,length)) { entry=&set[i];break; }
                    if (!entry && (!set[i].inode || set[i].epoch!=ext4_name_epoch(cache,set[i].parent)))
                        entry=&set[i];
                }
                if (!entry) entry=&set[cache->victim++%EXT4_NAME_WAYS];
                entry->epoch=epoch;entry->parent=parent;entry->inode=inode;entry->hash=hash;
                entry->length=(uint8_t)length;
                memcpy(entry->name,name,length);
                break;
            }
        }
        if (kernel_heap_allocate_zeroed_nosleep(adapter->instance.heap,1,sizeof(*candidate),(void **)&candidate))
            return;
    }
    if (candidate) kernel_heap_release(adapter->instance.heap,candidate);
}

static int time_compare(struct ext4_timestamp a, struct ext4_timestamp b)
{
    if (a.seconds != b.seconds) return a.seconds < b.seconds ? -1 : 1;
    return (a.nanoseconds > b.nanoseconds) - (a.nanoseconds < b.nanoseconds);
}

static void publish_relatime_due(struct lwext4_node *node)
{
    struct ext4_timestamp atime=node->times[0];
    int modified=time_compare(node->times[1],atime)>=0 ||
                 time_compare(node->times[2],atime)>=0;
    /* The ext4 timestamp range leaves room for the 24-hour threshold.
     * INT64_MIN means that mtime or ctime already makes the update due. */
    __atomic_store_n(&node->relatime_due,modified ? INT64_MIN : atime.seconds+86400,
                     __ATOMIC_RELEASE);
}

static struct ext4_timestamp normalize_time(struct lwext4_node *node,
                                            unsigned field, struct ext4_timestamp time)
{
    int extended = node->extra_times & (1U << field);
    int64_t maximum = extended ? INT64_C(15032385535) : INT32_MAX;
    if (time.seconds <= INT32_MIN) { time.seconds = INT32_MIN; time.nanoseconds = 0; }
    if (time.seconds >= maximum) { time.seconds = maximum; time.nanoseconds = 0; }
    if (!extended) time.nanoseconds = 0;
    return time;
}

static void time_unlink_dirty(struct lwext4_node *node)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->node.instance);
    *node->dirty_previous = node->dirty_next;
    if (node->dirty_next) node->dirty_next->dirty_previous = node->dirty_previous;
    else adapter->dirty_times_tail = node->dirty_previous;
    node->dirty_previous = 0;
    node->dirty_next = 0;
    if (!adapter->dirty_times_count) __builtin_trap();
    adapter->dirty_times_count--;
    if (!adapter->dirty_times) adapter->times_deadline = 0;
}

static void time_append_dirty(struct lwext4_node *node)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->node.instance);
    if (!adapter->dirty_times_tail) adapter->dirty_times_tail = &adapter->dirty_times;
    node->dirty_previous = adapter->dirty_times_tail;
    *adapter->dirty_times_tail = node;
    adapter->dirty_times_tail = &node->dirty_next;
    adapter->dirty_times_count++;
}

static struct kernel_vfs_node *time_drop_dirty(struct lwext4_node *node)
{
    if (node->dirty_fields || !node->dirty_previous) return NULL;
    time_unlink_dirty(node);
    return &node->node;
}

static inline void ext4_stat_seq_begin(struct lwext4_node *node)
{
    __atomic_store_n(&node->stat_seq, node->stat_seq + 1U, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_ACQ_REL);
}

static inline void ext4_stat_seq_end(struct lwext4_node *node)
{
    __atomic_store_n(&node->stat_seq, node->stat_seq + 1U, __ATOMIC_RELEASE);
}

/* Caller holds timestamp_lock. The acquired list pin is atomic; wakeups and
 * final node releases stay outside this short cross-hart publication. */
static inline int time_update_locked(struct lwext4_node *node, unsigned fields,
    const struct ext4_timestamp *values, bool shared_value, bool clear_queried)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->node.instance);
    int notify = 0;
    unsigned changed=0;
    bool seq_open = false;
    for (unsigned i = 0; i < 3; i++) if (fields & (1U << i)) {
        struct ext4_timestamp value = normalize_time(node, i, values[shared_value ? 0 : i]);
        if (!time_compare(node->times[i], value)) continue;
        if (!seq_open) { ext4_stat_seq_begin(node); seq_open = true; }
        node->times[i] = value;
        changed=1;
        if (!++node->time_version[i]) __builtin_trap();
        node->dirty_fields |= 1U << i;
    }
    if (clear_queried) {
        if (!seq_open) { ext4_stat_seq_begin(node); seq_open = true; }
        __atomic_store_n(&node->time_queried, 0U, __ATOMIC_RELAXED);
    }
    if (seq_open) ext4_stat_seq_end(node);
    if (changed) publish_relatime_due(node);
    if (node->dirty_fields && !node->dirty_previous) {
        if (kernel_vfs_node_acquire(&node->node)) __builtin_trap();
        time_append_dirty(node);
        if (!adapter->times_deadline) {
            adapter->times_deadline = kernel_time_monotonic_ns() + UINT64_C(100000000);
            notify = adapter->journal_started;
        }
    }
    return notify;
}

static int time_dirty_locked(struct lwext4_node *node, unsigned fields,
                             struct ext4_timestamp now)
{ return time_update_locked(node, fields, &now, true, false); }

static void time_notify(struct lwext4_mount_adapter *adapter, int notify)
{
    if (!notify) return;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        adapter->journal_requested |= EXT4_JOURNAL_WORK_COMMIT;
    }
    journal_wake(&adapter->journal_work);
}

static void time_dirty(struct lwext4_node *node, unsigned fields,
                        struct ext4_timestamp now)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->node.instance);
    int notify;
    {
        TIMESTAMP_SCOPE(times, adapter);
        notify = time_dirty_locked(node, fields, now);
    }
    time_notify(adapter, notify);
}

static uint64_t time_deadline(struct lwext4_mount_adapter *adapter)
{
    TIMESTAMP_SCOPE(times, adapter);
    return adapter->times_deadline;
}

struct lwext4_staged_inode {
    struct lwext4_staged_inode *next;
    struct lwext4_node *node;
    struct jbd_journal *journal;
    struct ext4_timestamp values[3];
    uint64_t versions[3];
    uint64_t file_size, file_position;
    unsigned fields;
    bool restore_file;
    bool keep_directory_mapping;
};

/* Caller holds the timestamp qualification. */
static void advance_metadata_epoch_seq(struct lwext4_node *node)
{
    uint64_t next=node->metadata_epoch+1U;
    if (!next) __builtin_trap();
    __atomic_store_n(&node->metadata_epoch,next,__ATOMIC_RELEASE);
}

static void advance_metadata_epoch(struct lwext4_node *node)
{
    ext4_stat_seq_begin(node);
    advance_metadata_epoch_seq(node);
    ext4_stat_seq_end(node);
}

static struct lwext4_staged_inode *stage_inode(struct lwext4_mount_adapter *adapter,
    void *owner,uint32_t inode)
{
    struct ext4_operation *operation=ext4_current_operation(adapter->device.fs);
    if (!operation) __builtin_trap();
    for (struct lwext4_staged_inode *record=operation->staged_inodes;record;record=record->next)
        if (record->node->node.inode==inode) {
            if (owner && owner!=&record->node->node) __builtin_trap();
            return record;
        }
    struct kernel_vfs_node *pin=owner?NULL:kernel_vfs_node_pin(&adapter->instance,inode);
    struct kernel_vfs_node *base=owner?owner:pin;
    if (base && (base->instance!=&adapter->instance || base->inode!=inode)) __builtin_trap();
    struct lwext4_staged_inode *record=NULL;
    if (base) {
        struct jbd_journal *journal=adapter->device.fs->jbd_journal;
        record=journal?jbd_journal_alloc(journal,sizeof(*record)):ext4_user_calloc(1,sizeof(*record));
        if (!record) {
            /* Nonjournal bytes can already be modified on this failure.
             * There is no record left to invalidate at completion. */
            { TIMESTAMP_SCOPE(snapshot,adapter);advance_metadata_epoch((struct lwext4_node *)base); }
            if (!operation->error) operation->error=ENOMEM;
            if (operation->trans && !operation->trans->error) operation->trans->error=ENOMEM;
        } else {
            *record=(struct lwext4_staged_inode){.next=operation->staged_inodes,
                .node=(struct lwext4_node *)base,.journal=journal};
            /* Transfer the lookup pin to the staged record. An explicitly
             * supplied owner remains borrowed from the caller. */
            if (pin) pin = NULL;
            else if (kernel_vfs_node_acquire(base)) __builtin_trap();
            operation->staged_inodes=record;
        }
    }
    if (pin && kernel_vfs_node_release(&pin)) __builtin_trap();
    return record;
}
static bool inode_changed(void *context,uint32_t inode)
{
    struct lwext4_mount_adapter *adapter=context;
    struct ext4_name_cache *cache=adapter->name_cache;
    if (cache) {
        /* Directory edits call the observer before changing name records.
         * The directory writer stays held until transaction completion. */
        if (__atomic_fetch_add(&cache->epochs[inode%EXT4_NAME_EPOCHS],1,__ATOMIC_RELEASE)==UINT64_MAX)
            __builtin_trap();
    }
    struct lwext4_staged_inode *record = stage_inode(context,NULL,inode);
    if (record) record->keep_directory_mapping=false;
    return record!=NULL;
}

static int track_nested_file(void *context, ext4_file *file)
{
    struct kernel_vfs_node *node = file->time_owner;
    if (file != lwext4_node_file(node))
        return EOK;
    struct lwext4_staged_inode *record = stage_inode(context, node, file->inode);
    if (!record) return ENOMEM;
    if (!record->restore_file) {
        record->file_size = file->fsize;
        record->file_position = file->fpos;
        record->restore_file = true;
    }
    return EOK;
}

static void time_stage(void *context,void *owner,uint32_t inode,unsigned fields,
    const struct ext4_timestamp values[3])
{
    struct lwext4_mount_adapter *adapter=context;
    struct lwext4_staged_inode *record=stage_inode(adapter,owner,inode);
    if (record) record->keep_directory_mapping = !!(fields & EXT4_TIME_KEEP_DIRECTORY_MAPPING);
    if (record && (record->node->node.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG) {
        TIMESTAMP_SCOPE(times,adapter);
        for (unsigned i=0;i<3;i++) if (fields&(1U<<i)) {
            record->values[i]=values[i];
            record->versions[i]=record->node->time_version[i];
        }
        record->fields|=fields;
    }
}

static void time_finish(void *context, void *staged_inodes, bool accepted)
{
    struct lwext4_mount_adapter *adapter = context;
    struct lwext4_staged_inode *record = staged_inodes;
    while (record) {
        struct lwext4_staged_inode *next = record->next;
        struct lwext4_node *node = record->node;
        struct kernel_vfs_node *dirty_pin, *staged_pin = &node->node;
        /* A nested operation can finish before its journal owner decides
         * whether to commit. Restore the live handle with the inode on abort. */
        if (!accepted && record->restore_file) {
            ext4_file *file = lwext4_node_file(staged_pin);
            file->fsize = record->file_size;
            file->fpos = record->file_position;
        }
        {
            TIMESTAMP_SCOPE(times, adapter);
            /* Invalidate even after abort: nonjournal failures may have an
             * accepted prefix. No candidate attributes are ever published. */
            struct lwext4_directory_mapping *mapping = node->directory_mapping;
            bool reuse = accepted && record->keep_directory_mapping && mapping &&
                mapping->epoch == node->metadata_epoch;
            ext4_stat_seq_begin(node);
            advance_metadata_epoch_seq(node);
            if (reuse) {
                /* A new name makes previous misses stale. The same inode
                 * image still describes the directory block mapping. */
                mapping->misses[0].length = mapping->misses[1].length = 0;
                __atomic_store_n(&mapping->recent_misses, 0, __ATOMIC_RELAXED);
                mapping->epoch = node->metadata_epoch;
            }
            unsigned changed=0;
            for (unsigned i = 0; i < 3; i++) {
                if (!accepted || !(record->fields & (1U << i)) ||
                    record->versions[i] != node->time_version[i]) continue;
                node->times[i] = record->values[i];
                changed=1;
                if (!++node->time_version[i]) __builtin_trap();
                node->dirty_fields &= ~(1U << i);
            }
            ext4_stat_seq_end(node);
            if (changed) publish_relatime_due(node);
            dirty_pin = time_drop_dirty(node);
        }
        if (record->journal) jbd_journal_free(record);
        else ext4_user_free(record);
        if (dirty_pin && kernel_vfs_node_release(&dirty_pin)) __builtin_trap();
        if (kernel_vfs_node_release(&staged_pin)) __builtin_trap();
        record = next;
    }
}

static unsigned ext4_backend_pending_times(struct kernel_vfs_node *base,
                                            struct ext4_timestamp times[3])
{
    struct lwext4_node *node = (struct lwext4_node *)base;
    struct lwext4_mount_adapter *adapter = lwext4_instance(base->instance);
    TIMESTAMP_SCOPE(guard, adapter);
    memcpy(times, node->times, sizeof(node->times));
    return node->dirty_fields;
}

static void ext4_backend_finish_times(struct kernel_vfs_node *base, unsigned fields,
                                      const struct ext4_timestamp times[3], int result)
{
    if (result) return;
    struct lwext4_node *node = (struct lwext4_node *)base;
    struct lwext4_mount_adapter *adapter = lwext4_instance(base->instance);
    struct kernel_vfs_node *dirty_pin;
    {
        TIMESTAMP_SCOPE(guard, adapter);
        for (unsigned i = 0; i < 3; i++)
            if ((fields & (1U << i)) && !time_compare(node->times[i], times[i]))
                node->dirty_fields &= ~(1U << i);
        dirty_pin = time_drop_dirty(node);
    }
    if (dirty_pin && kernel_vfs_node_release(&dirty_pin)) __builtin_trap();
}

static unsigned time_snapshot(void *owner, struct ext4_timestamp times[3])
{ return owner ? ext4_backend_pending_times(owner, times) : 0; }

static void time_written(void *owner, unsigned fields,
                          const struct ext4_timestamp times[3], int result)
{ if (owner) ext4_backend_finish_times(owner, fields, times, result); }

static int writeback_times(struct kernel_vfs_node *node, bool wait)
{ return ext4_file_writeback_times(lwext4_node_file(node), wait); }

static int writeback_mount_times(struct lwext4_mount_adapter *adapter, bool wait,
    bool join_atime)
{
    size_t count;
    {
        TIMESTAMP_SCOPE(times, adapter);
        count = adapter->dirty_times_count;
    }
    if (join_atime && count>8) count=8;
    int result = EOK;
    while (count--) {
        struct kernel_vfs_node *node;
        bool reclaiming;
        {
            TIMESTAMP_SCOPE(times, adapter);
            struct lwext4_node *head = adapter->dirty_times;
            if (!head || (join_atime && head->dirty_fields!=EXT4_TIME_ATIME)) break;
            reclaiming = head->reclaiming_dirty;
            /* Growing files already owe an inode update. Keep their dirty
             * timestamps for admission with the reserved data. Explicit
             * sync and unmount still drain all timestamps. */
            bool with_data=!wait && (head->dirty_fields&EXT4_TIME_MTIME) &&
                __atomic_load_n(&head->delalloc.blocks,__ATOMIC_RELAXED);
            if (with_data || (reclaiming && !wait)) {
                /* Journal progress can be needed by the unlink itself. */
                if (!head->dirty_next) break;
                time_unlink_dirty(head);
                time_append_dirty(head);
                continue;
            }
            node = &head->node;
            if (kernel_vfs_node_acquire(node)) __builtin_trap();
        }
        {
            KERNEL_LOCK_SCOPE(io);
            if (reclaiming) kernel_vfs_node_lock(node, &io, 0);
            result = reclaiming && node->retired ? EOK : writeback_times(node, wait);
        }
        {
            TIMESTAMP_SCOPE(times, adapter);
            struct lwext4_node *current = (struct lwext4_node *)node;
            /* Newer RAM updates keep their pin without hiding other inodes
             * from this bounded flush pass. New entries join the tail. */
            if (!result && adapter->dirty_times == current && current->dirty_next) {
                time_unlink_dirty(current);
                time_append_dirty(current);
            }
        }
        if (result && result != EAGAIN) kernel_vfs_record_writeback_error(node, lwext4_error(result));
        if (kernel_vfs_node_release(&node)) __builtin_trap();
        if (result) break;
    }
    {
        TIMESTAMP_SCOPE(times, adapter);
        if (!adapter->dirty_times) adapter->times_deadline = 0;
        else if (!join_atime)
            adapter->times_deadline = kernel_time_monotonic_ns() + UINT64_C(100000000);
    }
    return result;
}

/* The node is still unpublished; its initial times and immutable format flags
 * become visible together when kernel_vfs_publish_node exposes it. */
static void initialize_times(struct kernel_vfs_node *base,
    struct lwext4_mount_adapter *adapter, struct ext4_inode *inode)
{
    struct lwext4_node *node = (struct lwext4_node *)base;
    node->extra_times=fill_stat(&adapter->instance.backend_mount,adapter->superblock,
        base->inode,inode,&node->metadata);
    node->metadata_seen=node->metadata_epoch;
    lwext4_node_file(base)->time_owner = base;
    lwext4_node_file(base)->delalloc = &node->delalloc;
    node->noatime = ext4_inode_has_flag(inode, EXT4_INODE_FLAG_NOATIME);
    node->synchronous = ext4_inode_has_flag(inode, EXT4_INODE_FLAG_SYNC);
    node->times[0] = (struct ext4_timestamp){node->metadata.atime.seconds,node->metadata.atime.nanoseconds};
    node->times[1] = (struct ext4_timestamp){node->metadata.mtime.seconds,node->metadata.mtime.nanoseconds};
    node->times[2] = (struct ext4_timestamp){node->metadata.ctime.seconds,node->metadata.ctime.nanoseconds};
    publish_relatime_due(node);
}


static int lwext4_error(int error)
{
    if (error == EOK) {
        return 0;
    }
    if (error < 0 || error > 4095) {
        return -KERNEL_EIO;
    }
    return -error;
}

/* The operation already owns the mount. A corrupt child may have no published
 * node, but its validated inode snapshot still supplies the handle identity. */
static void report_ext4_error(struct lwext4_mount_adapter *adapter, int error,
                              uint64_t inode, uint32_t generation)
{
    struct kernel_vfs_instance *instance = &adapter->instance;
    if (!(__atomic_load_n(&instance->fanotify_interest, __ATOMIC_ACQUIRE) & VFS_NOTIFY_FS_ERROR))
        return;
    const struct kernel_fanotify_ops *ops =
        __atomic_load_n(&instance->fanotify_ops, __ATOMIC_ACQUIRE);
    if (!ops) return;
    if (!inode) {
        ops->filesystem_error(instance, error, NULL, 0);
        return;
    }
    struct kernel_vfs_handle handle = {.inode = inode, .generation = generation};
    memcpy(handle.filesystem, adapter->device.fs->sb.uuid, sizeof(handle.filesystem));
    ops->filesystem_error(instance, error, &handle, KERNEL_VFS_HANDLE_EXT4);
}

static int ext4_node_io_error(struct kernel_vfs_node *node, int error)
{
    if (error == EIO || error == EUCLEAN)
        report_ext4_error(lwext4_instance(node->instance), error, node->inode,
                          ((struct lwext4_node *)node)->generation);
    return lwext4_error(error);
}

static int block_open(struct ext4_blockdev *device)
{
    struct lwext4_mount_adapter *adapter;

    if (device == 0 || device->bdif == 0) {
        return EINVAL;
    }
    adapter = device->bdif->p_user;
    if (adapter == 0 || adapter->block == 0) {
        return ENODEV;
    }
    return EOK;
}

static int block_read(struct ext4_blockdev *device,
                      void *buffer,
                      uint64_t block,
                      uint32_t count)
{
    struct lwext4_mount_adapter *adapter;
    uint64_t offset;
    uint64_t byte_count;
    enum kernel_block_status status;

    if (device == 0 || device->bdif == 0 ||
        (buffer == 0 && count != 0U)) {
        return EINVAL;
    }
    adapter = device->bdif->p_user;
    if (adapter == 0 || adapter->block == 0 ||
        block > UINT64_MAX / device->bdif->ph_bsize) {
        return EINVAL;
    }
    offset = block * device->bdif->ph_bsize;
    byte_count = (uint64_t)count * device->bdif->ph_bsize;
    if (byte_count > SIZE_MAX) {
        return EINVAL;
    }

    status = kernel_block_read_at(adapter->block,
                                  offset,
                                  buffer,
                                  (size_t)byte_count);
    switch (status) {
    case KERNEL_BLOCK_STATUS_OK:
        return EOK;
    case KERNEL_BLOCK_STATUS_NO_MEMORY:
        return ENOMEM;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED:
        return ENOTSUP;
    case KERNEL_BLOCK_STATUS_INVALID:
        return EINVAL;
    case KERNEL_BLOCK_STATUS_OUT_OF_RANGE:
    case KERNEL_BLOCK_STATUS_IO:
    case KERNEL_BLOCK_STATUS_TIMEOUT:
    case KERNEL_BLOCK_STATUS_STATE:
    default:
        return EIO;
    }
}

static int block_write(struct ext4_blockdev *device,
                       const void *buffer,
                       uint64_t block,
                       uint32_t count)
{
    struct lwext4_mount_adapter *adapter;
    uint64_t offset;
    uint64_t byte_count;
    enum kernel_block_status status;

    if (device == 0 || device->bdif == 0 ||
        (buffer == 0 && count != 0U)) {
        return EINVAL;
    }
    adapter = device->bdif->p_user;
    if (adapter == 0 || adapter->block == 0 ||
        block > UINT64_MAX / device->bdif->ph_bsize) {
        return EINVAL;
    }
    if (kernel_block_read_only(adapter->block)) {
        return EROFS;
    }
    offset = block * device->bdif->ph_bsize;
    byte_count = (uint64_t)count * device->bdif->ph_bsize;
    if (byte_count > SIZE_MAX) {
        return EINVAL;
    }

    status = kernel_block_write_at(adapter->block,
                                   offset,
                                   buffer,
                                   (size_t)byte_count);
    switch (status) {
    case KERNEL_BLOCK_STATUS_OK:
        return EOK;
    case KERNEL_BLOCK_STATUS_NO_MEMORY:
        return ENOMEM;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED:
    case KERNEL_BLOCK_STATUS_READ_ONLY:
        return EROFS;
    case KERNEL_BLOCK_STATUS_INVALID:
        return EINVAL;
    case KERNEL_BLOCK_STATUS_OUT_OF_RANGE:
    case KERNEL_BLOCK_STATUS_IO:
    case KERNEL_BLOCK_STATUS_TIMEOUT:
    case KERNEL_BLOCK_STATUS_STATE:
    default:
        return EIO;
    }
}

static int block_close(struct ext4_blockdev *device)
{
    return block_open(device);
}

static int block_write_array_next(const void *end, const void **cursor,
    struct kernel_block_span *span)
{
    const struct kernel_block_span *item = *cursor;
    if (item == end) return 0;
    *span = *item;
    *cursor = item + 1;
    return 1;
}

static int block_write_batch(struct ext4_blockdev *device,
                            const struct kernel_block_span *spans, unsigned count)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    if ((count && !spans) || count > (device->bdif->write_phase_bytes ?
            EXT4_WRITE_PHASE_SPANS : KERNEL_BLOCK_BATCH_MAX)) return EINVAL;
    bool phase = count > KERNEL_BLOCK_BATCH_MAX;
    if (device->bdif->write_phase_bytes && !phase) {
        size_t bytes = 0;
        for (unsigned i = 0; i < count; i++) {
            if (spans[i].size > EXT4_WRITE_BATCH_BYTES - bytes) {
                phase = true;
                break;
            }
            bytes += spans[i].size;
        }
    }
    enum kernel_block_status status = phase ?
        kernel_block_write_phase(adapter->block, block_write_array_next, spans + count, spans) :
        kernel_block_write_batch(adapter->block, spans, count);
    switch (status) {
    case KERNEL_BLOCK_STATUS_OK: return EOK;
    case KERNEL_BLOCK_STATUS_NO_MEMORY: return ENOMEM;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED:
    case KERNEL_BLOCK_STATUS_READ_ONLY: return EROFS;
    case KERNEL_BLOCK_STATUS_INVALID: return EINVAL;
    default: return EIO;
    }
}

static int block_write_batch_try_phase(struct ext4_blockdev *device,
    const struct kernel_block_span *spans, unsigned count)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    enum kernel_block_status status = kernel_block_try_write_phase(adapter->block,
        block_write_array_next, spans + count, spans);
    if (status == KERNEL_BLOCK_STATUS_NOT_SUBMITTED) return EAGAIN;
    if (status == KERNEL_BLOCK_STATUS_OK) return EOK;
    if (status == KERNEL_BLOCK_STATUS_NO_MEMORY) return ENOMEM;
    return EIO;
}

static int block_phase_next(const void *context, const void **cursor, struct kernel_block_span *span)
{
    (void)context;
    const struct ext4_block_write *io = *cursor;
    if (!io) return 0;
    *span = (struct kernel_block_span){io->offset, io->data, io->size};
    *cursor = io->next;
    return 1;
}

static int block_write_phase(struct ext4_blockdev *device,
                            const struct ext4_block_write *first)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    switch (kernel_block_write_phase(adapter->block, block_phase_next, 0, first)) {
    case KERNEL_BLOCK_STATUS_OK: return EOK;
    case KERNEL_BLOCK_STATUS_NO_MEMORY: return ENOMEM;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED:
    case KERNEL_BLOCK_STATUS_READ_ONLY: return EROFS;
    default: return EIO;
    }
}

static int block_try_write_phase(struct ext4_blockdev *device,
                                const struct ext4_block_write *first)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    enum kernel_block_status status = kernel_block_try_write_phase(adapter->block,
        block_phase_next, NULL, first);
    if (status == KERNEL_BLOCK_STATUS_NOT_SUBMITTED) return EAGAIN;
    if (status == KERNEL_BLOCK_STATUS_NO_MEMORY) return ENOMEM;
    if (status != KERNEL_BLOCK_STATUS_OK) return EIO;
    kernel_block_note_writeback(adapter->block);
    return EOK;
}

static void block_read_error(struct block_read_span *span)
{
    switch (span->status) {
    case KERNEL_BLOCK_STATUS_OK: span->status = span->completed == span->size ? EOK : EIO; break;
    case KERNEL_BLOCK_STATUS_NO_MEMORY: span->status = ENOMEM; break;
    case KERNEL_BLOCK_STATUS_INVALID: span->status = EINVAL; break;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED: span->status = ENOTSUP; break;
    default: span->status = EIO; break;
    }
}
/* 错误转换只转发当前结果，禁止间接递归内联放大I/O栈。 */
static void __attribute__((noinline)) block_read_completed(void *context, unsigned index, const struct block_read_span *span)
{
    const struct block_read_completion *completion = context;
    struct block_read_span result = *span;
    block_read_error(&result);
    completion->complete(completion->context, index, &result);
}
static int block_read_batch(struct ext4_blockdev *device,
    struct block_read_span *spans, unsigned count, const struct block_read_completion *completion)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    if (count > KERNEL_BLOCK_BATCH_MAX || (count && !spans)) return EINVAL;
    for (unsigned i = 0; i < count; i++) spans[i].status = KERNEL_BLOCK_STATUS_NOT_SUBMITTED;
    const struct block_read_completion forward = {block_read_completed, (void *)completion};
    /* Successful block-layer results already have the filesystem's success
     * status. The outer block-device layer still checks completed lengths. */
    if (kernel_block_read_batch(adapter->block, spans, count, completion ? &forward : NULL) ==
        KERNEL_BLOCK_STATUS_OK) return EOK;
    int result = EOK;
    for (unsigned i = 0; i < count; i++) {
        block_read_error(&spans[i]);
        if (!result) result = spans[i].status;
    }
    return result;
}

static int block_flush(struct ext4_blockdev *device)
{
    struct lwext4_mount_adapter *adapter = device->bdif->p_user;
    struct kernel_block_device *block=adapter->block;
    struct kernel_block_device *disk=block->parent ? block->parent : block;
    /* The journal calls after this stage's writes complete. A concurrent
     * successful fence can satisfy this stage once it covers its epoch. */
    uint64_t epoch=kernel_block_note_writeback(block);
    switch (kernel_block_flush_through(disk, epoch)) {
    case KERNEL_BLOCK_STATUS_OK: return EOK;
    case KERNEL_BLOCK_STATUS_NO_MEMORY: return ENOMEM;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED: return ENOTSUP;
    default: return EIO;
    }
}

static uint64_t ext4_buffer_bytes(void *context)
{
    uint64_t total = 0;
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    for (struct lwext4_mount_adapter *adapter = adapters; adapter; adapter = adapter->next_adapter) {
        struct ext4_bcache *bc = adapter->device.bc;
        if (adapter->instance.heap == context && adapter->mounted && !adapter->instance.quiescing && bc)
            total += (uint64_t)__atomic_load_n(&bc->ref_blocks,__ATOMIC_ACQUIRE) * bc->itemsize;
    }
    return total;
}

int kernel_vfs_sync_block_device(struct kernel_block_device *device)
{
    KERNEL_SERVICE_SCOPE(service);
    if (!device) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *selected = NULL;
    kernel_task_lock_guard irq = {0};
    kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
    /* 设备的独占 mount claim 保证至多一个匹配实例。 */
    for (struct lwext4_mount_adapter *a = adapters; a; a = a->next_adapter)
        if (a->block == device && a->mount->state == VFS_MOUNT_STATE_LIVE) {
            selected = a;
            break;
        }
    if (!selected) { kernel_task_lock_release(&irq); return 0; }
    if (selected->instance.quiescing) { kernel_task_lock_release(&irq); return -KERNEL_EBUSY; }
    struct kernel_vfs_mount *view=selected->instance.views;
    if (!view || kernel_vfs_mount_view_acquire_locked(view)) {
        kernel_task_lock_release(&irq);return -KERNEL_EBUSY;
    }
    kernel_task_lock_release(&irq);
    int result=kernel_vfs_sync_mount(view,NULL);
    kernel_vfs_mount_view_release(view);
    return result;
}

static int release_mount_storage(struct kernel_vfs_mount *mount)
{
    struct lwext4_mount_adapter *adapter = mount->private_data;
    struct kernel_heap *heap = adapter->instance.heap;

    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        struct lwext4_mount_adapter **link = &adapters;
        while (*link && *link != adapter) link = &(*link)->next_adapter;
        if (*link) *link = adapter->next_adapter;
        if (!adapters && heap->page_allocator->buffer_context == heap) {
            heap->page_allocator->buffer_bytes = 0;
            heap->page_allocator->buffer_context = 0;
        }
    }
    if (adapter->physical_buffer != 0) {
        kernel_heap_release(heap, adapter->physical_buffer);
        adapter->physical_buffer = 0;
    }
    ext4_name_cache_reclaim(adapter);
    if (adapter->name_cache) kernel_heap_release(heap,adapter->name_cache);
    boaros_lwext4_lock_fini(&adapter->backend_lock);
    if (adapter->heap_bound) {
        boaros_lwext4_heap_unbind(heap);
        adapter->heap_bound = 0U;
    }

    kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
    if (adapter->block_claimed) kernel_block_release_claim(adapter->block, &adapter->instance.backend_mount);
    mount->private_data = 0;
    mount->source_name = 0;
    mount->id = 0U;
    mount->state = VFS_MOUNT_STATE_EMPTY;
    kernel_heap_release(heap, adapter);
    return 0;
}

static void queue_orphan(struct lwext4_mount_adapter *adapter,
                         struct lwext4_orphan *orphan)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    orphan->next = adapter->orphans;
    adapter->orphans = orphan;
}

static void release_orphan(struct lwext4_mount_adapter *adapter,
                           struct lwext4_orphan *orphan)
{
    kernel_heap_release(adapter->instance.heap, orphan);
}

static int reserve_orphan(struct lwext4_mount_adapter *adapter,
                          struct lwext4_orphan **owner)
{
    enum kernel_heap_status status;

    status = kernel_heap_allocate_zeroed(adapter->instance.heap,
                                         1U,
                                         sizeof(**owner),
                                         (void **)owner);
    if (status == KERNEL_HEAP_STATUS_OK) {
        (*owner)->orphan_freed = 1U;
        return 0;
    }
    return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM
                                              : -KERNEL_EIO;
}

static int ext4_backend_prepare_unmount(struct kernel_vfs_mount *mount)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *adapter = mount->private_data;
    struct lwext4_orphan **orphan_link;
    struct kernel_vfs_node **cleanup_link;
    int result;

    if (adapter->unmount_prepared) return 0;
    if (adapter->instance.external_files != kernel_vfs_internal_file_count(&adapter->instance))
        return -KERNEL_EBUSY;
    /* Each outstanding sync still borrows its file and mount. Leave the
     * completion workers alive until those callers have consumed the result. */
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        if (adapter->sync_waiters) return -KERNEL_EBUSY;
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        adapter->instance.quiescing = 1U;
    }
    /* 停止并等待本实例 worker；后续失败仍保持静止，不能重新发布可写挂载。 */
    if (adapter->instance.page_cache)
        kernel_page_cache_stop_worker(adapter->instance.page_cache);

    /* An uncertain journal/recovery failure still owns its cache and log.
     * Never mark that filesystem clean or recycle its adapter on a retry. */
    result = mount_error(adapter);
    if (result != EOK) return lwext4_error(result);
    if (adapter->recovery_pending) {
        result = prepare_journal_mount(adapter);
        if (result != EOK) return lwext4_error(result);
    }

    if (!mount->root_path) mount->state = VFS_MOUNT_STATE_CLEANUP;
    if (adapter->instance.page_cache != 0) {
        enum kernel_page_cache_status cache_status =
            kernel_page_cache_purge_mount(adapter->instance.page_cache, mount);

        if (cache_status != KERNEL_PAGE_CACHE_STATUS_OK) {
            return cache_status == KERNEL_PAGE_CACHE_STATUS_STATE
                       ? -KERNEL_EBUSY : -KERNEL_EIO;
        }
    }
    result = writeback_mount_times(adapter, true, false);
    if (result != EOK) return lwext4_error(result);
    if (!kernel_vfs_nodes_internal_idle(&adapter->instance)) {
        /* Timestamp writeback and journal completion can still own inode pins
         * after the last open file has closed. Let the current group finish
         * before taking exclusive service access and checking for other users. */
        if (adapter->journal_started && adapter->device.fs->jbd_journal) {
            result=ext4_journal_group_drain(adapter->mount_point);
            if (result!=EOK) return lwext4_error(result);
        }
        KERNEL_LOCK_SCOPE(service);
        kernel_rwlock_write(&adapter->journal_service,&service);
        if (!kernel_vfs_nodes_internal_idle(&adapter->instance)) return -KERNEL_EBUSY;
    }
    orphan_link = &adapter->orphans;
    while (*orphan_link != 0) {
        struct lwext4_orphan *orphan = *orphan_link;
        struct lwext4_orphan *next = orphan->next;

        if (!orphan->orphan_freed) {
            result = free_orphan_inode(adapter, orphan->inode);
            if (result != EOK) {
                return lwext4_error(result);
            }
            orphan->orphan_freed = 1U;
        }
        kernel_heap_release(adapter->instance.heap, orphan);
        *orphan_link = next;
    }
    cleanup_link = &adapter->instance.cleanup_nodes;
    while (*cleanup_link != 0) {
        struct kernel_vfs_node *node = *cleanup_link;
        struct kernel_vfs_node *next = node->next;

        if (node->unlinked && !node->retired) {
            result = free_orphan_inode(adapter, node->inode);
            if (result == EOK) {
                node->retired = 1U;
            } else {
                return lwext4_error(result);
            }
        }
        if (((struct lwext4_node *)node)->write_completion && !node->retired) {
            result=ext4_file_complete_write(lwext4_node_file(node));
            if (result!=EOK) return lwext4_error(result);
            ((struct lwext4_node *)node)->write_completion=0;
        }
        if (!node->closed) {
            result = close_node_file(node);
            if (result != EOK) {
                return lwext4_error(result);
            }
            node->closed = 1U;
        }
        kernel_file_mapping_destroy(node);
        kernel_heap_release(adapter->instance.heap, node);
        *cleanup_link = next;
    }
    if (adapter->orphans != 0 || adapter->instance.cleanup_nodes != 0 ||
        !kernel_vfs_nodes_internal_idle(&adapter->instance)) {
        return -KERNEL_EIO;
    }
    /* Final view: canonical ancestors and bind roots own only internal handles. */
    for (struct kernel_vfs_node *node=adapter->instance.nodes;node;node=node->next) {
        if (node->unlinked && !node->retired) {
            result=free_orphan_inode(adapter,node->inode);
            if (result!=EOK) return lwext4_error(result);
            node->retired=1;
        }
        if (!node->closed) {
            result=close_node_file(node);if (result!=EOK) return lwext4_error(result);
            node->closed=1;
        }
    }
    if (adapter->journal_started) {
        if (adapter->device.fs->jbd_journal) {
            /* 持久 orphan 意图可由已关闭的外层事务留下；恢复会接受
             * 新的日志组，必须在提交与 checkpoint worker 仍存活时完成。 */
            result = ext4_orphan_recover(adapter->mount_point);
            if (result != EOK) return lwext4_error(result);
            result = ext4_journal_group_drain(adapter->mount_point);
            if (result != EOK) return lwext4_error(result);
        }
        journal_stop_workers(adapter);
        kernel_thread_join(&adapter->journal_worker);
        if (adapter->checkpoint_started) {
            kernel_thread_join(&adapter->checkpoint_worker);
            adapter->checkpoint_started = 0;
        }
        adapter->journal_started = 0;
    }
    if (adapter->mounted) {
        result = ext4_umount(adapter->mount_point);
        if (result != EOK) {
            return lwext4_error(result);
        }
        /* The backend makes its last write durable before closing the block
         * interface. Device unregister only releases in-memory ownership. */
        adapter->mounted = 0U;
    }
    if (adapter->registered) {
        result = ext4_device_unregister(adapter->device_name);
        if (result != EOK) {
            return lwext4_error(result);
        }
        adapter->registered = 0U;
    }

    adapter->unmount_prepared = 1U;
    return 0;
}

static uint64_t journal_now(void *context)
{ (void)context; return kernel_time_monotonic_ns(); }

static bool journal_join_pending_metadata(void *context)
{
    struct lwext4_mount_adapter *adapter = context;
    TIMESTAMP_SCOPE(times, adapter);
    return adapter->dirty_times_count != 0;
}

static bool journal_join_pending_data(void *context)
{
    struct lwext4_mount_adapter *adapter = context;
    return __atomic_load_n(&adapter->syncing_file_data, __ATOMIC_ACQUIRE) != 0;
}

static void journal_request(void *context, unsigned work)
{
    journal_request_flags(context, work);
}

static uint64_t journal_reached(const struct lwext4_mount_adapter *adapter, enum ext4_journal_wait kind)
{
    if (kind == EXT4_JOURNAL_WAIT_ORDERED_RELEASE)
        return adapter->published_ordered_release > adapter->published_durable ?
            adapter->published_ordered_release : adapter->published_durable;
    return kind == EXT4_JOURNAL_WAIT_SEALED ? adapter->published_sealed :
        kind == EXT4_JOURNAL_WAIT_DURABLE ? adapter->published_durable : adapter->published_checkpoint;
}

static unsigned sync_target_height(const struct kernel_vfs_sync_request *request)
{
    return request ? request->index_height : 0;
}

static void sync_target_update(struct kernel_vfs_sync_request *request)
{
    unsigned left=sync_target_height(request->index_left);
    unsigned right=sync_target_height(request->index_right);
    request->index_height=1+(left>right?left:right);
}

static struct kernel_vfs_sync_request *sync_target_rotate(
    struct kernel_vfs_sync_request *root,int left)
{
    struct kernel_vfs_sync_request *pivot;
    if (left) {
        pivot=root->index_right;
        root->index_right=pivot->index_left;
        pivot->index_left=root;
    } else {
        pivot=root->index_left;
        root->index_left=pivot->index_right;
        pivot->index_right=root;
    }
    sync_target_update(root);
    sync_target_update(pivot);
    return pivot;
}

static struct kernel_vfs_sync_request *sync_target_balance(struct kernel_vfs_sync_request *root)
{
    sync_target_update(root);
    int balance=(int)sync_target_height(root->index_left)-(int)sync_target_height(root->index_right);
    if (balance>1) {
        if (sync_target_height(root->index_left->index_right)>sync_target_height(root->index_left->index_left))
            root->index_left=sync_target_rotate(root->index_left,1);
        return sync_target_rotate(root,0);
    }
    if (balance < -1) {
        if (sync_target_height(root->index_right->index_left)>sync_target_height(root->index_right->index_right))
            root->index_right=sync_target_rotate(root->index_right,0);
        return sync_target_rotate(root,1);
    }
    return root;
}

static struct kernel_vfs_sync_request *sync_target_insert(struct kernel_vfs_sync_request *root,
    struct kernel_vfs_sync_request *request)
{
    if (!root) { request->index_height=1; return request; }
    if (root==request) __builtin_trap();
    if (request->target<root->target ||
        (request->target==root->target && (uintptr_t)request<(uintptr_t)root))
        root->index_left=sync_target_insert(root->index_left,request);
    else root->index_right=sync_target_insert(root->index_right,request);
    return sync_target_balance(root);
}

static struct kernel_vfs_sync_request *sync_target_take_first(struct kernel_vfs_sync_request *root)
{
    if (!root->index_left) return root->index_right;
    root->index_left=sync_target_take_first(root->index_left);
    return sync_target_balance(root);
}

static void complete_sync_waiters(struct lwext4_mount_adapter *adapter)
{
    enum { SYNC_COMPLETION_BATCH = 8 };
    for (;;) {
        struct kernel_vfs_sync_request *head = NULL, **tail = &head;
        int error;
        bool more = false;
        {
            KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
            error = adapter->published_error;
            for (unsigned count = 0; count < SYNC_COMPLETION_BATCH; count++) {
                struct kernel_vfs_sync_request *request = adapter->sync_waiters;
                while (request && request->index_left) request = request->index_left;
                if (!request || (!error && adapter->published_durable < request->target)) break;
                adapter->sync_waiters = sync_target_take_first(adapter->sync_waiters);
                request->index_left = request->index_right = NULL;
                request->index_height = 0;
                *tail = request;
                tail = &request->index_right;
                more = count + 1 == SYNC_COMPLETION_BATCH && adapter->sync_waiters;
            }
        }
        while (head) {
            struct kernel_vfs_sync_request *request = head;
            head = request->index_right;
            request->index_right = NULL;
            /* The caller may retire its stack as soon as completion returns. */
            kernel_vfs_sync_complete(request, lwext4_error(error));
        }
        if (!more) return;
    }
}

static int journal_wait(void *context, uint64_t sequence, enum ext4_journal_wait kind)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_scope elapsed __attribute__((cleanup(kernel_cost_leave))) = kernel_cost_enter(
        kind == EXT4_JOURNAL_WAIT_SEALED ? COST_JOURNAL_WAIT_SEALED_TICKS :
        kind == EXT4_JOURNAL_WAIT_DURABLE ? COST_JOURNAL_WAIT_DURABLE_TICKS :
        kind == EXT4_JOURNAL_WAIT_ORDERED_RELEASE ? COST_JOURNAL_WAIT_ORDERED_RELEASE_TICKS :
        COST_JOURNAL_WAIT_CHECKPOINT_TICKS);
#endif
    if (kind == EXT4_JOURNAL_WAIT_SEALED) COST_ADD(JOURNAL_WAIT_SEALED, 1);
    else if (kind == EXT4_JOURNAL_WAIT_DURABLE) COST_ADD(JOURNAL_WAIT_DURABLE, 1);
    else if (kind == EXT4_JOURNAL_WAIT_ORDERED_RELEASE) COST_ADD(JOURNAL_WAIT_ORDERED_RELEASE, 1);
    else COST_ADD(JOURNAL_WAIT_CHECKPOINT, 1);
    struct lwext4_mount_adapter *adapter = context;
    boaros_lwext4_state_read_lock(&adapter->backend_lock);
    int changed = journal_publish_locked(adapter);
    boaros_lwext4_state_unlock(&adapter->backend_lock);
    /* lwext4 已登记固定 seal/checkpoint target。晚到的等待者只推动
     * 这个目标，不能 force 封闭目标之后接纳的无关 running group。 */
    unsigned work = EXT4_JOURNAL_WORK_COMMIT;
    if (kind == EXT4_JOURNAL_WAIT_CHECKPOINT) work |= EXT4_JOURNAL_WORK_CHECKPOINT;
    journal_request_flags(adapter, work);
    unsigned depth = kernel_io_context_current()->backend_depth ? boaros_lwext4_pause() : 0;
    if (changed) complete_sync_waiters(adapter);
    int result;
    for (;;) {
        struct kernel_wait_token token;
        {
            KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
            result = adapter->published_error;
            if (result || journal_reached(adapter, kind) >= sequence) break;
            if (adapter->journal_stopping) { result = EIO; break; }
            if (kernel_wait_prepare(&adapter->journal_progress, 0, 0, &token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
    if (depth) boaros_lwext4_resume(&adapter->backend_lock, depth);
    return result;
}

static void journal_worker(void *context)
{
    struct lwext4_mount_adapter *adapter = context;
    if(!journal_await_start(adapter,0))return;
    kernel_io_context_current()->background_reclaim = 1;
    for (;;) {
        unsigned work;
        int force, stopping;
        {
            KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
            work = adapter->journal_requested;
            force = adapter->journal_force;
            adapter->journal_force = adapter->journal_requested = 0;
            stopping = adapter->journal_stopping;
        }
        if (stopping) break;
        KERNEL_LOCK_SCOPE(service);
        kernel_rwlock_read(&adapter->journal_service,&service);
        if (adapter->device.fs->read_only || mount_error(adapter)) {
            kernel_lock_release(&service);
            journal_idle(adapter, 0, 0);
            continue;
        }
        int metadata = EOK;
        uint64_t times_due = time_deadline(adapter);
        if (times_due && kernel_time_monotonic_ns() >= times_due)
            metadata = writeback_mount_times(adapter, false, false);
        else if (work & EXT4_JOURNAL_WORK_JOIN_TIMES)
            /* Stage already-dirty timestamps during the current group's
             * join window. Resource pressure leaves the remaining updates
             * queued for their original deadlines. */
            (void)writeback_mount_times(adapter, false, true);
        int result = EOK;
        struct ext4_journal_progress progress = {0};
        if (adapter->device.fs->jbd_journal) {
            result = ext4_journal_group_commit(adapter->mount_point, force || metadata == EAGAIN);
            if (ext4_journal_group_progress(adapter->mount_point, &progress) != EOK) __builtin_trap();
        }
        uint64_t deadline = 0;
        uint64_t due = progress.deadline_ns;
        times_due = time_deadline(adapter);
        if (!result && times_due && (!due || times_due < due)) due = times_due;
        if (!result && (progress.commit_ready || (due &&
            kernel_time_deadline_from_monotonic(due, &deadline) == KERNEL_TIME_STATUS_DEADLINE_PASSED))) continue;
        kernel_lock_release(&service);
        journal_idle(adapter, 0, deadline);
    }
    kernel_io_context_current()->background_reclaim = 0;
}

static void journal_checkpoint_worker(void *context)
{
    struct lwext4_mount_adapter *adapter = context;
    if(!journal_await_start(adapter,1))return;
    kernel_io_context_current()->background_reclaim = 1;
    for (;;) {
        int stopping;
        {
            KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
            adapter->checkpoint_requested = 0;
            stopping = adapter->journal_stopping;
        }
        if (stopping) break;
        KERNEL_LOCK_SCOPE(service);
        kernel_rwlock_read(&adapter->journal_service,&service);
        if (adapter->device.fs->read_only || mount_error(adapter)) {
            kernel_lock_release(&service);
            journal_idle(adapter, 1, 0);
            continue;
        }
        struct ext4_journal_progress progress;
        if (ext4_journal_group_progress(adapter->mount_point, &progress) != EOK) __builtin_trap();
        if (!progress.error && progress.checkpoint_ready) {
            int result = ext4_journal_group_checkpoint_background(adapter->mount_point);
            if (!result) continue;
        }
        kernel_lock_release(&service);
        journal_idle(adapter, 1, 0);
    }
    kernel_io_context_current()->background_reclaim = 0;
}

static void journal_ordered_released(void *context)
{
    struct lwext4_mount_adapter *adapter=context;
    boaros_lwext4_state_read_lock(&adapter->backend_lock);
    int changed=journal_publish_locked(adapter);
    boaros_lwext4_state_unlock(&adapter->backend_lock);
    if (changed) complete_sync_waiters(adapter);
}

static int start_journal_workers(struct kernel_vfs_mount *mount)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *adapter = mount->private_data;
    if (adapter->instance.backend_data != adapter || !adapter->mounted) return -KERNEL_EINVAL;
    /* The same mount worker also owns timestamp-only writeback on writable
     * filesystems without JBD; dirty inode pins need a consumer there too. */
    if (adapter->device.fs->jbd_journal) {
        uint64_t budget = physical_page_total(adapter->instance.page_cache->allocator) * BOAROS_PAGE_SIZE / 32;
        if (budget > 16 * 1024 * 1024) budget = 16 * 1024 * 1024;
        struct ext4_journal_runtime runtime = {
            .context=adapter,.now_ns=journal_now,.request=journal_request,.wait=journal_wait,
            .prewrite_fresh=kernel_cpu_get_boot_count()>1,
            .join_pending_metadata=journal_join_pending_metadata,
            .join_pending_data=journal_join_pending_data,
            .ordered_released=journal_ordered_released
        };
        int result = ext4_journal_group_enable(adapter->mount_point, &runtime, budget);
        if (result != EOK) return lwext4_error(result);
    }
    enum kernel_scheduler_status status = KERNEL_SCHEDULER_STATUS_OK;
#if BOAROS_USER_SMP
    unsigned checkpoint_cpu = 0, commit_cpu = 0;
    unsigned cpus = kernel_cpu_get_boot_count();
    if (adapter->device.fs->jbd_journal && cpus > 1) {
        /* Keep checkpoint off the device IRQ CPU. Spread mounts over the
         * secondary CPUs and separate commit and checkpoint when possible. */
        checkpoint_cpu = 1 + (mount->id - 1) % (cpus - 1);
        if (cpus > 2) commit_cpu = 1 + checkpoint_cpu % (cpus - 1);
    }
#endif
    if (!adapter->journal_started && adapter->device.fs->jbd_journal) {
#if BOAROS_USER_SMP
        if (checkpoint_cpu)
            status = kernel_thread_create_joinable_worker(journal_checkpoint_worker,
                adapter, &adapter->checkpoint_worker, checkpoint_cpu);
        else
#endif
        status = kernel_thread_create_joinable(journal_checkpoint_worker, adapter, &adapter->checkpoint_worker);
        if (status == KERNEL_SCHEDULER_STATUS_OK) adapter->checkpoint_started = 1;
    }
    if (!adapter->journal_started && status == KERNEL_SCHEDULER_STATUS_OK) {
#if BOAROS_USER_SMP
        if (commit_cpu)
            status = kernel_thread_create_joinable_worker(journal_worker,
                adapter, &adapter->journal_worker, commit_cpu);
        else
#endif
        status = kernel_thread_create_joinable(journal_worker, adapter, &adapter->journal_worker);
    }
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        if (adapter->checkpoint_started) {
            journal_stop_workers(adapter);
            kernel_thread_join(&adapter->checkpoint_worker);
            adapter->checkpoint_started = adapter->journal_stopping = 0;
        }
        if (adapter->device.fs->jbd_journal) jbd_journal_group_fini(adapter->device.fs->jbd_journal);
        return status == KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    }
#if BOAROS_MAX_CPUS > 1
    if(adapter->device.fs->jbd_journal && adapter->locks.resource_acquire && !adapter->backend_lock.parallel) {
        boaros_lwext4_enable_parallel(&adapter->backend_lock,adapter->device.fs);
        __atomic_store_n(&adapter->instance.namespace_parallel,1,__ATOMIC_RELEASE);
    }
#endif
    {
        KERNEL_TASK_LOCK_SCOPE(guard,&adapter->journal_control);
        adapter->journal_started=1;
        adapter->journal_requested=adapter->checkpoint_requested=1;
    }
    journal_wake(&adapter->journal_work);
    journal_wake(&adapter->checkpoint_work);
    return 0;
}

int kernel_vfs_start_journal_worker(struct kernel_vfs_mount *mount)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *adapter=mount->private_data;
    /* Group initialization can still roll back before both workers exist.
     * Mount sync already uses this qualification to pin the active mode. */
    KERNEL_LOCK_SCOPE(configuration);
    kernel_rwlock_write(&adapter->instance.reconfiguration,&configuration);
    if (adapter->instance.quiescing) return -KERNEL_EIO;
    if (adapter->instance.read_only) return 0;
    VFS_NAMESPACE_SCOPE(namespace_guard);
    kernel_vfs_namespace_lock(mount,&namespace_guard);
    if (adapter->journal_started) return -KERNEL_EBUSY;
    return start_journal_workers(mount);
}

static int ext4_backend_remount(struct kernel_vfs_mount *mount, int read_only)
{
    struct lwext4_mount_adapter *adapter=mount->private_data;
    struct ext4_fs *fs=adapter->device.fs;
    if (!read_only && adapter->forced_read_only) return -KERNEL_EROFS;
    int result=mount_error(adapter);
    if (result) return lwext4_error(result);
    /* Workers must still be able to service a sync before this exclusive
     * qualification. After drain they cannot retain a journal being replaced. */
    if (read_only && fs->jbd_journal) {
        result=ext4_journal_group_drain(adapter->mount_point);
        if (result) return lwext4_error(result);
    }
    KERNEL_LOCK_SCOPE(service);
    kernel_rwlock_write(&adapter->journal_service,&service);
    {
        KERNEL_TASK_LOCK_SCOPE(control,&adapter->journal_control);
        if (adapter->sync_waiters) return -KERNEL_EBUSY;
    }
    if (read_only) {
        result=ext4_remount(adapter->mount_point,true);
        if (!result) {
            kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
            if (kernel_page_cache_bind_writeback(adapter->instance.page_cache,adapter->block,0,
                &adapter->instance.writeback)) __builtin_trap();
        }
    } else {
        kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
        int bound=kernel_page_cache_bind_writeback(adapter->instance.page_cache,adapter->block,1,
            &adapter->instance.writeback);
        if (bound) {
            if (kernel_page_cache_bind_writeback(adapter->instance.page_cache,adapter->block,0,
                &adapter->instance.writeback)) __builtin_trap();
            return bound;
        }
        result=ext4_remount(adapter->mount_point,false);
        if (fs->jbd_journal && fs->jbd_journal->memory) {
            struct jbd_memory_account account={adapter->instance.writeback.domain,
                kernel_writeback_domain_get,kernel_writeback_domain_put,kernel_writeback_domain_memory};
            jbd_memory_set_account(fs->jbd_journal->memory,&account);
        }
        if (!result) {
            KERNEL_TASK_LOCK_SCOPE(control,&adapter->journal_control);
            if (adapter->sync_waiters) __builtin_trap();
            __atomic_store_n(&adapter->published_sealed, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&adapter->published_durable, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&adapter->published_checkpoint, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&adapter->published_ordered_release, 0, __ATOMIC_RELAXED);
        }
        if (!result) {
            int started=start_journal_workers(mount);
            if (started) {
                int rollback=ext4_remount(adapter->mount_point,true);
                if (rollback) result=rollback;
                else {
                    kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
                    if (kernel_page_cache_bind_writeback(adapter->instance.page_cache,adapter->block,0,
                        &adapter->instance.writeback)) __builtin_trap();
                    return started;
                }
            }
        }
        if (result) {
            kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
            if (kernel_page_cache_bind_writeback(adapter->instance.page_cache,adapter->block,0,
                &adapter->instance.writeback)) __builtin_trap();
        }
    }
    if (result==EIO || result==EUCLEAN)
        __atomic_store_n(&adapter->mount_error,result,__ATOMIC_RELEASE);
    journal_wake(&adapter->journal_work);
    journal_wake(&adapter->checkpoint_work);
    return lwext4_error(result);
}

static void ext4_backend_abort_mount(struct kernel_vfs_instance *instance)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    /* Remount has already drained the journal and completed the transition.
     * This instance may be unmounted but cannot resume writes. */
    if (!adapter->forced_read_only) {
        adapter->forced_read_only = true;
        report_ext4_error(adapter, KERNEL_ESHUTDOWN, 0, 0);
    }
}

static int cleanup_mount(struct kernel_vfs_mount *mount)
{
    struct lwext4_mount_adapter *adapter = mount->private_data;
    if (adapter->instance.external_files || mount->root_path)
        return -KERNEL_EBUSY;
    int result = ext4_backend_prepare_unmount(mount);
    if (result) return result;
    return release_mount_storage(mount);
}

static int mount_ext_filesystem(struct kernel_vfs_mount *mount,
                          struct kernel_block_device *block,
                          struct kernel_heap *heap,
                          struct kernel_page_cache *page_cache, int read_only,
                          enum ext4_disk_format format)
{
    struct lwext4_mount_adapter *adapter;
    struct ext4_sblock *superblock;
    enum kernel_heap_status heap_status;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_EMPTY ||
        mount->private_data != 0 || mount->id != 0U ||
        block == 0 || (block->parent ? block->parent : block)->read == 0 ||
        heap == 0 || page_cache == 0 ||
        page_cache->state != KERNEL_PAGE_CACHE_LIVE) {
        return -KERNEL_EINVAL;
    }
    if (!boaros_lwext4_heap_bind(heap)) {
        return -KERNEL_EBUSY;
    }

    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*adapter),
                                              (void **)&adapter);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        boaros_lwext4_heap_unbind(heap);
        return heap_status == KERNEL_HEAP_STATUS_EMPTY ?
                   -KERNEL_ENOMEM : -KERNEL_EIO;
    }
    adapter_names(adapter);
    boaros_lwext4_lock_init(&adapter->locks, &adapter->backend_lock, heap);
    adapter->locks.unlock = backend_unlock;
    kernel_raw_lock_init(&adapter->journal_control, KERNEL_RAW_RANK_OBJECT);
    kernel_rwlock_init(&adapter->journal_service,22,(uintptr_t)adapter);
    /* Progress publication also runs during synchronous journal service,
     * before background workers exist. Queues belong to the mount lifetime. */
    kernel_wait_queue_init(&adapter->journal_work);
    kernel_wait_queue_init(&adapter->checkpoint_work);
    kernel_wait_queue_init(&adapter->journal_progress);
#if BOAROS_MAX_CPUS > 1
    kernel_raw_lock_init(&adapter->timestamp_lock, KERNEL_RAW_RANK_OBJECT);
#endif
    adapter->mount = &adapter->instance.backend_mount;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        adapter->next_adapter = adapters;
        adapters = adapter;
    }
    kernel_rwlock_init(&adapter->instance.reconfiguration, 19, (uintptr_t)&adapter->instance);
    kernel_mutex_init(&adapter->instance.namespace_lock, 20, (uintptr_t)adapter);
    kernel_raw_lock_init(&adapter->instance.error_lock, KERNEL_RAW_RANK_OBJECT);
    initialize_backend();
    adapter->instance.backend_data = adapter;
    adapter->instance.ops = format == EXT4_DISK_EXT2 ? &ext2_backend :
                            format == EXT4_DISK_EXT3 ? &ext3_backend : &ext4_backend;
    adapter->instance.heap = heap;
    adapter->block = block;
    adapter->instance.page_cache = page_cache;
    adapter->heap_bound = 1U;
    mount->private_data = adapter;
    mount->state = VFS_MOUNT_STATE_CLEANUP;
    mount->id=kernel_vfs_allocate_mount_id();
    kernel_vfs_mount_initialize(mount);
    adapter->instance.device_id=block->device_number?block->device_number:adapter->instance.backend_mount.id;
    result = kernel_block_claim_filesystem(block, &adapter->instance.backend_mount);
    if (result) { (void)cleanup_mount(mount); return result; }
    adapter->block_claimed = 1U;
    read_only = read_only || kernel_block_read_only(block);
    result=kernel_page_cache_bind_writeback(page_cache,block,!read_only,&adapter->instance.writeback);
    if (result) {(void)cleanup_mount(mount);return result;}
    /* Claim excludes loop reconfiguration before allocating its sector buffer. */
    const uint32_t sector = block->logical_block_size;
    if (sector < 512 || sector > BOAROS_PAGE_SIZE || (sector & (sector - 1))) {
        (void)cleanup_mount(mount); return -KERNEL_EINVAL;
    }

    heap_status = kernel_heap_allocate(heap,
                                       sector,
                                       (void **)&adapter->physical_buffer);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        (void)cleanup_mount(mount);
        return heap_status == KERNEL_HEAP_STATUS_EMPTY ?
                   -KERNEL_ENOMEM : -KERNEL_EIO;
    }

    adapter->interface.open = block_open;
    adapter->interface.bread = block_read;
    adapter->interface.bread_batch = block_read_batch;
    adapter->interface.bwrite = block_write;
    adapter->interface.bwrite_batch = block_write_batch;
    adapter->interface.bwrite_phase = block_write_phase;
    adapter->interface.write_phase_bytes = kernel_block_write_phase_bytes(block);
    if (adapter->interface.write_phase_bytes) {
        adapter->interface.bwrite_batch_try_phase = block_write_batch_try_phase;
        adapter->interface.bwrite_phase_try = block_try_write_phase;
    }
    adapter->interface.close = block_close;
    adapter->interface.flush = block_flush;
    adapter->interface.lock = 0;
    adapter->interface.unlock = 0;
    adapter->interface.ph_bsize = sector;
    adapter->interface.ph_bcnt =
        block->capacity_bytes / sector;
    adapter->interface.ph_bbuf = adapter->physical_buffer;
    adapter->interface.p_user = adapter;
    adapter->interface.wait_read = boaros_lwext4_wait;
    adapter->interface.wake_read = boaros_lwext4_wake;
    adapter->interface.read_context = boaros_lwext4_read_context;
    adapter->device.bdif = &adapter->interface;
    adapter->device.part_offset = 0U;
    adapter->device.part_size =
        adapter->interface.ph_bcnt * sector;

    result = ext4_device_register(&adapter->device, adapter->device_name);
    if (result != EOK) {
        (void)cleanup_mount(mount);
        return lwext4_error(result);
    }
    adapter->registered = 1U;
    adapter->instance.read_only = (uint8_t)(read_only != 0 ? 1U : 0U);
    switch (format) {
    case EXT4_DISK_EXT2:
        result = ext4_mount_ext2(adapter->device_name, adapter->mount_point, read_only != 0);
        break;
    case EXT4_DISK_EXT3:
        result = ext4_mount_ext3(adapter->device_name, adapter->mount_point, read_only != 0);
        break;
    default:
        result = ext4_mount(adapter->device_name, adapter->mount_point, read_only != 0);
        break;
    }
    if (result != EOK) {
        (void)cleanup_mount(mount);
        return lwext4_error(result);
    }
    adapter->mounted = 1U;
    result = kernel_page_cache_enable_shadows(page_cache);
    if (result) { (void)cleanup_mount(mount); return result; }
    /* Keep the filesystem's metadata working set instead of the embedded
     * library's eight-block default. Storage is still allocated on misses;
     * pressure can reclaim idle clean blocks independently of journal owners.
     * This bounds retained payload; buffer/slab overhead is accounted separately. */
    uint64_t cache_bytes = physical_page_total(heap->page_allocator) * BOAROS_PAGE_SIZE / 64;
    if (cache_bytes < 128 * 1024) cache_bytes = 128 * 1024;
    if (cache_bytes > 8 * 1024 * 1024) cache_bytes = 8 * 1024 * 1024;
    adapter->device.bc->cnt = (uint32_t)(cache_bytes / adapter->device.bc->itemsize);
    heap->page_allocator->buffer_bytes = ext4_buffer_bytes;
    heap->page_allocator->buffer_context = heap;
    result = ext4_mount_setup_locks(adapter->mount_point, &adapter->locks);
    if (result != EOK) { (void)cleanup_mount(mount); return lwext4_error(result); }
    struct ext4_inode_observer observer={.context=adapter,.store=time_stage,
        .changed=inode_changed,.track_file=track_nested_file,.finish=time_finish,
        .snapshot=time_snapshot,.written=time_written};
    result = ext4_mount_setup_inode_observer(adapter->mount_point, &observer);
    if (result != EOK) { (void)cleanup_mount(mount); return lwext4_error(result); }
    result = ext4_mount_setup_clock(adapter->mount_point, vfs_realtime);
    if (result != EOK) {
        (void)cleanup_mount(mount);
        return lwext4_error(result);
    }

    result = ext4_get_sblock(adapter->mount_point, &superblock);
    if (result != EOK) {
        (void)cleanup_mount(mount);
        return lwext4_error(result);
    }
    bool restore_read_only = read_only && (ext4_sb_feature_incom(superblock, EXT4_FINCOM_RECOVER) ||
        ext4_get32(superblock, last_orphan) != 0 ||
        ext4_sb_feature_ro_com(superblock, EXT4_FRO_COM_ORPHAN_PRESENT));
    if (restore_read_only) {
        const uint32_t features = EXT3_SUPPORTED_FRO_COM | EXT4_FRO_COM_BTREE_DIR;
        if (format != EXT4_DISK_EXT3 || (ext4_get32(superblock, features_read_only) & ~features)) {
            (void)cleanup_mount(mount);
            return -KERNEL_EUCLEAN;
        }
        if (kernel_block_read_only(block)) {
            (void)cleanup_mount(mount);
            return -KERNEL_EROFS;
        }
        kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
        result=kernel_page_cache_bind_writeback(page_cache,block,1,&adapter->instance.writeback);
        if (result) {
            (void)cleanup_mount(mount);
            return result;
        }
        /* Until publication, only the mount owner can change this session. */
        adapter->device.fs->read_only = false;
    }

    if (ext4_sb_feature_com(superblock, EXT4_FCOM_HAS_JOURNAL)) {
        adapter->recovery_pending = 1U;
        result = prepare_journal_mount(adapter);
        if (result == EOK && restore_read_only) {
            result = ext4_remount(adapter->mount_point, true);
            if (result != EOK) __atomic_store_n(&adapter->mount_error, result, __ATOMIC_RELEASE);
            else {
                kernel_page_cache_unbind_writeback(&adapter->instance.writeback);
                if (kernel_page_cache_bind_writeback(page_cache,block,0,&adapter->instance.writeback))
                    __builtin_trap();
            }
        }
        if (result != EOK) {
            if (!mount_error(adapter)) (void)cleanup_mount(mount);
            return lwext4_error(result);
        }
    }

    adapter->superblock = superblock;
    adapter->instance.layer_whiteout=ext4_sb_feature_com(superblock,EXT4_FCOM_HAS_JOURNAL);
#if (BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP) && BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (format==EXT4_DISK_EXT4 && adapter->device.fs->jbd_journal &&
        ext4_sb_feature_incom(superblock,EXT4_FINCOM_EXTENTS))
        kernel_page_cache_enable_read_overlap(page_cache);
#endif
    ext4_name_cache_init(adapter);
    adapter->instance.writeback_block_size = ext4_sb_get_block_size(superblock);
    adapter->instance.writeback_window_bytes = adapter->interface.write_phase_bytes;
    mount->read_only=adapter->instance.read_only;
    mount->state = VFS_MOUNT_STATE_LIVE;
    adapter->instance.backend_mount.state=VFS_MOUNT_STATE_LIVE;
    kernel_vfs_mount_initialize(mount);
    adapter->instance.device_id=block->device_number?block->device_number:adapter->instance.backend_mount.id;
    return 0;
}

int kernel_vfs_mount_ext4(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only)
{ return mount_ext_filesystem(mount, block, heap, page_cache, read_only, EXT4_DISK_EXT4); }

int kernel_vfs_mount_ext2(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only)
{ return mount_ext_filesystem(mount, block, heap, page_cache, read_only, EXT4_DISK_EXT2); }

int kernel_vfs_mount_ext3(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only)
{ return mount_ext_filesystem(mount, block, heap, page_cache, read_only, EXT4_DISK_EXT3); }

int kernel_vfs_mount_root(struct kernel_vfs_mount *mount,
                          struct kernel_block_device *block,
                          struct kernel_heap *heap,
                          struct kernel_page_cache *page_cache)
{
    int result = kernel_vfs_mount_ext4(mount, block, heap, page_cache, 0);
    if (!result && block->registered) {
        struct lwext4_mount_adapter *adapter = mount->private_data;
        uint64_t number = block->device_number;
        unsigned major = (number >> 8) & 4095;
        unsigned minor = (number & 255) | ((number >> 12) & 0xffffff00U);
        char *out = adapter->root_source;
        memcpy(out, "/dev/block/", 11); out += 11;
        unsigned values[2] = {major, minor};
        for (unsigned i = 0; i < 2; i++) {
            char reverse[10]; unsigned n = 0, value = values[i];
            do { reverse[n++] = '0' + value % 10; value /= 10; } while (value);
            while (n) *out++ = reverse[--n];
            if (!i) *out++ = ':';
        }
        *out = 0; mount->source_name = adapter->root_source;
        adapter->instance.backend_mount.source_name=adapter->root_source;
    }
    return result;
}

static int valid_utime_nsec(int64_t value)
{
    return (value >= 0 && value < INT64_C(1000000000)) ||
           value == KERNEL_VFS_UTIME_NOW || value == KERNEL_VFS_UTIME_OMIT;
}

static uint32_t inode_extra_end(struct ext4_sblock *superblock,const struct ext4_inode *inode)
{
    uint32_t size=ext4_get16(superblock,inode_size);
    if (size<=EXT4_GOOD_OLD_INODE_SIZE) return 0;
    uint32_t end=EXT4_GOOD_OLD_INODE_SIZE+(uint32_t)to_le16(inode->extra_isize);
    return end>size?size:end;
}

static unsigned inode_time_fields(uint32_t end,const struct ext4_inode *inode)
{
    unsigned fields=0;
    if (end>=offsetof(struct ext4_inode,atime_extra)+sizeof(inode->atime_extra)) fields|=EXT4_TIME_ATIME;
    if (end>=offsetof(struct ext4_inode,mtime_extra)+sizeof(inode->mtime_extra)) fields|=EXT4_TIME_MTIME;
    if (end>=offsetof(struct ext4_inode,ctime_extra)+sizeof(inode->ctime_extra)) fields|=EXT4_TIME_CTIME;
    return fields;
}

static struct kernel_vfs_timespec decode_inode_time(
    uint32_t base, uint32_t extra, int has_extra)
{
    struct kernel_vfs_timespec result = {
        .seconds = (int32_t)base,
        .nanoseconds = 0,
    };

    if (has_extra) {
        extra = to_le32(extra);
        if ((extra & 3U) != 0U)
            result.seconds += (int64_t)(extra & 3U) << 32U;
        result.nanoseconds = (int64_t)(extra >> 2U);
    }
    return result;
}

static unsigned fill_stat(struct kernel_vfs_mount *mount,
                      struct ext4_sblock *superblock,
                      uint32_t inode_number,
                      struct ext4_inode *inode,
                      struct kernel_vfs_stat *stat)
{
    uint32_t creator_os;

    stat->dev = ((struct kernel_vfs_instance *)mount->private_data)->device_id;
    stat->ino = inode_number;
    stat->mode = ext4_inode_get_mode(superblock, inode);
    stat->attributes_mask=KERNEL_VFS_INODE_ATTRIBUTES|EXT4_INODE_FLAG_COMPR;
    stat->attributes=ext4_inode_get_flags(inode)&stat->attributes_mask;
    stat->nlink = ext4_inode_get_links_cnt(inode);
    stat->uid = to_le16(inode->uid);
    stat->gid = to_le16(inode->gid);
    creator_os = ext4_get32(superblock, creator_os);
    if (creator_os == EXT4_SUPERBLOCK_OS_LINUX) {
        stat->uid |= (uint32_t)to_le16(inode->osd2.linux2.uid_high) << 16U;
        stat->gid |= (uint32_t)to_le16(inode->osd2.linux2.gid_high) << 16U;
    }
    uint32_t type=stat->mode&EXT4_INODE_MODE_TYPE_MASK;
    stat->rdev = type==EXT4_INODE_MODE_CHARDEV || type==EXT4_INODE_MODE_BLOCKDEV ?
        ext4_inode_get_dev(inode) : 0;
    stat->size = ext4_inode_get_size(superblock, inode);
    stat->blocks = ext4_inode_get_blocks_count(superblock, inode);
    stat->blksize = ext4_sb_get_block_size(superblock);
    uint32_t extra_end=inode_extra_end(superblock,inode);
    unsigned times=inode_time_fields(extra_end,inode);
    stat->atime = decode_inode_time(to_le32(inode->access_time),inode->atime_extra,times&EXT4_TIME_ATIME);
    stat->mtime = decode_inode_time(to_le32(inode->modification_time),inode->mtime_extra,times&EXT4_TIME_MTIME);
    stat->ctime = decode_inode_time(to_le32(inode->change_inode_time),inode->ctime_extra,times&EXT4_TIME_CTIME);
    stat->statx_mask=0;
    stat->btime=(struct kernel_vfs_timespec){0};
    if (extra_end>=offsetof(struct ext4_inode,crtime)+sizeof(inode->crtime)) {
        stat->statx_mask=KERNEL_VFS_STATX_BTIME;
        stat->btime=decode_inode_time(to_le32(inode->crtime),inode->crtime_extra,
            extra_end>=offsetof(struct ext4_inode,crtime_extra)+sizeof(inode->crtime_extra));
    }
    return times;
}

static uint8_t dirent_type_from_ext4(uint8_t inode_type)
{
    switch (inode_type) {
    case 1U:
        return KERNEL_VFS_DT_REG;
    case 2U:
        return KERNEL_VFS_DT_DIR;
    case 3U:
        return KERNEL_VFS_DT_CHR;
    case 4U:
        return KERNEL_VFS_DT_BLK;
    case 5U:
        return KERNEL_VFS_DT_FIFO;
    case 6U:
        return KERNEL_VFS_DT_SOCK;
    case 7U:
        return KERNEL_VFS_DT_LNK;
    default:
        return KERNEL_VFS_DT_UNKNOWN;
    }
}

static int ext4_backend_unmount(struct kernel_vfs_mount *mount)
{
    if (mount == 0 || mount->private_data == 0 ||
        (mount->state != VFS_MOUNT_STATE_LIVE &&
         mount->state != VFS_MOUNT_STATE_CLEANUP)) {
        return -KERNEL_EINVAL;
    }

    struct lwext4_mount_adapter *adapter = mount->private_data;
    if (!adapter->block_claimed || adapter->instance.mount_views)
        return cleanup_mount(mount);

    /* The last view is gone. Keep the device and wait queue alive across
     * release_mount_storage(), which drops the claim and frees adapter. */
    struct kernel_block_device *device = adapter->block;
    kernel_block_get_device(device);
    __atomic_fetch_add(&device->final_drains, 1, __ATOMIC_ACQ_REL);
    int result = cleanup_mount(mount);
    if (__atomic_fetch_sub(&device->final_drains, 1, __ATOMIC_ACQ_REL) == 1) {
        KERNEL_IRQ_SCOPE(irq);
        if (kernel_wait_queue_wake_all(&device->drain_done)) __builtin_trap();
    }
    kernel_block_put(device);
    return result;
}

static int ext4_backend_statfs(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_statfs *stat)
{
    struct ext4_mount_stats disk;
    if (!mount || mount->state != VFS_MOUNT_STATE_LIVE ||
        !mount->private_data || !stat) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *adapter = mount->private_data;
    int result = mount_error(adapter);
    if (result) return lwext4_error(result);
    result = ext4_mount_point_stats(adapter->mount_point, &disk);
    if (result) return lwext4_error(result);
    if (disk.overhead_blocks > disk.blocks_count) return -KERNEL_EUCLEAN;
    memset(stat, 0, sizeof(*stat));
    stat->type = UINT64_C(0xef53);
    stat->block_size = disk.block_size;
    stat->blocks = disk.blocks_count - disk.overhead_blocks;
    stat->free_blocks = disk.free_blocks_count;
    stat->available_blocks = disk.free_blocks_count > disk.reserved_blocks_count
                          ? disk.free_blocks_count - disk.reserved_blocks_count : 0;
    stat->inodes = disk.inodes_count;
    stat->free_inodes = disk.free_inodes_count;
    for (unsigned i = 0; i < 8U; i++)
        stat->fsid |= (uint64_t)(disk.uuid[i] ^ disk.uuid[i + 8U]) << (8U * i);
    stat->name_length = 255U;
    stat->flags = UINT64_C(0x20) | UINT64_C(0x1000) | (adapter->instance.read_only ? 1U : 0U);
    return 0;
}

/* Accepted timestamp-only changes share the live regular inode and its
 * writeback reference. A nested operation must keep changes in its rollback
 * domain. The caller holds the inode writer and mount mutation qualification. */
static bool can_defer_attribute_times(const struct lwext4_node *node,
    const struct lwext4_mount_adapter *adapter)
{
    const struct ext4_fs *fs = adapter->device.fs;
    return (node->node.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG &&
        !node->synchronous && fs->jbd_journal && fs->jbd_journal->grouped &&
        !ext4_current_operation(adapter->device.fs);
}

static int defer_ctime(struct lwext4_node *node)
{
    struct ext4_timestamp now;
    if (!ext4_file_read_clock(&node->file, &now)) return -KERNEL_EIO;
    time_dirty(node, EXT4_TIME_CTIME, now);
    return 0;
}

static int ext4_backend_set_times(struct kernel_vfs_file *file,
                              const struct kernel_vfs_timespec times[2])
{
    if (!file || !file->private_data || file->state != VFS_FILE_STATE_LIVE)
        return -KERNEL_EINVAL;
    if (times && (!valid_utime_nsec(times[0].nanoseconds) ||
                  !valid_utime_nsec(times[1].nanoseconds))) return -KERNEL_EINVAL;
    if (times && times[0].nanoseconds == KERNEL_VFS_UTIME_OMIT &&
                 times[1].nanoseconds == KERNEL_VFS_UTIME_OMIT) return 0;
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if (node->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_inode_times_allowed(node,times); if (allowed) return allowed;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    int result = mount_error(adapter);
    if (result) return lwext4_error(result);
    struct ext4_timestamp now, values[3];
    if (!ext4_file_read_clock(lwext4_node_file(node), &now)) return -KERNEL_EIO;
    unsigned fields = EXT4_TIME_CTIME;
    values[2] = now;
    for (unsigned i = 0; i < 2; i++) {
        if (times && times[i].nanoseconds == KERNEL_VFS_UTIME_OMIT) continue;
        fields |= i ? EXT4_TIME_MTIME : EXT4_TIME_ATIME;
        values[i] = !times || times[i].nanoseconds == KERNEL_VFS_UTIME_NOW
                  ? now : (struct ext4_timestamp){times[i].seconds,
                                                    (uint32_t)times[i].nanoseconds};
    }
    struct lwext4_node *owner = (struct lwext4_node *)node;
    __atomic_store_n(&owner->last_write_epoch_gen, 0U, __ATOMIC_RELEASE);
    if (can_defer_attribute_times(owner, adapter)) {
        int notify;
        {
            TIMESTAMP_SCOPE(guard, adapter);
            notify = time_update_locked(owner, fields, values, false, false);
        }
        time_notify(adapter, notify);
        if (kernel_vfs_file_mount_synchronous(file)) return lwext4_error(writeback_times(node,true));
        return 0;
    }
    return lwext4_error(ext4_file_set_times(lwext4_node_file(node), fields, values));
}

static int ext4_backend_get_flags(struct kernel_vfs_node *node,uint32_t *flags)
{
    struct ext4_inode inode;
    int result=ext4_fraw_inode_fill(lwext4_node_file(node),&inode);
    if (result) return lwext4_error(result);
    /* EXT4_FL_USER_VISIBLE, excluding project inheritance on regular files. */
    uint32_t visible=UINT32_C(0x725bdfff);
    if ((node->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG) visible&=~UINT32_C(0x20000000);
    *flags=ext4_inode_get_flags(&inode)&visible;
    return 0;
}

static int ext4_backend_set_flags(struct kernel_vfs_node *node,uint32_t flags)
{
    uint32_t old=kernel_vfs_node_attributes(node);
    if ((old&flags&KERNEL_VFS_INODE_IMMUTABLE) && flags!=old) return -KERNEL_EPERM;
    struct ext4_timestamp ctime;
    bool published;
    int result=lwext4_error(ext4_file_set_flags(lwext4_node_file(node),KERNEL_VFS_INODE_ATTRIBUTES,
        flags,&ctime,&published));
    if (published) {
        struct lwext4_node *owner=(struct lwext4_node *)node;
        struct kernel_vfs_node *pin;
        {
            TIMESTAMP_SCOPE(times,lwext4_instance(node->instance));
            ext4_stat_seq_begin(owner);
            owner->times[2]=ctime;
            ext4_stat_seq_end(owner);
            publish_relatime_due(owner);
            if (!++owner->time_version[2]) __builtin_trap();
            owner->dirty_fields&=~EXT4_TIME_CTIME;
            pin=time_drop_dirty(owner);
            __atomic_store_n(&node->attributes,flags,__ATOMIC_RELEASE);
        }
        if (pin && kernel_vfs_node_release(&pin)) __builtin_trap();
        if (result) kernel_vfs_record_writeback_error(node,result);
    }
    return result;
}

static int ext4_backend_set_mode(struct kernel_vfs_file *file, uint32_t mode)
{
    if (!file || !file->private_data || file->state != VFS_FILE_STATE_LIVE)
        return -KERNEL_EINVAL;
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if (node->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_chmod_allowed(node->uid,node->gid,&mode); if (allowed) return allowed;
    struct lwext4_node *owner = (struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    int result = mount_error(adapter);
    if (result) return lwext4_error(result);
    uint64_t epoch;
    bool cacheable = can_defer_attribute_times(owner, adapter);
    void *acl=NULL;size_t acl_size=0;
    result = cacheable && ext4_access_acl_absent(owner, &epoch) ?
        -KERNEL_ENODATA : ext4_acl_read(node,KERNEL_ACL_ACCESS,&acl,&acl_size);
    bool no_acl = result == -KERNEL_ENODATA;
    if (cacheable && no_acl && (mode & 07777U) == (node->mode & 07777U)) {
        __atomic_store_n(&owner->access_acl_absent_epoch,epoch,__ATOMIC_RELEASE);
        result=defer_ctime(owner);
        if (!result && kernel_vfs_file_mount_synchronous(file))
            result=lwext4_error(writeback_times(node,true));
        return result;
    }
    if (no_acl)
        result=lwext4_error(ext4_file_set_mode(lwext4_node_file(node),mode & 07777U));
    else if (!result) {
        result=kernel_acl_chmod(acl,acl_size,mode);
        size_t disk_size=0;void *disk=NULL;
        if (!result) result=kernel_acl_to_ext4(acl,acl_size,NULL,0,&disk_size);
        if (!result) {
            enum kernel_heap_status status=kernel_heap_allocate(node->instance->heap,disk_size,&disk);
            if (status) result=status==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        }
        if (!result) result=kernel_acl_to_ext4(acl,acl_size,disk,disk_size,&disk_size);
        if (!result) result=lwext4_error(ext4_file_set_acl(lwext4_node_file(node),
            EXT4_XATTR_INDEX_POSIX_ACL_ACCESS,disk,disk_size,false,true,mode));
        if (disk) kernel_heap_release(node->instance->heap,disk);
        kernel_heap_release(node->instance->heap,acl);
    }
    if (!result) {
        node->mode = (node->mode & ~07777U) | (mode & 07777U);
        file->mode = node->mode;
        /* chmod without an access ACL only edits mode and ctime. The inode
         * writer excludes ACL changes until we publish the accepted epoch. */
        if (cacheable && no_acl) {
            uint64_t next = __atomic_load_n(&owner->metadata_epoch,__ATOMIC_ACQUIRE) + 1U;
            __atomic_store_n(&owner->access_acl_absent_epoch,next,__ATOMIC_RELEASE);
        }
    }
    return result;
}

static int ext4_backend_set_owner(struct kernel_vfs_file *file, uint32_t uid, uint32_t gid)
{
    if (!file || !file->private_data || file->state != VFS_FILE_STATE_LIVE)
        return -KERNEL_EINVAL;
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if (node->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_chown_allowed(node->uid,node->gid,node->mode,uid,gid); if (allowed) return allowed;
    struct lwext4_node *owner = (struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    int result = mount_error(adapter);
    if (result) return lwext4_error(result);
    uint32_t mode=kernel_vfs_chown_mode(node->mode,node->gid,gid==UINT32_MAX?node->gid:gid);
    if ((uid == UINT32_MAX || uid == node->uid) && (gid == UINT32_MAX || gid == node->gid) &&
        mode == node->mode && owner->capability_absent && can_defer_attribute_times(owner, adapter)) {
        result=defer_ctime(owner);
        if (!result && kernel_vfs_file_mount_synchronous(file))
            result=lwext4_error(writeback_times(node,true));
        return result;
    }
    result = lwext4_error(ext4_file_set_owner(lwext4_node_file(node), uid, gid, mode));
    if (!result) {
        file->mode = node->mode = mode;
        if (uid!=UINT32_MAX) node->uid=uid;
        if (gid!=UINT32_MAX) node->gid=gid;
    }
    return result;
}

static int retain_node_inode(struct kernel_vfs_node *node)
{
#if BOAROS_MAX_CPUS > 1
    struct lwext4_node *live=(struct lwext4_node *)node;
    kernel_raw_lock_init(&live->read_extents.lock,KERNEL_RAW_RANK_FILE_MAPPING);
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    if(!adapter->locks.resource_acquire || adapter->instance.read_only ||
       !adapter->device.fs->jbd_journal)return EOK;
    /* Root and directory handles can precede worker/parallel publication.
     * Their identity already lives; no mutex is held by this reference. */
    return boaros_lwext4_inode_get(&adapter->backend_lock,
        lwext4_node_file(node)->inode,&live->inode_resource);
#else
    (void)node;return EOK;
#endif
}
static int close_node_file(struct kernel_vfs_node *node)
{
    ext4_file *file=lwext4_node_file(node);
    if (file->mp) ext4_file_release_reservations(file,0);
    int result=file->mp?ext4_fclose(file):EOK;
    /* Failed close remains owned by the existing cleanup node. */
    struct lwext4_node *live=(struct lwext4_node *)node;
    if (!result && live->directory_mapping) {
        kernel_heap_release(node->instance->heap,live->directory_mapping);
        live->directory_mapping=NULL;
    }
    if (!result && (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK &&
        !live->inline_link_length && live->external_link) {
        kernel_heap_release(node->instance->heap,live->external_link);
        live->external_link=NULL;
    }
#if BOAROS_MAX_CPUS > 1
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    if(!result)boaros_lwext4_inode_put(&adapter->backend_lock,
        &((struct lwext4_node *)node)->inode_resource);
#endif
    return result;
}

static bool valid_disk_inode_type(uint32_t mode)
{
    switch (mode & KERNEL_VFS_S_IFMT) {
    case KERNEL_VFS_S_IFREG:
    case KERNEL_VFS_S_IFDIR:
    case KERNEL_VFS_S_IFLNK:
    case KERNEL_VFS_S_IFBLK:
    case KERNEL_VFS_S_IFCHR:
    case KERNEL_VFS_S_IFIFO:
    case KERNEL_VFS_S_IFSOCK:
        return true;
    default:
        return false;
    }
}
static int ext4_backend_open_inode(struct kernel_vfs_mount *mount,
                        const char *path, uint64_t inode_number,
                        uint32_t inode_mode,
                        struct kernel_vfs_file *file, const uint32_t *generation)
{
    struct lwext4_mount_adapter *adapter;
    struct kernel_vfs_node *node;
    enum kernel_heap_status heap_status;
    uint32_t mode;
    struct ext4_inode inspected;
    struct ext4_inode *initial=&inspected;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_LIVE ||
        mount->private_data == 0 ||
        (path == 0 ? inode_number == 0U : path[0] != '/') ||
        file == 0 || file->state != VFS_FILE_STATE_EMPTY ||
        file->private_data != 0) {
        return -KERNEL_EINVAL;
    }
    if (inode_number > UINT32_MAX) return -KERNEL_EINVAL;
    adapter = mount->private_data;
    BACKEND_PATH(adapter, path);
    if (path != 0) {
        result = ext4_mode_get(path, &mode);
        if (result != EOK) return lwext4_error(result);
    } else {
        mode = inode_mode;
    }
    heap_status = kernel_heap_allocate_zeroed(adapter->instance.heap,
                                              1U,
                                              sizeof(struct lwext4_node),
                                              (void **)&node);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY ?
                   -KERNEL_ENOMEM : -KERNEL_EIO;
    }

    node->instance=&adapter->instance;
    node->backend_data = &((struct lwext4_node *)node)->file;
    if (path == 0) {
        if (generation)
            result=ext4_fopen_handle(lwext4_node_file(node),adapter->mount_point,
                inode_number,*generation,initial);
        else {
#if BOAROS_MAX_CPUS == 1
            struct lwext4_node *live=(struct lwext4_node *)node;
            result=ext4_fopen_inode_snapshot(lwext4_node_file(node),adapter->mount_point,
                inode_number,&live->open_snapshot);
            initial=&live->open_snapshot.inode;
            if (live->open_snapshot.no_xattrs) live->access_acl_absent_epoch=1;
#else
            result=ext4_fopen_inode(lwext4_node_file(node),adapter->mount_point,inode_number,initial);
#endif
        }
        if (result != EOK) {
            if (result == EIO || result == EUCLEAN) report_ext4_error(adapter, result, 0, 0);
            kernel_heap_release(adapter->instance.heap, node);
            return lwext4_error(result);
        }
    } else if ((mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) {
        /* ext4_fopen refuses directories; ext4_dir_open_file accepts them and
         * leaves the same file handle shape without allocating an ext4_dir on stack. */
        result = ext4_dir_open_file(lwext4_node_file(node), path);
        if (result != EOK) {
            kernel_heap_release(adapter->instance.heap, node);
            return lwext4_error(result);
        }
    } else if ((mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFCHR) {
        result = ext4_chrdev_open_file(lwext4_node_file(node), path);
        if (result != EOK) {
            kernel_heap_release(adapter->instance.heap, node);
            return lwext4_error(result);
        }
    } else {
        if (!adapter->instance.read_only) {
            result = ext4_fopen(lwext4_node_file(node), path, "r+");
            if (result != EOK) {
                result = ext4_fopen(lwext4_node_file(node), path, "r");
            }
        } else {
            result = ext4_fopen(lwext4_node_file(node), path, "r");
        }
        if (result != EOK) {
            kernel_heap_release(adapter->instance.heap, node);
            return lwext4_error(result);
        }
    }
    node->inode = lwext4_node_file(node)->inode;
    node->max_size = lwext4_node_file(node)->fmax;
    node->size = ext4_fsize(lwext4_node_file(node));
    if (path) result=ext4_fraw_inode_fill(lwext4_node_file(node),initial);
    node->mode=ext4_inode_get_mode(&adapter->device.fs->sb,initial);
    ((struct lwext4_node *)node)->generation = ext4_inode_get_generation(initial);
    if (!result && !valid_disk_inode_type(node->mode)) {
        report_ext4_error(adapter, EUCLEAN, node->inode, ((struct lwext4_node *)node)->generation);
        result = EUCLEAN;
    }
    node->uid=ext4_inode_get_uid(initial);node->gid=ext4_inode_get_gid(initial);
    node->attributes=ext4_inode_get_flags(initial)&KERNEL_VFS_INODE_ATTRIBUTES;
    if (!result) {
        node->detached_read = adapter->device.fs->jbd_journal &&
            (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
            ext4_inode_has_flag(initial,EXT4_INODE_FLAG_EXTENTS);
        initialize_times(node,adapter,initial);
        /* An inline link's target is already in the validated inode snapshot.
         * The live inode owns these immutable bytes across rename and unlink. */
        if ((node->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK &&
            node->size < sizeof(initial->blocks) &&
            !ext4_inode_get_blocks_count(&adapter->device.fs->sb, initial)) {
            struct lwext4_node *owner = (struct lwext4_node *)node;
            memcpy(owner->inline_link, initial->blocks, node->size);
            owner->inline_link_length = node->size;
        }
    }
    if(!result)result=retain_node_inode(node);
    if (result) {
        if (close_node_file(node) != EOK) {
            node->instance = &adapter->instance;
            kernel_vfs_cleanup_node(node);
        } else kernel_heap_release(adapter->instance.heap, node);
        return lwext4_error(result);
    }
    return kernel_vfs_publish_node(mount, node, file, 0);
}

static int ext4_backend_open(struct kernel_vfs_mount *mount, const char *path,
    uint64_t inode, uint32_t mode, struct kernel_vfs_file *file)
{ return ext4_backend_open_inode(mount, path, inode, mode, file, NULL); }

static void ext4_handle_filesystem(struct kernel_vfs_instance *instance, unsigned char uuid[16])
{ memcpy(uuid, lwext4_instance(instance)->device.fs->sb.uuid, 16); }

static uint32_t ext4_handle_generation(struct kernel_vfs_node *node)
{ return ((struct lwext4_node *)node)->generation; }

static int ext4_handle_open(struct kernel_vfs_mount *mount, const struct kernel_vfs_handle *handle,
    struct kernel_vfs_file *file)
{ return ext4_backend_open_inode(mount, NULL, handle->inode, 0, file, &handle->generation); }

static const struct kernel_vfs_export_ops ext4_export = {
    .type = KERNEL_VFS_HANDLE_EXT4,
    .filesystem = ext4_handle_filesystem,
    .generation = ext4_handle_generation,
    .open = ext4_handle_open,
};

struct namespace_create {
    const char *mount, *path, *target;
    struct kernel_vfs_node *node, *qualified_parent;
    struct ext4_inode *initial;
    uint32_t parent, mode, type, device;
    uint32_t uid,gid,umask;
    void *access_acl,*default_acl;
    size_t access_size,default_size;
    struct kernel_vfs_handle *handle;
    bool prepare_acl;
    bool reuse_parent_times;
};
static int apply_namespace_create(void *context)
{
    struct namespace_create *request = context;
    ext4_file temporary={0};
    ext4_file *file=request->node?lwext4_node_file(request->node):&temporary;
    if (file && file->mp) {
        int result = close_node_file(request->node);
        if (result) return result;
        memset(file, 0, sizeof(*file));
    }
    struct ext4_create_acl acl = {request->access_acl, request->default_acl,
        request->access_size, request->default_size};
    int result;
    if (request->qualified_parent && request->type == KERNEL_VFS_S_IFREG &&
        ext4_current_trans(lwext4_instance(request->qualified_parent->instance)->device.fs))
        result = ext4_create_regular_missing(lwext4_node_file(request->qualified_parent),
            request->path, request->mode, request->uid, request->gid, file, request->initial,
            request->reuse_parent_times);
    else if (request->qualified_parent && (request->type == KERNEL_VFS_S_IFDIR ||
        request->type == KERNEL_VFS_S_IFIFO) &&
        ext4_current_trans(lwext4_instance(request->qualified_parent->instance)->device.fs))
        result = ext4_create_node_missing(lwext4_node_file(request->qualified_parent),
            request->path, request->mode | request->type, request->uid, request->gid, file);
    else if (request->path)
        result = ext4_create_child_acl(request->mount, request->parent, request->path,
            request->mode | request->type, request->device, request->target, file,
            request->initial, request->uid, request->gid, request->prepare_acl ? &acl : NULL);
    else
        result = ext4_tmpfile_child_acl(request->mount, request->parent, request->mode | request->type,
            file, request->initial, request->uid, request->gid, request->prepare_acl ? &acl : NULL);
    if (!result && !request->prepare_acl && request->access_acl)
        result=ext4_file_set_acl(file,EXT4_XATTR_INDEX_POSIX_ACL_ACCESS,
            request->access_acl,request->access_size,false,false,0);
    if (!result && !request->prepare_acl && request->default_acl)
        result=ext4_file_set_acl(file,EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT,
            request->default_acl,request->default_size,false,false,0);
    /* The live node's time cache must include the inherited ACL updates. */
    if (!result && !request->prepare_acl && request->initial && (request->access_acl || request->default_acl))
        result=ext4_fraw_inode_fill(file,request->initial);
    /* Bind before the outer operation accepts the new directory entry, so
     * allocation failure aborts create instead of following a committed name. */
    if(!result && request->node)result=retain_node_inode(request->node);
    if (!result && request->handle) {
        request->handle->inode = file->inode;
        request->handle->generation = ext4_inode_get_generation(request->initial);
    }
    if (!request->node && file->mp) {
        int close_result=ext4_fclose(file);
        if (!result) result=close_result;
    }
    return result;
}
static int namespace_acl_encode(struct kernel_heap *heap,const void *acl,size_t size,
                                void **out,size_t *length)
{
    int result=kernel_acl_to_ext4(acl,size,NULL,0,length);
    if (result) return -result;
    enum kernel_heap_status status=kernel_heap_allocate(heap,*length,out);
    if (status) return status==KERNEL_HEAP_STATUS_EMPTY ? ENOMEM : EIO;
    result=kernel_acl_to_ext4(acl,size,*out,*length,length);
    return result ? -result : EOK;
}
static int namespace_create_execute(struct lwext4_mount_adapter *adapter,struct namespace_create *request)
{
    struct kernel_vfs_node *parent=request->qualified_parent;
    if (!parent) parent=kernel_vfs_node_pin(&adapter->instance,request->parent);
    if (!parent) return EIO;
    uint32_t mode=request->mode|request->type;
    int result=EOK;void *def=NULL,*access=NULL;size_t size=0;
    {
        KERNEL_LOCK_SCOPE(io);kernel_vfs_node_lock(parent,&io,0);
        kernel_vfs_creation_identity(parent->mode,parent->gid,&mode,&request->uid,&request->gid);
        if (request->type!=KERNEL_VFS_S_IFLNK) {
            struct lwext4_node *directory=(struct lwext4_node *)parent;
            bool accepted_view=!kernel_io_context_inline()->ext4_operations;
            int error=-KERNEL_ENODATA;
            if (!accepted_view || !__atomic_load_n(&directory->default_acl_absent,__ATOMIC_RELAXED)) {
                error=ext4_acl_read(parent,KERNEL_ACL_DEFAULT,&def,&size);
                if (accepted_view && error==-KERNEL_ENODATA)
                    __atomic_store_n(&directory->default_acl_absent,1,__ATOMIC_RELAXED);
            }
            if (error==-KERNEL_ENODATA) mode &= ~request->umask;
            else if (error) result=-error;
            else {
                enum kernel_heap_status status=kernel_heap_allocate(adapter->instance.heap,size,&access);
                if (status) result=status==KERNEL_HEAP_STATUS_EMPTY ? ENOMEM : EIO;
                else {
                    memcpy(access,def,size);
                    int extended=kernel_acl_create(access,size,&mode);
                    if (extended<0) result=EIO;
                    else if (extended) result=namespace_acl_encode(adapter->instance.heap,access,size,
                                                &request->access_acl,&request->access_size);
                    if (!result && request->type==KERNEL_VFS_S_IFDIR)
                        result=namespace_acl_encode(adapter->instance.heap,def,size,
                                                &request->default_acl,&request->default_size);
                }
            }
        }
    }
    /* mkdir and FIFO creation hold the parent namespace writer from the
     * negative lookup through acceptance. Keep the ACL lookup's parent pin
     * for the same transaction, including the unjournaled fallback. */
    bool keep_parent=!request->qualified_parent && !request->handle &&
        (request->type==KERNEL_VFS_S_IFDIR || request->type==KERNEL_VFS_S_IFIFO);
    if (keep_parent) request->qualified_parent=parent;
    else if (!request->qualified_parent && kernel_vfs_node_release(&parent)) __builtin_trap();
    request->mode=mode;
    if (def) kernel_heap_release(adapter->instance.heap,def);
    if (access) kernel_heap_release(adapter->instance.heap,access);
    request->prepare_acl = !adapter->device.fs->jbd_journal &&
        (request->access_acl || request->default_acl);
    request->reuse_parent_times = adapter->device.fs->jbd_journal &&
        request->qualified_parent && request->type == KERNEL_VFS_S_IFREG &&
        !request->access_acl && !request->default_acl && !ext4_current_operation(adapter->device.fs);
    if (!result) {
        result=ext4_metadata_execute(adapter->mount_point,apply_namespace_create,request);
        if (result==EAGAIN && request->reuse_parent_times) {
            request->reuse_parent_times=false;
            result=ext4_metadata_execute(adapter->mount_point,apply_namespace_create,request);
        }
    }
    if (keep_parent) {
        request->qualified_parent=NULL;
        if (kernel_vfs_node_release(&parent)) __builtin_trap();
    }
    if (request->access_acl) kernel_heap_release(adapter->instance.heap,request->access_acl);
    if (request->default_acl) kernel_heap_release(adapter->instance.heap,request->default_acl);
    return result;
}

struct namespace_remove {
    const char *mount, *path;
    uint32_t parent, inode;
    bool orphan;
    int directory;
};
static int apply_namespace_remove(void *context)
{
    struct namespace_remove *request = context;
    request->inode = 0; request->orphan = false;
    return ext4_unlink_child(request->mount, request->parent, request->path,
        request->directory, &request->inode, &request->orphan);
}
struct namespace_rename {
    const char *mount,*old_name,*new_name;
    uint32_t old_parent,new_parent;
    unsigned flags;
    uint32_t whiteout_uid,whiteout_gid;
    struct ext4_rename_result result;
};
static int apply_namespace_rename(void *context)
{
    struct namespace_rename *request=context;
    request->result=(struct ext4_rename_result){0};
    int error=ext4_rename_child(request->mount,request->old_parent,request->old_name,strlen(request->old_name),
        request->new_parent,request->new_name,strlen(request->new_name),
        request->flags & ~KERNEL_VFS_LAYER_WHITEOUT,&request->result);
    if (error || !request->result.changed || !(request->flags & KERNEL_VFS_LAYER_WHITEOUT))
        return error;
    /* The enclosing journal operation accepts both names or neither. A
     * failed allocation rolls back the victim and its orphan enrollment too. */
    return ext4_create_child(request->mount,request->old_parent,request->old_name,
        KERNEL_VFS_S_IFCHR,0,NULL,NULL,NULL,request->whiteout_uid,request->whiteout_gid);
}
struct namespace_link { const char *mount,*name;uint32_t source,parent; bool tmpfile; };
static int apply_namespace_link(void *context)
{
    struct namespace_link *request=context;
    return request->tmpfile ?
        ext4_tmpfile_link_child(request->mount,request->source,request->parent,request->name,strlen(request->name)) :
        ext4_link_child(request->mount,request->source,request->parent,request->name,strlen(request->name));
}


static int ext4_backend_create_common(struct kernel_vfs_mount *mount,
                          uint64_t parent_inode, struct kernel_vfs_node *parent, const char *path,
                          uint32_t mode,
                          struct kernel_vfs_file *file,uint32_t umask)
{
    struct lwext4_mount_adapter *adapter;
    struct kernel_vfs_node *node;
    enum kernel_heap_status heap_status;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_LIVE ||
        mount->private_data == 0 || !parent_inode || parent_inode > UINT32_MAX ||
        file == 0 || file->state != VFS_FILE_STATE_EMPTY ||
        file->private_data != 0) {
        return -KERNEL_EINVAL;
    }
    adapter = mount->private_data;
    if (adapter->instance.read_only) {
        return -KERNEL_EROFS;
    }
    if (!path && adapter->device.fs->ext2_format)
        return -KERNEL_EOPNOTSUPP;
    heap_status = kernel_heap_allocate_zeroed(adapter->instance.heap,
                                              1U,
                                              sizeof(struct lwext4_node),
                                              (void **)&node);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY ?
                   -KERNEL_ENOMEM : -KERNEL_EIO;
    }

    node->instance=&adapter->instance;
    node->backend_data = &((struct lwext4_node *)node)->file;
    struct ext4_inode initial;
    uint32_t type=mode & KERNEL_VFS_S_IFMT;
    if (!type) type=KERNEL_VFS_S_IFREG;
    struct namespace_create request={.mount=adapter->mount_point,.parent=parent_inode,
        .qualified_parent=parent,.path=path,.node=node,.initial=&initial,
        .mode=mode&07777U,.type=type,.umask=umask};
    result=namespace_create_execute(adapter,&request);
    if (result != EOK) {
        /* This unopened owner has no data or mapping; the mount owns any
         * uncertain journal state. An aborted create must not unlink by name. */
        if (close_node_file(node)!=EOK) {
            node->instance=&adapter->instance;
            kernel_vfs_cleanup_node(node);
        } else kernel_heap_release(adapter->instance.heap,node);
        return lwext4_error(result);
    }

    node->inode = lwext4_node_file(node)->inode;
    node->max_size = lwext4_node_file(node)->fmax;
    node->size = ext4_fsize(lwext4_node_file(node));
    node->mode=ext4_inode_get_mode(&adapter->device.fs->sb,&initial);
    ((struct lwext4_node *)node)->generation = ext4_inode_get_generation(&initial);
    node->uid=ext4_inode_get_uid(&initial);node->gid=ext4_inode_get_gid(&initial);
    node->attributes=ext4_inode_get_flags(&initial)&KERNEL_VFS_INODE_ATTRIBUTES;
    initialize_times(node, adapter, &initial);
    ((struct lwext4_node *)node)->capability_absent=1;
    if (!request.access_size)
        ((struct lwext4_node *)node)->access_acl_absent_epoch=1;
    ((struct lwext4_node *)node)->delalloc.fresh_extent=type==KERNEL_VFS_S_IFREG &&
        (adapter->device.fs->ext2_format || ext4_inode_has_flag(&initial,EXT4_INODE_FLAG_EXTENTS));
    node->detached_read = adapter->device.fs->jbd_journal &&
        ((struct lwext4_node *)node)->delalloc.fresh_extent;
    node->unlinked = path == NULL;
    return kernel_vfs_publish_node(mount, node, file, 1);
}

static int ext4_backend_create(struct kernel_vfs_mount *mount,
    struct kernel_vfs_node *parent, const char *path, uint32_t mode,
    struct kernel_vfs_file *file, uint32_t umask)
{ return ext4_backend_create_common(mount, parent->inode, parent, path, mode, file, umask); }

static int ext4_backend_tmpfile(struct kernel_vfs_mount *mount, uint64_t parent,
    uint32_t mode, struct kernel_vfs_file *file, uint32_t umask)
{ return ext4_backend_create_common(mount, parent, NULL, NULL, mode, file, umask); }

static int time_access_needed(const struct lwext4_node *node, struct ext4_timestamp now,unsigned policy)
{
    return (policy&VFS_ATIME_STRICT) ||
        now.seconds>=__atomic_load_n(&node->relatime_due,__ATOMIC_RELAXED);
}

/* The common relatime hit only samples the current clock. Keep mutation
 * guards, the dirty list and the second clock sample on the update path. */
static __attribute__((noinline)) void ext4_update_access_time(
    struct kernel_vfs_file *file, struct kernel_vfs_node *base, bool nowait)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(base->instance);
    struct lwext4_node *node = (struct lwext4_node *)base;
    struct ext4_timestamp now;
    /* Suppressed relatime reads do not mutate the mount. Recheck after taking
     * remount qualification: another reader may already have published atime. */
    KERNEL_LOCK_SCOPE(mutation);
    if (!file->write_lease) {
        if (nowait) {
            struct kernel_rwlock *reconfiguration = &base->instance->reconfiguration;
            if (!kernel_lock_held(reconfiguration, 0) &&
                !kernel_rwlock_try_read(reconfiguration, &mutation)) return;
        } else kernel_vfs_mutation_lock(file->mount, &mutation);
    }
    if (!kernel_vfs_file_atime_enabled(file) || mount_error(adapter) ||
        !ext4_file_read_clock(lwext4_node_file(base), &now)) return;
    int notify = 0;
    {
        TIMESTAMP_SCOPE(times, adapter);
        if (time_access_needed(node, now,file->mount->atime_policy))
            notify = time_dirty_locked(node, EXT4_TIME_ATIME, now);
    }
    time_notify(adapter, notify);
}

static void ext4_backend_accessed_mode(struct kernel_vfs_file *file,
    bool relatime_expired, bool nowait)
{
    if (__builtin_expect(!file, 0)) return;
    struct kernel_vfs_node *base = file->private_data;
    if (__builtin_expect((((uint64_t)(file->state != VFS_FILE_STATE_LIVE) |
                           (uint64_t)(base == NULL)) != 0U), 0))
        return;
    if (__builtin_expect((base->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG, 0)) {
        struct lwext4_mount_adapter *adapter = lwext4_instance(base->instance);
        if (nowait || base->instance->read_only || mount_error(adapter)) return;
        KERNEL_LOCK_SCOPE(mutation);
        if (!file->write_lease) kernel_vfs_mutation_lock(file->mount, &mutation);
        if (kernel_vfs_file_atime_enabled(file)) {
            unsigned fields=EXT4_TIME_ATIME;
            if (!(file->mount->atime_policy&VFS_ATIME_STRICT)) {
                fields|=EXT4_TIME_RELATIME;
                if (relatime_expired) fields|=EXT4_TIME_RELATIME_CHECKED;
            }
            (void)ext4_file_touch(lwext4_node_file(base),fields);
        }
        return;
    }
    struct lwext4_node *node = (struct lwext4_node *)base;
    if (__builtin_expect(node->noatime != 0, 0)) return;
    struct ext4_timestamp now;
    if (__builtin_expect(!(file->mount->atime_policy & VFS_ATIME_STRICT), 1)) {
#if BOAROS_MAX_CPUS == 1
        int64_t due = node->relatime_due;
#else
        int64_t due = __atomic_load_n(&node->relatime_due, __ATOMIC_ACQUIRE);
#endif
        if (__builtin_expect(due != INT64_MIN, 1)) {
            if (__builtin_expect(ext4_file_uses_clock(lwext4_node_file(base), vfs_realtime), 1)) {
#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
                int64_t sec;
                if (!kernel_time_coarse_realtime_seconds_up(&sec) || sec < due) return;
#else
                if (kernel_time_coarse_realtime_second() < due) return;
#endif
            } else if (!ext4_file_read_clock(lwext4_node_file(base),&now) ||
                now.seconds<due) return;
        }
    }
    ext4_update_access_time(file, base, nowait);
}

static void ext4_backend_accessed(struct kernel_vfs_file *file)
{ ext4_backend_accessed_mode(file,false,false); }

static void ext4_backend_accessed_nowait(struct kernel_vfs_file *file)
{ ext4_backend_accessed_mode(file,false,true); }

static void ext4_backend_accessed_after_relatime(struct kernel_vfs_file *file)
{ ext4_backend_accessed_mode(file,true,false); }

static int ext4_backend_exec_metadata(struct kernel_vfs_node *node,struct kernel_vfs_exec_metadata *out)
{
    size_t size=0;
    int result=ext4_file_capability(lwext4_node_file(node),out->filecap,sizeof(out->filecap),&size);
    if (result==ENODATA || result==ENOTSUP) return 0;
    if (result) return lwext4_error(result);
    out->filecap_size=size;out->filecap_present=1;
    return 0;
}
/* The inode qualification keeps the ACL and mode stable across both reads. */
static int ext4_acl_read(struct kernel_vfs_node *node,const char *name,void **out,size_t *length)
{
    size_t raw_size=0,converted_size=0;
    int result=ext4_file_getxattr(lwext4_node_file(node),name,strlen(name),NULL,0,&raw_size);
    if (result) return lwext4_error(result);
    if (raw_size>KERNEL_XATTR_SIZE_MAX) return -KERNEL_EIO;
    void *raw=NULL,*converted=NULL;
    enum kernel_heap_status status=kernel_heap_allocate(node->instance->heap,raw_size,&raw);
    if (status) return status==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    size_t actual=0;
    result=lwext4_error(ext4_file_getxattr(lwext4_node_file(node),name,strlen(name),raw,raw_size,&actual));
    if (!result) result=kernel_acl_from_ext4(raw,actual,NULL,0,&converted_size);
    if (!result && converted_size>KERNEL_XATTR_SIZE_MAX) result=-KERNEL_EIO;
    if (!result) {
        status=kernel_heap_allocate(node->instance->heap,converted_size,&converted);
        if (status) result=status==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    }
    if (!result) result=kernel_acl_from_ext4(raw,actual,converted,converted_size,&converted_size);
    kernel_heap_release(node->instance->heap,raw);
    if (result) {if (converted) kernel_heap_release(node->instance->heap,converted);return result;}
    *out=converted;*length=converted_size;return 0;
}
static bool ext4_access_acl_absent(const struct lwext4_node *node,uint64_t *epoch)
{
    *epoch=__atomic_load_n(&node->metadata_epoch,__ATOMIC_ACQUIRE)+1U;
    return *epoch && __atomic_load_n(&node->access_acl_absent_epoch,__ATOMIC_ACQUIRE)==*epoch;
}

static bool ext4_access_cached(struct kernel_vfs_node *node,const struct kernel_credentials *cred,unsigned access)
{
    if (cred->fsuid!=node->uid && (node->mode&0070U)) {
        uint64_t epoch;
        if (!ext4_access_acl_absent((struct lwext4_node *)node,&epoch) ||
            ext4_current_operation(lwext4_instance(node->instance)->device.fs)) return false;
    }
    return !kernel_vfs_dac_permission(node->mode,node->uid,node->gid,access,cred);
}

static int ext4_backend_permission(struct kernel_vfs_node *node,const struct kernel_credentials *cred,unsigned access)
{
    if (cred->fsuid==node->uid || !(node->mode & 0070U))
        return kernel_vfs_dac_permission(node->mode,node->uid,node->gid,access,cred);
    struct lwext4_node *live=(struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    bool accepted=!ext4_current_operation(adapter->device.fs);
    uint64_t epoch=0;
    /* The caller's inode or directory guard excludes access ACL edits. */
    if (accepted && ext4_access_acl_absent(live,&epoch))
        return kernel_vfs_dac_permission(node->mode,node->uid,node->gid,access,cred);
    void *acl=NULL;size_t length=0;
    int result=ext4_acl_read(node,KERNEL_ACL_ACCESS,&acl,&length);
    if (result==-KERNEL_ENODATA) {
        if (accepted) {
            TIMESTAMP_SCOPE(guard,adapter);
            if (live->metadata_epoch+1U==epoch)
                __atomic_store_n(&live->access_acl_absent_epoch,epoch,__ATOMIC_RELEASE);
        }
        return kernel_vfs_dac_permission(node->mode,node->uid,node->gid,access,cred);
    }
    if (result) return result;
    result=kernel_acl_dac_permission(acl,length,node->mode,node->uid,node->gid,cred,access);
    kernel_heap_release(node->instance->heap,acl);
    return result;
}
/* VFS checks access for each caller. The identifier and bytes share the
 * link storage on regular files. A failed transaction also retires its
 * metadata epoch, so a reader never saves the result across a version change. */
static int get_file_attribute(struct lwext4_node *live, const char *name,
    void *value, size_t size)
{
    ext4_file *file=lwext4_node_file(&live->node);
    struct lwext4_mount_adapter *adapter=lwext4_instance(live->node.instance);
    struct lwext4_user_attribute *cache=&live->user_attr;
    size_t length=strlen(name), count=0;
    uint64_t epoch=0;
    bool eligible=length<=sizeof(cache->bytes) && !strncmp(name,"user.",5) &&
        (live->node.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
        !ext4_current_operation(adapter->device.fs) && !mount_error(adapter);
    if (eligible) {
        TIMESTAMP_SCOPE(guard,adapter);
        epoch=live->metadata_epoch;
        if (cache->epoch==epoch && cache->name_size==length &&
            !memcmp(cache->bytes,name,length)) {
            count=cache->value_size;
            if (size && count>size) return -KERNEL_ERANGE;
            if (size && count) memcpy(value,cache->bytes+length,count);
            return (int)count;
        }
    }
    int result=ext4_file_getxattr(file,name,length,value,size,&count);
    if (result) return lwext4_error(result);
    if (eligible && value && count<=sizeof(cache->bytes)-length) {
        TIMESTAMP_SCOPE(guard,adapter);
        if (live->metadata_epoch==epoch) {
            cache->epoch=epoch;
            cache->name_size=length;
            cache->value_size=count;
            memcpy(cache->bytes,name,length);
            memcpy(cache->bytes+length,value,count);
        }
    }
    return (int)count;
}
static int ext4_backend_xattr(struct kernel_vfs_node *node,enum kernel_xattr_operation op,
    const char *name,void *value,size_t size,uint32_t flags)
{
    ext4_file *file=lwext4_node_file(node);size_t count=0;int result;
    int acl=op!=KERNEL_XATTR_LIST && (!strcmp(name,KERNEL_ACL_ACCESS) ||
                                      !strcmp(name,KERNEL_ACL_DEFAULT));
    if (acl) {
        bool access=!strcmp(name,KERNEL_ACL_ACCESS);
        uint8_t index=access ? EXT4_XATTR_INDEX_POSIX_ACL_ACCESS : EXT4_XATTR_INDEX_POSIX_ACL_DEFAULT;
        if (op==KERNEL_XATTR_GET) {
            void *data=NULL;size_t length=0;
            result=ext4_acl_read(node,name,&data,&length);
            if (result) return result;
            if (size && size<length) result=-KERNEL_ERANGE;
            else if (size) memcpy(value,data,length);
            kernel_heap_release(node->instance->heap,data);
            return result ? result : (int)length;
        }
        uint32_t mode=node->mode;int extended=1;
        if (access && op==KERNEL_XATTR_SET) {
            extended=kernel_acl_mode(value,size,&mode);
            if (extended<0) return extended;
            result=kernel_vfs_chmod_allowed(node->uid,node->gid,&mode);
            if (result) return result;
        }
        bool remove=op==KERNEL_XATTR_REMOVE || !extended;
        void *disk=NULL;size_t length=0;
        if (!remove) {
            result=kernel_acl_to_ext4(value,size,NULL,0,&length);
            if (result) return result;
            enum kernel_heap_status status=kernel_heap_allocate(node->instance->heap,length,&disk);
            if (status) return status==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
            result=kernel_acl_to_ext4(value,size,disk,length,&length);
            if (result) {kernel_heap_release(node->instance->heap,disk);return result;}
        }
        struct lwext4_node *owner=(struct lwext4_node *)node;
        /* An unsuccessful update can have reached metadata publication. */
        if (!access) __atomic_store_n(&owner->default_acl_absent,0,__ATOMIC_RELAXED);
        result=lwext4_error(ext4_file_set_acl(file,index,disk,length,remove,
                                             access && op==KERNEL_XATTR_SET,mode));
        if (disk) kernel_heap_release(node->instance->heap,disk);
        if (!result && access && op==KERNEL_XATTR_SET) node->mode=mode;
        return result;
    }
    switch (op) {
    case KERNEL_XATTR_SET: result=ext4_file_setxattr(file,name,strlen(name),value,size,flags);break;
    case KERNEL_XATTR_GET: return get_file_attribute((struct lwext4_node *)node,name,value,size);
    case KERNEL_XATTR_LIST: result=ext4_file_listxattr(file,value,size,&count,flags & KERNEL_XATTR_LIST_TRUSTED);break;
    case KERNEL_XATTR_REMOVE: result=ext4_file_removexattr(file,name,strlen(name));break;
    default: __builtin_trap();
    }
    if (result) return lwext4_error(result);
    if (op==KERNEL_XATTR_SET || op==KERNEL_XATTR_REMOVE) {
        if (!strcmp(name,"security.capability")) ((struct lwext4_node *)node)->capability_absent=op==KERNEL_XATTR_REMOVE;
        return 0;
    }
    return (int)count;
}
static int ext4_backend_killpriv(struct kernel_vfs_node *node,uint32_t mode)
{
    struct lwext4_node *ext=(struct lwext4_node *)node;
    if (!ext->capability_absent) {
        size_t size=0;
        int result=ext4_file_capability(lwext4_node_file(node),NULL,0,&size);
        if (result==ENODATA || result==ENOTSUP) ext->capability_absent=1;
        else if (result && result!=ERANGE) return lwext4_error(result);
    }
    if (mode==node->mode && ext->capability_absent) return 0;
    int result=ext4_file_remove_privileges(lwext4_node_file(node),mode);
    if (!result) {node->mode=mode;ext->capability_absent=1;}
    return lwext4_error(result);
}

static inline bool write_coarse_time_current(const struct lwext4_node *ext,
    struct ext4_timestamp now, uint32_t gen)
{
    return ((uint64_t)(__atomic_load_n(&ext->time_queried, __ATOMIC_ACQUIRE) != 0) |
            (uint64_t)(__atomic_load_n(&ext->last_write_epoch_gen, __ATOMIC_RELAXED) ^ gen) |
            (uint64_t)(ext->last_write_coarse_sec ^ now.seconds) |
            (uint64_t)(ext->last_write_coarse_nsec ^ now.nanoseconds) |
            (uint64_t)(__atomic_load_n(&ext->relatime_due, __ATOMIC_RELAXED) != INT64_MIN)) == 0;
}

/* The inode writer serializes write-side sampling. The timestamp lock also
 * covers stat observations, relatime updates and the dirty timestamp list. */
static void write_coarse_time(struct lwext4_node *ext, struct lwext4_mount_adapter *adapter,
    struct ext4_timestamp coarse, uint32_t gen)
{
    int notify;
    {
        TIMESTAMP_SCOPE(times, adapter);
        bool queried = __atomic_load_n(&ext->time_queried, __ATOMIC_RELAXED) != 0;
        struct ext4_timestamp now = coarse;
        if ((queried ||
             __atomic_load_n(&ext->relatime_due, __ATOMIC_RELAXED) != INT64_MIN) &&
            !vfs_realtime(&now)) return;
        notify = time_update_locked(ext, EXT4_TIME_MTIME | EXT4_TIME_CTIME, &now, true, queried);
        ext->last_write_coarse_sec = coarse.seconds;
        ext->last_write_coarse_nsec = coarse.nanoseconds;
        __atomic_store_n(&ext->last_write_epoch_gen, gen, __ATOMIC_RELEASE);
    }
    time_notify(adapter, notify);
}

static int ext4_write_timestamps(struct kernel_vfs_node *node)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    int result = mount_error(adapter);
    if (result) return lwext4_error(result);
    struct lwext4_node *ext = (struct lwext4_node *)node;
    ext4_file *file = lwext4_node_file(node);
    if (ext4_file_uses_clock(file, vfs_realtime)) {
        struct ext4_timestamp coarse;
        uint32_t gen;
        if (kernel_time_coarse_realtime_split(&coarse.seconds, &coarse.nanoseconds, &gen) &&
            !write_coarse_time_current(ext, coarse, gen))
            write_coarse_time(ext, adapter, coarse, gen);
        return 0;
    }
    struct ext4_timestamp now;
    if (ext4_file_read_clock(file, &now))
        time_dirty(ext, EXT4_TIME_MTIME | EXT4_TIME_CTIME, now);
    return 0;
}

static int ext4_backend_modified(struct kernel_vfs_file *file,
                              uint64_t offset, int append)
{
    struct kernel_vfs_node *node;
    if (file == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0) return -KERNEL_EINVAL;
    node = file->private_data;
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if (node->instance->read_only) return -KERNEL_EROFS;
    if (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_IMMUTABLE) return -KERNEL_EPERM;
    if (append) offset = node->size;
    /* Linux generic/ext4 write checks reject the maximum position before
     * file_modified, even when the user buffer would fault. */
    if (offset >= node->max_size) return -KERNEL_EFBIG;
    return ext4_write_timestamps(node);
}

/* Keep the raw inode buffer out of a metadata hit's call frame. */
static __attribute__((noinline)) int read_inode_attributes(const struct kernel_vfs_file *file,
    struct kernel_vfs_stat *stat)
{
    struct kernel_vfs_node *node=file->private_data;
    struct ext4_inode inode;
    int result=ext4_fraw_inode_fill(lwext4_node_file(node),&inode);
    if (result!=EOK) return lwext4_error(result);
    fill_stat(file->mount,lwext4_instance(node->instance)->superblock,node->inode,&inode,stat);
    return 0;
}

static inline void snapshot_queried_times(struct lwext4_node *node,
    struct ext4_timestamp times[3])
{
    memcpy(times, node->times, sizeof(node->times));
    __atomic_store_n(&node->time_queried, 1U, __ATOMIC_RELEASE);
}

static inline void finish_regular_stat(const struct kernel_vfs_node *node,
    const struct lwext4_node *live, const struct ext4_timestamp times[3],
    struct kernel_vfs_stat *stat)
{
    /* The accepted attributes and timestamps have already been copied.
     * Like Linux getattr, live EOF and delayed blocks are separate
     * samples. Neither requires data I/O exclusion or a tree walk. */
    stat->size = kernel_vfs_node_size(node);
    stat->blocks+=__atomic_load_n(&live->delalloc.blocks,__ATOMIC_RELAXED)*(stat->blksize/512);
    stat->atime = (struct kernel_vfs_timespec){times[0].seconds, times[0].nanoseconds};
    stat->mtime = (struct kernel_vfs_timespec){times[1].seconds, times[1].nanoseconds};
    stat->ctime = (struct kernel_vfs_timespec){times[2].seconds, times[2].nanoseconds};
}

static bool ext4_backend_stat_cached(const struct kernel_vfs_file *file,
    struct kernel_vfs_stat *stat)
{
    if (__builtin_expect(!file || !stat || file->state != VFS_FILE_STATE_LIVE ||
        !file->private_data || !file->mount ||
        file->mount->state != VFS_MOUNT_STATE_LIVE || !file->mount->id, 0))
        return false;
    const struct kernel_vfs_node *node = file->private_data;
    if (__builtin_expect(!node->instance || !lwext4_instance(node->instance)->superblock, 0))
        return false;
    struct lwext4_node *live = (struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    if (__builtin_expect(ext4_current_operation(adapter->device.fs) != NULL, 0))
        return false;
    bool regular = (node->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG;
    uint32_t seq = __atomic_load_n(&live->stat_seq, __ATOMIC_ACQUIRE);
    if (__builtin_expect((seq & 1U) != 0U ||
        (regular && !*(const volatile uint32_t *)&live->time_queried), 0))
        return false;
    uint64_t epoch = *(const volatile uint64_t *)&live->metadata_epoch;
    if (__builtin_expect(*(const volatile uint64_t *)&live->metadata_seen != epoch, 0))
        return false;
    *stat = live->metadata;
    if (regular) {
        stat->atime = (struct kernel_vfs_timespec){live->times[0].seconds, live->times[0].nanoseconds};
        stat->mtime = (struct kernel_vfs_timespec){live->times[1].seconds, live->times[1].nanoseconds};
        stat->ctime = (struct kernel_vfs_timespec){live->times[2].seconds, live->times[2].nanoseconds};
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__builtin_expect(*(const volatile uint32_t *)&live->stat_seq != seq, 0))
        return false;
    stat->dev = node->instance->device_id;
    if (regular) {
        /* Like Linux getattr, live EOF and delayed blocks are independent
         * samples that do not need an additional acquire barrier here. */
        stat->size = *(const volatile uint64_t *)&node->size;
        uint64_t delalloc = *(const volatile uint64_t *)&live->delalloc.blocks;
        if (__builtin_expect(delalloc != 0U, 0))
            stat->blocks += delalloc * (stat->blksize / 512U);
    }
    return true;
}

static int ext4_backend_stat(const struct kernel_vfs_file *file,
                     struct kernel_vfs_stat *stat)
{
    const struct kernel_vfs_node *node;
    int result;

    if (ext4_backend_stat_cached(file, stat))
        return 0;
    if (file == 0 || stat == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0 || file->mount == 0 ||
        file->mount->state != VFS_MOUNT_STATE_LIVE || file->mount->id == 0U) {
        return -KERNEL_EINVAL;
    }
    node = file->private_data;
    if (node->instance == 0 || lwext4_instance(node->instance)->superblock == 0)
        return -KERNEL_EIO;
    struct lwext4_node *live=(struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    struct ext4_timestamp times[3];
    int regular=(node->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG;
    uint64_t epoch=0;
    int cached=0,private=ext4_current_operation(adapter->device.fs)!=NULL;
    if (!private) {
        TIMESTAMP_SCOPE(snapshot,adapter);
        epoch=live->metadata_epoch;
        if (live->metadata_seen==epoch) {
            *stat=live->metadata;cached=1;
            if (regular) snapshot_queried_times(live, times);
        }
    }
    KERNEL_LOCK_SCOPE(inode_guard);
    if (!cached) {
        if ((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR)
            kernel_vfs_node_lock(&live->node,&inode_guard,0);
        result=read_inode_attributes(file,stat);
        if (result) return result;
        if (!private || regular) {
            TIMESTAMP_SCOPE(snapshot,adapter);
            if (!private && epoch==live->metadata_epoch) {
                ext4_stat_seq_begin(live);
                live->metadata=*stat;live->metadata_seen=epoch;
                ext4_stat_seq_end(live);
            }
            if (regular) snapshot_queried_times(live, times);
        }
    }
    stat->dev=node->instance->device_id;
    if (regular) finish_regular_stat(node, live, times, stat);
    return 0;
}

static int ext4_backend_stat_inode(struct kernel_vfs_mount *mount,
    struct kernel_vfs_node *parent,uint64_t number,struct kernel_vfs_node *node,
    uint64_t publications,struct kernel_vfs_stat *stat)
{
    struct kernel_vfs_instance *instance=parent->instance;
    struct lwext4_mount_adapter *adapter=lwext4_instance(instance);
    struct ext4_inode inode;
    int result=0;
    struct kernel_vfs_node *late=NULL;
    if (!node) {
        ext4_file *directory=lwext4_node_file(parent);
        bool cached=ext4_file_copy_cached_inode(directory,(uint32_t)number,&inode);
        if (!cached) {
            ext4_file file={.mp=directory->mp,.inode=(uint32_t)number};
            result=ext4_fraw_inode_fill(&file,&inode);
        }
        /* A different name can publish the same inode during the read.
         * An immutable cache hit and unchanged publication sequence reuse
         * the resolver's earlier proof that this inode had no live node. */
#if BOAROS_MAX_CPUS > 1
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
#endif
        if (!cached || __atomic_load_n(&instance->node_publications,__ATOMIC_RELAXED)!=publications) {
            late=kernel_vfs_node_pin(instance,number);
            node=late;
        }
    }
    if (node) {
        struct kernel_vfs_file file={.mount=mount,.private_data=node,.state=VFS_FILE_STATE_LIVE};
        result=(node->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG ?
            ext4_backend_stat(&file,stat) : -KERNEL_ENOTSUP;
        if (late && kernel_vfs_node_release(&late)) __builtin_trap();
        return result;
    }
    if (result) {
        if (result==EIO || result==EUCLEAN) report_ext4_error(adapter,result,0,0);
        return lwext4_error(result);
    }
    if (ext4_inode_type(adapter->superblock,&inode)!=EXT4_INODE_MODE_FILE)
        return -KERNEL_ENOTSUP;
    fill_stat(mount,adapter->superblock,(uint32_t)number,&inode,stat);
    return 0;
}

static int ext4_backend_mkdir(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path,
                         uint32_t mode,uint32_t umask)
{
    struct lwext4_mount_adapter *adapter;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_LIVE ||
        mount->private_data == 0 || path == 0 || !parent_inode || parent_inode > UINT32_MAX) {
        return -KERNEL_EINVAL;
    }
    adapter = mount->private_data;
    if (adapter->instance.read_only) {
        return -KERNEL_EROFS;
    }

    struct namespace_create request={.mount=adapter->mount_point,.parent=parent_inode,
        .path=path,.mode=mode&07777U,.type=KERNEL_VFS_S_IFDIR,.umask=umask};
    result=namespace_create_execute(adapter,&request);
    if (result != EOK) return lwext4_error(result);
    return 0;
}

static int ext4_backend_unlink(struct kernel_vfs_mount *mount,
                          uint64_t parent_inode, const char *path)
{
    struct lwext4_mount_adapter *adapter;
    struct kernel_vfs_node *node;
    struct lwext4_orphan *orphan = 0;
    uint32_t inode = 0U;
    bool is_orphan = false;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_LIVE ||
        mount->private_data == 0 || path == 0 || !parent_inode || parent_inode > UINT32_MAX) {
        return -KERNEL_EINVAL;
    }
    adapter = mount->private_data;
    if (adapter->instance.read_only) {
        return -KERNEL_EROFS;
    }
    result = reserve_orphan(adapter, &orphan);
    if (result != 0) {
        return result;
    }

    struct namespace_remove request={.mount=adapter->mount_point,.parent=parent_inode,.path=path};
    result=ext4_metadata_execute(adapter->mount_point,apply_namespace_remove,&request);
    inode=request.inode;is_orphan=request.orphan;
    if (result != EOK) {
        release_orphan(adapter, orphan);
        return lwext4_error(result);
    }

    node = pin_linked_node(adapter, inode);

    if (node != 0) {
        if (is_orphan) {
            node->unlinked = 1U;
            ext4_backend_release_unlinked(node);
        }
        release_orphan(adapter, orphan);
        if (kernel_vfs_node_release(&node)) __builtin_trap();
        return 0;
    } else if (is_orphan) {
        orphan->inode = inode;
        orphan->orphan_freed = 0U;
        result = free_orphan_inode(adapter, inode);
        if (result != EOK) {
            queue_orphan(adapter, orphan);
            return 0;
        }
        orphan->orphan_freed = 1U;
    }
    release_orphan(adapter, orphan);
    return 0;
}

static int ext4_backend_rmdir(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path)
{
    struct lwext4_mount_adapter *adapter;
    struct kernel_vfs_node *node;
    struct lwext4_orphan *orphan = 0;
    uint32_t inode = 0U;
    int result;

    if (mount == 0 || mount->state != VFS_MOUNT_STATE_LIVE ||
        mount->private_data == 0 || path == 0 || !parent_inode || parent_inode > UINT32_MAX) {
        return -KERNEL_EINVAL;
    }
    adapter = mount->private_data;
    if (adapter->instance.read_only) {
        return -KERNEL_EROFS;
    }
    result = reserve_orphan(adapter, &orphan);
    if (result != 0) return result;
    struct namespace_remove request={.mount=adapter->mount_point,.parent=parent_inode,.path=path,.directory=1};
    result=ext4_metadata_execute(adapter->mount_point,apply_namespace_remove,&request);
    inode=request.inode;
    if (result != EOK) {
        release_orphan(adapter, orphan);
        return lwext4_error(result);
    }
    node = pin_linked_node(adapter, inode);
    if (node != 0) {
        node->unlinked = 1U;
        ext4_backend_release_unlinked(node);
        release_orphan(adapter, orphan);
        if (kernel_vfs_node_release(&node)) __builtin_trap();
        return 0;
    }
    orphan->inode = inode;
    orphan->orphan_freed = 0U;
    result = free_orphan_inode(adapter, inode);
    if (result != EOK) {
        queue_orphan(adapter, orphan);
        return 0;
    }
    orphan->orphan_freed = 1U;
    release_orphan(adapter, orphan);
    return 0;
}

static void retire_resolved_inode(void *context)
{
    struct kernel_vfs_node *node = context;
    /* Acceptance still holds the inode's allocation group. A new incarnation
     * cannot borrow the old VFS node after checkpoint releases quarantine. */
    retire_freed_inode(lwext4_instance(node->instance), node->inode, node);
}

/* The last dentry, idle cache pages and deferred timestamps can all
 * retire with the inode. Keep them intact until the journal accepts the
 * combined operation. A live file or any other borrower needs an orphan. */
static bool claim_cached_unlink(struct lwext4_mount_adapter *adapter, struct lwext4_node *target,
    bool clean_only)
{
    struct kernel_vfs_node *node = &target->node;
    if (!adapter->device.fs->jbd_journal || !node->instance->page_cache ||
        node->mapping_state || (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG)
        return false;
    KERNEL_LOCK_SCOPE(cache_guard);
    unsigned pages = kernel_page_cache_unlink_pins(node, &cache_guard);
    if (!pages || (clean_only && node->dirty_cache_pages.count)) return false;
#if BOAROS_MAX_CPUS > 1
    if (clean_only && node->dirty_cache_pages.staged_count) return false;
#endif
    TIMESTAMP_SCOPE(times, adapter);
    unsigned pins = 1U + pages + (target->dirty_previous != NULL);
    if (__atomic_load_n(&node->references, __ATOMIC_ACQUIRE) != pins) return false;
    target->reclaiming_dirty = true;
    return true;
}

static void finish_cached_unlink(struct lwext4_mount_adapter *adapter, struct lwext4_node *target,
    struct kernel_page_cache_disposal *disposal)
{
    struct kernel_vfs_node *node = &target->node, *pin = NULL;
    {
        TIMESTAMP_SCOPE(times, adapter);
        if (node->retired) {
            target->dirty_fields = 0;
            pin = time_drop_dirty(target);
        }
        target->reclaiming_dirty = false;
    }
    if (pin && kernel_vfs_node_release(&pin)) __builtin_trap();
    if (node->retired) kernel_page_cache_detach(node->instance->page_cache,node,0,disposal);
}

static int ext4_backend_remove_resolved(struct kernel_vfs_mount *mount,
    uint64_t parent, const char *name, struct kernel_vfs_node *node,
    bool directory, bool exclusive, struct kernel_page_cache_disposal *disposal)
{
    struct lwext4_mount_adapter *adapter = mount->private_data;
    if (!parent || parent > UINT32_MAX || !node->inode || node->inode > UINT32_MAX ||
        node->instance != &adapter->instance || node->unlinked || node->retired)
        return -KERNEL_EINVAL;
    struct lwext4_node *target = (struct lwext4_node *)node;
    bool orphan;
    bool cached = false;
    if (target->write_completion) exclusive = false;
    if (exclusive && (__atomic_load_n(&node->references, __ATOMIC_ACQUIRE) != 1 ||
                      __atomic_load_n(&target->delalloc.blocks, __ATOMIC_RELAXED))) {
        cached = claim_cached_unlink(adapter, target, false);
        exclusive = cached;
    }
    int result = ext4_unlink_child_resolved(adapter->mount_point, parent, name,
        directory, node->inode, &orphan, exclusive ? retire_resolved_inode : NULL, node);
    if (cached) finish_cached_unlink(adapter, target, disposal);
    /* VFS still owns the target through its dentry. If it or another path is
     * kept, the normal final close owns reclaim and any cleanup retry. */
    if (result == EOK && orphan) node->unlinked = 1;
    return lwext4_error(result);
}

#if BOAROS_USER_SMP
struct unlink_set {
    unsigned count;
    struct kernel_lock_guard *writer;
    struct lwext4_node *nodes[VFS_UNLINK_BATCH];
};

static void retire_unlink_set(void *context)
{
    struct unlink_set *set=context;
    /* Acceptance has released the journal state lock. The caller owns
     * the directory; the other names occupy the first count-1 waiters. */
    kernel_rwlock_prepare_successor(set->writer,set->count-1);
    for (unsigned i=0;i<set->count;i++) retire_resolved_inode(&set->nodes[i]->node);
}

/* The directory writer only borrows clean, exclusively held names. Dirty
 * files must account cancelled writes to the original calling task. */
static bool ext4_backend_remove_batch(struct vfs_unlink_item **items,unsigned count,
    struct kernel_lock_guard *writer)
{
    struct kernel_vfs_path *parent=items[0]->parent;
    struct lwext4_mount_adapter *adapter=parent->file.mount->private_data;
    if (mount_error(adapter)) return false;
    struct ext4_unlink_entry entries[VFS_UNLINK_BATCH];
    struct boaros_lwext4_resource_request inodes[VFS_UNLINK_BATCH+1]={0};
    struct unlink_set set={.count=count,.writer=writer};
    unsigned claimed=0;
    int result=ENOTSUP;
    for (unsigned i=0;i<count;i++) {
        struct lwext4_node *target=items[i]->leaf->file.private_data;
        struct kernel_vfs_node *node=&target->node;
        if (node->unlinked || node->retired || target->write_completion ||
            __atomic_load_n(&target->delalloc.blocks,__ATOMIC_RELAXED)) goto out;
        if (__atomic_load_n(&node->references,__ATOMIC_ACQUIRE)!=1) {
            if (!claim_cached_unlink(adapter,target,true)) goto out;
            claimed|=1U<<i;
        }
        set.nodes[i]=target;
        unsigned pos=i;
        while (pos && entries[pos-1].inode>node->inode) {
            entries[pos]=entries[pos-1];
            inodes[pos].resource=inodes[pos-1].resource;
            pos--;
        }
        entries[pos]=(struct ext4_unlink_entry){items[i]->name,node->inode};
        inodes[pos].resource=target->inode_resource;
    }
    uint32_t directory=kernel_vfs_path_inode(parent);
    unsigned pos=count;
    while (pos && entries[pos-1].inode>directory) {
        inodes[pos].resource=inodes[pos-1].resource;
        pos--;
    }
    inodes[pos].resource=((struct lwext4_node *)parent->file.private_data)->inode_resource;
    boaros_lwext4_plan_inodes(&adapter->backend_lock,inodes,count+1);
    result=ext4_unlink_batch(adapter->mount_point,directory,
        entries,count,retire_unlink_set,&set);
    if (result) {
        /* Invalid mount arguments can fail before backend entry. */
        struct boaros_lwext4_resource_set *plan=&kernel_io_context_inline()->backend_resources;
        if (plan->head==inodes) plan->head=plan->tail=NULL;
    }
out:
    for (unsigned i=0;i<count;i++)
        if (claimed&(1U<<i)) finish_cached_unlink(adapter,set.nodes[i],items[i]->disposal);
    return result==EOK;
}
#endif

static void ext4_backend_release_unlinked(struct kernel_vfs_node *node)
{
    struct kernel_vfs_node *temp;
    int result;

    if (node == 0) return;
    __atomic_fetch_add(&node->references,1,__ATOMIC_RELAXED);
    struct kernel_lock_guard guard = {0};
    kernel_vfs_node_lock(node, &guard, 1);
    if (!node->unlinked || node->retired) {
        goto out;
    }
    if (node->open_files > 0U || node->exec_users > 0U) {
        goto out;
    }

    bool close_mapping=node->detached_read &&
        __atomic_load_n(&node->mapping_state,__ATOMIC_ACQUIRE);
    if (close_mapping) kernel_file_mapping_close(node);
    if (node->instance != 0 && node->instance->page_cache != 0) {
        /* Retire prepared snapshots through the same path as truncation. */
        kernel_page_cache_truncate(node->instance->page_cache, node, 0);
    }

    result = free_orphan_inode(lwext4_instance(node->instance), node->inode);
    if (result == EOK) {
        node->retired = 1U;
        struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
        struct kernel_vfs_node *dirty_pin;
        {
            TIMESTAMP_SCOPE(times, adapter);
            ((struct lwext4_node *)node)->dirty_fields = 0;
            dirty_pin = time_drop_dirty((struct lwext4_node *)node);
        }
        if (dirty_pin && kernel_vfs_node_release(&dirty_pin)) __builtin_trap();
    }
    if (close_mapping) kernel_file_mapping_open(node);

out:
    kernel_lock_scope_release(&guard);
    temp = node;
    (void)kernel_vfs_node_release(&temp);

}

static int ext4_backend_emit(void *context, uint64_t offset, uint64_t next,
    uint32_t inode, uint8_t type, const char *name, size_t length)
{
    struct kernel_vfs_dir_batch *batch = context;
    /* A seek need not point exactly at a record boundary. */
    if (offset < batch->position) return 1;
    return kernel_vfs_dir_emit(batch, next, inode, dirent_type_from_ext4(type), name, length);
}

static int directory_cached_eof(struct lwext4_node *node, const ext4_file *directory,
    struct kernel_vfs_dir_batch *batch, uint64_t position)
{
    if (!position) return 0;
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->node.instance);
    if (ext4_current_operation(adapter->device.fs) || mount_error(adapter)) return 0;
    struct ext4_timestamp atime, mtime, ctime;
    {
        TIMESTAMP_SCOPE(snapshot,adapter);
        const struct kernel_vfs_stat *stat=&node->metadata;
        if (node->metadata_seen!=node->metadata_epoch || position<stat->size || !stat->nlink)
            return 0;
        batch->position=stat->size;
        if (!batch->check_relatime) return 1;
        atime=(struct ext4_timestamp){stat->atime.seconds,stat->atime.nanoseconds};
        mtime=(struct ext4_timestamp){stat->mtime.seconds,stat->mtime.nanoseconds};
        ctime=(struct ext4_timestamp){stat->ctime.seconds,stat->ctime.nanoseconds};
    }
    struct ext4_timestamp now;
    bool current=node->noatime || !ext4_file_read_clock(directory,&now) ||
        (time_compare(mtime,atime)<0 && time_compare(ctime,atime)<0 && now.seconds-atime.seconds<86400);
    batch->relatime=current ? KERNEL_VFS_DIR_RELATIME_CURRENT : KERNEL_VFS_DIR_RELATIME_EXPIRED;
    return 1;
}

static int ext4_backend_read_directory(struct kernel_vfs_file *file,
    struct kernel_vfs_dir_batch *batch)
{
    struct kernel_vfs_node *node = file->private_data;
    if ((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    /* The VFS holds the directory namespace qualification, which excludes
     * entry publication and invalidates the accepted inode snapshot on growth.
     * The live file pins the backend handle's immutable inode identity. */
    const ext4_file *handle=lwext4_node_file(node);
    ext4_file directory = {.mp=handle->mp,.inode=handle->inode};
    uint64_t position = batch->position & ~UINT64_C(3);
    if (directory_cached_eof((struct lwext4_node *)node,&directory,batch,position)) return 0;
    bool current = false;
    int result = ext4_dir_iterate(&directory, &position, ext4_backend_emit, batch,
                                  batch->check_relatime ? &current : NULL);
    if (current) batch->relatime=KERNEL_VFS_DIR_RELATIME_CURRENT;
    if (result != EOK) return ext4_node_io_error(node, result);
    if (batch->check_relatime && !current) batch->relatime=KERNEL_VFS_DIR_RELATIME_EXPIRED;
    if (position == UINT64_MAX) {
        batch->position = directory.fsize;
        return 0;
    }
    return 1;
}

static int ext4_backend_pread(struct kernel_vfs_node *node,
                          uint64_t offset,
                          void *buffer,
                          size_t size,
                          size_t *bytes_read)
{
    size_t requested;
    int result;

    if (node == 0 || __atomic_load_n(&node->references,__ATOMIC_ACQUIRE) == 0U || node->closed ||
        bytes_read == 0 || (buffer == 0 && size != 0U)) {
        return -KERNEL_EINVAL;
    }
    if (offset > INT64_MAX) {
        return -KERNEL_EOVERFLOW;
    }
    if (offset >= node->size || size == 0U) {
        *bytes_read = 0U;
        return 0;
    }
    requested = size;
    if ((uint64_t)requested > node->size - offset) {
        requested = (size_t)(node->size - offset);
    }
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    adapter->locks.read_lock(adapter->locks.context);
    uint64_t stored=ext4_fsize(lwext4_node_file(node));
    if (stored>node->size) stored=node->size;
    size_t prefix=offset>=stored?0:stored-offset<requested?(size_t)(stored-offset):requested;
    struct file_read_span span={offset,buffer,prefix,0,0};
    result=ext4_fpread_batch(lwext4_node_file(node),&span,1,NULL,stored,NULL,EXT4_PREAD_LOCK_HELD);
    adapter->locks.unlock(adapter->locks.context);
    if (result != EOK) return ext4_node_io_error(node, result);
    if (span.completed != prefix) return ext4_node_io_error(node, EIO);
    /* Cache-only growth has known zero holes beyond the accepted inode EOF. */
    memset((unsigned char *)buffer+prefix,0,requested-prefix);
    *bytes_read = requested;
    return 0;
}

struct ext4_file_read_progress {
    uint64_t size;
    const struct file_read_completion *completion;
    uint32_t completed;
};
static void file_read_result(struct ext4_file_read_progress *progress, struct file_read_span *span, int fill)
{
    span->error = lwext4_error(span->error);
    if (!span->error) {
        uint64_t size = progress->size;
        size_t logical = span->offset >= size ? 0 : size - span->offset < span->size ?
            (size_t)(size - span->offset) : span->size;
        if (logical < span->completed) __builtin_trap();
        if (fill) memset((unsigned char *)span->buffer + span->completed, 0, logical - span->completed);
        span->completed = logical;
    }
}
static void file_read_completed(void *context, unsigned index, const struct file_read_span *span)
{
    struct ext4_file_read_progress *progress = context;
    struct file_read_span result = *span;
    file_read_result(progress, &result, 1);
    progress->completed |= UINT32_C(1) << index;
    progress->completion->complete(progress->completion->context, index, &result);
}
static int ext4_backend_pread_batch(struct kernel_vfs_node *node,
    struct file_read_span *spans, size_t count, struct file_read_workspace *workspace,
    const struct file_read_completion *completion, const struct kernel_file_mapping_state *read_loan)
{
    if (!node || !__atomic_load_n(&node->references,__ATOMIC_ACQUIRE) || node->closed || count > KERNEL_VFS_READ_BATCH_MAX) return -KERNEL_EINVAL;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    /* The backend plan reads the accepted disk size with the inode block.
     * A successful short plan ends at that size; block-layer short DMA is
     * already an error. Extend the former to the captured cache EOF. */
    struct ext4_file_read_progress progress = {kernel_vfs_node_size(node), completion, 0};
    const struct file_read_completion forward = {file_read_completed, &progress};
    unsigned flags = EXT4_PREAD_PAD_EOF |
        (read_loan && !adapter->locks.resource_acquire ? EXT4_PREAD_DETACH_LAST : 0);
    int result;
    struct lwext4_node *live=(struct lwext4_node *)node;
    uint64_t epoch;
#if BOAROS_MAX_CPUS == 1
    if (live->open_snapshot.readonly_epoch && adapter->instance.read_only)
        result=ext4_fpread_snapshot_batch(lwext4_node_file(node),spans,count,workspace,progress.size,
            completion?&forward:NULL,flags,&live->open_snapshot);
    else
#endif
    if (node->detached_read && (read_loan || kernel_lock_held(&node->io_lock,0)) &&
             !ext4_current_operation(adapter->device.fs) &&
             !kernel_file_mapping_epoch(node, &epoch))
        result = ext4_fpread_cached_batch(lwext4_node_file(node), spans, count, workspace, progress.size,
            completion ? &forward : NULL, flags, &live->read_extents, epoch);
    else
        result = ext4_fpread_batch(lwext4_node_file(node), spans, count, workspace, progress.size,
            completion ? &forward : NULL, flags);
    for (size_t i = 0; i < count; i++)
        file_read_result(&progress, &spans[i], !(progress.completed & (UINT32_C(1) << i)));
    return result ? ext4_node_io_error(node, result) : 0;
}

#if BOAROS_MAX_CPUS == 1
static void ext4_independent_completed(void *context,unsigned index,const struct block_read_span *result)
{
    struct file_read_workspace *work=context;
    if (result->status) return;
    unsigned owner=work->owners[index];
    struct file_read_span *span=&work->completion_spans[owner];
    span->completed=result->completed;
    span->error=0;
    work->completion_emitted|=UINT32_C(1)<<owner;
    work->completion->complete(work->completion->context,owner,span);
}

static void ext4_backend_pread_independent(struct kernel_vfs_node *const *nodes,
    struct file_read_span *spans,struct kernel_file_mapping_state *const *loans,
    unsigned count,struct file_read_workspace *work,const struct file_read_completion *completion)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(nodes[0]->instance);
    unsigned pending=0;
    uint32_t submitted=0;
    adapter->locks.read_lock(adapter->locks.context);
    for (unsigned i=0;i<count;i++) {
        struct lwext4_node *live=(struct lwext4_node *)nodes[i];
        uint64_t epoch;
        if (kernel_file_mapping_epoch(nodes[i],&epoch) ||
            !ext4_file_plan_disk_read(&live->file,&spans[i],&live->read_extents,epoch,&work->reads[pending]))
            continue;
        work->owners[pending++]=i;
        submitted|=UINT32_C(1)<<i;
    }
    adapter->locks.unlock(adapter->locks.context);
    /* All prepared mappings are pinned, so submit the independent sectors
     * together without retaining the mount lock across DMA. */
    if (pending) {
        work->completion_spans=spans;
        work->completion=completion;
        work->completion_emitted=0;
        const struct block_read_completion early={ext4_independent_completed,work};
        ext4_blockdev_read_batch(&adapter->device,work->reads,pending,&early);
        for (unsigned i=0;i<pending;i++) {
            unsigned owner=work->owners[i];
            if (work->completion_emitted&(UINT32_C(1)<<owner)) continue;
            struct file_read_span *span=&spans[owner];
            span->error=lwext4_error(work->reads[i].status);
            span->completed=work->reads[i].completed;
            if (pending<count && !span->error)
                completion->complete(completion->context,owner,span);
        }
    }
    for (unsigned i=0;i<count;i++) if (!(submitted&(UINT32_C(1)<<i)))
        (void)ext4_backend_pread_batch(nodes[i],&spans[i],1,NULL,NULL,loans[i]);
}
#endif

static int ext4_backend_writeback_mapped(struct kernel_vfs_node *node,
    struct file_write_span *spans, size_t count, bool try_only)
{
    ext4_file *file = lwext4_node_file(node);
    int result = try_only ? ext4_fpwrite_mapped_try(file, spans, count) :
        ext4_fpwrite_mapped_batch(file, spans, count);
    if (result != ENOTSUP && (!try_only || result != EAGAIN)) for (size_t i = 0; i < count; i++) {
        COST_ADD(BACKEND_REQUESTED, spans[i].size);
        COST_ADD(BACKEND_ACCEPTED, spans[i].written);
    }
    if (!result && !try_only)
        kernel_block_note_writeback(lwext4_instance(node->instance)->block);
    return result == ENOTSUP ? -KERNEL_EOPNOTSUPP : lwext4_error(result);
}

static int ext4_backend_writeback(struct kernel_vfs_node *node,
    struct file_write_span *spans, size_t count, struct file_writeback_wait *wait)
{
    _Static_assert(KERNEL_VFS_GROWTH_WRITEBACK_MAX <= EXT4_FILE_WRITEBACK_MAX,
        "VFS writeback batches must fit ext4");
    if (count > KERNEL_VFS_GROWTH_WRITEBACK_MAX) __builtin_trap();
    for (size_t i = 0; i < count; i++) COST_ADD(BACKEND_REQUESTED, spans[i].size);
    int result = wait ? ext4_fpwrite_batch_wait(lwext4_node_file(node), spans, count, wait) :
        ext4_fpwrite_batch(lwext4_node_file(node), spans, count);
    for (size_t i = 0; i < count; i++) {
        COST_ADD(BACKEND_ACCEPTED, spans[i].written);
    }
    return lwext4_error(result);
}

static int ext4_backend_wait_writeback(struct kernel_vfs_instance *instance,
    const struct file_writeback_wait *wait)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(instance);
    if (wait->device_phase) {
        if (kernel_block_wait_write_phase(adapter->block)) return -KERNEL_EIO;
        return lwext4_error(mount_error(adapter));
    }
    return lwext4_error(journal_wait(adapter, wait->sequence, wait->kind));
}

static int ext4_backend_writeback_files(struct kernel_vfs_node *const *nodes,
    const struct file_write_set *sets,unsigned count,int *data_result)
{
    ext4_file *files[EXT4_SMALL_WRITEBACK_MAX];
    if (count<2 || count>EXT4_SMALL_WRITEBACK_MAX) __builtin_trap();
    for (size_t i=0;i<count;i++) files[i]=lwext4_node_file(nodes[i]);
    int result=ext4_fpwrite_files(files,sets,count,data_result);
    if (data_result) *data_result=lwext4_error(*data_result);
    if (!result) for (unsigned i=0;i<count;i++) {
        for (unsigned j=0;j<sets[i].count;j++) {
            COST_ADD(BACKEND_REQUESTED,sets[i].spans[j].size);
            COST_ADD(BACKEND_ACCEPTED,sets[i].spans[j].written);
        }
    }
    return lwext4_error(result);
}

static bool ext4_backend_writeback_small_candidate(const struct kernel_vfs_node *node)
{
    const struct lwext4_node *live=(const struct lwext4_node *)node;
    return __atomic_load_n(&live->delalloc.fresh_extent,__ATOMIC_RELAXED);
}

static uint64_t ext4_backend_writeback_size(struct kernel_vfs_node *node)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    struct jbd_journal *journal = adapter->device.fs->jbd_journal;
    if (!journal || !journal->grouped || !adapter->interface.bwrite_batch) return UINT64_MAX;
    boaros_lwext4_state_read_lock(&adapter->backend_lock);
    uint64_t stored = ext4_fsize(lwext4_node_file(node));
    boaros_lwext4_state_unlock(&adapter->backend_lock);
    return stored;
}

static int complete_data_result(struct lwext4_mount_adapter *adapter, int result)
{
    if (result && jbd_journal_error(adapter->device.fs->jbd_journal)) {
        const struct ext4_lock *locks = &adapter->locks;
        /* Failed home I/O may have used a read scope. Publish the sticky
         * error to durability waiters through the mount writer's exit. */
        locks->lock(locks->context);
        locks->unlock(locks->context);
    }
    return lwext4_error(result);
}

static int ext4_backend_complete_data_range(struct kernel_vfs_node *node, uint64_t start, uint64_t end)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    struct jbd_journal *journal = adapter->device.fs->jbd_journal;
    if (!journal || jbd_journal_error(journal))
        return 0;
    if (!__atomic_load_n(&journal->ordered_trees, __ATOMIC_ACQUIRE))
        return 0;
    return complete_data_result(adapter,
        ext4_fdata_complete(lwext4_node_file(node), start, end - start));
}

static void release_data_inode(void *guard)
{
    kernel_lock_release(guard);
}

static int ext4_backend_complete_data_detached(struct kernel_vfs_node *node,
    uint64_t start, uint64_t end)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    KERNEL_LOCK_SCOPE(service);
    kernel_rwlock_read(&adapter->journal_service, &service);
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 0);
    int result = ext4_fdata_complete_detached(lwext4_node_file(node), start, end,
        release_data_inode, &node_guard);
    return result == ENOTSUP ? -KERNEL_EOPNOTSUPP : complete_data_result(adapter, result);
}

static int ext4_backend_complete_data_batch(const struct kernel_vfs_data_range *ranges, unsigned count)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(ranges[0].node->instance);
    struct jbd_journal *journal = adapter->device.fs->jbd_journal;
    if (!journal || jbd_journal_error(journal) ||
        !__atomic_load_n(&journal->ordered_trees, __ATOMIC_ACQUIRE)) return 0;
    if (count > EXT4_SMALL_WRITEBACK_MAX) __builtin_trap();
    struct ext4_file_data_range files[EXT4_SMALL_WRITEBACK_MAX];
    for (unsigned i = 0; i < count; i++)
        files[i] = (struct ext4_file_data_range){
            lwext4_node_file(ranges[i].node), ranges[i].start, ranges[i].end};
    return complete_data_result(adapter, ext4_fdata_complete_batch(files, count));
}

static int ext4_bmap(struct kernel_vfs_node *node,uint32_t index,uint64_t *block)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    struct ext4_inode_ref ref={0};
    struct ext4_inode_block_range range={0};
    adapter->locks.read_lock(adapter->locks.context);
    int error=ext4_fs_get_inode_ref_read(adapter->device.fs,lwext4_node_file(node)->inode,&ref);
    if(!error) {
        error=ext4_fs_get_inode_dblk_range(&ref,index,1,false,&range);
        int put=ext4_fs_put_inode_ref(&ref);
        if(!error)error=put;
    }
    adapter->locks.unlock(adapter->locks.context);
    *block=range.unwritten?0:range.block;
    return lwext4_error(error);
}

/* Both written and preallocated extents own stable disk blocks. The VFS excludes layout changes throughout
 * activation and use. Drop the filesystem read lock between bounded runs. */
static int ext4_swap_map(struct kernel_vfs_node *node,uint64_t *offsets,uint32_t pages)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    struct ext4_fs *fs=adapter->device.fs;
    unsigned block=fs->bdev->lg_bsize;
    if(!block || BOAROS_PAGE_SIZE%block)return -KERNEL_EINVAL;
    unsigned per_page=BOAROS_PAGE_SIZE/block;
    if(pages>UINT32_MAX/per_page)return -KERNEL_EFBIG;
    uint32_t total=pages*per_page;
    for(uint32_t pos=0;pos<total;) {
        struct ext4_inode_ref ref={0};
        struct ext4_inode_block_range range={0};
        adapter->locks.read_lock(adapter->locks.context);
        int error=ext4_fs_get_inode_ref_read(fs,lwext4_node_file(node)->inode,&ref);
        if(!error) {
            error=ext4_fs_get_inode_dblk_range(&ref,pos,total-pos,false,&range);
            int put=ext4_fs_put_inode_ref(&ref);
            if(!error)error=put;
        }
        adapter->locks.unlock(adapter->locks.context);
        if(error)return lwext4_error(error);
        if(!range.block || !range.count || range.count>total-pos)
            return -KERNEL_EINVAL;
        for(unsigned i=0;i<range.count;i++,pos++) {
            uint64_t physical=(range.block+i)*block;
            if(pos%per_page==0)offsets[pos/per_page]=physical;
            else if(offsets[pos/per_page]+(pos%per_page)*block!=physical) {
                /* An indirect block can split one large base page. Never
                 * treat the intervening metadata as swap space. */
                if(pos<per_page)return -KERNEL_EINVAL;
                offsets[pos/per_page]=UINT64_MAX;
            }
        }
    }
    return 0;
}

static size_t ext4_backend_direct_alignment(struct kernel_vfs_node *node)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    return adapter->device.bdif->ph_bsize;
}

static uint64_t ext4_seek_cached(void *context, uint64_t start, uint64_t end,
    bool seek_hole, bool unwritten)
{
    struct kernel_vfs_node *node = context;
    struct kernel_page_cache *cache = node->instance->page_cache;
    return cache ? kernel_page_cache_seek_sparse(cache, node, start, end, seek_hole, unwritten) :
        seek_hole ? start : end;
}

static int ext4_backend_seek_sparse(struct kernel_vfs_node *node, uint64_t offset,
    uint64_t end, bool seek_hole, uint64_t *position)
{
    return lwext4_error(ext4_file_seek_sparse(lwext4_node_file(node), offset, end,
        seek_hole, ext4_seek_cached, node, position));
}

static uint64_t ext4_backend_direct_limit(struct kernel_vfs_node *node)
{ return node->max_size; }

static int ext4_backend_direct_io(struct kernel_vfs_node *node,uint64_t offset,
    void *buffer,size_t size,int writing,size_t *done,uint16_t ioprio)
{
    *done=0;
    int result=0;
    if (writing>0) {
        struct file_write_span span={.offset=offset,.buffer=buffer,.size=size};
        bool journal=lwext4_instance(node->instance)->device.fs->jbd_journal!=NULL;
        result=journal?ext4_backend_writeback(node,&span,1,NULL):
            lwext4_error(ext4_fpwrite_direct(lwext4_node_file(node),&span));
        uint64_t accepted=ext4_fsize(lwext4_node_file(node));
        if (accepted>node->size) __atomic_store_n(&node->size,accepted,__ATOMIC_RELEASE);
        if (result) {
            /* Without rollback, completed earlier batches remain visible. */
            if (!journal) *done=span.written;
            return result;
        }
        size=span.written;
    }
    result=lwext4_error(ext4_fdata_complete(lwext4_node_file(node),offset,size));
    if (result) return result;
    if (!writing) {
        if (!ioprio) return ext4_backend_pread(node,offset,buffer,size,done);
        /* Neither the prerequisite flush nor later work by this owner
         * inherits the read's priority. */
        struct kernel_io_context *owner=kernel_io_context_current();
        uint16_t previous=owner->block_read_ioprio;
        owner->block_read_ioprio=ioprio;
        result=ext4_backend_pread(node,offset,buffer,size,done);
        owner->block_read_ioprio=previous;
        return result;
    }
    if (writing>0) *done=size;
    return 0;
}

static int ext4_backend_error(struct kernel_vfs_instance *instance)
{ return instance->quiescing ? -KERNEL_EIO : lwext4_error(mount_error(lwext4_instance(instance))); }
static int ext4_backend_root(struct kernel_vfs_instance *instance, uint64_t *inode, uint32_t *mode)
{ *inode = EXT4_INODE_ROOT_INDEX; return lwext4_error(ext4_mode_get(lwext4_instance(instance)->mount_point, mode)); }
_Static_assert(sizeof(struct lwext4_directory_mapping)<=256,
    "directory lookup state must fit its existing heap size class");

static void ext4_directory_mapping_reset(struct lwext4_directory_mapping *mapping,
    uint64_t epoch,const struct ext4_inode *inode)
{
    mapping->epoch=epoch;
    mapping->inode=*inode;
    mapping->misses[0].length=0;
    mapping->misses[1].length=0;
    mapping->next_miss=0;
    __atomic_store_n(&mapping->recent_misses,0,__ATOMIC_RELAXED);
    __atomic_store_n(&mapping->lookup_block,0,__ATOMIC_RELAXED);
}

static int ext4_backend_lookup(struct kernel_vfs_node *parent,
    const char *name, size_t length, uint64_t *inode, uint32_t *mode, bool *cached)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(parent->instance);
    int error = ext4_backend_error(parent->instance);
    if (error) return error;
    ext4_file *directory=lwext4_node_file(parent);
    struct lwext4_node *live=(struct lwext4_node *)parent;
    struct ext4_name_cache *names=adapter->name_cache;
    uint32_t result_inode,hash=0;
    uint64_t name_epoch=0;
    bool remember=false;
    if (ext4_current_operation(adapter->device.fs)) {
        error=lwext4_error(ext4_file_lookup_child(directory,name,length,&result_inode,mode,NULL,NULL,NULL));
    } else {
        struct ext4_inode snapshot;
        uint64_t epoch;
        uint32_t lookup_block=0;
        bool ready;
        struct lwext4_directory_mapping *mapping;
        bool cacheable=!mode && length && length<=sizeof(mapping->misses[0].name);
        remember=names && !mode && length && length<=sizeof(((struct ext4_cached_name *)0)->name);
        if (remember) hash=ext4_name_hash(directory->inode,name,length);
        {
            TIMESTAMP_SCOPE(guard,adapter);
            if (remember) {
                name_epoch=ext4_name_epoch(names,directory->inode);
                uint32_t hit=ext4_name_cached(names,directory->inode,name_epoch,hash,name,length);
                if (hit) {
                    *inode=hit;
                    if (cached) *cached=true;
                    return 0;
                }
            }
            epoch=live->metadata_epoch;
            mapping=live->directory_mapping;
            ready=mapping && mapping->epoch==epoch;
            if (ready) {
                if (cacheable)
                    for (unsigned i=0;i<2;i++) {
                        if (mapping->misses[i].length==length &&
                            !memcmp(mapping->misses[i].name,name,length))
                            return -KERNEL_ENOENT;
                    }
                snapshot=mapping->inode;
                lookup_block=__atomic_load_n(&mapping->lookup_block,__ATOMIC_RELAXED);
            }
        }
        bool reused=ready;
        error=lwext4_error(ext4_file_lookup_child(directory,name,length,&result_inode,mode,
            &snapshot,&ready,&lookup_block));
        /* A concurrent update only changes the search order. */
        if (!error && reused)
            __atomic_store_n(&mapping->lookup_block,lookup_block,__ATOMIC_RELAXED);
        /* The namespace reader covers directory mapping changes. The epoch
         * also rejects snapshots superseded by another metadata publication. */
        bool missing=cacheable && ready && error==-KERNEL_ENOENT;
        if (missing && reused) {
            /* The parent pins this mapping. Races here only affect admission;
             * publication still checks the epoch and stores the full name. */
            uint16_t tag=(uint16_t)((uint8_t)name[0]*251U ^
                (uint8_t)name[length/2]*31U ^ (uint8_t)name[length-1] ^ length);
            uint32_t recent=__atomic_load_n(&mapping->recent_misses,__ATOMIC_RELAXED);
            missing=tag==(uint16_t)recent || tag==(recent>>16);
            if (tag!=(uint16_t)recent)
                __atomic_store_n(&mapping->recent_misses,(recent<<16)|tag,__ATOMIC_RELAXED);
        }
        if (ready && (!reused || missing)) {
            struct lwext4_directory_mapping *candidate=NULL;
            if (!mapping) {
                (void)kernel_heap_allocate_nosleep(adapter->instance.heap,sizeof(*candidate),
                                                  (void **)&candidate);
                if (candidate) ext4_directory_mapping_reset(candidate,epoch,&snapshot);
            }
            {
                TIMESTAMP_SCOPE(guard,adapter);
                if (epoch==live->metadata_epoch) {
                    if (!live->directory_mapping && candidate) {
                        live->directory_mapping=candidate;
                        candidate=NULL;
                    }
                    mapping=live->directory_mapping;
                    if (mapping) {
                        if (mapping->epoch!=epoch)
                            ext4_directory_mapping_reset(mapping,epoch,&snapshot);
                        if (!error)
                            __atomic_store_n(&mapping->lookup_block,lookup_block,__ATOMIC_RELAXED);
                        if (missing) {
                            unsigned slot=mapping->next_miss;
                            unsigned other=slot^1U;
                            /* A concurrent reader may have published this miss. */
                            if (mapping->misses[other].length!=length ||
                                memcmp(mapping->misses[other].name,name,length)) {
                                memcpy(mapping->misses[slot].name,name,length);
                                mapping->misses[slot].length=length;
                                mapping->next_miss=other;
                            }
                        }
                    }
                }
            }
            if (candidate) kernel_heap_release(adapter->instance.heap,candidate);
        }
    }
    if (!error) {
        const struct ext4_sblock *sb = &adapter->device.fs->sb;
        uint32_t first = ext4_get32(sb, rev_level) ?
            ext4_get32(sb, first_inode) : EXT4_GOOD_OLD_FIRST_INO;
        if (result_inode == EXT4_ROOT_INO ||
            (result_inode >= first && result_inode <= ext4_get32(sb, inodes_count))) {
            *inode = result_inode;
            if (remember) ext4_name_remember(adapter,directory->inode,name_epoch,hash,name,length,result_inode);
            return 0;
        }
        error = -KERNEL_EUCLEAN;
    }
    if (error == -KERNEL_EUCLEAN || error == -KERNEL_EIO)
        report_ext4_error(adapter, -error, parent->inode, live->generation);
    return error;
}
static const char *ext4_cached_link(struct kernel_vfs_node *node, size_t *length)
{
    struct lwext4_node *owner = (struct lwext4_node *)node;
    const char *target = owner->inline_link_length ? owner->inline_link :
        __atomic_load_n(&owner->external_link, __ATOMIC_ACQUIRE);
    if (target) *length = owner->inline_link_length ? owner->inline_link_length : kernel_vfs_node_size(node);
    return target;
}
static int ext4_backend_readlink(struct kernel_vfs_node *node, char *buffer, size_t size, size_t *count)
{
    struct lwext4_node *owner = (struct lwext4_node *)node;
    size_t length;
    const char *target = ext4_cached_link(node, &length);
    if (target) {
        *count = size < length ? size : length;
        if (*count) memcpy(buffer, target, *count);
        return 0;
    }
    KERNEL_LOCK_SCOPE(inode_guard);
    kernel_vfs_node_lock(node,&inode_guard,0);
    int error = lwext4_error(ext4_fpread(lwext4_node_file(node), 0, buffer, size, count));
    /* Only a complete read can supply later, longer readlink requests. A
     * reader pins this inode, including across unlink and name reuse. */
    if (!error && *count && *count <= KERNEL_FS_PATH_MAX && *count == kernel_vfs_node_size(node)) {
        char *copy, *empty = NULL;
        if (!kernel_heap_allocate_nosleep(node->instance->heap, *count, (void **)&copy)) {
            memcpy(copy, buffer, *count);
            if (!__atomic_compare_exchange_n(&owner->external_link, &empty, copy, false,
                                             __ATOMIC_RELEASE, __ATOMIC_RELAXED))
                kernel_heap_release(node->instance->heap, copy);
        }
    }
    return error;
}
static int ext4_backend_truncate(struct kernel_vfs_node *node, uint64_t size, uint64_t *actual, int *changed)
{
    ext4_file *file = lwext4_node_file(node);
    uint64_t before = ext4_fsize(file);
    uint32_t mode = kernel_vfs_write_mode(node->mode,node->gid);
    bool prune_tail = before < size && size <= node->size &&
        lwext4_instance(node->instance)->device.fs->jbd_journal;
    int result = prune_tail ? ext4_ftruncate_prune_tail(file, size, mode) :
        ext4_ftruncate(file, size, mode);
    *actual = ext4_fsize(file);
    *changed = result == EOK || before != *actual;
    if (*changed) {
        ext4_file_release_reservations(file, *actual);
        if (node->mode != mode) {
            vfs_seq_write_begin(&node->attr_seq);
            node->mode = mode;
            vfs_seq_write_end(&node->attr_seq);
        }
        ((struct lwext4_node *)node)->capability_absent = 1;
    }
    return lwext4_error(result);
}
static int ext4_backend_range_unchanged(struct kernel_vfs_node *node,
    uint64_t offset, uint64_t length)
{
    struct lwext4_node *owner = (struct lwext4_node *)node;
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    if (!can_defer_attribute_times(owner, adapter) || mount_error(adapter)) return 0;
    if (!length && (!owner->capability_absent ||
        kernel_vfs_write_mode(node->mode, node->gid) != node->mode)) return 0;
    ext4_file *file = lwext4_node_file(node);
    if (ext4_fsize(file) != node->size) return 0;
    bool unchanged;
    int result = ext4_file_range_unchanged(file, offset, length, &unchanged);
    if (result) return lwext4_error(result);
    if (unchanged && !length && owner->delalloc.blocks)
        ext4_file_release_reservations(file, offset);
    return unchanged;
}

static bool ext4_backend_truncate_preserves_dirty_prefix(struct kernel_vfs_node *node, uint64_t size)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    uint64_t stored = ext4_fsize(lwext4_node_file(node));
    /* Extending the backing inode across its own partial EOF block still
     * reconciles buffered data before the backend zeroes that block's tail. */
    return adapter->device.fs->jbd_journal &&
        (size <= stored || !(stored & (node->instance->writeback_block_size - 1U)));
}
static bool ext4_backend_fallocate_preserves_outside(struct kernel_vfs_node *node, bool within_size)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    /* A partial backing EOF block can need zeroing even when the logical
     * EOF is aligned. Keep the ordinary reconciliation for that case. */
    uint64_t stored = ext4_fsize(lwext4_node_file(node));
    return adapter->device.fs->jbd_journal && (!within_size ||
        (stored == node->size && adapter->device.fs->jbd_journal->grouped &&
         !ext4_current_operation(adapter->device.fs))) &&
        !(stored & (node->instance->writeback_block_size-1U));
}

static int ext4_backend_fallocate(struct kernel_vfs_node *node, unsigned mode,
    uint64_t offset, uint64_t length, uint64_t *actual, int *changed)
{
    bool committed;
    ext4_file *file = lwext4_node_file(node);
    /* VFS completed killpriv under the write-operation lock that also
     * excludes mode and capability changes across the cache handoff. */
    int result = ext4_fallocate(file, mode, offset, length, &committed,
        EXT4_FALLOC_PRIVILEGES_PREPARED);
    *actual = ext4_fsize(file);
    *changed = committed;
    return lwext4_error(result);
}
enum { EXT4_COMPLETE_REQUIRED=1, EXT4_COMPLETE_IF_SHORT=2 };

static int ext4_backend_prepare_write(struct kernel_vfs_node *node,uint64_t offset,
    size_t length,size_t *ready,int *complete)
{
    bool needed;
    int result=ext4_file_prepare_write(lwext4_node_file(node),offset,length,ready,&needed);
    struct ext4_fs *fs=lwext4_instance(node->instance)->device.fs;
    if (needed && !fs->jbd_journal) {
        struct lwext4_node *file=(struct lwext4_node *)node;
        bool prepared_append=fs->ext2_format && !result && !file->write_completion &&
            offset==kernel_vfs_node_size(node);
        file->write_completion=prepared_append?EXT4_COMPLETE_IF_SHORT:EXT4_COMPLETE_REQUIRED;
    }
    *complete=needed;
    return lwext4_error(result);
}
static int ext4_backend_reserve_write(struct kernel_vfs_node *node,uint64_t offset,
    size_t length,size_t *ready,int *complete,struct file_write_reservation *ticket)
{
    *complete=0;
    int result=ext4_file_reserve_write(lwext4_node_file(node),offset,length,ready,ticket);
    if (result==ENOTSUP)return ext4_backend_prepare_write(node,offset,length,ready,complete);
    struct ext4_fs *fs=lwext4_instance(node->instance)->device.fs;
    if (result==ENOSPC && !*ready && !ticket->space_pressure &&
        (fs->ext2_format || offset>=node->size)) {
        uint64_t free=ext4_fs_available_blocks(fs);
        if (free && free<=EXT4_EXTENT_MAX_DEPTH) {
            /* With only a few blocks left, try the actual mapping. The
             * conservative tree-growth credit can be larger than this write needs. */
            size_t extent=free*fs->bdev->lg_bsize-offset%fs->bdev->lg_bsize;
            if (extent>length) extent=length;
            int error=ext4_backend_prepare_write(node,offset,extent,ready,complete);
            size_t first=fs->bdev->lg_bsize-offset%fs->bdev->lg_bsize;
            if (error==-KERNEL_ENOSPC && !*ready && !*complete && extent>first) {
                extent=first;
                error=ext4_backend_prepare_write(node,offset,extent,ready,complete);
            }
            return !error && extent<length ? -KERNEL_ENOSPC : error;
        }
    }
    return lwext4_error(result);
}
static void ext4_backend_accept_reservation(struct kernel_vfs_node *node,struct file_write_reservation *ticket,uint64_t start,uint64_t end)
{ ext4_file_accept_reservation(lwext4_node_file(node),ticket,start,end); }
static bool ext4_backend_overwrite_mapped(struct kernel_vfs_node *node, uint64_t offset, size_t length)
{ return ext4_file_overwrite_mapped(lwext4_node_file(node), offset, length); }
static bool ext4_backend_extend_reserved(struct kernel_vfs_node *node, uint64_t offset, size_t length)
{ return ext4_file_extend_reserved(lwext4_node_file(node), offset, length); }
static bool ext4_backend_prepare_resident_write(struct kernel_vfs_node *node, uint64_t offset, size_t length)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    struct lwext4_node *ext = (struct lwext4_node *)node;
    struct ext4_fs *fs = adapter->device.fs;
    uint64_t head_bad = (uint64_t)(node->instance->quiescing != 0) |
                        (uint64_t)(adapter->mount_error != 0) |
                        (uint64_t)(fs == NULL) |
                        (uint64_t)(ext->capability_absent == 0) |
                        (uint64_t)((node->mode & 06000U) != 0U);
    if (__builtin_expect(head_bad != 0U, 0)) return false;
    struct jbd_journal *journal = fs->jbd_journal;
    if (fs->read_only || kernel_io_context_inline()->ext4_operations) return false;
    if (!journal) {
        /* Only continue a previously accepted partial block. A fresh legacy
         * allocation still needs the mount writer and full ENOSPC handling. */
        if (!fs->ext2_format || offset!=node->size || ext->write_completion ||
            __atomic_load_n(&fs->nojournal_error,__ATOMIC_ACQUIRE)) return false;
    } else if (__builtin_expect(journal->error != 0, 0)) return false;
    ext4_file *file = lwext4_node_file(node);
    if (__builtin_expect(!ext4_file_uses_clock(file, vfs_realtime), 0))
        return false;
    struct ext4_timestamp coarse;
    uint32_t gen;
#if BOAROS_MAX_CPUS == 1 && (defined(__riscv) || defined(__loongarch__))
    bool clock_ready = kernel_time_coarse_realtime_irqs_off(&coarse.seconds, &coarse.nanoseconds, &gen);
#else
    bool clock_ready = kernel_time_coarse_realtime_split(&coarse.seconds, &coarse.nanoseconds, &gen);
#endif
    bool update_time = clock_ready && !write_coarse_time_current(ext, coarse, gen);
    uint64_t current_size = node->size;
    if (__builtin_expect((((uint64_t)(offset > current_size) |
                           (uint64_t)(length > current_size - offset)) == 0U), 1)) {
        const struct ext4_delalloc *da = &ext->delalloc;
        uint64_t block = fs->bdev->lg_bsize;
        uint64_t end = da->mapped_end * block;
        uint64_t map_bad = (uint64_t)(da->mapped_end == 0U) |
                           (uint64_t)(offset < da->mapped_first * block) |
                           (uint64_t)(offset > end) |
                           (uint64_t)(length > end - offset);
#if BOAROS_MAX_CPUS > 1
        if (__builtin_expect(map_bad != 0U, 0) &&
            !ext4_file_overwrite_mapped(file, offset, length)) return false;
        /* An admitted overwrite already holds the inode writer. Refreshing
         * timestamps here does not require the outer space-operation lock. */
        if (__builtin_expect(update_time, 0)) write_coarse_time(ext, adapter, coarse, gen);
        return true;
#else
        /* A dirty block can already own delayed-allocation credits before
         * it has an on-disk extent. IRQ exclusion and the idle inode writer
         * keep its accepted bitmap stable for this bounded copy. */
        if (map_bad && (kernel_rwlock_busy_locked(&adapter->backend_lock.serial,1) ||
            !ext4_file_overwrite_mapped(file,offset,length))) return false;
        if (__builtin_expect(update_time, 0)) {
            /* Only update an already queued timestamp owner with IRQs off.
             * Enqueuing the first dirty inode may wake the journal worker. */
            if (!ext->dirty_previous) return false;
            write_coarse_time(ext, adapter, coarse, gen);
        }
        return true;
#endif
    }
    if (update_time) return false;
    if (!journal) return ext4_file_extend_reserved(file,offset,length);
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_SIZE > 4096U
    if (length>1024U) {
        /* An incumbent filesystem writer or waiter keeps its qualification. */
        return (offset&BOAROS_PAGE_MASK) &&
            offset==current_size && fs->bdev->lg_bsize==4096U &&
            !kernel_rwlock_busy_locked(&adapter->backend_lock.serial,1) &&
            ext4_file_accept_resident_block(file,offset);
    }
#endif
    if (offset == current_size)
        return ext4_file_extend_reserved(file, offset, length);
    return false;
}
static void ext4_backend_finish_reservation(struct kernel_vfs_node *node,struct file_write_reservation *ticket,uint64_t start,uint64_t end)
{ ext4_file_finish_reservation(lwext4_node_file(node),ticket,start,end); }
static int ext4_backend_complete_write(struct kernel_vfs_node *node)
{
    /* Legacy 指针没有 unwritten 状态。已接纳数据先交给后端，再按持久
     * EOF 回收没有被复制的尾部；失败保留脏数据及持久 orphan owner。 */
    KERNEL_LOCK_SCOPE(io); kernel_vfs_node_lock(node,&io,1);
    int result=ext4_file_complete_write(lwext4_node_file(node));
    if (!result) ((struct lwext4_node *)node)->write_completion=0;
    return lwext4_error(result);
}
static bool ext4_backend_accept_prepared_append(struct kernel_vfs_node *node)
{
    struct lwext4_node *file=(struct lwext4_node *)node;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,1);
    if (file->write_completion!=EXT4_COMPLETE_IF_SHORT) return false;
    /* The accepted EOF covers every allocated block. The dirty pages keep
     * the inode alive and writeback advances the on-disk length. */
    file->write_completion=0;
    return true;
}
static struct kernel_block_device *ext4_backend_block_device(struct kernel_vfs_instance *instance)
{ return lwext4_instance(instance)->block; }
static int ext4_backend_close_node(struct kernel_vfs_node *node)
{
    /* close 不做递归 I/O；通用末引用路径把未完成的对象交给 cleanup_nodes。 */
    if (((struct lwext4_node *)node)->write_completion) return -KERNEL_EIO;
    return lwext4_error(close_node_file(node));
}
static int ext4_backend_writeback_allowed(struct kernel_vfs_instance *instance)
{ (void)instance; return !boaros_lwext4_allocation_active(); }
static void ext4_backend_reclaim_clean(struct kernel_vfs_instance *instance)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(instance);
    ext4_name_cache_reclaim(adapter);
    (void)ext4_bcache_reclaim(adapter->device.bc);
}
static int ext4_backend_writeback_reclaim(struct kernel_vfs_instance *instance, int memory_pressure)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    struct jbd_journal *journal = adapter->device.fs->jbd_journal;
    return journal && journal->grouped ?
        lwext4_error(ext4_journal_group_reclaim(adapter->mount_point,memory_pressure != 0)) : 0;
}
static void ext4_backend_sync_prepare(struct kernel_vfs_node *node, int data_only,
    struct kernel_vfs_sync_request *request)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(node->instance);
    request->writeback_epoch = kernel_block_writeback_epoch(adapter->block);
    int result = data_only ? EOK : writeback_times(node, true);
    if (result == EOK)
        result = ext4_file_sync_metadata_prepare(lwext4_node_file(node), data_only != 0,
                                                 &request->target);
    if (result == EOK && !adapter->device.fs->jbd_journal) result = block_flush(&adapter->device);
    if (result != EOK || !request->target) {
        kernel_vfs_sync_complete(request, lwext4_error(result));
        return;
    }
    int reached;
    {
        KERNEL_TASK_LOCK_SCOPE(guard, &adapter->journal_control);
        result = adapter->published_error;
        reached = result || adapter->published_durable >= request->target;
        if (!reached) adapter->sync_waiters = sync_target_insert(adapter->sync_waiters, request);
    }
    if (reached) kernel_vfs_sync_complete(request, lwext4_error(result));
}

static int ext4_backend_stage_layer_copy(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=file->private_data;
    struct lwext4_mount_adapter *adapter=lwext4_instance(node->instance);
    struct jbd_journal *journal=adapter->device.fs->jbd_journal;
    if (!journal || !journal->grouped || kernel_vfs_file_mount_synchronous(file))
        return -KERNEL_EOPNOTSUPP;
    /* Writeback admits initialized data and its inode mappings into the same
     * ordered log, or completes freshly allocated data before admitting its
     * mapping. A later rename on this instance cannot replay ahead of them. */
    int error=kernel_page_cache_writeback_range_borrowing(node->instance->page_cache,
        node,0,UINT64_MAX,NULL,true);
    if (error) return error;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,0);
    return lwext4_error(writeback_times(node,true));
}
static int ext4_backend_flush(struct kernel_vfs_instance *instance)
{
    enum kernel_block_status status = kernel_block_flush(lwext4_instance(instance)->block);
    return status == KERNEL_BLOCK_STATUS_OK ? 0 :
        status == KERNEL_BLOCK_STATUS_UNSUPPORTED ? -KERNEL_ENOTSUP : -KERNEL_EIO;
}

static void ext4_backend_sync_file_data(struct kernel_vfs_instance *instance, bool entering)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    if (entering) {
        __atomic_add_fetch(&adapter->syncing_file_data, 1, __ATOMIC_RELEASE);
        return;
    }
    unsigned previous = __atomic_fetch_sub(&adapter->syncing_file_data, 1, __ATOMIC_ACQ_REL);
    if (!previous) __builtin_trap();
    if (previous != 1) return;

    bool resume = false;
    boaros_lwext4_state_lock(&adapter->backend_lock);
    struct jbd_journal *journal = adapter->device.fs->jbd_journal;
    if (journal && journal->sync_data_join_deadline_ns) {
        journal->sync_data_join_deadline_ns = 0;
        resume = true;
    }
    boaros_lwext4_state_unlock(&adapter->backend_lock);
    if (resume) journal_request_flags(adapter, EXT4_JOURNAL_WORK_COMMIT);
}

static void ext4_backend_sync_drain(struct kernel_vfs_instance *instance, bool entering)
{
    struct lwext4_mount_adapter *adapter=lwext4_instance(instance);
    bool resume=false;
    boaros_lwext4_state_lock(&adapter->backend_lock);
    struct jbd_journal *journal=adapter->device.fs->jbd_journal;
    if (journal && journal->grouped) {
        if (entering) journal->sync_drains++;
        else if (!--journal->sync_drains) resume=jbd_journal_checkpoint_ready(journal);
    }
    boaros_lwext4_state_unlock(&adapter->backend_lock);
    if (resume) journal_request_flags(adapter,EXT4_JOURNAL_WORK_CHECKPOINT);
}

static int ext4_backend_sync_metadata(struct kernel_vfs_mount *mount)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(mount->private_data);
    int result = ext4_filesystem_sync_metadata(adapter->mount_point);
    if (result == EOK && !adapter->device.fs->jbd_journal) result = block_flush(&adapter->device);
    uint64_t epoch = kernel_block_writeback_epoch(adapter->block);
    if (result == EOK && epoch && kernel_block_flush_through(adapter->block, epoch))
        result = EIO;
    if (result != EOK) kernel_vfs_record_mount_writeback_error(mount, lwext4_error(result));
    return lwext4_error(result);
}
static int ext4_backend_sync_filesystem(struct kernel_vfs_mount *mount)
{
    int result = writeback_mount_times(lwext4_instance(mount->private_data), true, false);
    /* Timestamp failures have already been published on the affected inode. */
    return result == EOK ? ext4_backend_sync_metadata(mount) : lwext4_error(result);
}
static int ext4_backend_symlink(struct kernel_vfs_instance *instance,
    uint64_t parent_inode, const char *target, const char *name)
{
    if (!parent_inode || parent_inode > UINT32_MAX) return -KERNEL_EOVERFLOW;
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    struct namespace_create request = {.mount=adapter->mount_point, .parent=parent_inode,
        .path=name, .target=target, .type=KERNEL_VFS_S_IFLNK, .mode=0777};
    return lwext4_error(namespace_create_execute(adapter,&request));
}
static int ext4_backend_mknod(struct kernel_vfs_instance *instance,
    uint64_t parent_inode, const char *name, uint32_t type, uint32_t mode, uint32_t device,uint32_t umask)
{
    if (!parent_inode || parent_inode > UINT32_MAX) return -KERNEL_EOVERFLOW;
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    if (adapter->instance.read_only) return -KERNEL_EROFS;
    struct namespace_create request = {.mount=adapter->mount_point, .parent=parent_inode,
        .path=name, .type=type, .mode=mode & 07777U, .device=device,.umask=umask};
    return lwext4_error(namespace_create_execute(adapter,&request));
}

static int ext4_backend_create_with_handle(struct kernel_vfs_mount *mount, uint64_t parent,
    const char *name, uint32_t mode, uint32_t device, const char *target, uint32_t umask,
    struct kernel_vfs_handle *handle)
{
    if (!parent || parent > UINT32_MAX) return -KERNEL_EOVERFLOW;
    struct lwext4_mount_adapter *adapter = mount->private_data;
    if (adapter->instance.read_only) return -KERNEL_EROFS;
    uint32_t type = mode & KERNEL_VFS_S_IFMT;
    struct ext4_inode initial;
    *handle = (struct kernel_vfs_handle){0};
    struct namespace_create request = {.mount=adapter->mount_point, .parent=parent,
        .path=name, .target=target, .type=type, .mode=mode & 07777U, .device=device,
        .umask=umask, .initial=&initial, .handle=handle};
    int error = namespace_create_execute(adapter, &request);
    if (!error) ext4_handle_filesystem(&adapter->instance, handle->filesystem);
    return lwext4_error(error);
}

static int ext4_backend_rename(struct kernel_vfs_instance *instance,
    uint64_t old_parent, const char *old_name, uint64_t new_parent,
    const char *new_name, unsigned flags, struct kernel_vfs_rename_result *result)
{
    struct lwext4_mount_adapter *adapter = lwext4_instance(instance);
    if (old_parent > UINT32_MAX || new_parent > UINT32_MAX)
        return -KERNEL_EINVAL;
    struct namespace_rename request={.mount=adapter->mount_point,.old_parent=old_parent,
        .old_name=old_name,.new_parent=new_parent,.new_name=new_name,.flags=flags};
    if (flags & KERNEL_VFS_LAYER_WHITEOUT) {
        if (!adapter->device.fs->jbd_journal) return -KERNEL_EXDEV;
        struct kernel_vfs_node *parent=kernel_vfs_node_pin(instance,old_parent);
        if (!parent) return -KERNEL_ENOENT;
        uint32_t mode=KERNEL_VFS_S_IFCHR;
        kernel_vfs_creation_identity(parent->mode,parent->gid,&mode,
            &request.whiteout_uid,&request.whiteout_gid);
        if (kernel_vfs_node_release(&parent)) __builtin_trap();
    }
    int status=ext4_metadata_execute(adapter->mount_point,apply_namespace_rename,&request);
    if (!status) {
        result->replaced_inode = request.result.replaced_inode;
        result->replaced_last_link = request.result.replaced_last_link;
        result->changed = request.result.changed;
    }
    return lwext4_error(status);
}

static int ext4_backend_link(struct kernel_vfs_instance *instance,
    uint64_t source, uint64_t parent, const char *name)
{
    if (source > UINT32_MAX || parent > UINT32_MAX) return -KERNEL_EINVAL;
    const char *mount=lwext4_instance(instance)->mount_point;
    struct namespace_link request={mount,name,source,parent,false};
    return lwext4_error(ext4_metadata_execute(mount,apply_namespace_link,&request));
}

static int ext4_backend_link_tmpfile(struct kernel_vfs_node *node, uint64_t parent, const char *name)
{
    struct kernel_vfs_instance *instance = node->instance;
    uint64_t source = node->inode;
    if (source > UINT32_MAX || parent > UINT32_MAX) return -KERNEL_EINVAL;
    const char *mount=lwext4_instance(instance)->mount_point;
    struct namespace_link request={mount,name,source,parent,true};
    return lwext4_error(ext4_metadata_execute(mount,apply_namespace_link,&request));
}

static void initialize_backend(void)
{
    /* 首次在当前执行域生成回调；其他挂载不能再写远端读者共享的表。 */
    if (__atomic_load_n(&ext4_backend.pread_batch,__ATOMIC_ACQUIRE)) return;
    volatile struct kernel_vfs_backend *ops = &ext4_backend;
    ops->type="ext4";
    ops->read_execution = KERNEL_VFS_EXECUTION_CALLER;
    ops->file_operation_execution = KERNEL_VFS_EXECUTION_CALLER;
    ops->namespace_execution = KERNEL_VFS_EXECUTION_CALLER;
    ops->owns_dentry_names = true;
    ops->exchange_support = KERNEL_VFS_EXCHANGE_NATIVE;
    ops->export = &ext4_export;
    ops->error = ext4_backend_error;
    ops->root = ext4_backend_root;
    ops->lookup_node = ext4_backend_lookup;
    ops->readlink = ext4_backend_readlink;
    ops->cached_link = ext4_cached_link;
    ops->check_domain = ext4_check_domain;
    ops->truncate = ext4_backend_truncate;
    ops->truncate_preserves_dirty_prefix = ext4_backend_truncate_preserves_dirty_prefix;
    ops->range_unchanged = ext4_backend_range_unchanged;
    ops->fallocate_zero_range = true;
    ops->partial_cache_writes = true;
    ops->fallocate_preserves_outside = ext4_backend_fallocate_preserves_outside;
    ops->fallocate = ext4_backend_fallocate;
    ops->reserve_write = ext4_backend_reserve_write;
    ops->overwrite_mapped = ext4_backend_overwrite_mapped;
    ops->extend_reserved = ext4_backend_extend_reserved;
    ops->prepare_resident_write = ext4_backend_prepare_resident_write;
#if BOAROS_MAX_CPUS == 1
    ops->pread_independent = ext4_backend_pread_independent;
#endif
    ops->finish_reservation = ext4_backend_finish_reservation;
    ops->finish_full_reservation = ext4_finish_full_reservation;
    ops->accept_reservation = ext4_backend_accept_reservation;
    ops->complete_write = ext4_backend_complete_write;
    ops->accept_prepared_append = ext4_backend_accept_prepared_append;
    ops->block_device = ext4_backend_block_device;
    ops->close_node = ext4_backend_close_node;
    ops->writeback_allowed = ext4_backend_writeback_allowed;
    ops->reclaim_clean = ext4_backend_reclaim_clean;
    ops->writeback_reclaim = ext4_backend_writeback_reclaim;
    ops->complete_data_range = ext4_backend_complete_data_range;
    ops->complete_data_batch = ext4_backend_complete_data_batch;
    ops->sync_prepare = ext4_backend_sync_prepare;
    ops->stage_layer_copy = ext4_backend_stage_layer_copy;
    ops->sync_file_data = ext4_backend_sync_file_data;
    ops->sync_filesystem = ext4_backend_sync_filesystem;
    ops->sync_metadata = ext4_backend_sync_metadata;
    ops->sync_drain = ext4_backend_sync_drain;
    ops->flush = ext4_backend_flush;
    ops->symlink = ext4_backend_symlink;
    ops->mknod = ext4_backend_mknod;
    ops->create_with_handle = ext4_backend_create_with_handle;
    ops->rename = ext4_backend_rename;
    ops->link = ext4_backend_link;
    ops->link_tmpfile = ext4_backend_link_tmpfile;
    ops->unmount = ext4_backend_unmount;
    ops->prepare_unmount = ext4_backend_prepare_unmount;
    ops->remount = ext4_backend_remount;
    ops->abort_mount = ext4_backend_abort_mount;
    ops->statfs = ext4_backend_statfs;
    ops->get_flags = ext4_backend_get_flags;
    ops->set_flags = ext4_backend_set_flags;
    ops->set_times = ext4_backend_set_times;
    ops->set_mode = ext4_backend_set_mode;
    ops->set_owner = ext4_backend_set_owner;
    ops->acl_permission = ext4_backend_permission;
    ops->access_cached = ext4_access_cached;
    ops->exec_metadata=ext4_backend_exec_metadata;
    ops->xattr=ext4_backend_xattr;
    ops->killpriv=ext4_backend_killpriv;
    ops->open = ext4_backend_open;
    ops->create = ext4_backend_create;
    ops->tmpfile = ext4_backend_tmpfile;
    ops->accessed = ext4_backend_accessed;
    ops->accessed_nowait = ext4_backend_accessed_nowait;
    ops->forget_cache_shadows = kernel_page_cache_forget_node;
    ops->accessed_after_relatime = ext4_backend_accessed_after_relatime;
    ops->modified = ext4_backend_modified;
    ops->write_timestamps = ext4_write_timestamps;
    ops->stat = ext4_backend_stat;
    ops->stat_cached = ext4_backend_stat_cached;
    ops->stat_inode = ext4_backend_stat_inode;
    ops->mkdir = ext4_backend_mkdir;
    ops->unlink = ext4_backend_unlink;
    ops->rmdir = ext4_backend_rmdir;
    ops->remove_resolved = ext4_backend_remove_resolved;
#if BOAROS_USER_SMP
    ops->remove_batch = ext4_backend_remove_batch;
#endif
    ops->release_unlinked = ext4_backend_release_unlinked;
    ops->read_directory = ext4_backend_read_directory;
    ops->pread = ext4_backend_pread;
    ops->writeback = ext4_backend_writeback;
    ops->wait_writeback = ext4_backend_wait_writeback;
    ops->writeback_files = ext4_backend_writeback_files;
    ops->writeback_small_candidate = ext4_backend_writeback_small_candidate;
    ops->writeback_mapped = ext4_backend_writeback_mapped;
    ops->writeback_size = ext4_backend_writeback_size;
    ops->complete_data_detached = ext4_backend_complete_data_detached;
    ops->direct_io = ext4_backend_direct_io;
    ops->bmap = ext4_bmap;
    ops->swap_map = ext4_swap_map;
    ops->direct_alignment = ext4_backend_direct_alignment;
    ops->seek_sparse = ext4_backend_seek_sparse;
    ops->direct_write_limit = ext4_backend_direct_limit;
    ext2_backend = ext4_backend;
    ext2_backend.type = "ext2";
    ext2_backend.exchange_support = KERNEL_VFS_EXCHANGE_LAYER;
    ext2_backend.abort_mount = NULL;
    ext2_backend.pread_batch = ext4_backend_pread_batch;
    ext3_backend = ext4_backend;
    ext3_backend.type = "ext3";
    ext3_backend.pread_batch = ext4_backend_pread_batch;
    __atomic_store_n(&ext4_backend.pread_batch,ext4_backend_pread_batch,__ATOMIC_RELEASE);
}
