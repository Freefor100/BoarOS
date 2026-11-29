#ifndef BOAROS_KERNEL_TASK_H
#define BOAROS_KERNEL_TASK_H

#include <stdbool.h>
#include <kernel/pid.h>
#include <kernel/rlimit.h>

struct kernel_task;
/* 返回请求affinity；临时CPU0内核服务资格不改变这个值。 */
int kernel_task_affinity_get(struct kernel_task *, int32_t, uint64_t *);
int kernel_task_affinity_set(struct kernel_task *, int32_t, uint64_t);
struct kernel_mm;
/* Own the target's current MM after coherent REALCREDS/exec access checks.
 * The returned owner remains valid if the target later exits or execs. */
int kernel_task_remote_mm_acquire(int32_t tid,struct kernel_mm *owner);
struct kernel_files;
struct kernel_fs_context;
struct kernel_fs_context_record;
/* 调用者持 FS 状态保护；返回组内实际持有该 FS 的线程数。 */
unsigned kernel_task_fs_group_users(struct kernel_task *, const struct kernel_fs_context_record *);
struct kernel_socket_read_request;
struct kernel_socket_write_request;
struct kernel_socket_call;
struct kernel_epoll_wait_request;

struct physical_page_allocator;
struct kernel_page_cache;
struct kernel_page_cache_read_page;
/* 当前I/O持有scratch或取得的源页引用；forced exit沿同一登记归还。 */
struct kernel_task_io_buffer {
    struct kernel_task *task;
    struct physical_page_allocator *allocator;
    union {
        struct {
            uint64_t physical_address;
            void *data;
            uint32_t wipe_bytes;
            uint8_t retained_scratch;
        };
        struct {
            struct kernel_page_cache *cache;
            struct kernel_page_cache_read_page *pages;
            size_t count;
        } read_batch;
    };
};

enum kernel_task_status {
    KERNEL_TASK_STATUS_OK = 0,
    KERNEL_TASK_STATUS_INVALID_ARGUMENT,
    KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE,
    KERNEL_TASK_STATUS_STATE,
};

/* Returns the scheduler current task, or null before scheduler publication. */
struct kernel_task *kernel_task_current(void);
/* Root-relative TID lookup includes unreaped process zombies and keeps one
 * storage borrow; completed nonleaders await cleanup without staying visible. */
struct kernel_task *kernel_task_find_by_tid(kernel_pid_t tid);
/* Stable task-storage identity. A borrow does not keep user resources live. */
void kernel_task_storage_get(struct kernel_task *);
void kernel_task_storage_put(struct kernel_task *);
/* Same storage ownership, with an explicit user namespace observer. */
struct kernel_task *kernel_task_find_user_tid(struct kernel_task *,kernel_pid_t tid);
/* 当前执行owner覆盖读取；内核任务没有用户信号/重启上下文。 */
int kernel_task_has_user_context(const struct kernel_task *);
/* Releases only a lookup storage borrow, not MM/files or a running owner. */
void kernel_task_lookup_put(struct kernel_task *task);
enum kernel_task_status kernel_task_epoll_register(
    struct kernel_task *task, struct kernel_epoll_wait_request *request,
    struct kernel_epoll_wait_request **previous);
enum kernel_task_status kernel_task_epoll_clear(
    struct kernel_task *task, struct kernel_epoll_wait_request *request,
    struct kernel_epoll_wait_request *previous);
enum kernel_task_status kernel_task_socket_write_register(
    struct kernel_task *task, struct kernel_socket_write_request *request);
enum kernel_task_status kernel_task_socket_write_clear(
    struct kernel_task *task, struct kernel_socket_write_request *request);
enum kernel_task_status kernel_task_socket_read_register(
    struct kernel_task *task, struct kernel_socket_read_request *request);
enum kernel_task_status kernel_task_socket_read_clear(
    struct kernel_task *task, struct kernel_socket_read_request *request);
enum kernel_task_status kernel_task_socket_call_register(struct kernel_task *, struct kernel_socket_call *);
enum kernel_task_status kernel_task_socket_call_clear(struct kernel_task *, struct kernel_socket_call *);

enum kernel_task_status kernel_task_io_buffer_acquire(
    struct kernel_task_io_buffer *buffer, struct physical_page_allocator *allocator);
/* 接管调用者已有的物理页引用，不额外hold；成功后由release或任务退出归还。 */
void kernel_task_io_buffer_take_page(struct kernel_task_io_buffer *buffer,
    struct physical_page_allocator *allocator, uint64_t physical_address,const void *mapped);
void kernel_task_io_buffer_take_read_pages(struct kernel_task_io_buffer *,
    struct kernel_page_cache *, struct kernel_page_cache_read_page *, size_t count);
void kernel_task_io_buffer_release(struct kernel_task_io_buffer *buffer);

/* 非零表示本次返回需要选择信号；USER_SMP在这里消费本批本地通知。 */
int kernel_task_prepare_user_return(void);

/* Records the set_tid_address clear pointer and returns the caller tid. */
enum kernel_task_status kernel_task_set_tid_address(
    struct kernel_task *task,
    uint64_t address,
    kernel_pid_t *tid);

enum kernel_task_status kernel_task_tid(
    const struct kernel_task *task,
    kernel_pid_t *tid);

enum kernel_task_status kernel_task_tgid(
    const struct kernel_task *task,
    kernel_pid_t *tgid);

/* User ABI numbers in the task's active PID namespace. The existing tid/tgid
 * accessors retain initial-namespace IDs for internal completion/async users. */
enum kernel_task_status kernel_task_user_tid(const struct kernel_task *, kernel_pid_t *);
enum kernel_task_status kernel_task_user_tgid(const struct kernel_task *, kernel_pid_t *);

enum kernel_task_status kernel_task_get_rlimit(
    const struct kernel_task *task, uint32_t resource,
    struct kernel_rlimit64 *limit);
int kernel_task_prlimit(struct kernel_task *,uint32_t,
    const struct kernel_rlimit64 *replacement,struct kernel_rlimit64 *before,int can_raise);

/* Current user task's stack soft limit; default capacity for kernel setup. */
uint64_t kernel_task_current_stack_limit(void);
/* Snapshot at the original user request; internal kernel I/O has no file limit. */
uint64_t kernel_task_current_fsize_limit(void);
enum kernel_task_status kernel_task_memory_limits(
    const struct kernel_task *, struct kernel_memory_limits *);
uint64_t kernel_task_current_memlock_limit(void);
void kernel_task_current_memory_limits(struct kernel_memory_limits *);

enum kernel_task_status kernel_task_ppid(
    const struct kernel_task *task,
    kernel_pid_t *ppid);

#define KERNEL_DEFAULT_TIMER_SLACK_NS UINT64_C(50000)
/* Policy changes and explicit writes serialize in the scheduler wait domain. */
uint64_t kernel_task_timerslack_get(const struct kernel_task *);
void kernel_task_timerslack_set(struct kernel_task *, uint64_t nanoseconds);
void kernel_task_timerslack_set_locked(struct kernel_task *, uint64_t nanoseconds);

/* The returned MM is borrowed for the duration of the current task call. */
enum kernel_task_status kernel_task_mm_borrow(
    const struct kernel_task *task,
    const struct kernel_mm **mm);

/* The current task may mutate its MM through the returned borrowed handle. */
enum kernel_task_status kernel_task_mm_borrow_mutable(
    struct kernel_task *task,
    struct kernel_mm **mm);

/* Borrow a file table and sample the descriptor allocation limit. */
enum kernel_task_status kernel_task_files_borrow(
    struct kernel_task *task,
    struct kernel_files **files);
/* Borrow a file table without preparing to install a descriptor. */
enum kernel_task_status kernel_task_existing_files_borrow(
    struct kernel_task *task,
    struct kernel_files **files);
/* Borrow the table and address space for I/O on installed descriptors. */
enum kernel_task_status kernel_task_file_io_borrow(
    struct kernel_task *,struct kernel_files **,struct kernel_mm **);
/* Borrow the current user task's three pathname resources together. */
enum kernel_task_status kernel_task_file_path_borrow(struct kernel_task *,
    struct kernel_files **,const struct kernel_fs_context **,struct kernel_mm **,
    bool allocates_fd);
int64_t kernel_task_close_range(struct kernel_task *, uint32_t first,
    uint32_t last, uint32_t flags);


enum kernel_task_status kernel_task_fs_context_borrow(
    const struct kernel_task *task,
    const struct kernel_fs_context **fs);
struct kernel_namespace;
struct kernel_namespace *kernel_task_uts_namespace(void);
int kernel_task_unshare_namespaces(struct kernel_task *,uint64_t flags);
int kernel_task_setns(struct kernel_task *,int32_t fd,uint32_t type);

/*
 * CPU accounting in scheduler ticks: own user/kernel time plus the rolled
 * up time of reaped children.
 */
void kernel_task_cpu_ticks(const struct kernel_task *task,
                           uint64_t *user_ticks,
                           uint64_t *kernel_ticks,
                           uint64_t *child_user_ticks,
                           uint64_t *child_kernel_ticks);

int kernel_task_set_parent_death_signal(struct kernel_task *, uint64_t);
uint32_t kernel_task_get_parent_death_signal(struct kernel_task *);
void kernel_task_set_subreaper(struct kernel_task *, int);
uint32_t kernel_task_get_subreaper(struct kernel_task *);

/* Linux process-group/session operations; all identity changes are atomic. */
int64_t kernel_task_setpgid(struct kernel_task *task, kernel_pid_t pid, kernel_pid_t pgid);
int64_t kernel_task_getpgid(struct kernel_task *task, kernel_pid_t pid);
int64_t kernel_task_getsid(struct kernel_task *task, kernel_pid_t pid);
int64_t kernel_task_setsid(struct kernel_task *task);

#endif
