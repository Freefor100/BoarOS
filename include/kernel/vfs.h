#ifndef BOAROS_KERNEL_VFS_H
#define BOAROS_KERNEL_VFS_H
#include <kernel/xattr.h>

#include <kernel/block.h>
#include <kernel/heap.h>
#include <kernel/read_source.h>
#include <kernel/uaccess.h>

#include <stddef.h>
#include <stdint.h>

struct kernel_vfs_node;
struct kernel_hugetlb_map;
/* 单次用户操作借用调用者的限额；后台写回不重新套用它。
 * exceeded只报告限额拒绝，文件系统自身的最大尺寸错误保持独立。 */
struct kernel_vfs_size_limit {
    uint64_t maximum;
    unsigned exceeded;
};

#define KERNEL_VFS_S_IFMT UINT32_C(0170000)
#define KERNEL_VFS_S_IFREG UINT32_C(0100000)
#define KERNEL_VFS_S_IFDIR UINT32_C(0040000)
#define KERNEL_VFS_S_IFLNK UINT32_C(0120000)
#define KERNEL_VFS_S_IFBLK UINT32_C(0060000)
#define KERNEL_VFS_S_IFCHR UINT32_C(0020000)
#define KERNEL_VFS_S_IFIFO UINT32_C(0010000)
#define KERNEL_VFS_S_IFSOCK UINT32_C(0140000)
#define KERNEL_VFS_S_IXUSR UINT32_C(0000100)
#define KERNEL_VFS_S_IXGRP UINT32_C(0000010)
#define KERNEL_VFS_S_IXOTH UINT32_C(0000001)

/* Attribute decisions are shared by filesystem inodes and anonymous pipes. */
int kernel_vfs_chmod_allowed(uint32_t owner, uint32_t group, uint32_t *mode);
int kernel_vfs_chown_allowed(uint32_t owner, uint32_t group, uint32_t mode, uint32_t uid, uint32_t gid);
uint32_t kernel_vfs_chown_mode(uint32_t mode, uint32_t old_gid, uint32_t new_gid);
uint32_t kernel_vfs_write_mode(uint32_t mode, uint32_t gid);

#define KERNEL_VFS_MOUNT_UNIQUE_ID_BASE (UINT64_C(1) << 31)
uint64_t kernel_vfs_allocate_mount_id(void);
static inline uint64_t kernel_vfs_unique_mount_id(uint64_t id)
{ return KERNEL_VFS_MOUNT_UNIQUE_ID_BASE + id; }
struct kernel_vfs_path;
struct kernel_vfs_dentry;
struct kernel_fs_context;
struct kernel_mount_namespace;
struct kernel_open_file_description;
struct kernel_lock_guard;
struct kernel_vfs_mount {
    void *private_data;
    uint64_t id;
    uint32_t state;
    /* Attached mounts own a root path and the covered path in their parent. */
    struct kernel_vfs_path *root_path;
    struct kernel_vfs_path *covered_path;
    struct kernel_vfs_mount *parent;
    struct kernel_vfs_mount *first_child;
    struct kernel_vfs_mount *next_sibling;
    struct kernel_vfs_mount *previous_sibling;
    uint32_t child_mounts;
    const char *source_name; /* Borrowed from the mount owner. */
    struct kernel_mount_namespace *namespace_owner; /* Weak, only on the namespace tree root. */
    /* Optional owner release, invoked only after backend teardown succeeds. */
    void (*release_owner)(struct kernel_vfs_mount *mount);
    /* 路径借用实际挂载；重配置成功后在状态锁内发布。 */
    uint8_t nosuid, nodev, noexec, silent;
    uint8_t read_only, dynamic_view, retired, backend_owner;
    uint32_t references, write_openers;
    struct kernel_vfs_dentry *root_dentry;
    struct kernel_vfs_path *paths, *path_index; /* Weak mount-location registry and identity index. */
    struct kernel_vfs_mount *instance_next, **instance_previous;
    struct kernel_vfs_mount *namespace_retirement_next;
    uint8_t atime_policy; /* 0=relatime; NOATIME/STRICT/NODIR are per-view. */
    uint8_t nosymfollow, inherited_locks;
    uint8_t unbindable,namespace_retiring,propagation_staged,detached_tree,external_owner;
    uint8_t paths_closing;
    uint32_t expiry_mark;
    uint64_t propagation_group,propagation_visit,unmount_visit,detached_origin;
    size_t unmount_index;
    struct kernel_vfs_mount *peer_next,*peer_previous;
    struct kernel_vfs_mount *master,*first_slave,*next_slave,*previous_slave;
};

/* 连接由挂载树持有 root/covered 引用；路径与打开文件分别保留实际视图。
 * 最后 view 归还只排队，reap 在所有 VFS/MM 资格释放后于 CPU0 执行。 */
void kernel_vfs_mount_initialize(struct kernel_vfs_mount *mount);
int kernel_vfs_bind_mount(struct kernel_vfs_path *source, struct kernel_vfs_path *target, int recursive);
void kernel_vfs_mount_topology_lock(struct kernel_lock_guard *);
struct kernel_vfs_mount *kernel_vfs_mount_next(struct kernel_vfs_mount *,struct kernel_vfs_mount *);
int kernel_vfs_change_propagation(struct kernel_vfs_path *,uint64_t type,int recursive);
int kernel_vfs_mount_contains(struct kernel_vfs_mount *, const struct kernel_vfs_path *);
int kernel_vfs_mount_reachable(struct kernel_vfs_mount *,const struct kernel_vfs_path *root);
int kernel_vfs_copy_mount_tree(struct kernel_vfs_mount *top,
    struct kernel_vfs_path *const source[3], struct kernel_vfs_path *destination[3],
    bool less_privileged);
bool kernel_vfs_proc_mount_visible(struct kernel_vfs_mount *top,struct kernel_vfs_mount *candidate);
/* Consume the private tree owner; detach at the existing lock-free reap point. */
void kernel_vfs_retire_mount_tree(struct kernel_vfs_mount *);
/* Transfer the attached source view and its children; existing owners retain
 * their exact mount and inode identities. Both input paths remain borrowed. */
int kernel_vfs_move_mount(struct kernel_vfs_path *source, struct kernel_vfs_path *target,unsigned flags);
int kernel_vfs_clone_tree(struct kernel_vfs_path *,int,struct kernel_vfs_path **);
void kernel_vfs_close_tree(struct kernel_vfs_mount *);
int kernel_vfs_detach_created_mount(struct kernel_vfs_mount *,struct kernel_heap *,uint64_t,struct kernel_vfs_path **);
int kernel_vfs_set_mount_attributes(struct kernel_vfs_path *,uint64_t,uint64_t,uint64_t,int);
int kernel_vfs_pivot_root(const struct kernel_fs_context *,struct kernel_vfs_path *,struct kernel_vfs_path *);
enum { KERNEL_VFS_MNT_DETACH = 2U, KERNEL_VFS_MNT_EXPIRE = 4U };
int kernel_vfs_umount(struct kernel_vfs_path *root, unsigned flags);
/* The target lookup of umount must preserve an earlier expiry mark. */
int kernel_vfs_umount_path_release(struct kernel_vfs_path **owner);
/* User-return/exit drains fresh retirements; explicit cleanup also retries failures. */
extern uint32_t kernel_vfs_reap_pending;
int kernel_vfs_reap_mounts(void);
int kernel_vfs_cleanup_pending(void);
int kernel_vfs_mount_attach(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_path *covered);
int kernel_vfs_mount_reconfigure(struct kernel_vfs_path *,uint64_t,uint64_t,const char *);
int kernel_vfs_remount(struct kernel_vfs_path *root, uint64_t flags, const char *options);
int kernel_vfs_mount_prepare_detach(struct kernel_vfs_mount *mount,
    const struct kernel_vfs_path *named_root);
int kernel_vfs_mount_detach(struct kernel_vfs_mount *mount,
                            const struct kernel_vfs_path *named_root);

struct kernel_vfs_timespec {
    int64_t seconds;
    int64_t nanoseconds;
};

#define KERNEL_VFS_UTIME_NOW INT64_C(1073741823)
#define KERNEL_VFS_UTIME_OMIT INT64_C(1073741822)

struct kernel_vfs_statfs {
    uint64_t type, block_size, blocks, free_blocks, available_blocks;
    uint64_t inodes, free_inodes, fsid, name_length, flags;
};

struct kernel_vfs_stat {
    uint64_t dev;
    uint64_t ino;
    uint32_t mode;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint64_t rdev;
    uint64_t size;
    uint64_t blocks;
    uint64_t blksize;
    uint32_t attributes, attributes_mask;
    struct kernel_vfs_timespec atime;
    struct kernel_vfs_timespec mtime;
    struct kernel_vfs_timespec ctime;
    struct kernel_vfs_timespec btime;
    uint32_t statx_mask;
};

#define KERNEL_VFS_STATX_BTIME UINT32_C(0x0800)
#define KERNEL_VFS_STATX_MNT_ID UINT32_C(0x1000)
#define KERNEL_VFS_STATX_DIOALIGN UINT32_C(0x2000)
#define KERNEL_VFS_STATX_MNT_ID_UNIQUE UINT32_C(0x4000)
#define KERNEL_VFS_STATX_ATTR_MOUNT_ROOT UINT32_C(0x2000)

struct kernel_vfs_statx_extra {
    uint32_t request;
    uint32_t dio_alignment;
    uint64_t mount_id;
};

struct kernel_page_cache;
struct kernel_vfs_file;
struct kernel_vfs_path;

/* An owned path identity; root and cwd may name the same object while each
 * holding an independent reference. Input paths are borrowed: callers retain
 * a live reference through the entire call, including migration and waits.
 * Returned paths and successfully opened files own independent references. */
int kernel_vfs_path_root(struct kernel_vfs_mount *mount,
                         struct kernel_heap *heap,
                         struct kernel_vfs_path **owner);
int kernel_vfs_path_acquire(struct kernel_vfs_path *path);
int kernel_vfs_path_lookup(struct kernel_vfs_path *parent,
                           const char *name, size_t name_length,
                           struct kernel_vfs_path **owner);
int kernel_vfs_path_resolve(struct kernel_vfs_path *start,
                            struct kernel_vfs_path *root,
                            const char *path, int follow_final,
                            struct kernel_vfs_path **owner);
#define KERNEL_VFS_HANDLE_EXT4 0x4241
#define KERNEL_VFS_HANDLE_TMPFS 0x4242
#define KERNEL_VFS_HANDLE_OVERLAY 0x4243
#define KERNEL_VFS_HANDLE_FAT32 0x4244
struct kernel_vfs_handle {
    uint64_t inode;
    uint32_t generation, reserved;
    unsigned char filesystem[16];
};
int kernel_vfs_handle_type(const struct kernel_vfs_path *, int fid_only);
void kernel_vfs_encode_handle(const struct kernel_vfs_path *, struct kernel_vfs_handle *);
int kernel_vfs_decode_handle(struct kernel_vfs_mount *, int, const struct kernel_vfs_handle *,
    struct kernel_vfs_path **);

uint64_t kernel_vfs_path_inode(const struct kernel_vfs_path *path);
int kernel_vfs_path_is_mount_root(const struct kernel_vfs_path *path);
int kernel_vfs_path_truncate(struct kernel_vfs_path *path, uint64_t size,
    struct kernel_vfs_size_limit *limit);
uint32_t kernel_vfs_path_mode(const struct kernel_vfs_path *path);
int kernel_vfs_path_readlink(struct kernel_vfs_path *path, char *buffer, size_t size, size_t *read);
int kernel_vfs_path_stat(const struct kernel_vfs_path *path,
                         struct kernel_vfs_stat *stat);
void kernel_vfs_statx_extra(const struct kernel_vfs_file *, const struct kernel_vfs_path *,
                           struct kernel_vfs_stat *, struct kernel_vfs_statx_extra *);
int kernel_vfs_path_set_times(struct kernel_vfs_path *path,
                              const struct kernel_vfs_timespec times[2]);
int kernel_vfs_path_set_mode(struct kernel_vfs_path *path, uint32_t mode);
int kernel_vfs_path_set_owner(struct kernel_vfs_path *path, uint32_t uid, uint32_t gid);
int kernel_vfs_path_release(struct kernel_vfs_path **owner);
struct kernel_vfs_mount *kernel_vfs_path_mount(
    const struct kernel_vfs_path *path);

struct kernel_vfs_file {
    void *private_data;
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_path *path;
    uint64_t size;
    uint32_t mode;
    uint32_t state;
    uint32_t write_lease;
    uint32_t exec_lease;
    uint8_t location_owner;
    uint8_t lease_access; /* A real open or pathname mutation counted for file leases. */
    uint8_t lease_owner;
    uint8_t notify_suppressed; /* Opened by a file-event reader. */
    uint8_t notify_access_perm; /* Open-time fanotify access permission interest. */
    uint8_t accounting; /* A published accounting handle closed by mount retirement. */
};

/* Paths are borrowed for the duration of a call; successful opens own a path
 * reference independently of the caller. Kernel path bytes stay immutable
 * through the call; expansion storage is needed only for textual symlinks.
 * Absolute paths start at root. */
int kernel_vfs_path_open(struct kernel_vfs_path *path,
                         struct kernel_vfs_file *file);
/* Reopen this exact path as executable, checking current permissions and
 * retaining its mount view and an independent executable lease on success. */
int kernel_vfs_path_open_executable(struct kernel_vfs_path *path,
                                    struct kernel_vfs_file *file);
int kernel_vfs_path_string(const struct kernel_vfs_path *path,
                           const struct kernel_vfs_path *root,
                           char *buffer, size_t capacity);
/* getcwd additionally reports a connected cwd outside root as (unreachable). */
int kernel_vfs_path_cwd_string(const struct kernel_vfs_path *path,
                               const struct kernel_vfs_path *root,
                               char *buffer, size_t capacity);
/* proc display keeps an absolute name outside root or in a detached view,
 * and appends (deleted) when the held entry has been removed. */
int kernel_vfs_path_link_string(const struct kernel_vfs_path *path,
                                const struct kernel_vfs_path *root,
                                char *buffer, size_t capacity);
/* Copy one bounded basename while rename publication is protected. */
int kernel_vfs_path_copy_name(const struct kernel_vfs_path *path, char *buffer, size_t capacity);
enum kernel_vfs_open_flags {
    KERNEL_VFS_OPEN_FOLLOW = 1U << 0,
    KERNEL_VFS_OPEN_CREATE = 1U << 1,
    KERNEL_VFS_OPEN_EXCLUSIVE = 1U << 2,
    KERNEL_VFS_OPEN_EXECUTABLE = 1U << 3,
    KERNEL_VFS_OPEN_PATH_ONLY = 1U << 4,
    KERNEL_VFS_OPEN_DIRECTORY = 1U << 5,
    KERNEL_VFS_OPEN_REGULAR = 1U << 6,
    KERNEL_VFS_OPEN_NOATIME = 1U << 7,
    KERNEL_VFS_OPEN_APPEND = 1U << 8,
    KERNEL_VFS_OPEN_TMPFILE = 1U << 9,
};
enum kernel_vfs_resolve_flags {
    KERNEL_VFS_RESOLVE_NO_XDEV = 1U << 0,
    KERNEL_VFS_RESOLVE_NO_MAGICLINKS = 1U << 1,
    KERNEL_VFS_RESOLVE_NO_SYMLINKS = 1U << 2,
    KERNEL_VFS_RESOLVE_BENEATH = 1U << 3,
    KERNEL_VFS_RESOLVE_IN_ROOT = 1U << 4,
    KERNEL_VFS_RESOLVE_CACHED = 1U << 5,
};
#define KERNEL_VFS_RESOLVE_SCOPED (KERNEL_VFS_RESOLVE_BENEATH | KERNEL_VFS_RESOLVE_IN_ROOT)
struct kernel_vfs_open_request {
    unsigned flags;
    uint32_t mode, umask;
    unsigned access, resolve;
    /* Length of the imported, null-terminated path. Kernel paths may leave it zero. */
    size_t path_length;
};
/* A failed final magic-link follow can return its owned link identity for
 * an OFD-level reopen. The caller releases pathless_link even on failure. */
struct kernel_vfs_open_result { int created; struct kernel_vfs_path *pathless_link; };
#define KERNEL_VFS_MAY_EXEC 1U
enum {
    KERNEL_VFS_CONTROL_READ=1,
    KERNEL_VFS_CONTROL_WRITE=2,
    KERNEL_VFS_CONTROL_SYSTEM=4,
};
enum {
    KERNEL_VFS_INODE_IMMUTABLE=0x10, KERNEL_VFS_INODE_APPEND=0x20, KERNEL_VFS_INODE_NODUMP=0x40,
    KERNEL_VFS_INODE_PROTECTED=KERNEL_VFS_INODE_IMMUTABLE|KERNEL_VFS_INODE_APPEND,
    KERNEL_VFS_INODE_ATTRIBUTES=KERNEL_VFS_INODE_PROTECTED|KERNEL_VFS_INODE_NODUMP
};
uint32_t kernel_vfs_node_attributes(const struct kernel_vfs_node *);
int kernel_vfs_file_attributes(struct kernel_vfs_file *,int set,uint32_t *flags);

#define KERNEL_VFS_MAY_WRITE 2U
#define KERNEL_VFS_MAY_READ 4U
int kernel_vfs_path_permission(struct kernel_vfs_path *path, unsigned access);
struct kernel_credentials;
int kernel_vfs_dac_permission(uint32_t mode,uint32_t uid,uint32_t gid,
    unsigned access,const struct kernel_credentials *credentials);
struct kernel_vfs_exec_metadata {
    uint32_t mode, uid, gid;
    uint8_t filecap[24];
    size_t filecap_size;
    int filecap_present, nosuid, readable;
};
int kernel_vfs_exec_metadata(struct kernel_vfs_file *file,
    struct kernel_vfs_exec_metadata *metadata, int read_filecap);
/* One lookup yields an existing identity or its held parent and missing name.
 * FOLLOW is explicit: syscall O_EXCL omits it; strict VFS create may follow.
 * result reports creation and may own a pathless final link on failure. */
int kernel_vfs_open_resolved(struct kernel_vfs_path *, struct kernel_vfs_file *,
    const struct kernel_vfs_open_request *);
/* Open can block on a lease and returns a file with regular mount ownership.
 * Publish runs under the accounting lock and attaches the file to the mount's
 * detach callback, leaving only the inode open. */
int kernel_vfs_acct_open(struct kernel_vfs_path *cwd, struct kernel_vfs_path *root,
                         const char *path, struct kernel_vfs_file *file);
int kernel_vfs_acct_publish(struct kernel_vfs_file *);
int kernel_vfs_append_record(struct kernel_vfs_file *, const void *, size_t);
int kernel_vfs_open_at(struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *path,
                       const struct kernel_vfs_open_request *request,
                       struct kernel_vfs_file *file, struct kernel_vfs_open_result *result);
/* Borrows the actual final link retained by this same lookup. */
int kernel_vfs_reopen_link(struct kernel_vfs_path *link, struct kernel_heap *heap,
    uint32_t flags, struct kernel_open_file_description **owner);
int kernel_vfs_create_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *path,
                         uint32_t mode, struct kernel_vfs_file *file, uint32_t umask);
int kernel_vfs_mknod_at(struct kernel_vfs_path *start,
                        struct kernel_vfs_path *root, const char *path,
                        uint32_t mode, uint32_t device, uint32_t umask);
/* Bind creates and retains one socket inode under the parent namespace lock.
 * Lookup follows symlinks and checks
 * target write permission; both results own a normal path reference. */
int kernel_vfs_socket_bind_at(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path, uint32_t mode,
    struct kernel_vfs_path **owner, uint32_t umask);
int kernel_vfs_socket_lookup_at(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path, struct kernel_vfs_path **owner);
int kernel_vfs_mkdir_at(struct kernel_vfs_path *start,
                        struct kernel_vfs_path *root, const char *path,
                        uint32_t mode, uint32_t umask);
int kernel_vfs_unlink_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *path,
                         int directory);
/* source is held by the caller; NULL denotes a pinned anonymous OFD. */
int kernel_vfs_link_at(struct kernel_vfs_path *source,
                       struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *input);
int kernel_vfs_symlink_at(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root, const char *target,
                          const char *path);
int kernel_vfs_readlink_at(struct kernel_vfs_path *start,
                           struct kernel_vfs_path *root, const char *path,
                           char *buffer, size_t size, size_t *bytes_read);
int kernel_vfs_stat_at(struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *path,
                       int follow_final, struct kernel_vfs_stat *stat);
int kernel_vfs_statx_at(struct kernel_vfs_path *start, struct kernel_vfs_path *root,
    const char *path, size_t length, int follow_final, struct kernel_vfs_stat *,
    struct kernel_vfs_statx_extra *);
/* Both lookup and final access checks use the active actor credentials. */
int kernel_vfs_access_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *path,
                         unsigned mode, int follow_final);
int kernel_vfs_access_check(const struct kernel_vfs_stat *stat,
                             const struct kernel_vfs_mount *mount, unsigned mode);
int kernel_vfs_file_access_check(const struct kernel_vfs_file *file,
                                 const struct kernel_vfs_stat *stat,unsigned mode);
int kernel_vfs_rename_at(struct kernel_vfs_path *old_start,
                         struct kernel_vfs_path *new_start,
                         struct kernel_vfs_path *root,
                         const char *old_path, const char *new_path,
                         unsigned flags);

/* Returns zero or a negative Linux-compatible errno value. */
int kernel_vfs_mount_ext4(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only);
int kernel_vfs_mount_ext2(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only);
int kernel_vfs_mount_ext3(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only);
struct kernel_vfat_options {
    uint32_t uid, gid, fmask, dmask;
};
int kernel_vfat_option(struct kernel_vfat_options *, const char *key, size_t key_length,
    const char *value, size_t value_length);
int kernel_vfat_mount_options(const struct kernel_vfs_mount *, struct kernel_vfat_options *);
int kernel_vfs_mount_fat32(struct kernel_vfs_mount *mount,
    struct kernel_block_device *block, struct kernel_heap *heap,
    struct kernel_page_cache *page_cache, int read_only, const struct kernel_vfat_options *);
int kernel_vfs_disk_create(struct kernel_heap *heap, uint64_t device_number,
    int read_only, const char *source, const char *type, const struct kernel_vfat_options *,
    struct kernel_vfs_mount **owner);
/* Shutdown-only: retry retained filesystem/disk cleanup after user owners exit. */
int kernel_vfs_disk_cleanup_pending(void);
void kernel_vfs_disk_defer_cleanup(struct kernel_vfs_mount *mount);
int kernel_vfs_mount_root(struct kernel_vfs_mount *mount,
                          struct kernel_block_device *block,
                          struct kernel_heap *heap,
                          struct kernel_page_cache *page_cache);

int kernel_vfs_unmount(struct kernel_vfs_mount *mount);
int kernel_vfs_start_journal_worker(struct kernel_vfs_mount *mount);

int kernel_vfs_mount_is_readonly(const struct kernel_vfs_mount *mount);
/* Caller holds a path/file owner of the mount throughout the call. */
uint64_t kernel_vfs_mount_error_sequence(const struct kernel_vfs_mount *mount);
int kernel_vfs_sync_mount(struct kernel_vfs_mount *mount, uint64_t *observed_error);
/* Snapshot the current single namespace; failures remain with their mount. */
void kernel_vfs_sync_all(struct kernel_vfs_path *root);
int kernel_vfs_mount_statfs(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_statfs *stat);
int kernel_vfs_file_set_times(struct kernel_vfs_file *file,
                              const struct kernel_vfs_timespec times[2]);
int kernel_vfs_file_set_mode(struct kernel_vfs_file *file, uint32_t mode);
int kernel_vfs_file_set_owner(struct kernel_vfs_file *file, uint32_t uid, uint32_t gid);

int kernel_vfs_open(struct kernel_vfs_mount *mount,
                    const char *path,
                    struct kernel_vfs_file *file);

int kernel_vfs_open_nofollow(struct kernel_vfs_mount *mount,
                             const char *path,
                             struct kernel_vfs_file *file);

int kernel_vfs_create(struct kernel_vfs_mount *mount,
                      const char *path,
                      uint32_t mode,
                      struct kernel_vfs_file *file);

/* Rejects non-regular or non-executable files with EACCES, or running executables with ETXTBSY. */
int kernel_vfs_open_executable(struct kernel_vfs_mount *mount,
                               const char *path,
                               struct kernel_vfs_file *file);

int kernel_vfs_file_acquire_write(struct kernel_vfs_file *file);

/* Request-boundary touches include cache hits, EOF and partial user faults.
 * Access-time I/O errors do not override the read result; modification errors
 * are returned before copying caller data. Neither API depends on a path. */
void kernel_vfs_file_accessed(struct kernel_vfs_file *file, uint32_t open_flags);
int kernel_vfs_file_modified(struct kernel_vfs_file *file,
                              uint64_t offset, int append);

/* Optional cache_miss reports absent/loading pages in the copied prefix;
 * it does not claim that this reader submitted physical I/O. */
struct kernel_vfs_read_options { int no_reuse, cache_miss; };
int kernel_vfs_pread(struct kernel_vfs_file *file,
                     uint64_t offset,
                     void *buffer,
                     size_t size,
                     size_t *bytes_read, struct kernel_vfs_read_options *options);

int kernel_vfs_pwrite(struct kernel_vfs_file *file,
                      uint64_t offset,
                      const void *buffer,
                      size_t size,
                      size_t *bytes_written);

struct kernel_uaccess_iovec;
size_t kernel_vfs_direct_alignment(const struct kernel_vfs_file *);
int kernel_vfs_seek_sparse(struct kernel_vfs_file *, uint64_t offset, bool seek_hole, uint64_t *);
int kernel_vfs_pwrite_direct(struct kernel_vfs_file *,uint64_t,const void *,size_t,size_t *,const struct kernel_lock_guard *);
int kernel_vfs_direct_pread(struct kernel_vfs_file *,uint64_t,void *,size_t,size_t *);
int kernel_vfs_direct_pread_ioprio(struct kernel_vfs_file *,uint64_t,void *,size_t,size_t *,
    uint16_t ioprio);
struct kernel_vfs_user_write_result {
    uint64_t end_offset;
    size_t written, chunks;
    enum kernel_uaccess_status access;
};
/* 调用者持file/MM/iovec owner，iovec已导入并完成区间校验；
 * 保持整个请求写操作门，直接填入最终页。
 * 用户fault保留已提交前缀，内部uaccess错误单独报告，不转换为磁盘I/O错误。 */
int kernel_vfs_write_user_mode(struct kernel_vfs_file *,struct kernel_mm *,
    const struct kernel_uaccess_iovec *,size_t iov_count,size_t count,
    uint64_t offset,int append,int direct,struct kernel_vfs_size_limit *,
    struct kernel_vfs_user_write_result *);

int kernel_vfs_write_user(struct kernel_vfs_file *,struct kernel_mm *,
    const struct kernel_uaccess_iovec *,size_t,size_t,uint64_t,int,
    struct kernel_vfs_size_limit *,struct kernel_vfs_user_write_result *);

#define KERNEL_VFS_FALLOC_KEEP_SIZE 1U
#define KERNEL_VFS_FALLOC_PUNCH_HOLE 2U
#define KERNEL_VFS_FALLOC_ZERO_RANGE 0x10U
static inline int kernel_vfs_fallocate_mode_supported(unsigned mode)
{
    switch (mode & ~KERNEL_VFS_FALLOC_KEEP_SIZE) {
    case 0:
    case KERNEL_VFS_FALLOC_ZERO_RANGE:
        return 1;
    case KERNEL_VFS_FALLOC_PUNCH_HOLE:
        return (mode & KERNEL_VFS_FALLOC_KEEP_SIZE) != 0;
    default:
        return 0;
    }
}
int kernel_vfs_fallocate(struct kernel_vfs_file *file, unsigned mode,
    uint64_t offset, uint64_t length);
/* Borrowed while the caller retains its file/OFD owner. */
struct kernel_block_device *kernel_vfs_file_block_device(const struct kernel_vfs_file *file);
/* Flush the mounted filesystem holding this device before raw invalidation. */
int kernel_vfs_sync_block_device(struct kernel_block_device *device);

int kernel_vfs_ftruncate(struct kernel_vfs_file *file,
                         uint64_t size);

/* Each OFD owns an error observation cursor; dup/fork share it with the OFD. */
uint64_t kernel_vfs_error_sequence(const struct kernel_vfs_file *file);
int kernel_vfs_sync(struct kernel_vfs_file *file, int datasync,
                    uint64_t *observed_error);
int kernel_vfs_sync_range(struct kernel_vfs_file *file,
    uint64_t start, uint64_t end, uint64_t *observed_error);
enum kernel_sync_file_range_flags {
    KERNEL_SYNC_FILE_RANGE_WAIT_BEFORE = 1,
    KERNEL_SYNC_FILE_RANGE_WRITE = 2,
    KERNEL_SYNC_FILE_RANGE_WAIT_AFTER = 4,
    KERNEL_SYNC_FILE_RANGE_ALL = 7,
};
int kernel_vfs_sync_file_range(struct kernel_vfs_file *, uint64_t start,
    uint64_t end, unsigned flags, uint64_t *observed_error);

int kernel_vfs_mkdir(struct kernel_vfs_mount *mount,
                     const char *path,
                     uint32_t mode);

int kernel_vfs_unlink(struct kernel_vfs_mount *mount,
                      const char *path);

int kernel_vfs_rmdir(struct kernel_vfs_mount *mount,
                     const char *path);

int kernel_vfs_symlink(struct kernel_vfs_mount *mount,
                       const char *target,
                       const char *path);

int kernel_vfs_readlink(struct kernel_vfs_mount *mount,
                        const char *path,
                        char *buffer,
                        size_t size,
                        size_t *bytes_read);

/* The file must remain open while the source is in use. */
int kernel_vfs_file_read_source(struct kernel_vfs_file *file,
                                struct kernel_read_source *source);

int kernel_vfs_close(struct kernel_vfs_file *file);

/* Reads live inode metadata into a filesystem-independent representation. */
int kernel_vfs_fstat(const struct kernel_vfs_file *file,
                     struct kernel_vfs_stat *stat);

int kernel_vfs_stat_path(struct kernel_vfs_mount *mount,
                         const char *path,
                         int follow_final,
                         struct kernel_vfs_stat *stat);

/* Filesystem inode identity; zero when unavailable. */
uint64_t kernel_vfs_file_inode(const struct kernel_vfs_file *file);

/* Returns the current file size in bytes from the live VFS node. */
uint64_t kernel_vfs_file_size(const struct kernel_vfs_file *file);

/* Linux d_type values for directory entries. */
#define KERNEL_VFS_DT_UNKNOWN UINT8_C(0)
#define KERNEL_VFS_DT_FIFO UINT8_C(1)
#define KERNEL_VFS_DT_CHR UINT8_C(2)
#define KERNEL_VFS_DT_DIR UINT8_C(4)
#define KERNEL_VFS_DT_BLK UINT8_C(6)
#define KERNEL_VFS_DT_REG UINT8_C(8)
#define KERNEL_VFS_DT_LNK UINT8_C(7)
#define KERNEL_VFS_DT_SOCK UINT8_C(12)

/* Bounded kernel-owned linux_dirent64 batch. No user access occurs while the
 * backend/namespace locks are held. position advances only for packed records,
 * or to the backend EOF cookie; the caller commits it after copying the batch.
 * Return 0 at EOF, 1 when full, or a negative errno (possibly after a prefix). */
enum kernel_vfs_dir_relatime {
    KERNEL_VFS_DIR_RELATIME_UNCHECKED,
    KERNEL_VFS_DIR_RELATIME_CURRENT,
    KERNEL_VFS_DIR_RELATIME_EXPIRED,
};
struct kernel_vfs_dir_batch {
    unsigned char *data;
    size_t capacity, used;
    uint64_t position;
    unsigned check_relatime;
    enum kernel_vfs_dir_relatime relatime;
};
/* Pass open flags on the first batch of a user read to account for access time. */
int kernel_vfs_read_directory(struct kernel_vfs_file *, struct kernel_vfs_dir_batch *,
    const uint32_t *open_flags);
/* Backend sink: 0 rejects a record, 1 accepts, 2 accepts and fills the batch. */
int kernel_vfs_dir_emit(struct kernel_vfs_dir_batch *, uint64_t next_position,
    uint64_t inode, uint8_t type, const char *name, size_t name_length);

int kernel_vfs_files_share_node(const struct kernel_vfs_file *left,
                                const struct kernel_vfs_file *right);

/* 已持有 node 的调用者可取得独立引用，跨关闭或撤映射保持 inode 身份。 */
int kernel_vfs_node_acquire(struct kernel_vfs_node *node);
int kernel_vfs_node_release(struct kernel_vfs_node **owner);
/* Call under inode I/O qualification; the OFD covers the returned counter. */
uint64_t *kernel_vfs_node_shared_write_counter(struct kernel_vfs_node *, int *sealed);
struct kernel_hugetlb_map *kernel_vfs_node_hugetlb(const struct kernel_vfs_node *);
/* Caller holds the inode writer and has admitted a huge-aligned mapping. */
void kernel_vfs_hugetlb_grow(struct kernel_vfs_node *, uint64_t size);

int kernel_vfs_file_xattr(struct kernel_vfs_file *, enum kernel_xattr_operation,
    const char *, void *, size_t, uint32_t);
int kernel_vfs_path_xattr(struct kernel_vfs_path *, enum kernel_xattr_operation,
    const char *, void *, size_t, uint32_t);
#endif
