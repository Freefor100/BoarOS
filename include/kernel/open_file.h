#ifndef BOAROS_KERNEL_OPEN_FILE_H
#define BOAROS_KERNEL_OPEN_FILE_H

#include <kernel/page_cache.h>

#include <stddef.h>
#include <stdint.h>

struct kernel_heap;
struct kernel_open_file_description;
struct kernel_vfs_size_limit;
/* The caller retains the OFD and enters without MM/user-page qualifications.
 * Mapping advice and FD range operations share authorization and handoff. */
int kernel_open_file_fallocate(struct kernel_open_file_description *, unsigned,
    int64_t offset, int64_t length, struct kernel_vfs_size_limit *);
uint32_t kernel_open_file_references(const struct kernel_open_file_description *);
struct kernel_vfs_mount;
struct kernel_vfs_node;
struct kernel_vfs_stat;
struct kernel_socket;
struct kernel_credentials;
/* OFD owner 覆盖打开时的不可变凭据。 */
const struct kernel_credentials *kernel_open_file_credentials(const struct kernel_open_file_description *);

/* acquire needs an existing owner; atomic references cannot revive raw pointers.
 * A controlled CPU1 memory-file fault only drops nonlast refs: CPU0 retains a
 * controller ref until MM registrations and all preparation borrows drain.
 * The sole last releaser performs backend cleanup. A zero-ref detached cleanup
 * owner is retained on real cleanup errors and may retry; it is not a live ref. */

/* Borrowed identity, valid while the regular-file OFD is owned. */
struct kernel_vfs_node *kernel_open_file_node(
    const struct kernel_open_file_description *description);
struct kernel_vfs_path *kernel_open_file_path(
    const struct kernel_open_file_description *description);
/* 同一OFD owner下借用真实文件/cache，不增加引用或允许后端跨核。 */
const struct kernel_vfs_file *kernel_open_file_vfs_borrow(const struct kernel_open_file_description *);
struct kernel_page_cache *kernel_open_file_page_cache(const struct kernel_open_file_description *);
int kernel_open_file_mapping_backing(struct kernel_open_file_description **);
int kernel_open_file_mapping_noexec(const struct kernel_open_file_description *);

enum kernel_open_file_status {
    KERNEL_OPEN_FILE_STATUS_OK = 0,
    KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT,
    KERNEL_OPEN_FILE_STATUS_NO_MEMORY,
    KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED,
    KERNEL_OPEN_FILE_STATUS_STATE,
};

enum kernel_open_file_kind {
    KERNEL_OPEN_FILE_KIND_REGULAR = 0,
    KERNEL_OPEN_FILE_KIND_DIRECTORY,
    KERNEL_OPEN_FILE_KIND_CONSOLE,
    KERNEL_OPEN_FILE_KIND_PIPE,
    KERNEL_OPEN_FILE_KIND_EPOLL,
    KERNEL_OPEN_FILE_KIND_NULL,
    KERNEL_OPEN_FILE_KIND_ZERO,
    KERNEL_OPEN_FILE_KIND_FULL,
    KERNEL_OPEN_FILE_KIND_SOCKET,
    KERNEL_OPEN_FILE_KIND_GENERATED,
    KERNEL_OPEN_FILE_KIND_RANDOM,
    KERNEL_OPEN_FILE_KIND_URANDOM,
    KERNEL_OPEN_FILE_KIND_RTC,
    KERNEL_OPEN_FILE_KIND_PATH,
    KERNEL_OPEN_FILE_KIND_BLOCK,
    KERNEL_OPEN_FILE_KIND_EVENTFD,
    KERNEL_OPEN_FILE_KIND_TIMERFD,
    KERNEL_OPEN_FILE_KIND_SIGNALFD,
    KERNEL_OPEN_FILE_KIND_PIDFD,
    KERNEL_OPEN_FILE_KIND_MQUEUE,
    KERNEL_OPEN_FILE_KIND_INOTIFY,
    KERNEL_OPEN_FILE_KIND_NAMESPACE,
    KERNEL_OPEN_FILE_KIND_BPF,
    KERNEL_OPEN_FILE_KIND_FS_CONTEXT,
    KERNEL_OPEN_FILE_KIND_FANOTIFY,
    KERNEL_OPEN_FILE_KIND_USERFAULTFD,
    KERNEL_OPEN_FILE_KIND_IO_URING,
    KERNEL_OPEN_FILE_KIND_SECRETMEM,
    KERNEL_OPEN_FILE_KIND_SECCOMP,
    KERNEL_OPEN_FILE_KIND_COUNT,
};

/* VFS errors are returned through linux_result when status is OK. */
struct kernel_vfs_path;
struct kernel_vfs_open_request;
struct kernel_vfs_open_result;
enum kernel_open_file_status kernel_open_file_create_at(
    struct kernel_heap *heap, struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path,
    const struct kernel_vfs_open_request *request,
    struct kernel_open_file_description **owner, struct kernel_vfs_open_result *result,
    int *linux_result);

/* Exact path owner; detached cleanup is consumed by this OFD, not each dup. */
int kernel_open_file_create_path(struct kernel_heap *,struct kernel_vfs_path *,
    struct kernel_vfs_mount *,struct kernel_open_file_description **);

/* Recheck current execute permission and acquire an independent executable
 * owner from the actual path identity, including an unlinked O_PATH file. */
enum kernel_open_file_status kernel_open_file_create_executable_path(
    struct kernel_heap *heap, struct kernel_vfs_path *path,
    struct kernel_open_file_description **owner, int *linux_result);

enum kernel_open_file_status kernel_open_file_create(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result);

enum kernel_open_file_status kernel_open_file_create_nofollow(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result);

enum kernel_open_file_status kernel_open_file_create_mode(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    uint32_t mode,
    struct kernel_open_file_description **owner,
    int *linux_result);

enum kernel_open_file_status kernel_open_file_create_executable(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result);

/* A console description owns no VFS node and never touches the page cache. */
enum kernel_open_file_status kernel_open_file_create_console(
    struct kernel_heap *heap,
    struct kernel_open_file_description **owner);

/* socket可为空以在accept等待/出队前创建真实OFD；此时只能由调用者
 * 持有，take_socket接管child后才能发布到FD表。失败按普通release归还。 */
enum kernel_open_file_status kernel_open_file_create_socket(
    struct kernel_heap *heap, struct kernel_socket *socket,
    uint32_t flags, struct kernel_open_file_description **owner);
void kernel_open_file_take_socket(struct kernel_open_file_description *file,
    struct kernel_socket **owner);

struct kernel_socket *kernel_open_file_socket(
    struct kernel_open_file_description *file);

enum kernel_open_file_kind kernel_open_file_kind(
    const struct kernel_open_file_description *file);

/* Stable within an open pseudo object; zero for path-backed descriptions. */
uint64_t kernel_open_file_pseudo_identity(
    const struct kernel_open_file_description *file);

/* Snapshot metadata of a pathless object while its OFD is borrowed/pinned. */
int kernel_open_file_pseudo_stat(
    const struct kernel_open_file_description *file,
    struct kernel_vfs_stat *stat);

struct kernel_pipe;
struct kernel_open_file_pipe_pin {
    struct kernel_pipe *pipe;
    uint8_t endpoint;
};
/* Pin under the fd-table guard; finish outside it, including on failure. */
int kernel_open_file_pipe_pin(const struct kernel_open_file_description *source,
    uint32_t flags, struct kernel_open_file_pipe_pin *pin);
int kernel_open_file_pipe_finish(struct kernel_heap *heap,
    struct kernel_open_file_pipe_pin *pin, uint32_t flags,
    struct kernel_open_file_description **owner);

int kernel_open_file_advise(struct kernel_open_file_description *,int64_t offset,
    int64_t length,int advice,int explicit_readahead);

int kernel_open_file_supports_epoll(
    const struct kernel_open_file_description *file);

/* caller's actual OFD owner covers the claim through exactly one finish.
 * prepare returns outside inode protection; pin is not a content snapshot.
 * EBUSY means epoch closed, EFAULT means EOF, ENOSPC/ENOMEM retain no claim.
 * accepted retains the page ref for caller/PTE; rejected consumes it. A copied
 * source is accepted too, then caller returns its extra physical reference. */
struct kernel_open_file_page_preparation {
    uint64_t address, index;
    uint64_t epoch, size; /* Memory-object rollback state; disk epochs belong to the MM caller. */
    uint32_t pending, created;
};
int kernel_open_file_prepare_memory_page(struct kernel_open_file_description *,
    uint64_t index, struct kernel_open_file_page_preparation *);
void kernel_open_file_finish_memory_page(struct kernel_open_file_description *,
    struct kernel_open_file_page_preparation *, int accepted);
/* Disk preparation owns a real cache-page reference, not a mapping epoch.
 * The MM caller captures and rechecks the inode epoch around this operation;
 * a hint caller only returns the page. Failure never publishes a PTE.
 * Memory objects keep their separate rollback/finish protocol. */
int kernel_open_file_prepare_mapping_page(struct kernel_open_file_description *,
    uint64_t index, int read_window, struct kernel_open_file_page_preparation *);
int kernel_open_file_try_prepare_disk_mapping_page(struct kernel_open_file_description *,
    uint64_t index, struct kernel_open_file_page_preparation *);
void kernel_open_file_finish_mapping_page(struct kernel_open_file_description *,
    struct kernel_open_file_page_preparation *, int accepted);
enum kernel_open_file_status kernel_open_file_check_mapping_domain(
    const struct kernel_open_file_description *,const struct kernel_heap *,
    const struct physical_page_allocator *);

enum kernel_open_file_status kernel_open_file_acquire(
    struct kernel_open_file_description *file);

/* Success consumes owner; cleanup failure leaves it retryable. */
enum kernel_open_file_status kernel_open_file_release(
    struct kernel_open_file_description **owner);

uint64_t kernel_open_file_size(
    const struct kernel_open_file_description *file);
uint32_t kernel_open_file_mode(
    const struct kernel_open_file_description *file);
uint32_t kernel_open_file_flags(
    const struct kernel_open_file_description *file);
/* 已有OFD owner覆盖寿命；status共享于dup/fork别名，访问方向不改变。 */
int kernel_open_file_noatime_allowed(const struct kernel_open_file_description *);
void kernel_open_file_set_status_flags(struct kernel_open_file_description *, uint32_t);
/* Access mode is OFD state and therefore survives descriptor duplication. */
int kernel_open_file_readable(
    const struct kernel_open_file_description *file);
int kernel_open_file_writable(
    const struct kernel_open_file_description *file);
uint64_t kernel_open_file_offset(
    const struct kernel_open_file_description *file);

enum kernel_open_file_status kernel_open_file_advance(
    struct kernel_open_file_description *file,
    uint64_t bytes);

/* Absolute reposition; the caller validates the requested offset. */
enum kernel_open_file_status kernel_open_file_seek(
    struct kernel_open_file_description *file,
    uint64_t offset);
/* A user relative seek holds the shared file-position lock. */
enum kernel_open_file_status kernel_open_file_seek_relative(
    struct kernel_open_file_description *file, uint64_t offset);

/* Successful regular-file reads feed only this OFD's sequential predictor. */
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
void kernel_open_file_read_begin(struct kernel_open_file_description *file, uint64_t offset);
void kernel_open_file_read_progress(struct kernel_open_file_description *file,
    uint64_t offset, size_t count, int cache_miss);
#else
static inline void kernel_open_file_read_begin(struct kernel_open_file_description *file,
    uint64_t offset) { (void)file; (void)offset; }
static inline void kernel_open_file_read_progress(struct kernel_open_file_description *file,
    uint64_t offset, size_t count, int cache_miss) { (void)file; (void)offset; (void)count; (void)cache_miss; }
#endif

int kernel_open_file_memory_backed(struct kernel_open_file_description *file);
/* Existing owner covers lifetime; sample the current OFD advice atomically.
 * RANDOM/NOREUSE prohibit optional reads and neighbour mappings. */
int kernel_open_file_speculative_read_allowed(const struct kernel_open_file_description *);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
enum kernel_page_cache_fault_window kernel_open_file_read_narrow_window(
    const struct kernel_open_file_description *, uint64_t, uint64_t, bool positioned);
bool kernel_open_file_positioned_read_ahead(struct kernel_open_file_description *,uint64_t,uint64_t);
#if defined(__loongarch__) || BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP
void kernel_open_file_positioned_read_progress(struct kernel_open_file_description *,
    uint64_t offset, size_t count, int cache_miss);
unsigned kernel_open_file_read_demand_pages(const struct kernel_open_file_description *);
#endif
#if BOAROS_PAGE_CACHE_WIDE_READ
enum {
    KERNEL_OPEN_FILE_WIDE_STREAM_START = 1,
    KERNEL_OPEN_FILE_WIDE_STREAM_TRAINED,
};
unsigned kernel_open_file_read_wide_window(const struct kernel_open_file_description *, uint64_t, size_t);
#endif
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && BOAROS_PAGE_SIZE > 4096
int kernel_open_file_read_forward_window(const struct kernel_open_file_description *,uint64_t);
#endif
/* Memory shared first-write notification; source pin owns the inode lifetime. */
void kernel_open_file_memory_modified(struct kernel_open_file_description *file);
/* A newly materialized memory page remains rollback-owned until publication.
 * Disk-cache pages always report created == 0 and keep their cache owner. */
enum kernel_page_cache_status kernel_open_file_get_page_for_fault(
    struct kernel_open_file_description *file, uint64_t page_index,
    uint64_t *physical_address, size_t *valid_bytes, int *created,int read_window);
void kernel_open_file_discard_new_page(struct kernel_open_file_description *file,
    uint64_t page_index, uint64_t physical_address);
enum kernel_page_cache_status kernel_open_file_get_page(
    struct kernel_open_file_description *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes);

enum kernel_page_cache_status kernel_open_file_lookup_page(
    struct kernel_open_file_description *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes);

enum kernel_page_cache_status kernel_open_file_alias_attach(
    struct kernel_open_file_description *file, uint64_t page_index,
    uint64_t physical_address, struct kernel_page_cache_alias *alias,
    void *owner, uint64_t virtual_address,
    int (*rearm)(void *owner, uint64_t virtual_address));

int kernel_open_file_pread(struct kernel_open_file_description *file,
                           uint64_t offset,
                           void *buffer,
                           size_t size,
                           size_t *bytes_read);
int kernel_open_file_sync_range(struct kernel_open_file_description *file,
    uint64_t start, uint64_t end);

#define KERNEL_POLLIN 0x0001U
#define KERNEL_POLLPRI 0x0002U
#define KERNEL_POLLOUT 0x0004U
#define KERNEL_POLLERR 0x0008U
#define KERNEL_POLLHUP 0x0010U
#define KERNEL_POLLNVAL 0x0020U
#define KERNEL_POLLRDNORM 0x0040U
#define KERNEL_POLLRDBAND 0x0080U
#define KERNEL_POLLWRNORM 0x0100U
#define KERNEL_POLLWRBAND 0x0200U
#define KERNEL_POLLRDHUP 0x2000U

struct kernel_wait_queue;

/* The caller holds an OFD reference while choosing the query execution CPU. */
int kernel_open_file_poll_requires_cpu0(const struct kernel_open_file_description *file);

uint32_t kernel_open_file_poll(
    struct kernel_open_file_description *file,
    uint32_t requested_events,
    struct kernel_wait_queue **out_queue);

#endif
