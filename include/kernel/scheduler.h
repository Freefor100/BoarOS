#ifndef BOAROS_KERNEL_SCHEDULER_H
#define BOAROS_KERNEL_SCHEDULER_H

#include <kernel/mm.h>
#include <kernel/physical_page.h>
#include <kernel/pid.h>

#include <stdint.h>
#include <kernel/cpu_config.h>
#include <kernel/raw_lock.h>

struct kernel_files;
struct kernel_fs_context;
struct kernel_task;
struct kernel_cpu;

enum kernel_scheduler_status {
    KERNEL_SCHEDULER_STATUS_OK = 0,
    KERNEL_SCHEDULER_STATUS_EMPTY,
    KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT,
    KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED,
    KERNEL_SCHEDULER_STATUS_ALREADY_INITIALIZED,
    KERNEL_SCHEDULER_STATUS_NO_MEMORY,
    KERNEL_SCHEDULER_STATUS_PAGE_ACCESS,
    KERNEL_SCHEDULER_STATUS_INVALID_STATE,
    KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT,
    KERNEL_SCHEDULER_STATUS_STACK_CORRUPT,
    KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE,
    KERNEL_SCHEDULER_STATUS_RESOURCE_CLEANUP,
    KERNEL_SCHEDULER_STATUS_BUSY,
};

enum kernel_thread_kind {
    KERNEL_THREAD_KIND_KERNEL = 0,
    KERNEL_THREAD_KIND_USER,
};

enum kernel_thread_exit_reason {
    KERNEL_THREAD_EXIT_RETURNED = 0,
    KERNEL_THREAD_EXIT_SYSCALL,
    KERNEL_THREAD_EXIT_USER_FAULT,
    KERNEL_THREAD_EXIT_RESOURCE,
    KERNEL_THREAD_EXIT_SIGNAL,
};

enum kernel_thread_resource {
    KERNEL_THREAD_RESOURCE_NO_MEMORY = 1,
};

struct kernel_thread_completion {
    enum kernel_thread_kind kind;
    enum kernel_thread_exit_reason reason;
    kernel_pid_t tid;
    kernel_pid_t tgid;
    uint64_t status;
    uint64_t detail;
};

/* Measurements are accumulated only when a non-running stack is released.
 * No scan or allocation occurs on the tick/context-switch hot path. */
struct kernel_stack_statistics {
    uint64_t stacks_released;
    uint64_t minimum_free_bytes;
    uint64_t maximum_used_bytes;
};
void kernel_scheduler_stack_statistics(struct kernel_stack_statistics *statistics);
/* One registered kernel task owns potentially sleeping exit cleanup. */
void kernel_scheduler_notify_cleanup(void);
void kernel_scheduler_register_cleanup(void);
void kernel_scheduler_wait_cleanup(uint64_t retry_deadline);
int kernel_scheduler_can_sleep(void);

enum kernel_scheduler_status kernel_scheduler_init(
    struct physical_page_allocator *allocator,
    uintptr_t idle_stack_low,
    uintptr_t idle_stack_high);

enum kernel_scheduler_status kernel_thread_create(
    void (*entry)(void *),
    void *argument);

/*
 * Success consumes mm and, when non-null, the files/fs pair.  Failure
 * leaves every caller-owned resource unchanged.
 */
enum kernel_scheduler_status kernel_user_thread_create(
    struct kernel_mm *mm,
    struct kernel_files *files,
    struct kernel_fs_context *fs,
    uintptr_t entry,
    uintptr_t stack_pointer,
    uintptr_t thread_pointer);

void kernel_scheduler_rt_bandwidth_get(int64_t *period_us, int64_t *runtime_us);
int kernel_scheduler_rt_bandwidth_set(int runtime_field, int64_t value);

void kernel_scheduler_system_statistics(uint64_t loads[3], uint16_t *tasks);

enum kernel_scheduler_status kernel_scheduler_on_tick(
    uint64_t elapsed_ticks);
/* CPU0处理远端新增期限时，只重装本地硬件事件。 */
void kernel_scheduler_deadline_changed(void);

/* Commits the image prepared by the current user task's exec transaction. */
enum kernel_scheduler_status kernel_scheduler_exec_commit(void);
void kernel_user_group_exit(enum kernel_thread_exit_reason reason,
                            uint64_t status, uint64_t detail)
    __attribute__((noreturn));

/*
 * Linux riscv64 asm-generic rusage layout (144 bytes): only ru_utime and
 * ru_stime carry real values; the remaining fields are zero until the
 * kernel tracks those resources.
 */
struct kernel_linux_rusage {
    struct {
        int64_t tv_sec;
        int64_t tv_usec;
    } ru_utime;
    struct {
        int64_t tv_sec;
        int64_t tv_usec;
    } ru_stime;
    int64_t ru_maxrss;
    int64_t ru_ixrss;
    int64_t ru_idrss;
    int64_t ru_isrss;
    int64_t ru_minflt;
    int64_t ru_majflt;
    int64_t ru_nswap;
    int64_t ru_inblock;
    int64_t ru_oublock;
    int64_t ru_msgsnd;
    int64_t ru_msgrcv;
    int64_t ru_nsignals;
    int64_t ru_nvcsw;
    int64_t ru_nivcsw;
};

enum kernel_scheduler_status kernel_scheduler_wait4_current(
    int64_t pid,
    uint64_t status_address,
    uint32_t options,
    uint64_t rusage_address,
    int64_t *linux_result);

enum kernel_scheduler_status kernel_scheduler_waitid_current(
    int32_t which,
    int64_t upid,
    uint64_t infop_address,
    uint32_t options,
    uint64_t rusage_address,
    int64_t *linux_result);

enum kernel_wait_wake_reason {
    KERNEL_WAIT_WOKEN = 0,
    KERNEL_WAIT_TIMEOUT = 1,
    KERNEL_WAIT_SIGNALLED = 2,
    KERNEL_WAIT_POLL_FREE = 3, /* Internal callback: detach a retiring source. */
};

enum kernel_wait_signal_mode {
    KERNEL_WAIT_UNINTERRUPTIBLE = 0,
    KERNEL_WAIT_INTERRUPTIBLE = 1,
    KERNEL_WAIT_KILLABLE = 2,
    /* An uninterruptible wait for block-device completion or queue progress. */
    KERNEL_WAIT_BLOCK_IO = 3,
};

#define KERNEL_WAIT_QUEUE_INITIALIZED UINT32_C(0x57414954)

struct kernel_wait_node;
/* 通知方须在使用期间保有稳定的 token 和任务存储：对象锁或实际借用
 * 覆盖共享请求；跨保护使用的通知方持有不可变副本。 */
struct kernel_wait_token {
    struct kernel_task *task;
    uint64_t generation;
};

typedef void (*kernel_wait_callback_fn)(struct kernel_wait_node *node,
                                        uint32_t reason, uint64_t event);

/* 一个node最多登记一条queue；token绑定节点必须保持至wait_finish。
 * 队列借用不取得业务对象引用。回调在调度raw锁外同步执行，禁止抢占/阻塞；
 * 非阻塞remove只摘队，释放callback/context前须remove_sync收完在途借用。 */
struct kernel_wait_node {
    struct kernel_task *task;
    kernel_wait_callback_fn callback;
    union {
        void *context;
        /* Only for a task's default readiness registration. */
        uint32_t consume_mask;
    };
    struct kernel_wait_queue *queue;
    struct kernel_wait_node *previous;
    struct kernel_wait_node *next;
    struct kernel_wait_node *retired_next;
    union {
        struct kernel_wait_node *token_next;
        /* Callback-only nodes never join a task's token list. This optional
         * hook returns the claims made on this wake, not on the queue.
         * POLLFREE always goes to the ordinary callback. */
        unsigned (*exclusive)(struct kernel_wait_node *, uint64_t event,
                              unsigned claimed);
    };
    struct kernel_wait_queue *borrow_owner;
    uint64_t generation, sequence;
    uint32_t references;
    /* Poll event bits, or zero to accept all events. Changes to a linked
     * callback's interest must use an atomic store. */
    uint32_t readiness_mask;
    /* Optional source interest, protected by its queue. The registration
     * owner keeps this mask storage alive through all cursor borrows. */
    const uint64_t *event_mask;
};

/* 单CPU业务条件仍由调用者的IRQ纪律保护；短调度锁仅保护登记/通知。
 * close停止新登记，destroy在注册/游标/回调借用未归零时返回BUSY并保留owner。 */
struct kernel_wait_queue {
    uint32_t initialized;
    /* Nonzero only for a known singleton with immutable poll interest. */
    uint32_t single_poll_interest;
    struct kernel_wait_node *head;
    struct kernel_wait_node *tail;
    uint64_t sequence;
    uint32_t closed;
    /* 队列保护内修改并release发布；空通知可直接跳过。 */
    uint32_t registrations;
    uint32_t borrows;
    struct kernel_raw_lock lock;
};
#define KERNEL_WAIT_QUEUE_STATIC_INITIALIZER { .initialized=KERNEL_WAIT_QUEUE_INITIALIZED, \
    .lock={.rank=KERNEL_RAW_RANK_WAIT_QUEUE,.initialized=KERNEL_RAW_INITIALIZED} }

static inline uint32_t kernel_wait_node_references(const struct kernel_wait_node *node)
{
#if BOAROS_MAX_CPUS > 1
    return __atomic_load_n(&node->references,__ATOMIC_ACQUIRE);
#else
    return node->references;
#endif
}
static inline uint32_t kernel_wait_queue_registrations(const struct kernel_wait_queue *queue)
{ return __atomic_load_n(&queue->registrations,__ATOMIC_ACQUIRE); }

void kernel_wait_node_init(struct kernel_wait_node *node,
                           struct kernel_task *task);
void kernel_wait_node_init_callback(struct kernel_wait_node *node,
                                    kernel_wait_callback_fn callback,
                                    void *context);
void kernel_wait_queue_init(struct kernel_wait_queue *queue);
/* 同一轮嵌套唤醒共享序号；仅在通知回调内非零，用于合并对象的向上传播。 */
uint64_t kernel_wait_notification_sequence(void);
void kernel_wait_queue_add(struct kernel_wait_queue *queue,
                           struct kernel_wait_node *node);
void kernel_wait_queue_remove(struct kernel_wait_node *node);
enum kernel_scheduler_status kernel_wait_node_bind(struct kernel_wait_queue *,
    struct kernel_wait_node *, const struct kernel_wait_token *);
enum kernel_scheduler_status kernel_wait_node_remove_sync(struct kernel_wait_node *);
enum kernel_scheduler_status kernel_wait_queue_close(struct kernel_wait_queue *);
void kernel_wait_queue_pollfree(struct kernel_wait_queue *);
enum kernel_scheduler_status kernel_wait_queue_destroy(struct kernel_wait_queue *);
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *,
    uint64_t deadline, int interruptible, struct kernel_wait_token *);
enum kernel_scheduler_status kernel_wait_prepare_realtime(struct kernel_wait_queue *,
    uint64_t nanoseconds, int interruptible, struct kernel_wait_token *);
enum kernel_scheduler_status kernel_wait_prepare_monotonic(struct kernel_wait_queue *,
    uint64_t nanoseconds, int interruptible, struct kernel_wait_token *);
/* Register the task's default node for one readiness source. The deadline
 * is absolute monotonic nanoseconds, or zero for an unbounded wait. */
enum kernel_scheduler_status kernel_wait_prepare_poll(struct kernel_wait_queue *,
    uint64_t deadline, uint32_t mask, struct kernel_wait_token *);
int kernel_scheduler_set_realtime(uint64_t nanoseconds);
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *,
    enum kernel_wait_wake_reason *);
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *);
enum kernel_scheduler_status kernel_wait_park_and_finish(struct kernel_wait_token *,
    enum kernel_wait_wake_reason *);
enum kernel_scheduler_status kernel_wait_notify(const struct kernel_wait_token *,
    enum kernel_wait_wake_reason);
void kernel_scheduler_switch_finish(void);
/* 已持单CPU IRQ保护的业务调用边界：登记后只复查非阻塞的业务条件。
 * 需要释放对象raw的调用方使用显式prepare/park/finish，不能把锁放进表达式。 */
#define KERNEL_WAIT_RECHECK(queue_, deadline_, interruptible_, reason_, must_wait_) \
    ({ struct kernel_wait_token wait_recheck_token_; \
       enum kernel_wait_wake_reason *wait_recheck_reason_ = (reason_); \
       enum kernel_scheduler_status wait_recheck_status_ = wait_recheck_reason_ ? \
           kernel_wait_prepare((queue_), (deadline_), (interruptible_), &wait_recheck_token_) : \
           KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT; \
       if (wait_recheck_status_ == KERNEL_SCHEDULER_STATUS_OK) { \
           *wait_recheck_reason_ = KERNEL_WAIT_WOKEN; \
           if (must_wait_) wait_recheck_status_ = kernel_wait_park(&wait_recheck_token_, wait_recheck_reason_); \
           if (kernel_wait_finish(&wait_recheck_token_) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap(); \
       } \
       wait_recheck_status_; })

/* Wakes the longest-blocked waiter.  Requires interrupts disabled. */
enum kernel_scheduler_status kernel_wait_queue_wake_one(
    struct kernel_wait_queue *queue);
enum kernel_scheduler_status kernel_wait_queue_wake_all(
    struct kernel_wait_queue *queue);
#if BOAROS_USER_SMP
/* Wake all as usual. A single remote reader may establish reply timing. */
enum kernel_scheduler_status kernel_wait_queue_wake_readers(
    struct kernel_wait_queue *queue);
#endif

/*
 * Sleeps until woken through `queue` (NULL = pure timeout sleep) or until
 * `deadline` time-counter ticks elapse (0 = no deadline).  Requires
 * interrupts disabled; the caller must recheck its condition on return.
 * 兼容包装为prepare→park→finish。持对象raw保护时须显式prepare并复查条件，
 * 释放raw后才能park；登记后的提前wake保留通知，不会再次提交阻塞。
 */
enum kernel_scheduler_status kernel_scheduler_block_current(
    struct kernel_wait_queue *queue,
    uint64_t deadline,
    int interruptible,
    enum kernel_wait_wake_reason *wake_reason);

/* Wakes an interruptible waiter so a pending signal can be delivered. */
enum kernel_scheduler_status kernel_scheduler_wake_signal(
    struct kernel_task *task);

/*
 * Timer-interrupt path: wakes every blocked task whose deadline has
 * passed.  Requires interrupts disabled; `now` is the time-counter value.
 */
enum kernel_scheduler_status kernel_scheduler_expire_deadlines(uint64_t now);

/* Requeues the current task behind any ready task and switches away. */
/* The caller owns the handle until join has reclaimed the stopped stack. */
struct kernel_thread_join {
    struct kernel_task *task;
    struct kernel_wait_queue waiters;
};
enum kernel_scheduler_status kernel_thread_create_joinable(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join);
#if BOAROS_MAX_CPUS > 1
/* CPU0 owns creation and join; a regular worker runs on the selected CPU. */
enum kernel_scheduler_status kernel_thread_create_joinable_worker(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join, unsigned cpu);
/* CPU0创建并持有join；仅显式受控任务可改变mask，且必须已阻塞/off_cpu。 */
enum kernel_scheduler_status kernel_thread_create_joinable_mask(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join, uint32_t mask);
/* CPU0创建，成功转移已开放匿名/tmpfs/受控磁盘映射域的MM引用；失败保留原句柄。
 * 受控任务只使用绑定记录；MM与任务栈最终由CPU0可信栈回收。 */
enum kernel_scheduler_status kernel_thread_create_joinable_mm(
    void (*entry)(void *), void *, struct kernel_thread_join *, uint32_t, struct kernel_mm *);
/* CPU0私有准备MM/files各一份引用；成功移入任务，失败完整归还。
 * caller保留原句柄，任务只使用已校验的同域匿名pipe表。 */
enum kernel_scheduler_status kernel_thread_create_joinable_files(
    void (*entry)(void *), void *, struct kernel_thread_join *, uint32_t,
    const struct kernel_mm *, const struct kernel_files *);
enum kernel_scheduler_status kernel_thread_set_cpu_mask(struct kernel_thread_join *, uint32_t);
int kernel_scheduler_core_quiescent(struct kernel_cpu *);
#endif
void kernel_thread_join(struct kernel_thread_join *join);
void kernel_thread_interrupt_joinable_wait(struct kernel_thread_join *join);

enum kernel_scheduler_status kernel_scheduler_yield_current(void);

/*
 * Timer-interrupt path: credits `elapsed_ticks` to the interrupted task
 * as user or kernel time.  The idle task is never charged.  Call with
 * interrupts disabled before any switch decisions.
 */
void kernel_scheduler_charge_ticks(uint64_t elapsed_ticks, int from_user);
/* Tick-accounted time spent in the single-hart idle task. */
uint64_t kernel_scheduler_idle_ticks(void);
/* IRQ return may leave idle without waiting for a timer tick. */
void kernel_scheduler_prepare_idle_return(void);
/* 实际调用任务迁到CPU0；只允许无业务锁/pin的用户陷入或恢复边界。
 * 同一内核栈保留调用现场，switch_finish后才可在另一CPU继续执行。 */
void kernel_scheduler_enter_user_service(void);
void kernel_scheduler_leave_user_service(void);
int kernel_scheduler_user_service_active(void);
int kernel_scheduler_user_return_pending(void);
int kernel_scheduler_take_signal_work(void);
/* 实际业务入口持有最外层服务范围；嵌套调用借用当前执行资格。 */
struct kernel_service_scope { unsigned entered; };
#if BOAROS_USER_SMP
/* IRQ内只在当前CPU0取得资格；不迁移、不等待，可覆盖已持用户pin的本地协议。 */
int kernel_service_scope_try_local(struct kernel_service_scope *);
void kernel_service_scope_begin(struct kernel_service_scope *);
void kernel_service_scope_end(struct kernel_service_scope *);
void kernel_scheduler_ack_user_service(void);
#define KERNEL_SERVICE_SCOPE_IF(name, condition) \
    struct kernel_service_scope name __attribute__((cleanup(kernel_service_scope_end))) = {0}; \
    if (condition) kernel_service_scope_begin(&(name))
#else
static inline int kernel_service_scope_try_local(struct kernel_service_scope *scope) { (void)scope; return 1; }
static inline void kernel_service_scope_begin(struct kernel_service_scope *scope) { (void)scope; }
static inline void kernel_service_scope_end(struct kernel_service_scope *scope) { (void)scope; }
/* Execution-domain predicates have no work when user service migration is
 * absent. Keep type checking without calling out-of-line backend queries. */
#define KERNEL_SERVICE_SCOPE_IF(name, condition) \
    struct kernel_service_scope name __attribute__((cleanup(kernel_service_scope_end))) = {0}; \
    (void)sizeof(!!(condition))
#endif
#define KERNEL_SERVICE_SCOPE(name) KERNEL_SERVICE_SCOPE_IF(name, 1)

/* Resolves a hardware fault in the running user task's active MM. */
enum kernel_mm_status kernel_scheduler_resolve_current_user_fault(
    uint64_t virtual_address,
    uint32_t access);

enum kernel_scheduler_status kernel_scheduler_reap_one(
    struct kernel_thread_completion *completion);

/* O(1) immediately executable cleanup predicate, with interrupts disabled.
 * Outstanding lookup/event/execution owners are pending, not runnable work;
 * the worker parks until their release notification. reap_one may return BUSY. */
int kernel_scheduler_reap_pending(void);

/* PID 1 shutdown, with interrupts disabled: terminate remaining user groups
 * through normal exit cleanup, leaving kernel I/O workers running.
 * Returns nonzero until their task/owner records have all been reaped. */
int kernel_scheduler_stop_users(void);
unsigned kernel_stack_cache_reclaim(struct physical_page_allocator *);

void kernel_thread_exit(void) __attribute__((noreturn));

void kernel_user_thread_exit(
    enum kernel_thread_exit_reason reason,
    uint64_t status,
    uint64_t detail) __attribute__((noreturn));


#endif
