#ifndef BOAROS_FS_OPEN_FILE_INTERNAL_H
#define BOAROS_FS_OPEN_FILE_INTERNAL_H

#include <kernel/open_file.h>
#include <kernel/vfs.h>
#include <kernel/sync.h>
#include "flock.h"

struct kernel_files;
struct kernel_epoll;
struct kernel_epoll_item;
struct kernel_record_lock;
struct kernel_char_device;
struct kernel_block_device;
struct kernel_block_write_window;
struct kernel_async_io;
struct kernel_namespace;
struct kernel_mm_pagemap;
struct kernel_ipc_limits;
int kernel_open_file_control_permission(const struct kernel_open_file_description *, int write);
int kernel_open_file_control(const struct kernel_open_file_description *, int write,
    uint64_t *offset, char *buffer, size_t size, size_t *count);
int kernel_open_file_try_seek_regular(struct kernel_open_file_description *, int64_t,
    bool relative, int64_t *result);
#if BOAROS_MAX_CPUS == 1
int kernel_open_file_try_seek_regular_irqs_off(struct kernel_open_file_description *,
    int64_t, bool relative, int64_t *result);
#endif
enum kernel_proc_page_stream {
    KERNEL_PROC_PAGE_STREAM_NONE,
    KERNEL_PROC_PAGE_STREAM_PAGEMAP,
    KERNEL_PROC_PAGE_STREAM_FLAGS,
};

enum {
    READ_TRACKED = 1, READ_FORWARD_SEEK = 2, READ_WIDE = 4, READ_NARROW_STREAM = 8,
    READ_WIDE_TRAINED = 16, READ_POSITIONED_DEMAND = 32, READ_TAIL_COVERED = 64,
};

int kernel_open_file_pread_mode(struct kernel_open_file_description *file,
    uint64_t offset, void *buffer, size_t size, uint32_t status_flags, size_t *bytes_read);
int kernel_open_file_pread_backing(struct kernel_open_file_description *file,
    struct kernel_vfs_file *backing, uint64_t offset, void *buffer, size_t size,
    uint32_t status_flags, size_t *bytes_read);

struct kernel_open_file_description {
    struct kernel_vfs_file file;
    struct kernel_open_file_description *cleanup_next;
    struct kernel_heap *heap;
    /* read/readv与位置操作的调用者持有；CPU0请求只借用已有资格，
     * 不能先进入executor后等待此锁，否则会阻挡持锁读者的cache miss。 */
    struct kernel_mutex offset_lock;
    uint64_t offset;
    uint64_t observed_writeback_error;
    uint64_t observed_mount_error;
    union {
        uint64_t proc_identity; /* Pathless socket/namespace inode, never a generated file. */
        struct kernel_pid_registry *ipc_proc_pid_view; /* Valid iff ipc_proc_namespace != NULL. */
    };
    uint32_t open_flags;
    uint32_t references;
    struct kernel_namespace *cgroup_namespace; /* Delegation scope at control-file open. */
    struct kernel_async_io *async_io; /* On demand; shared by all OFD aliases. */
    uint8_t kind;
    uint8_t vfs_closed;
    uint8_t notify_opened;
    union {
        uint8_t pipe_endpoint;
        uint8_t unix_socket; /* Immutable once the endpoint is attached. */
    };
    uint8_t pipe_endpoint_closed;
    uint8_t device_opened;
    uint8_t generated_ready;
    uint8_t proc_page_stream;
    struct kernel_pipe *pipe;
    uint64_t pipe_observed_writers;
    struct kernel_epoll *epoll;
    struct kernel_socket *socket;
    struct kernel_epoll_item *ep_items;
    struct kernel_record_lock *record_locks;
    struct kernel_block_device *block;
    struct kernel_block_write_window *block_window;
    const struct kernel_char_device *device;
    void *device_instance;
    union {
        char *generated_data;
        struct kernel_mm_pagemap *proc_pagemap;
    };
    size_t generated_length;
    uint64_t generated_read_offset;
    const struct kernel_credentials *credentials;
    struct kernel_namespace *ipc_proc_namespace; /* /proc/sysvipc discovery owner from open. */
    struct kernel_ipc_limits *proc_ipc_limits;
    struct kernel_namespace *proc_user_map;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    uint64_t read_end,readahead_cookie,readahead_end; /* Last field is a page boundary. */
    uint64_t positioned_read_header;
    unsigned readahead_pages;
    uint8_t read_sequential, positioned_read_matches;
#endif
    struct kernel_flock_owner flock_owner;
    struct kernel_flock_identity flock_identity; /* Pathless private inode. */
    uint32_t read_advice; /* Shared by dup/fork/SCM_RIGHTS, independently of status flags. */
    bool created_name; /* This open added a named file. Immutable through dup and fork. */
    struct kernel_vfs_mount *mount_tree; /* Borrowed through file.path; one detached tree owner. */
    struct kernel_vfs_path *notify_backing; /* Backing path opened by this stacked file. */
    struct kernel_vfs_path *mapping_path; /* Visible name of an internal backing description. */
};
enum { KERNEL_READ_RANDOM=1, KERNEL_READ_SEQUENTIAL=2, KERNEL_READ_NOREUSE=4 };
/* Caller has an OFD reference or a stable installed slot. Creation and
 * descriptor-only flags are hidden, except the pidfd-specific use of O_EXCL. */
static inline uint32_t kernel_open_file_owned_flags(const struct kernel_open_file_description *file)
{
    const uint32_t open_only = 0100U | 0200U | 0400U | 01000U | 02000000U;
    return __atomic_load_n(&file->open_flags, __ATOMIC_RELAXED) &
        ~(file->kind==KERNEL_OPEN_FILE_KIND_PIDFD ? (open_only & ~0200U) : open_only);
}
static inline int kernel_open_file_has_epoll_watches(const struct kernel_open_file_description *file)
{ return __atomic_load_n(&file->ep_items, __ATOMIC_ACQUIRE) != 0; }
static inline int kernel_open_file_read_no_reuse(const struct kernel_open_file_description *file)
{ return !!(__atomic_load_n(&file->read_advice,__ATOMIC_RELAXED)&KERNEL_READ_NOREUSE); }
struct kernel_flock_identity *kernel_open_file_flock_identity(
    struct kernel_open_file_description *);
/* 已有OFD owner下的私有域验证，不为未映射普通文件分配映射登记状态。 */
enum kernel_open_file_status kernel_open_file_check_io_domain(
    const struct kernel_open_file_description *,const struct kernel_heap *,
    const struct physical_page_allocator *);
/* 只用于真正的后端操作；普通缓存访问由调用CPU执行。 */
int kernel_open_file_io_requires_cpu0(const struct kernel_open_file_description *);

/* Caller holds offset_lock for a shared OFD snapshot. */
int kernel_open_file_generate(struct kernel_open_file_description *file);
void kernel_open_file_reset_generated(struct kernel_open_file_description *file);

int kernel_open_file_create_memfd(struct kernel_files *, const char *, uint32_t,
    struct kernel_open_file_description **);
enum kernel_open_file_status kernel_open_file_create_pipe(
    struct kernel_heap *heap,
    struct kernel_pipe *pipe,
    uint32_t endpoint,
    uint64_t flags,
    struct kernel_open_file_description **owner);

/* A cache hit supplies a fresh VFS file or a path-only reference. */
void kernel_open_file_init_cached(struct kernel_open_file_description *file,
    struct kernel_heap *heap, enum kernel_open_file_kind kind, bool recycled);
/* The caller keeps unused storage on error. Only clean descriptions from
 * the descriptor table have an initialized, idle offset lock. */
struct kernel_open_file_storage {
    struct kernel_open_file_description *storage;
    bool recycled;
};
enum kernel_open_file_status kernel_open_file_create_at_storage(
    struct kernel_heap *heap, struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path,
    const struct kernel_vfs_open_request *request,
    struct kernel_open_file_storage *prealloc,
    struct kernel_open_file_description **owner, struct kernel_vfs_open_result *opened,
    int *linux_result);
/* Release an open file description, optionally returning clean regular storage
 * in *recycled instead of returning it to the heap. */
enum kernel_open_file_status kernel_open_file_release_recycle(
    struct kernel_open_file_description **owner,
    struct kernel_open_file_description **recycled);


#endif
