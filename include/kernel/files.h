#ifndef BOAROS_KERNEL_FILES_H
#define BOAROS_KERNEL_FILES_H
#include <kernel/xattr.h>

#include <stddef.h>
#include <stdint.h>
#include <kernel/page.h>

#define KERNEL_FILES_MAX_RW_COUNT \
    ((uint64_t)INT32_MAX & ~(uint64_t)BOAROS_PAGE_MASK)

struct kernel_file_slot;
struct kernel_files;
struct kernel_files_record;
struct kernel_fs_context;
struct kernel_heap;
struct kernel_mm;
struct kernel_open_file_description;
struct kernel_task;
struct kernel_vfs_path;

enum kernel_files_status {
    KERNEL_FILES_STATUS_OK = 0,
    KERNEL_FILES_STATUS_INVALID_ARGUMENT,
    KERNEL_FILES_STATUS_NO_MEMORY,
    KERNEL_FILES_STATUS_CLEANUP_REQUIRED,
    KERNEL_FILES_STATUS_STATE,
};

enum kernel_files_state {
    KERNEL_FILES_EMPTY = 0,
    KERNEL_FILES_LIVE,
    KERNEL_FILES_MOVED,
    KERNEL_FILES_CLEANUP,
    KERNEL_FILES_RELEASED,
};

struct kernel_files_statistics {
    uint64_t open_calls;
    uint64_t open_failures;
    uint64_t read_calls;
    uint64_t read_failures;
    uint64_t write_calls;
    uint64_t write_failures;
    uint64_t close_calls;
    uint64_t close_failures;
    uint64_t bytes_read;
    uint64_t bytes_written;
    uint64_t read_chunks;
    uint64_t write_chunks;
    uint32_t current_open_fds;
    uint32_t peak_open_fds;
    uint32_t close_on_exec_fds;
    uint32_t capacity;
};

#define KERNEL_FILES_SEEK_SET UINT64_C(0)
#define KERNEL_FILES_SEEK_CUR UINT64_C(1)
#define KERNEL_FILES_SEEK_END UINT64_C(2)
#define KERNEL_FILES_SEEK_DATA UINT64_C(3)
#define KERNEL_FILES_SEEK_HOLE UINT64_C(4)
#define KERNEL_FILES_AT_SYMLINK_NOFOLLOW UINT64_C(0x100)
#define KERNEL_FILES_AT_REMOVEDIR UINT64_C(0x200)
#define KERNEL_FILES_AT_SYMLINK_FOLLOW UINT64_C(0x400)
#define KERNEL_FILES_AT_EMPTY_PATH UINT64_C(0x1000)
#define KERNEL_FILES_AT_EACCESS UINT64_C(0x200)
#define KERNEL_FILES_F_DUPFD UINT64_C(0)
#define KERNEL_FILES_F_GETFD UINT64_C(1)
#define KERNEL_FILES_F_SETFD UINT64_C(2)
#define KERNEL_FILES_F_GETFL UINT64_C(3)
#define KERNEL_FILES_F_SETFL UINT64_C(4)
#define KERNEL_FILES_F_GETLK UINT64_C(5)
#define KERNEL_FILES_F_SETLK UINT64_C(6)
#define KERNEL_FILES_F_SETLKW UINT64_C(7)
#define KERNEL_FILES_F_SETOWN UINT64_C(8)
#define KERNEL_FILES_F_GETOWN UINT64_C(9)
#define KERNEL_FILES_F_SETSIG UINT64_C(10)
#define KERNEL_FILES_F_GETSIG UINT64_C(11)
#define KERNEL_FILES_F_SETOWN_EX UINT64_C(15)
#define KERNEL_FILES_F_GETOWN_EX UINT64_C(16)
#define KERNEL_FILES_F_OFD_GETLK UINT64_C(36)
#define KERNEL_FILES_F_OFD_SETLK UINT64_C(37)
#define KERNEL_FILES_F_OFD_SETLKW UINT64_C(38)
#define KERNEL_FILES_F_SETLEASE UINT64_C(1024)
#define KERNEL_FILES_F_GETLEASE UINT64_C(1025)
#define KERNEL_FILES_F_DUPFD_QUERY UINT64_C(1027)
#define KERNEL_FILES_F_CREATED_QUERY UINT64_C(1028)
#define KERNEL_FILES_F_DUPFD_CLOEXEC UINT64_C(1030)
#define KERNEL_FILES_FIONREAD UINT32_C(0x541b)
#define KERNEL_FILES_FIOASYNC UINT32_C(0x5452)
#define KERNEL_FILES_FIONBIO UINT32_C(0x5421)
#define KERNEL_FILES_F_ADD_SEALS UINT64_C(1033)
#define KERNEL_FILES_F_GET_SEALS UINT64_C(1034)
#define KERNEL_FILES_O_APPEND UINT64_C(00002000)
#if defined(BOAROS_ARCH_AARCH64)
/* Linux arm64 UAPI retains the four arm32 file flag positions. */
#define KERNEL_FILES_O_DIRECTORY UINT64_C(00040000)
#define KERNEL_FILES_O_NOFOLLOW UINT64_C(00100000)
#define KERNEL_FILES_O_DIRECT UINT64_C(00200000)
#define KERNEL_FILES_O_LARGEFILE UINT64_C(00400000)
#else
#define KERNEL_FILES_O_DIRECT UINT64_C(00040000)
#define KERNEL_FILES_O_LARGEFILE UINT64_C(00100000)
#define KERNEL_FILES_O_DIRECTORY UINT64_C(00200000)
#define KERNEL_FILES_O_NOFOLLOW UINT64_C(00400000)
#endif
#define KERNEL_FILES_O_DSYNC UINT64_C(00010000)
#define KERNEL_FILES_O_SYNC UINT64_C(04010000)
#define KERNEL_FILES_O_NOATIME UINT64_C(01000000)
#define KERNEL_FILES_O_NONBLOCK UINT64_C(00004000)
#define KERNEL_FILES_O_ASYNC UINT64_C(00020000)
#define KERNEL_FILES_O_CLOEXEC UINT64_C(02000000)

/* Linux asm-generic struct stat as the riscv64 ABI defines it. */
struct kernel_linux_stat {
    uint64_t st_dev;
    uint64_t st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint64_t st_pad1;
    int64_t st_size;
    int32_t st_blksize;
    int32_t st_pad2;
    int64_t st_blocks;
    int64_t st_atime;
    int64_t st_atime_nsec;
    int64_t st_mtime;
    int64_t st_mtime_nsec;
    int64_t st_ctime;
    int64_t st_ctime_nsec;
    uint32_t st_pad4;
    uint32_t st_pad5;
};

_Static_assert(sizeof(struct kernel_linux_stat) == 128U,
               "Linux struct stat ABI size must remain 128 bytes");

/* RV64 asm-generic statfs: 120 bytes, including zeroed spare fields. */
struct kernel_linux_statfs {
    int64_t f_type, f_bsize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    int64_t f_namelen, f_frsize, f_flags, f_spare[4];
};
_Static_assert(sizeof(struct kernel_linux_statfs) == 120U, "statfs ABI size");
_Static_assert(offsetof(struct kernel_linux_statfs, f_fsid) == 56U, "statfs fsid ABI");
_Static_assert(offsetof(struct kernel_linux_statfs, f_flags) == 80U, "statfs flags ABI");

struct kernel_files {
    struct kernel_heap *heap;
    struct kernel_files_record *record;
    uint32_t nofile_limit;
    enum kernel_files_state state;
};

enum kernel_files_status kernel_files_create(
    struct kernel_files *files,
    struct kernel_heap *heap);
/* LIVE表owner在无用户pin/业务锁的返回边界推进已经退休的OFD。 */
enum kernel_files_status kernel_files_drain_file_cleanup(struct kernel_files *);
/* 受控内核任务在创建处检查实际后备、设备和观察者；不改变FD/OFD保护规则。 */
enum kernel_files_status kernel_files_check_task_domain(const struct kernel_files *, const struct kernel_mm *);

/* Share the complete descriptor table and its cleanup ownership. */
enum kernel_files_status kernel_files_acquire(
    struct kernel_files *destination,
    const struct kernel_files *source);

/* Copy descriptor slots while sharing their open-file descriptions. */
enum kernel_files_status kernel_files_fork(
    struct kernel_files *destination,
    const struct kernel_files *source);
enum kernel_files_status kernel_files_fork_except(struct kernel_files *,
    const struct kernel_files *, uint32_t first, uint32_t last);
enum kernel_files_status kernel_files_close_range(struct kernel_files *,
    uint32_t first, uint32_t last, int cloexec, struct kernel_task *closing);
void kernel_files_abort_flock(struct kernel_task *);
enum kernel_files_status kernel_files_flock(struct kernel_files *,
    struct kernel_task *, int64_t fd, unsigned operation, int64_t *linux_result);
enum kernel_files_status kernel_files_copy_range(struct kernel_files *,
    struct kernel_mm *, int64_t in_fd, uint64_t user_in, int64_t out_fd,
    uint64_t user_out, uint64_t count, uint32_t flags, int64_t *linux_result);

/* The current owner remains live while this checks table sharing. */
int kernel_files_is_shared(const struct kernel_files *files);

enum kernel_files_status kernel_files_move(
    struct kernel_files *destination,
    struct kernel_files *source);

extern uint32_t kernel_files_cleanup_pending;

/* First member of the owned file table record. */
struct kernel_files_retire_queue {
    _Atomic(struct kernel_open_file_description *) first;
};
static inline int kernel_files_has_cleanup_ordered(const struct kernel_files *files, int order)
{
    if (files->state != KERNEL_FILES_LIVE) return 0;
    const struct kernel_files_retire_queue *queue = (const void *)files->record;
    return __atomic_load_n(&queue->first, order) != NULL;
}
static inline int kernel_files_has_cleanup(const struct kernel_files *files)
{ return kernel_files_has_cleanup_ordered(files, __ATOMIC_ACQUIRE); }

#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
static inline int kernel_files_is_live(const struct kernel_files *files)
{
    if (__builtin_expect(!files, 0)) return 0;
    return (((uint64_t)(files->state != KERNEL_FILES_LIVE) |
             (uint64_t)(files->heap == 0) |
             (uint64_t)(files->record == 0)) == 0U);
}
#else
int kernel_files_is_live(const struct kernel_files *files);
#endif

int kernel_files_next_open_fd(const struct kernel_files *files, int after,
                              int *fd);

/* Normal Linux ABI results, including negative errno, use linux_result. */
enum kernel_files_status kernel_files_utimensat(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int64_t dirfd, uint64_t user_path,
    uint64_t user_times, uint32_t flags, int64_t *linux_result);
enum kernel_files_status kernel_files_fchmod(
    struct kernel_files *files, int64_t fd, uint32_t mode,
    int64_t *linux_result);
enum kernel_files_status kernel_files_fchmodat(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int64_t dirfd, uint64_t user_path,
    uint32_t mode, int64_t *linux_result);
enum kernel_files_status kernel_files_fchmodat2(struct kernel_files *,
    const struct kernel_fs_context *, struct kernel_mm *, int64_t dirfd,
    uint64_t user_path, uint32_t mode, uint32_t flags, int64_t *linux_result);
enum kernel_files_status kernel_files_fchown(
    struct kernel_files *files, int64_t fd, uint32_t uid, uint32_t gid,
    int64_t *linux_result);
enum kernel_files_status kernel_files_fchownat(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int64_t dirfd, uint64_t user_path,
    uint32_t uid, uint32_t gid, uint32_t flags, int64_t *linux_result);
enum kernel_files_status kernel_files_statfs(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, uint64_t user_path, uint64_t user_buffer,
    int64_t *linux_result);
enum kernel_files_status kernel_files_fstatfs(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t user_buffer, int64_t *linux_result);

enum kernel_files_status kernel_files_chdir(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, uint64_t user_path, int64_t *linux_result);
enum kernel_files_status kernel_files_chroot(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, uint64_t user_path, int64_t *linux_result);
enum kernel_files_status kernel_files_fchdir(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    int64_t fd, int64_t *linux_result);
enum kernel_files_status kernel_files_getcwd(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, uint64_t user_buffer, uint64_t size,
    int64_t *linux_result);
enum kernel_files_status kernel_files_linkat(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int64_t old_dirfd, uint64_t old_user_path,
    int64_t new_dirfd, uint64_t new_user_path, uint32_t flags,
    int64_t *linux_result);
enum kernel_files_status kernel_files_renameat(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int64_t old_dirfd, uint64_t old_user_path,
    int64_t new_dirfd, uint64_t new_user_path, uint32_t flags,
    int64_t *linux_result);

int kernel_files_name_to_handle(struct kernel_files *, const struct kernel_fs_context *,
    struct kernel_mm *, int32_t dirfd, uint64_t path, uint64_t handle, uint64_t mount, uint32_t flags);
int kernel_files_open_by_handle(struct kernel_files *, const struct kernel_fs_context *,
    struct kernel_mm *, int32_t mountfd, uint64_t handle, uint32_t flags);

enum kernel_files_status kernel_files_openat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint64_t flags,
    uint64_t mode,
    int64_t *linux_result);

enum kernel_files_status kernel_files_openat2(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, int32_t dirfd, uint64_t user_path, uint64_t flags,
    uint64_t mode, uint64_t resolve, int64_t *linux_result);

enum kernel_files_status kernel_files_symlinkat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    uint64_t user_target,
    int64_t dirfd,
    uint64_t user_linkpath,
    int64_t *linux_result);

enum kernel_files_status kernel_files_readlinkat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint64_t user_buffer,
    int32_t size,
    int64_t *linux_result);

enum kernel_files_status kernel_files_mkdirat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint32_t mode,
    int64_t *linux_result);
enum kernel_files_status kernel_files_mknodat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint32_t mode,
    uint32_t device,
    int64_t *linux_result);

enum kernel_files_status kernel_files_unlinkat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint32_t flags,
    int64_t *linux_result);

/* Creates a read/write pipe pair and copies the two descriptors to userland. */
enum kernel_files_status kernel_files_pipe2(
    struct kernel_files *files,
    struct kernel_mm *mm,
    uint64_t user_pipefd,
    uint64_t flags,
    int64_t *linux_result);

struct kernel_uaccess_iovec;
struct kernel_socket;
struct kernel_socket_address;
struct kernel_socket_message;
/* The caller obtains socket from the pinned description. Page permissions
 * are checked when the validated vector ranges are copied or pinned. */
enum kernel_files_status kernel_files_socket_iov_io(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **owner, struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count,
    uint32_t flags, int writing, struct kernel_socket_address *peer,
    uint32_t *message_size, int64_t *linux_result, struct kernel_socket_message *);
enum kernel_files_status kernel_files_socket_io(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **owner, struct kernel_socket *socket, uint64_t user_buffer,
    uint64_t count, uint32_t flags, int writing, int64_t *linux_result);

enum kernel_files_status kernel_files_read(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t *linux_result);

/* pread64 reads without changing the shared open-file description offset. */
enum kernel_files_status kernel_files_pread(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t offset,
    int64_t *linux_result);

enum kernel_files_status kernel_files_write(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t *linux_result);

enum kernel_files_status kernel_files_splice(struct kernel_files *,struct kernel_mm *,
    int64_t in_fd,uint64_t in_offset,int64_t out_fd,uint64_t out_offset,uint64_t count,uint32_t flags,int64_t *);
enum kernel_files_status kernel_files_tee(struct kernel_files *,int64_t in_fd,int64_t out_fd,
    uint64_t count,uint32_t flags,int64_t *);
int64_t kernel_files_uring_splice(struct kernel_files *, int is_tee,
    struct kernel_open_file_description **input, int64_t in,
    struct kernel_open_file_description **output, int64_t out, uint64_t count, uint32_t flags);
enum kernel_files_status kernel_files_vmsplice(struct kernel_files *,struct kernel_mm *,
    int64_t fd,uint64_t iov,uint64_t count,uint32_t flags,int64_t *);

enum kernel_files_status kernel_files_sendfile(
    struct kernel_files *files, struct kernel_mm *mm, int64_t out_fd,
    int64_t in_fd, uint64_t user_offset, uint64_t count, int64_t *linux_result);

/* pwrite64 writes without changing the shared open-file description offset. */
enum kernel_files_status kernel_files_pwrite(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t offset,
    int64_t *linux_result);

/* Native Linux per-call I/O flags, separate from persistent O_* state. */
#define KERNEL_RWF_HIPRI UINT32_C(0x001)
#define KERNEL_RWF_DSYNC UINT32_C(0x002)
#define KERNEL_RWF_SYNC UINT32_C(0x004)
#define KERNEL_RWF_NOWAIT UINT32_C(0x008)
#define KERNEL_RWF_APPEND UINT32_C(0x010)
#define KERNEL_RWF_NOAPPEND UINT32_C(0x020)
#define KERNEL_RWF_ATOMIC UINT32_C(0x040)
#define KERNEL_RWF_DONTCACHE UINT32_C(0x080)
#define KERNEL_RWF_NOSIGNAL UINT32_C(0x100)

struct kernel_uaccess_iovec {
    uint64_t base;
    uint64_t length;
};

enum kernel_files_status kernel_files_readv(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_iov,
    uint64_t iovcnt,
    int64_t *linux_result);

enum kernel_files_status kernel_files_writev(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_iov,
    uint64_t iovcnt,
    int64_t *linux_result);

enum kernel_files_status kernel_files_preadv(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t offset, int64_t *linux_result);
enum kernel_files_status kernel_files_pwritev(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t offset, int64_t *linux_result);

enum kernel_files_status kernel_files_preadv2(struct kernel_files *,struct kernel_mm *,
    int64_t fd,uint64_t user_iov,uint64_t count,int64_t offset,uint32_t flags,int64_t *result);
enum kernel_files_status kernel_files_pwritev2(struct kernel_files *,struct kernel_mm *,
    int64_t fd,uint64_t user_iov,uint64_t count,int64_t offset,uint32_t flags,int64_t *result);
enum kernel_files_status kernel_files_cachestat(struct kernel_files *, struct kernel_mm *,
    uint32_t fd, uint64_t range, uint64_t stat, uint32_t flags, int64_t *result);

/* Install the console description at an empty fixed slot for PID 1 stdio. */
enum kernel_files_status kernel_files_open_console(
    struct kernel_files *files,
    int64_t fd,
    int64_t *linux_result);

/* Boot stdio prefers a real console node; only a missing node uses UART. */
enum kernel_files_status kernel_files_open_boot_console(
    struct kernel_files *files, struct kernel_vfs_path *root,
    int64_t fd, int64_t *linux_result);

enum kernel_files_status kernel_files_lseek(
    struct kernel_files *files,
    int64_t fd,
    int64_t offset,
    uint64_t whence,
    int64_t *linux_result);

enum kernel_files_status kernel_files_truncate(
    struct kernel_files *files, const struct kernel_fs_context *fs,
    struct kernel_mm *mm, uint64_t user_path, int64_t length,
    int64_t *linux_result);

enum kernel_files_status kernel_files_advise(struct kernel_files *, int64_t fd,
    int64_t offset, int64_t length, int advice, int explicit_readahead, int64_t *result);

enum kernel_files_status kernel_files_fallocate(struct kernel_files *files,
    int64_t fd, unsigned mode, int64_t offset, int64_t length, int64_t *linux_result);

enum kernel_files_status kernel_files_ftruncate(
    struct kernel_files *files,
    int64_t fd,
    uint64_t length,
    int64_t *linux_result);

enum kernel_files_status kernel_files_sync(struct kernel_files *files,
    int64_t fd, int datasync, int64_t *linux_result);
enum kernel_files_status kernel_files_sync_file_range(struct kernel_files *,
    int64_t fd, int64_t offset, int64_t length, unsigned flags, int64_t *linux_result);
enum kernel_files_status kernel_files_syncfs(struct kernel_files *files,
    int64_t fd, int64_t *linux_result);

enum kernel_files_status kernel_files_fstat(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    int64_t *linux_result);

/* newfstatat: AT_FDCWD or absolute paths, plus AT_EMPTY_PATH on a fd. */
/* Fixed 256-byte Linux statx ABI; only available BASIC_STATS are reported. */
enum kernel_files_status kernel_files_statx(struct kernel_files *,
    const struct kernel_fs_context *,struct kernel_mm *,int64_t,
    uint64_t,uint64_t,uint32_t,uint64_t,int64_t *);

enum kernel_files_status kernel_files_fstatat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint64_t user_buffer,
    uint64_t flags,
    int64_t *linux_result);

/* access uses real IDs; AT_EACCESS retains the caller's fs IDs/capabilities. */
enum kernel_files_status kernel_files_faccessat(
    struct kernel_files *files,
    const struct kernel_fs_context *fs,
    struct kernel_mm *mm,
    int64_t dirfd,
    uint64_t user_path,
    uint64_t mode,
    uint64_t flags,
    int64_t *linux_result);

enum kernel_files_status kernel_files_getdents(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t *linux_result);

enum kernel_files_status kernel_files_dup(
    struct kernel_files *files,
    int64_t oldfd,
    int64_t *linux_result);

/* dup3 semantics: oldfd == newfd is EINVAL, flags accept O_CLOEXEC. */
enum kernel_files_status kernel_files_dup3(
    struct kernel_files *files,
    int64_t oldfd,
    int64_t newfd,
    uint64_t flags,
    int64_t *linux_result);

/* dup2 semantics: oldfd == newfd returns newfd without closing it. */
enum kernel_files_status kernel_files_dup2(
    struct kernel_files *files,
    int64_t oldfd,
    int64_t newfd,
    int64_t *linux_result);

enum kernel_files_status kernel_files_memfd(struct kernel_files *, const char *,
    uint32_t flags, int64_t *result);
/* Caller is the executing user thread. */
int64_t kernel_files_current_flags(struct kernel_files *, uint32_t fd, uint32_t command);
enum kernel_files_status kernel_files_fcntl(
    struct kernel_files *files,
    int64_t fd,
    uint64_t command,
    uint64_t argument,
    int64_t *linux_result);

enum kernel_files_status kernel_files_fcntl_lock(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_task *task, int64_t fd, uint64_t command,
    uint64_t user_flock, int64_t *linux_result);

enum kernel_files_status kernel_files_ioctl(
    struct kernel_files *files, struct kernel_mm *mm,
    int64_t fd,
    uint64_t command,
    uint64_t argument,
    int64_t *linux_result);

enum kernel_files_status kernel_files_close(
    struct kernel_files *files,
    int64_t fd,
    int64_t *linux_result);

struct kernel_socket_address;
struct kernel_socket_message;
enum kernel_files_status kernel_files_socket_create(
    struct kernel_files *files, int family, int type, int protocol, uint32_t flags,
    int64_t *linux_result);

enum kernel_files_status kernel_files_socketpair_create(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int type,
    uint32_t flags,
    int creation_error,
    uint64_t user_sv,
    int64_t *linux_result);

enum kernel_files_status kernel_files_socket_accept(
    struct kernel_files *files, struct kernel_open_file_description *listener,
    uint32_t flags,
    int (*copy_peer)(void *context, const struct kernel_socket_address *address),
    void *context,
    int64_t *linux_result);

enum kernel_files_status kernel_files_socket_accept_owned(
    struct kernel_files *, struct kernel_open_file_description *,
    uint32_t flags, int force_nonblock,
    int (*copy_peer)(void *, const struct kernel_socket_address *), void *,
    int64_t *linux_result);

/* fd_flags accepts only Linux FD_CLOEXEC (1). Copy one int32 FD before sharing
 * the acquired OFD; success consumes owner. Failure preserves owner and cancels
 * only this reservation, leaving any previously received descriptors installed.
 * A non-NULL call registers the reservation for task-exit cleanup. */
struct kernel_socket_call;
int kernel_files_receive_fd(struct kernel_files *files, struct kernel_mm *mm,
    uint64_t user_fd, unsigned fd_flags,
    struct kernel_open_file_description **owner, struct kernel_socket_call *call);

/* Success returns an owned OFD reference independent of the fd slot. */
enum kernel_files_status kernel_files_pin(
    struct kernel_files *files,
    int64_t fd,
    struct kernel_open_file_description **owner,
    int64_t *linux_result);
enum kernel_files_status kernel_files_pin_exec(
    struct kernel_files *files, int64_t fd,
    struct kernel_open_file_description **owner, uint32_t *fd_flags,
    int64_t *linux_result);
/* Reject path-only descriptors before accessing operation buffers. */
enum kernel_files_status kernel_files_pin_data(
    struct kernel_files *files,
    int64_t fd,
    struct kernel_open_file_description **owner,
    int64_t *linux_result);

/* All marked descriptors become unreachable even when cleanup must retry. */
enum kernel_files_status kernel_files_close_on_exec(
    struct kernel_files *files);

/* Operation counters are opt-in outside cost diagnostics. FD occupancy is
 * maintained for every table. */
void kernel_files_enable_io_statistics(void);
void kernel_files_get_statistics(
    const struct kernel_files *files,
    struct kernel_files_statistics *statistics);

enum kernel_files_status kernel_files_release(
    struct kernel_files *files);
/* Reaper/construction rollback closes slots on behalf of this actual task. */
enum kernel_files_status kernel_files_release_for_task(struct kernel_files *,struct kernel_task *);

enum kernel_files_status kernel_files_drain_file_cleanup(
    struct kernel_files *files);

enum kernel_files_status kernel_files_ppoll(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    uint64_t user_fds,
    uint32_t nfds,
    uint64_t user_timeout,
    uint64_t user_sigmask,
    size_t sigsetsize,
    int64_t *linux_result);

enum kernel_files_status kernel_files_pselect6(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    int64_t nfds,
    uint64_t user_readfds,
    uint64_t user_writefds,
    uint64_t user_exceptfds,
    uint64_t user_timeout,
    uint64_t user_sigdata,
    int64_t *linux_result);

enum kernel_files_status kernel_files_epoll_create1(
    struct kernel_files *files,
    uint32_t flags,
    int64_t *linux_result);

enum kernel_files_status kernel_files_epoll_ctl(
    struct kernel_files *files,
    int64_t epfd,
    int32_t op,
    int64_t fd,
    uint32_t events,
    uint64_t data,
    int64_t *linux_result);

enum kernel_files_status kernel_files_epoll_pwait(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    int64_t epfd,
    uint64_t user_events,
    int32_t maxevents,
    int32_t timeout,
    uint64_t user_sigmask,
    size_t sigsetsize,
    int64_t *linux_result);

enum kernel_files_status kernel_files_epoll_pwait2(struct kernel_files *,
    struct kernel_mm *, struct kernel_task *, int64_t epfd, uint64_t user_events,
    int32_t maxevents, uint64_t user_timeout, uint64_t user_mask, size_t sigsetsize,
    int64_t *linux_result);

struct kernel_files_xattr_request {
    enum kernel_xattr_operation operation;
    uint8_t by_fd,nofollow,relative,empty_path;
    int64_t fd;
    uint64_t path,name,value,size;
    uint32_t flags;
};
enum kernel_files_status kernel_files_xattr(struct kernel_files *,const struct kernel_fs_context *,
    struct kernel_mm *,const struct kernel_files_xattr_request *,int64_t *);
int64_t kernel_files_sync_range_owned(struct kernel_open_file_description *,
    int64_t offset, int64_t length, unsigned flags);
int64_t kernel_files_fsync_range_owned(struct kernel_open_file_description *,
    uint64_t start, uint64_t end, int data_only);
int64_t kernel_files_fallocate_owned(struct kernel_open_file_description *,
    unsigned mode, int64_t offset, int64_t length);
enum kernel_files_status kernel_files_truncate_owned(
    struct kernel_open_file_description *, uint64_t length, int64_t *linux_result);
enum kernel_files_status kernel_files_xattr_owned(struct kernel_files *,
    const struct kernel_fs_context *, struct kernel_mm *,
    const struct kernel_files_xattr_request *, struct kernel_open_file_description *,
    int64_t *linux_result);
enum kernel_files_status kernel_files_uring_close(
    struct kernel_files *, int64_t fd, int64_t *linux_result);
enum kernel_files_status kernel_files_uring_open(struct kernel_files *,
    const struct kernel_fs_context *, struct kernel_mm *, int32_t dirfd,
    uint64_t user_path, const uint64_t how[3], int strict,
    struct kernel_open_file_description **, int64_t *linux_result);
#endif
