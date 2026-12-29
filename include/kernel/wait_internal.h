#ifndef BOAROS_KERNEL_WAIT_INTERNAL_H
#define BOAROS_KERNEL_WAIT_INTERNAL_H
#include <kernel/scheduler.h>
#include <kernel/time.h>
#include <kernel/raw_lock.h>

enum kernel_wait_phase { KERNEL_WAIT_FINISHED, KERNEL_WAIT_PREPARED,
    KERNEL_WAIT_COMMITTED, KERNEL_WAIT_NOTIFIED };
enum kernel_scheduler_status kernel_wait_sleep_clock(uint64_t ns, uint64_t slack,
    enum kernel_wait_wake_reason *reason,
    enum kernel_time_status (*convert)(uint64_t, uint64_t *));
enum kernel_scheduler_status kernel_wait_prepare_clock(struct kernel_wait_queue *,
    uint64_t, int, struct kernel_wait_token *,
    enum kernel_time_status (*convert)(uint64_t, uint64_t *));
/* The request owner retains its node list through finish. Each event queue
 * protects links/cursors; the execution owner protects READY and stack handoff. */
struct kernel_wait_record {
#if BOAROS_MAX_CPUS > 1
    /* Publish the generation, completion state and lock requirements together. */
    uint64_t state;
#else
    uint64_t generation;
#endif
    uint64_t deadline;
    /* Preserve the original clock-domain timestamp through prepare/commit
     * and clock adjustments. Raw scheduler deadlines have no converter. */
    uint64_t clock_deadline;
    /* Nonzero only for a sleep with a permitted wake interval. The
     * deadline tree is ordered by the latest requested expiration. */
    uint64_t sleep_earliest_ns;
    enum kernel_time_status (*convert_deadline)(uint64_t, uint64_t *);
    struct kernel_wait_node *nodes;
#if BOAROS_MAX_CPUS == 1
    uint32_t phase, reason, interruptible;
#else
    uint32_t interruptible;
#endif
#if BOAROS_USER_SMP
    _Atomic uint32_t on_cpu;
#else
    uint32_t on_cpu;
#endif
    uint16_t ready_pending, ready_flags;
    uint32_t borrows;
};
static inline uint32_t kernel_wait_record_borrows(const struct kernel_wait_record *record)
{
#if BOAROS_MAX_CPUS > 1
    return __atomic_load_n(&record->borrows,__ATOMIC_ACQUIRE);
#else
    return record->borrows;
#endif
}
#if BOAROS_MAX_CPUS > 1
#define KERNEL_WAIT_STATE_TIMED (UINT64_C(1) << 6)
#define KERNEL_WAIT_GENERATION_SHIFT 7
#define KERNEL_WAIT_GENERATION_MAX (UINT64_MAX >> KERNEL_WAIT_GENERATION_SHIFT)
static inline uint64_t kernel_wait_state_generation(uint64_t state)
{ return state >> KERNEL_WAIT_GENERATION_SHIFT; }
static inline uint64_t kernel_wait_state(uint64_t generation, unsigned phase, unsigned reason)
{ return (generation << KERNEL_WAIT_GENERATION_SHIFT) | ((uint64_t)reason << 2) | phase; }
static inline uint64_t kernel_wait_state_mode(const struct kernel_wait_record *record)
{
    return ((uint64_t)record->interruptible << 4) |
        (record->deadline ? KERNEL_WAIT_STATE_TIMED : 0);
}
static inline uint64_t kernel_wait_record_load(const struct kernel_wait_record *record)
{ return __atomic_load_n(&record->state, __ATOMIC_ACQUIRE); }
static inline uint64_t kernel_wait_record_generation(const struct kernel_wait_record *record)
{ return kernel_wait_state_generation(kernel_wait_record_load(record)); }
static inline unsigned kernel_wait_record_phase(const struct kernel_wait_record *record)
{ return (unsigned)(kernel_wait_record_load(record) & 3U); }
static inline unsigned kernel_wait_record_reason(const struct kernel_wait_record *record)
{ return (unsigned)((kernel_wait_record_load(record) >> 2) & 3U); }
static inline void kernel_wait_record_store(struct kernel_wait_record *record,
    uint64_t generation, unsigned phase, unsigned reason)
{ __atomic_store_n(&record->state, kernel_wait_state(generation,phase,reason) |
        kernel_wait_state_mode(record), __ATOMIC_RELEASE); }
static inline void kernel_wait_record_transition(struct kernel_wait_record *record,
    uint64_t generation, unsigned phase, unsigned reason)
{ kernel_wait_record_store(record,generation,phase,reason); }
/* The owner publishes COMMITTED under the protection that guards BLOCKED.
 * A PREPARED notifier can win independently of either scheduling lock. */
static inline int kernel_wait_try_commit(struct kernel_wait_record *record,uint64_t generation)
{
    uint64_t expected=kernel_wait_state(generation,KERNEL_WAIT_PREPARED,KERNEL_WAIT_WOKEN) |
        kernel_wait_state_mode(record);
    uint64_t committed=(expected&~UINT64_C(3))|KERNEL_WAIT_COMMITTED;
    if (__atomic_compare_exchange_n(&record->state,&expected,committed,0,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    if (kernel_wait_state_generation(expected)!=generation || (expected&3U)!=KERNEL_WAIT_NOTIFIED) __builtin_trap();
    return 0;
}

#else
#define KERNEL_WAIT_GENERATION_MAX UINT64_MAX
static inline uint64_t kernel_wait_record_generation(const struct kernel_wait_record *record)
{ return record->generation; }
static inline unsigned kernel_wait_record_phase(const struct kernel_wait_record *record)
{ return record->phase; }
static inline unsigned kernel_wait_record_reason(const struct kernel_wait_record *record)
{ return record->reason; }
static inline void kernel_wait_record_store(struct kernel_wait_record *record,
    uint64_t generation, unsigned phase, unsigned reason)
{ record->generation=generation; record->phase=phase; record->reason=reason; }
static inline void kernel_wait_record_transition(struct kernel_wait_record *record,
    uint64_t generation, unsigned phase, unsigned reason)
{ (void)generation; record->reason=reason; record->phase=phase; }
#endif
static inline int kernel_wait_record_interruptible(const struct kernel_wait_record *record)
{
#if BOAROS_MAX_CPUS > 1
    unsigned mode = (unsigned)(kernel_wait_record_load(record) >> 4) & 3U;
#else
    unsigned mode = record->interruptible;
#endif
    return mode == KERNEL_WAIT_INTERRUPTIBLE || mode == KERNEL_WAIT_KILLABLE;
}
static inline int kernel_wait_record_io_blocked(const struct kernel_wait_record *record)
{
#if BOAROS_MAX_CPUS > 1
    uint64_t state = kernel_wait_record_load(record);
    return (state & 3U) == KERNEL_WAIT_COMMITTED &&
        ((state >> 4) & 3U) == KERNEL_WAIT_BLOCK_IO;
#else
    return record->phase == KERNEL_WAIT_COMMITTED && record->interruptible == KERNEL_WAIT_BLOCK_IO;
#endif
}
static inline uint64_t kernel_wait_signal_generation(const struct kernel_wait_record *record,
    int terminating)
{
#if BOAROS_MAX_CPUS > 1
    uint64_t state=kernel_wait_record_load(record);
    unsigned phase=(unsigned)(state&3U);
    unsigned mode = (unsigned)(state >> 4) & 3U;
    return (mode==KERNEL_WAIT_INTERRUPTIBLE || (mode==KERNEL_WAIT_KILLABLE && terminating)) &&
        (phase==KERNEL_WAIT_PREPARED || phase==KERNEL_WAIT_COMMITTED)
        ? kernel_wait_state_generation(state) : 0;
#else
    return (record->interruptible==KERNEL_WAIT_INTERRUPTIBLE ||
        (record->interruptible==KERNEL_WAIT_KILLABLE && terminating)) &&
        (record->phase==KERNEL_WAIT_PREPARED || record->phase==KERNEL_WAIT_COMMITTED)
        ? record->generation : 0;
#endif
}
extern struct kernel_raw_lock kernel_wait_domain;
/* 阻塞提交清除上次的轮转及唤醒交接提示。 */
enum { SCHED_READY_HEAD = 1, SCHED_READY_LOCAL = 2, SCHED_READY_HANDOFF = 4,
       SCHED_READY_TRACE_WAKEUP = 8, SCHED_READY_READ = 16 };
void kernel_wait_domain_init(void);
void kernel_wait_record_init(struct kernel_wait_record *);
/* Node operations require their queue lock. Release that lock before notifying
 * a task; completion and switch_finish need the actual execution protection. */
enum kernel_scheduler_status kernel_wait_node_bind_locked(struct kernel_wait_queue *,struct kernel_wait_node *,const struct kernel_wait_token *);
/* Register an untimed wait on a caller-owned node under its queue lock. */
enum kernel_scheduler_status kernel_wait_prepare_node_locked(struct kernel_wait_queue *,
    struct kernel_wait_node *, int interruptible, struct kernel_wait_token *);
/* A keyed notification consisting entirely of consume_mask events admits
 * one such task. Observers and unkeyed state changes retain broadcast. */
enum kernel_scheduler_status kernel_wait_prepare_consumer(struct kernel_wait_queue *,
    uint64_t monotonic_ns, uint32_t mask, uint32_t consume_mask, struct kernel_wait_token *);
int kernel_wait_notify_locked(const struct kernel_wait_token *, uint32_t);
#if BOAROS_USER_SMP
void kernel_wait_interrupt_locked(struct kernel_task *);
/* 1: target queue protected, 0: obsolete, -1: common placement needed.
 * For device completions the optional guard pins a lower-numbered idle
 * waker before the source. Fixed I/O deadlines belong to the source. */
int kernel_wait_backend_lock_local(const struct kernel_wait_token *,struct kernel_raw_guard *,int domain,
    struct kernel_raw_guard *waker);
#endif
void kernel_wait_node_add_locked(struct kernel_wait_queue *, struct kernel_wait_node *);
void kernel_wait_node_remove_locked(struct kernel_wait_node *);
void kernel_wait_switch_finish_locked(struct kernel_task *);
struct kernel_wait_cursor {
    struct kernel_wait_queue *queue;
    struct kernel_wait_node *node;
    uint64_t sequence;
    uint64_t event;
    struct kernel_task *recipient;
};
enum kernel_wait_delivery {
    KERNEL_WAIT_DELIVERY_CURSOR,
    KERNEL_WAIT_DELIVERY_DIRECT,
    KERNEL_WAIT_DELIVERY_HANDOFF,
    KERNEL_WAIT_DELIVERY_READ,
    KERNEL_WAIT_DELIVERY_CONSUMER,
};
struct kernel_wait_notification {
    struct kernel_wait_queue *queue;
    union {
        struct kernel_wait_cursor cursor;
        struct kernel_wait_token token;
    };
    enum kernel_wait_delivery direct;
};
/* For queues whose task nodes stay registered until their owner finishes.
 * Capture under the producer's condition lock, deliver after unlocking. */
int kernel_wait_notification_prepare(struct kernel_wait_queue *, struct kernel_wait_notification *,
    uint64_t event);
void kernel_wait_notification_wake(struct kernel_wait_notification *);
int kernel_wait_cursor_prepare_event(struct kernel_wait_queue *,struct kernel_wait_cursor *,uint64_t,struct kernel_task *);
void kernel_wait_cursor_wake(struct kernel_wait_cursor *, int);
/* Notify observers plus one live task on its default wait node. */
int kernel_wait_cursor_wake_one_owner(struct kernel_wait_cursor *);
/* Caller keeps the queue alive and holds the condition lock. Waiters register
 * under that lock, or recheck the condition under it after binding. */
int kernel_wait_cursor_prepare(struct kernel_wait_queue *, struct kernel_wait_cursor *);
void kernel_wait_cursor_begin(struct kernel_wait_queue *, struct kernel_wait_cursor *);
void kernel_wait_cursor_advance(struct kernel_wait_cursor *);
void kernel_wait_cursor_end(struct kernel_wait_cursor *);
void kernel_wait_task_pin(struct kernel_task *);
void kernel_wait_task_unpin(struct kernel_task *);
/* Both queues held in address order; node borrows ended, task borrow protects move. */
enum kernel_scheduler_status kernel_wait_node_move_locked(struct kernel_wait_node *, struct kernel_wait_queue *);

/* 构建期绑定：真实任务、期限索引和切换在 wait.c；宿主仅替换机器边界。 */
struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *);
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *);
struct kernel_task *kernel_wait_current_task(void);
int kernel_wait_backend_initialized(void);
int kernel_wait_backend_signal(struct kernel_task *);
uint64_t kernel_wait_backend_time(void);
void kernel_wait_backend_commit(struct kernel_task *, uint64_t, int);
#if BOAROS_USER_SMP
/* A handled request either resumed on its own stack or received an early
 * notification. False leaves PREPARED for the normal scheduler domain. */
int kernel_wait_backend_park_local(const struct kernel_wait_token *,
    enum kernel_scheduler_status *);
#endif
void kernel_wait_backend_notify(struct kernel_task *, uint32_t);
void kernel_wait_backend_ready(struct kernel_task *);
/* Success resumes this owner with a stable NOTIFIED result until finish. */
enum kernel_scheduler_status kernel_wait_backend_switch(struct kernel_task *);
#if BOAROS_MAX_CPUS > 1
/* SMP consumes the commit guard before the physical stack switch. */
struct kernel_raw_guard;
enum kernel_scheduler_status kernel_wait_backend_switch_locked(struct kernel_task *, struct kernel_raw_guard *);
#endif
void kernel_wait_backend_quiesce(void);
#endif
