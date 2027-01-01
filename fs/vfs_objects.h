#ifndef BOAROS_FS_VFS_OBJECTS_H
#define BOAROS_FS_VFS_OBJECTS_H

#include "vfs_internal.h"
#include "record_lock.h"
#include "flock.h"
#include <kernel/cost.h>
#include <kernel/vfs.h>
#include <kernel/heap.h>

#define VFS_MOUNT_STATE_EMPTY 0U
#define VFS_MOUNT_STATE_LIVE UINT32_C(0x564d4e54)
#define VFS_MOUNT_STATE_CLEANUP UINT32_C(0x56434c4e)
#define VFS_FILE_STATE_EMPTY 0U
#define VFS_FILE_STATE_LIVE UINT32_C(0x5646494c)
#define VFS_FILE_STATE_CLEANUP UINT32_C(0x5646434c)

static inline uint32_t vfs_name_hash(const char *name, size_t length)
{
    uint32_t hash = UINT32_C(2166136261);
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ (uint8_t)name[i]) * UINT32_C(16777619);
    return hash;
}

struct kernel_vfs_notify_ops;
struct kernel_fanotify_ops;
struct kernel_vfs_export_ops {
    int type;
    void (*filesystem)(struct kernel_vfs_instance *, unsigned char [16]);
    uint32_t (*generation)(struct kernel_vfs_node *);
    int (*open)(struct kernel_vfs_mount *, const struct kernel_vfs_handle *, struct kernel_vfs_file *);
};
struct kernel_vfs_instance {
    const struct kernel_vfs_backend *ops;
    void *backend_data;
    struct kernel_mutex namespace_lock;
    uint32_t namespace_seq; /* Seqlock for serial-namespace lock-free readers. */
    struct kernel_rwlock reconfiguration; /* Namespace mutation/new writer versus live remount. */
    struct kernel_heap *heap;
    struct kernel_namespace *user_owner;
    struct kernel_page_cache *page_cache;
    size_t writeback_block_size; /* Zero means no block alignment requirement. */
    uint32_t writeback_window_bytes; /* Preferred write phase size from the device. */
    struct kernel_vfs_node *nodes, *node_index;
    size_t node_count;
    uint64_t node_publications;
    uint64_t stat_gap_first, stat_gap_end; /* Empty interval of the live inode index. */
    struct kernel_vfs_node *cleanup_nodes;
    struct kernel_vfs_dentry *paths; /* Weak canonical directory-entry registry. */
    struct kernel_vfs_path *idle_path; /* Unbound storage under VFS state. */
    unsigned idle_path_count;
    uint32_t external_files;
    uint32_t accounting_files; /* Protected by kernel_vfs_state_lock. */
    uint64_t writeback_error_sequence;
    int writeback_error;
    uint8_t read_only;
    uint8_t quiescing;
    uint8_t sync_flags; /* Superblock flags, shared by every mount view. */
    struct kernel_raw_lock error_lock;
    struct kernel_vfs_dentry *root_name;
    struct kernel_vfs_dentry *dentry_cache_first, *dentry_cache_last;
    size_t dentry_cache_count, dentry_cache_limit;
    size_t transient_owners; /* Node retirement and clean reclaim still borrow the backend. */
    uint8_t namespace_parallel; /* Enabled only after this mount's metadata owners are ready. */
    uint8_t namespace_cpu0_backing; /* A layer requires CPU0 before the overlay takes its own locks. */
    bool layer_whiteout; /* Upper rename can install a 0:0 source marker atomically. */
    struct kernel_writeback_owner writeback;
    struct kernel_vfs_mount backend_mount; /* Instance lifetime, independent of caller view storage. */
    uint32_t mount_views;
    struct kernel_vfs_mount *views;
    struct kernel_vfs_instance *active_next, **active_previous;
    struct kernel_vfs_instance *cleanup_next;
    struct kernel_vfs_mount *owner_storage;
    void (*release_storage)(struct kernel_vfs_mount *);
    uint8_t cleanup_queued, cleanup_running;
    struct kernel_vfs_mount *retry_view;
    const struct kernel_vfs_notify_ops *notify_ops;
    unsigned notify_marks; /* Protected by the active notification backend. */
    unsigned fanotify_marks; /* Protected by the fanotify mark index. */
    unsigned fanotify_scope_count[3];
    const struct kernel_fanotify_ops *fanotify_ops;
    uint32_t fanotify_interest, fanotify_parent_interest;
    unsigned fanotify_interest_count[32], fanotify_parent_count[32];
    unsigned fanotify_create_targets;
    uint64_t device_id; /* Filesystem st_dev, shared by every mount view. */
    struct kernel_namespace *namespace_file; /* nsfs keeps the exported namespace alive. */
    char *owned_source_name; /* Non-disk mount source retained by the instance. */
};


/* inode 独占状态，仅在首次映射/来源准备时创建；现有 inode owner
 * 覆盖其寿命，最终 inode 释放才销毁，不增加第二层引用。 */
struct kernel_file_mapping_state {
    struct kernel_raw_lock metadata;
    struct kernel_wait_queue changed;
    struct kernel_file_mapping *mappings;
    uint64_t epoch;
    uint32_t borrows;
    uint32_t backend_reads;
#if BOAROS_MAX_CPUS > 1
    /* First page plus one of the current mapped fill, under cache_index_lock. */
    uint64_t mapped_fill;
#endif
};

#define FILE_MAPPING_CLOSED (UINT64_C(1) << 63)

struct kernel_vfs_node {
    struct kernel_pipe *fifo_pipe;
    struct kernel_vfs_node *next, **previous;
    struct kernel_vfs_node *index_left, *index_right;
    uint8_t index_height;
    struct kernel_page_cache_tree cache_pages;
    struct kernel_page_cache_dirty dirty_cache_pages;
    struct kernel_memory_object *memory;
    struct kernel_file_mapping_state *mapping_state;
    struct kernel_record_lock_state record_locks;
    struct kernel_flock_identity flock_identity;
    struct kernel_vfs_instance *instance;
    struct kernel_vfs_mount *mount;
    void *backend_data;
    uint64_t inode;
    uint64_t max_size;
    struct kernel_mutex write_operation;
    struct kernel_rwlock io_lock;
    uint64_t size;
    uint64_t writeback_error_sequence;
    int writeback_error;
    uint32_t mode;
    uint32_t references;
    uint32_t open_files;
    uint64_t lease_access;
    struct kernel_inode_leases *leases;
    unsigned fanotify_pins;
    uint32_t write_openers;
    uint32_t exec_users;
    uint8_t closed;
    uint8_t unlinked;
    uint8_t tmpfile_linkable; /* Only a never-published, non-exclusive tmpfile may gain its first name. */
    uint8_t retired;
    uint32_t cache_shadow_count; /* Protected by the page-cache metadata lock. */
    uint8_t generated_control, control_write_prefix, caller_snapshot;
#if BOAROS_COST_DIAGNOSTICS
    uint8_t generated_diagnostic;
#endif
    /* Directory entries use a separate qualification from file data I/O. */
    struct kernel_rwlock namespace_lock;
    uint32_t namespace_seq; /* Seqlock for directory/mode/owner/ACL write mutations. */
    uint32_t attr_seq; /* Seqlock for rare inode attribute/SUID mutations under io_lock. */
    uint32_t uid, gid;
    uint8_t attributes; /* Three Linux inode flags, published after backend acceptance. */
    uint8_t file_seals; /* Protected by the inode I/O qualification. */
    uint8_t memfd;
    bool swap_active;
    bool detached_read; /* Cold loads can hold a backing read loan instead of the inode lock. */
#if defined(__loongarch__) && BOAROS_USER_SMP
    uint32_t cache_write_range; /* first page and low three-bit length; inode index owns changes */
#endif
    uint64_t shared_write_bytes; /* Committed MAYWRITE VMA bytes, including read-only mappings. */
#if BOAROS_MAX_CPUS > 1
    struct kernel_raw_rwlock cache_index_lock;
    uint8_t cache_index_closed;
#if defined(__loongarch__) && BOAROS_USER_SMP
    bool cache_write_waiting;
#endif
#endif
    struct kernel_page_cache_entry *cache_read_hint;
    struct kernel_hugetlb_map *hugetlb;
};

/* The inode pins the optional state. A single epoch load observes both
 * admission and generation, including while truncate excludes new reads. */
static inline uint64_t kernel_file_mapping_snapshot(const struct kernel_vfs_node *node)
{
    const struct kernel_file_mapping_state *s =
        __atomic_load_n(&node->mapping_state, __ATOMIC_ACQUIRE);
    return s ? __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE) : 0;
}

/* A dentry owns its inode and canonical parent; mount aliases share mutations. */
struct kernel_vfs_dentry {
    struct kernel_vfs_file file;
    struct kernel_heap *heap;
    struct kernel_vfs_dentry *parent, *next, **previous;
    uint32_t references;
    uint32_t recently_used; /* Native word exchange when cache trimming consumes the hint. */
    struct kernel_vfs_dentry *cache_next, *cache_previous;
    uint8_t cached, detached, mountpoint_seen, name_length;
    uint32_t mountpoints;
    char *name;
    struct kernel_vfs_dentry *index_left, *index_right;
    /* Weak child names. VFS state precedes this lock on publication and
     * final retirement. A cache-hit reader can obtain a reference here. */
    struct kernel_raw_lock names_lock;
    uint32_t names_published; /* Saturates when a miss can no longer be reused. */
    struct kernel_vfs_dentry *children;
    union {
        struct kernel_vfs_dentry *lookup_hint;
        /* Regular dentries have no children. VFS state protects this hint. */
        struct kernel_vfs_path *location_hint;
    };
    uint32_t name_hash;
    uint8_t index_height;
    char initial_name[];
};
/* A path owns one mount view and dentry. Its file borrows the dentry inode. */
struct kernel_vfs_path {
    struct kernel_vfs_file file;
    struct kernel_heap *heap;
    struct kernel_vfs_dentry *dentry;
    struct kernel_vfs_path *next, **previous;
    struct kernel_vfs_path *index_left, *index_right;
    uint8_t index_height;
    struct kernel_vfs_mount *mounted_here;
    uint32_t references;
    uint8_t transient; /* Resolver-owned component storage, never published. */
    bool borrow_mount; /* Lifetime covered by a resolver input path. */
    bool embedded; /* Initial memfd path shares the dentry allocation. */
};

/* Only resolved layer operations can request a source whiteout. */
#define KERNEL_VFS_LAYER_WHITEOUT 4U

struct kernel_vfs_rename_result {
    uint64_t replaced_inode;
    int replaced_last_link, changed;
    int sync_error; /* Layer committed its names before a synchronous flush failed. */
};

struct kernel_open_file_description;

/* 前台后端操作选择执行位置；后台写回仍由缓存 worker 推进。 */
enum kernel_vfs_execution {
    KERNEL_VFS_EXECUTION_CPU0 = 0,
    KERNEL_VFS_EXECUTION_CALLER,
};
struct kernel_vfs_data_range {
    struct kernel_vfs_node *node;
    uint64_t start, end;
};
enum kernel_vfs_exchange_support {
    KERNEL_VFS_EXCHANGE_NONE,
    KERNEL_VFS_EXCHANGE_NATIVE,
    KERNEL_VFS_EXCHANGE_LAYER,
};

#if BOAROS_USER_SMP
#define VFS_UNLINK_BATCH 4U
struct vfs_unlink_item {
    struct kernel_lock_offer offer;
    struct kernel_task *caller;
    struct kernel_vfs_path *parent, *leaf;
    const struct kernel_credentials *credentials;
    const char *name;
    size_t length;
    struct kernel_lock_guard *inode;
    struct kernel_page_cache_disposal *disposal;
};
#endif

/* 回调返回负 errno；close_node 只释放私有 handle，不等待设备。
 * 后端分配的 node 必须位于同一堆对象首部，发布后由通用层回收。 */
struct kernel_vfs_backend {
    enum kernel_vfs_execution read_execution;
    enum kernel_vfs_execution file_operation_execution;
    enum kernel_vfs_execution namespace_execution;
    /* Existing positive dentries are authoritative: all name changes use VFS
     * parent qualification and update its index before releasing it. */
    bool owns_dentry_names;
    enum kernel_vfs_exchange_support exchange_support;
    /* Control writes authorize with the OFD opener, not current credentials. */
    bool control_open_credentials;
    int (*check_domain)(const struct kernel_vfs_node *, const struct kernel_heap *,
        const struct physical_page_allocator *);
    int (*error)(struct kernel_vfs_instance *instance);
    const struct kernel_vfs_export_ops *export;
    /* A stacked file may report both its own identity and the real object.
     * The backing path is borrowed while the stacked node remains live. */
    struct kernel_vfs_path *(*event_backing)(struct kernel_vfs_node *);
    int (*create_with_handle)(struct kernel_vfs_mount *, uint64_t parent, const char *name,
        uint32_t mode, uint32_t device, const char *target, uint32_t umask,
        struct kernel_vfs_handle *);
    int (*root)(struct kernel_vfs_instance *instance, uint64_t *inode, uint32_t *mode);
    /* Owned-name backends accept NULL mode: open imports real inode state. */
    int (*lookup)(struct kernel_vfs_instance *instance, uint64_t parent,
        const char *name, size_t length, uint64_t *inode, uint32_t *mode);
    /* Optional lookup through the live, namespace-qualified directory.
     * A backend may set *cached on a repeated exact name hit. This is
     * an admission hint only, never proof of a live inode or its attributes. */
    int (*lookup_node)(struct kernel_vfs_node *parent, const char *name,
        size_t length, uint64_t *inode, uint32_t *mode, bool *cached);
    /* Layered filesystems may acquire the real object while resolving a name. */
    int (*lookup_open)(struct kernel_vfs_node *, const char *, size_t,
        struct kernel_vfs_file *);
    const struct kernel_vfs_file *(*data_file)(struct kernel_vfs_node *);
    /* Matching copy methods may delegate a cross-instance copy to real files.
     * The returned file stays live while its outer open file is held. */
    const struct kernel_vfs_file *(*copy_range_backing)(struct kernel_vfs_node *);
    int (*prepare_access)(struct kernel_vfs_path *, unsigned);
    int (*copy_up)(struct kernel_vfs_file *);
    /* Prepare a private copy for rename on the same ordered journal. */
    int (*stage_layer_copy)(struct kernel_vfs_file *);
    /* A backend with one directory entry per inode can expose several lookup
     * spellings (VFAT long/short names). They share one canonical path owner. */
    int (*entry_name)(struct kernel_vfs_instance *, uint64_t inode, char *, size_t);
    int (*readlink)(struct kernel_vfs_node *node, char *buffer, size_t size, size_t *count);
    /* Immutable bytes owned by the live inode. Cannot block or acquire locks. */
    const char *(*cached_link)(struct kernel_vfs_node *, size_t *);
    int (*readlink_inode)(struct kernel_vfs_instance *, uint64_t inode,
                          char *buffer, size_t size, size_t *count);
    int (*lookup_readlink)(struct kernel_vfs_instance *, uint64_t directory,
                           const char *path, size_t length, uint64_t *inode);
    /* Object links resolve to a pinned path without a pathname relookup. */
    int (*follow_link)(struct kernel_vfs_node *node, unsigned resolve,
                       struct kernel_vfs_path **owner);
    /* A pseudo-object link may open a new description without a VFS path. */
    int (*reopen_link)(struct kernel_vfs_node *node, struct kernel_heap *heap,
        uint32_t flags, struct kernel_open_file_description **owner);
    /* Metadata of a pathless object named by a final symlink. */
    int (*stat_link)(struct kernel_vfs_node *node,
                     struct kernel_vfs_stat *stat);
    /* Generated files return an owned, single-read-epoch snapshot. The OFD
     * releases it and creates a new one after seek to offset zero. */
    int (*snapshot)(struct kernel_vfs_node *node, struct kernel_heap *heap,
        struct kernel_namespace *ipc_namespace, struct kernel_pid_registry *pid_view, char **buffer, size_t *length);
    int (*is_generated)(const struct kernel_vfs_node *);
    /* Controls use a complete kernel buffer and return the new position,
     * which can differ from old position + accepted bytes. The files layer
     * commits that position only after successful user copying. */
    int (*control)(struct kernel_vfs_node *node, void *open_context, int write, uint64_t *offset,
        char *buffer, size_t size, size_t *count);
    int (*truncate)(struct kernel_vfs_node *node, uint64_t size, uint64_t *actual, int *changed);
    /* Called with inode write ownership for a shrink or same-size truncate.
     * The backend may accept the resize with whole retained pages still dirty. */
    bool (*truncate_preserves_dirty_prefix)(struct kernel_vfs_node *node, uint64_t size);
    /* With the inode writer held, test a plain allocation within EOF, or
     * a same-size truncate (length zero). Negative results are errors. */
    int (*range_unchanged)(struct kernel_vfs_node *node, uint64_t offset, uint64_t length);
    bool fallocate_zero_range;
    /* Buffered writeback can store a complete filesystem block without
     * needing bytes from the rest of a larger cache page. */
    bool partial_cache_writes;
    /* Plain allocation may preserve dirty pages outside the interval if
     * publishing the backing size cannot shorten the visible file. */
    bool (*fallocate_preserves_outside)(struct kernel_vfs_node *node, bool within_size);
    int (*fallocate)(struct kernel_vfs_node *node, unsigned mode, uint64_t offset,
        uint64_t length, uint64_t *actual, int *changed);
    /* prepare returns a physically backed prefix without publishing EOF.
     * If complete is set, the caller must finish accepted data and unused tail
     * cleanup under its write-operation qualification, including error exits. */
    int (*prepare_write)(struct kernel_vfs_node *node, uint64_t offset,
        size_t length, size_t *ready, int *complete);
    int (*complete_write)(struct kernel_vfs_node *node);
    bool (*accept_prepared_append)(struct kernel_vfs_node *node);
    /* Delayed admission borrows prepared blocks until the actual copied
     * prefix is known; overlapping sources share acceptance and lifetime. */
    int (*reserve_write)(struct kernel_vfs_node *, uint64_t, size_t, size_t *, int *, struct file_write_reservation *);
    /* Called under the inode writer. The outer write gate excludes destructive
     * range changes until all accepted bytes have been copied. */
    bool (*overwrite_mapped)(struct kernel_vfs_node *, uint64_t, size_t);
    /* The inode I/O writer keeps an accepted tail-block reservation live. */
    bool (*extend_reserved)(struct kernel_vfs_node *, uint64_t, size_t);
    /* Optional UP fast-path readiness check (IRQs off, inode locks idle):
     * backend healthy, killpriv/timestamps require no work, and range is
     * already mapped or accepted in the tail reservation. */
    bool (*prepare_resident_write)(struct kernel_vfs_node *, uint64_t, size_t);
    void (*finish_reservation)(struct kernel_vfs_node *, struct file_write_reservation *, uint64_t start, uint64_t accepted_end);
    /* Accept while inode qualification still protects this mapping generation. */
    void (*accept_reservation)(struct kernel_vfs_node *, struct file_write_reservation *, uint64_t start, uint64_t accepted_end);
    /* Called under the inode writer after all bytes were published. Only
     * in-line, nonblocking completion; leave other tickets to the caller. */
    void (*finish_full_reservation)(struct file_write_reservation *);

    struct kernel_block_device *(*block_device)(struct kernel_vfs_instance *instance);
    int (*close_node)(struct kernel_vfs_node *node);
    int (*writeback_allowed)(struct kernel_vfs_instance *instance);
    /* No allocation, I/O or executor migration; only release idle clean storage. */
    void (*reclaim_clean)(struct kernel_vfs_instance *instance);
    /* Caller has returned source/entry and inode qualifications before waiting. */
    int (*writeback_reclaim)(struct kernel_vfs_instance *instance, int memory_pressure);
    /* Complete data already accepted by writeback, without committing metadata. */
    int (*complete_data_range)(struct kernel_vfs_node *, uint64_t start, uint64_t end);
    int (*complete_data_batch)(const struct kernel_vfs_data_range *, unsigned count);
    /* Returns after capturing/registering a fixed target. The backend completes
     * request once durable or failed, without borrowing a CPU0 executor stack.
     * NULL denotes a memory-only backend without persistent metadata. */
    void (*sync_prepare)(struct kernel_vfs_node *node, int data_only,
                         struct kernel_vfs_sync_request *request);
    void (*sync_file_data)(struct kernel_vfs_instance *instance, bool entering);
    /* Synchronizes the instance owned by the view. NULL denotes a backend
     * without persistent writeback. */
    int (*sync_filesystem)(struct kernel_vfs_mount *mount);
    /* Wait for metadata already published by a mutation, without draining file data. */
    int (*sync_metadata)(struct kernel_vfs_mount *mount);
    /* Brackets foreground writeback and durability with reconfiguration held. */
    void (*sync_drain)(struct kernel_vfs_instance *instance, bool entering);
    int (*flush)(struct kernel_vfs_instance *instance);
    int (*symlink)(struct kernel_vfs_instance *instance, uint64_t parent_inode, const char *target, const char *path);
    int (*mknod)(struct kernel_vfs_instance *instance, uint64_t parent_inode, const char *path,
        uint32_t type, uint32_t mode, uint32_t device, uint32_t umask);
    int (*link)(struct kernel_vfs_instance *instance, uint64_t source_inode,
        uint64_t target_parent, const char *name);
    int (*rename)(struct kernel_vfs_instance *instance,
        uint64_t old_parent, const char *old_name, uint64_t new_parent,
        const char *new_name, unsigned flags, struct kernel_vfs_rename_result *result);
    /* Failure keeps the attached root and backend owner reachable for retry. */
    int (*remount)(struct kernel_vfs_mount *mount, int read_only);
    void (*abort_mount)(struct kernel_vfs_instance *);
    int (*prepare_unmount)(struct kernel_vfs_mount *mount);
    int (*unmount)(struct kernel_vfs_mount *mount);
    int (*statfs)(struct kernel_vfs_mount *mount,
        struct kernel_vfs_statfs *stat);
    int (*set_times)(struct kernel_vfs_file *file,
        const struct kernel_vfs_timespec times[2]);
    int (*get_flags)(struct kernel_vfs_node *,uint32_t *);
    int (*set_flags)(struct kernel_vfs_node *,uint32_t);
    int (*set_mode)(struct kernel_vfs_file *file, uint32_t mode);
    int (*set_owner)(struct kernel_vfs_file *file, uint32_t uid, uint32_t gid);
    int (*permission)(struct kernel_vfs_node *, const struct kernel_credentials *, unsigned);
    /* ACL-aware DAC on backends that store per-inode access ACLs. */
    int (*acl_permission)(struct kernel_vfs_node *, const struct kernel_credentials *, unsigned);
    /* True only when stable metadata grants the specified access without I/O. */
    bool (*access_cached)(struct kernel_vfs_node *,const struct kernel_credentials *,unsigned access);
    int (*exec_metadata)(struct kernel_vfs_node *, struct kernel_vfs_exec_metadata *);
    int (*killpriv)(struct kernel_vfs_node *, uint32_t mode);
    int (*open)(struct kernel_vfs_mount *mount,
        const char *path, uint64_t inode_number,
        uint32_t inode_mode,
        struct kernel_vfs_file *file);
    /* The caller holds the parent namespace writer across the negative lookup
     * and publication. The parent node remains borrowed throughout. */
    int (*create)(struct kernel_vfs_mount *mount,
        struct kernel_vfs_node *parent, const char *path,
        uint32_t mode,
        struct kernel_vfs_file *file, uint32_t umask);
    int (*tmpfile)(struct kernel_vfs_mount *, uint64_t parent_inode, uint32_t mode,
        struct kernel_vfs_file *, uint32_t umask);
    int (*link_tmpfile)(struct kernel_vfs_node *, uint64_t parent, const char *name);
    /* The backend takes mutation qualification only when it publishes atime. */
    void (*accessed)(struct kernel_vfs_file *file);
    /* Also advertises cached NOWAIT reads and cache statistics for regular files. */
    void (*accessed_nowait)(struct kernel_vfs_file *file);
    void (*forget_cache_shadows)(struct kernel_page_cache *, struct kernel_vfs_node *);
    /* A directory scan observed expired relatime. Recheck before publishing. */
    void (*accessed_after_relatime)(struct kernel_vfs_file *file);
    int (*modified)(struct kernel_vfs_file *file,
        uint64_t offset, int append);
    /* The caller owns the inode I/O writer and has validated the write. */
    int (*write_timestamps)(struct kernel_vfs_node *);
    int (*stat)(const struct kernel_vfs_file *file,
        struct kernel_vfs_stat *stat);
    /* Lock-free snapshot of cached attributes for an already-pinned live file. */
    bool (*stat_cached)(const struct kernel_vfs_file *file,
        struct kernel_vfs_stat *stat);
    /* Metadata-only lookup of a regular entry in a namespace-qualified directory. */
    int (*stat_inode)(struct kernel_vfs_mount *, struct kernel_vfs_node *parent,
        uint64_t inode, struct kernel_vfs_node *live, uint64_t publications,
        struct kernel_vfs_stat *);
    int (*mkdir)(struct kernel_vfs_mount *mount,
        uint64_t parent_inode, const char *path,
        uint32_t mode, uint32_t umask);
    int (*unlink)(struct kernel_vfs_mount *mount,
        uint64_t parent_inode, const char *path);
    int (*rmdir)(struct kernel_vfs_mount *mount,
        uint64_t parent_inode, const char *path);
    /* Namespace and target I/O qualifications protect the resolved identity.
     * Exclusive means only the caller and name cache hold the dentry, whose
     * embedded file is the only open file. Check other node pins separately. */
    int (*remove_resolved)(struct kernel_vfs_mount *, uint64_t parent_inode,
        const char *name, struct kernel_vfs_node *target, bool directory, bool exclusive,
        struct kernel_page_cache_disposal *);
#if BOAROS_USER_SMP
    bool (*remove_batch)(struct vfs_unlink_item **,unsigned,struct kernel_lock_guard *);
#endif
    void (*release_unlinked)(struct kernel_vfs_node *node);
    int (*read_directory)(struct kernel_vfs_file *, struct kernel_vfs_dir_batch *);
    int (*dir_entry)(struct kernel_vfs_file *file,
        uint64_t position,
        uint64_t *next_position,
        uint64_t *inode,
        uint8_t *type,
        char *name,
        size_t name_size);
    /* Nonzero alignment advertises real synchronous file-data direct I/O. */
    int (*bmap)(struct kernel_vfs_node *,uint32_t,uint64_t *);
    int (*swap_map)(struct kernel_vfs_node *,uint64_t *,uint32_t);
    size_t (*direct_alignment)(struct kernel_vfs_node *);
    int (*seek_sparse)(struct kernel_vfs_node *, uint64_t, uint64_t, bool, uint64_t *);
    /* Closed mapping epoch; direction is read=0, write=1, drain-only=-1. */
    int (*direct_io)(struct kernel_vfs_node *,uint64_t,void *,size_t,int,size_t *,uint16_t);
    uint64_t (*direct_write_limit)(struct kernel_vfs_node *);
    int (*pread)(struct kernel_vfs_node *node,
        uint64_t offset,
        void *buffer,
        size_t size,
        size_t *bytes_read);
    int (*pread_batch)(struct kernel_vfs_node *node,
        struct file_read_span *spans, size_t count, struct file_read_workspace *workspace,
        const struct file_read_completion *completion, const struct kernel_file_mapping_state *read_loan);
    /* Each loading page and its backing loan belong to this batch until
     * completion. All nodes share the same filesystem instance. */
    void (*pread_independent)(struct kernel_vfs_node *const *, struct file_read_span *,
        struct kernel_file_mapping_state *const *, unsigned, struct file_read_workspace *,
        const struct file_read_completion *);
    void (*memory_written)(struct kernel_vfs_node *node, uint64_t end);
    int (*writeback)(struct kernel_vfs_node *node,
        struct file_write_span *spans, size_t count, struct file_writeback_wait *);
    int (*wait_writeback)(struct kernel_vfs_instance *, const struct file_writeback_wait *);
    int (*complete_data_detached)(struct kernel_vfs_node *, uint64_t start, uint64_t end);
    /* One transaction for independent inodes. A failure leaves all their
     * bytes dirty so the caller can retry them individually. */
    int (*writeback_files)(struct kernel_vfs_node *const *, const struct file_write_set *,
        unsigned, int *data_result);
    /* Lock-free eligibility hint while the cache owns the entry. */
    bool (*writeback_small_candidate)(const struct kernel_vfs_node *);
    /* Under the inode read lock, choose a larger allocation transaction. */
    uint64_t (*writeback_size)(struct kernel_vfs_node *);
    /* Synchronous data-only submission; EOPNOTSUPP leaves bytes untouched. */
    int (*writeback_mapped)(struct kernel_vfs_node *, struct file_write_span *, size_t, bool try_only);
    /* Caller owns inode io_lock; positive result is the returned byte count. */
    int (*xattr)(struct kernel_vfs_node *, enum kernel_xattr_operation,
        const char *, void *, size_t, uint32_t);
    const char *type; /* Immutable filesystem type, independent of its mount source. */
};
/* Called under the same inode writer as the corresponding metadata update. */


/* Writable OFDs already exclude RO transitions. Other mutation publishers
 * borrow this qualification after deciding that an update is needed. */
static inline void kernel_vfs_mutation_lock(struct kernel_vfs_mount *mount,
    struct kernel_lock_guard *guard)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    if (!kernel_lock_held(&instance->reconfiguration,0))
        kernel_rwlock_read(&instance->reconfiguration,guard);
}
static inline uint8_t kernel_vfs_super_sync_flags(const struct kernel_vfs_instance *instance)
{
    return __atomic_load_n(&instance->sync_flags, __ATOMIC_RELAXED);
}
int kernel_vfs_inode_times_allowed(struct kernel_vfs_node *, const struct kernel_vfs_timespec [2]);
void kernel_vfs_creation_identity(uint32_t parent_mode, uint32_t parent_gid,
    uint32_t *mode, uint32_t *uid, uint32_t *gid);
void kernel_vfs_record_writeback_error(struct kernel_vfs_node *node, int error);
int kernel_vfs_node_complete_data_range(struct kernel_vfs_node *, uint64_t start, uint64_t end);
void kernel_vfs_record_mount_writeback_error(struct kernel_vfs_mount *mount, int error);
/* Both publishers consume a fresh, zero-allocated backend node. */
int kernel_vfs_publish_memfd(struct kernel_vfs_mount *, struct kernel_vfs_node *,
    struct kernel_vfs_file *, const char *name);
int kernel_vfs_publish_node(struct kernel_vfs_mount *mount, struct kernel_vfs_node *node,
    struct kernel_vfs_file *file, int creating);
#endif
