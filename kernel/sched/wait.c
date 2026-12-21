#include <kernel/bpf.h>
#include <kernel/time.h>
#include <kernel/timex.h>
#include <kernel/errno.h>
#include <kernel/posix_timer.h>
#include <arch/context.h>
#include <arch/timer.h>
#include <kernel/scheduler.h>
#include <kernel/event_fd.h>
#if BOAROS_MAX_CPUS > 1
#include <arch/smp.h>
#endif

#include "private.h"

/* 事件由等待队列通知，有期限的等待另由AVL索引到期任务。 */

/*
 * Tasks with a timeout enter an intrusive AVL keyed by (deadline, tid).
 * Insertion happens once per block, removal rides the single wake path
 * (scheduler_wake_task), and expiry pops only the earliest entries, so
 * tick cost tracks expirations instead of the blocked population.
 */

static int deadline_height(const struct kernel_task *task)
{
    return task ? task->deadline_height : 0;
}

static void deadline_update(struct kernel_task *task)
{
    int left = deadline_height(task->deadline_left);
    int right = deadline_height(task->deadline_right);
    task->deadline_height = (int8_t)(1 + (left > right ? left : right));
}

static struct kernel_task *deadline_rotate_left(struct kernel_task *root)
{
    struct kernel_task *next = root->deadline_right;
    root->deadline_right = next->deadline_left;
    next->deadline_left = root;
    deadline_update(root);
    deadline_update(next);
    return next;
}

static struct kernel_task *deadline_rotate_right(struct kernel_task *root)
{
    struct kernel_task *next = root->deadline_left;
    root->deadline_left = next->deadline_right;
    next->deadline_right = root;
    deadline_update(root);
    deadline_update(next);
    return next;
}

static struct kernel_task *deadline_balance(struct kernel_task *root)
{
    deadline_update(root);
    if (deadline_height(root->deadline_left) -
            deadline_height(root->deadline_right) > 1) {
        if (deadline_height(root->deadline_left->deadline_left) <
            deadline_height(root->deadline_left->deadline_right))
            root->deadline_left = deadline_rotate_left(root->deadline_left);
        return deadline_rotate_right(root);
    }
    if (deadline_height(root->deadline_right) -
            deadline_height(root->deadline_left) > 1) {
        if (deadline_height(root->deadline_right->deadline_right) <
            deadline_height(root->deadline_right->deadline_left))
            root->deadline_right = deadline_rotate_right(root->deadline_right);
        return deadline_rotate_left(root);
    }
    return root;
}

static int deadline_before(const struct kernel_task *a,
                           const struct kernel_task *b)
{
    return a->wait.deadline < b->wait.deadline ||
           (a->wait.deadline == b->wait.deadline &&
            (a->tid < b->tid || (a->tid == b->tid && (uintptr_t)a < (uintptr_t)b)));
}

static struct kernel_task *deadline_insert_node(struct kernel_task *root,
                                                struct kernel_task *task)
{
    if (root == 0) return task;
    if (deadline_before(task, root))
        root->deadline_left = deadline_insert_node(root->deadline_left, task);
    else
        root->deadline_right = deadline_insert_node(root->deadline_right, task);
    return deadline_balance(root);
}

static struct kernel_task *deadline_extract_min(struct kernel_task *root,
                                                struct kernel_task **minimum)
{
    if (root->deadline_left == 0) {
        *minimum = root;
        return root->deadline_right;
    }
    root->deadline_left = deadline_extract_min(root->deadline_left, minimum);
    return deadline_balance(root);
}

static struct kernel_task *deadline_remove_node(struct kernel_task *root,
                                                const struct kernel_task *task)
{
    if (root == 0) __builtin_trap();
    if (root != task) {
        if (deadline_before(task, root))
            root->deadline_left =
                deadline_remove_node(root->deadline_left, task);
        else
            root->deadline_right =
                deadline_remove_node(root->deadline_right, task);
        return deadline_balance(root);
    }
    if (root->deadline_left == 0) return root->deadline_right;
    if (root->deadline_right == 0) return root->deadline_left;
    struct kernel_task *next;
    struct kernel_task *right = deadline_extract_min(root->deadline_right, &next);
    next->deadline_left = root->deadline_left;
    next->deadline_right = right;
    return deadline_balance(next);
}

static struct kernel_task *first_waiter(unsigned cpu)
{
    struct kernel_task *task = scheduler.deadlines[cpu].root;
    while (task && task->deadline_left) task = task->deadline_left;
    return task;
}

/* The owner is fixed from insertion to removal, independent of which
 * CPU wakes the task. Zero denotes no index, owner IDs are stored plus one. */
static int insert_waiter(struct kernel_task *task, unsigned cpu)
{
    if (task == 0 || task->wait.deadline == 0U ||
        task->deadline_indexed) __builtin_trap();
    task->deadline_left = 0;
    task->deadline_right = 0;
    task->deadline_height = 1;
    task->deadline_indexed = cpu + 1U;
    struct kernel_task **root = &scheduler.deadlines[cpu].root;
    *root = deadline_insert_node(*root, task);
#if BOAROS_USER_SMP
    uint64_t *key = &scheduler.deadlines[cpu].first;
    if (!*key || task->wait.deadline < *key) {
        __atomic_store_n(key,task->wait.deadline,__ATOMIC_RELEASE);
        return 1;
    }
    return 0;
#elif BOAROS_MAX_CPUS > 1
    return deadline_index_first()==task;
#else
    return 0;
#endif
}

int deadline_index_insert(struct kernel_task *task)
{
    return insert_waiter(task,0);
}

void deadline_index_remove(struct kernel_task *task)
{
    if (task == 0 || !task->deadline_indexed) return;
    unsigned cpu = task->deadline_indexed - 1U;
    struct kernel_task **root = &scheduler.deadlines[cpu].root;
    *root = deadline_remove_node(*root, task);
#if BOAROS_USER_SMP
    uint64_t *key = &scheduler.deadlines[cpu].first;
    if (task->wait.deadline == *key) {
        struct kernel_task *first = first_waiter(cpu);
        __atomic_store_n(key,first ? first->wait.deadline : 0,__ATOMIC_RELEASE);
    }
#endif
    task->deadline_left = 0;
    task->deadline_right = 0;
    task->deadline_height = 0;
    task->deadline_indexed = 0U;
}

struct kernel_task *deadline_index_first(void)
{
    return first_waiter(0);
}

/* STOPPED tasks are indexed until SIGCONT/SIGKILL moves them to READY. */
void stopped_append_locked(struct kernel_task *thread)
{
#if BOAROS_USER_SMP
    scheduler_user_reservation_release_locked(thread);
#endif
    thread->stopped_previous = scheduler.stopped_tail;
    thread->next = 0;
    if (scheduler.stopped_tail == 0) {
        scheduler.stopped_head = thread;
    } else {
        scheduler.stopped_tail->next = thread;
    }
    scheduler.stopped_tail = thread;
}

void stopped_unlink_locked(struct kernel_task *thread)
{
    struct kernel_task *previous = thread->stopped_previous;
    if (previous) previous->next = thread->next;
    else {
        if (scheduler.stopped_head != thread) __builtin_trap();
        scheduler.stopped_head = thread->next;
    }
    if (thread->next) thread->next->stopped_previous = previous;
    else scheduler.stopped_tail = previous;
    thread->next = thread->stopped_previous = 0;
}
void stopped_append(struct kernel_task *thread)
{ KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); stopped_append_locked(thread); }
void stopped_unlink(struct kernel_task *thread)
{ KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); stopped_unlink_locked(thread); }


struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *task) { return &task->wait; }
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *task) { return &task->default_wait_node; }
struct kernel_task *kernel_wait_current_task(void)
{
    struct kernel_task *task = kernel_cpu_current()->current;
    return task && !task->idle ? task : 0;
}
int kernel_wait_backend_initialized(void) { return scheduler.initialized == KERNEL_SCHEDULER_INITIALIZED; }
int kernel_wait_backend_signal(struct kernel_task *task)
{
    if (!task->arch.user_mode) {
        const struct kernel_file_io_actor *actor=task->io_context.file_actor;
        return actor && __atomic_load_n(actor->stopping,__ATOMIC_ACQUIRE);
    }
    return __atomic_load_n(&task->terminate_requested,__ATOMIC_RELAXED) ||
        (task->wait.interruptible != KERNEL_WAIT_KILLABLE && kernel_signal_has_pending(task));
}
uint64_t kernel_wait_backend_time(void) { return arch_time_read(); }
static inline void publish_blocked(struct kernel_task *task)
{
    task->wait.ready_flags=0;
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_block(&task->cost);
#endif
    if (task->accounted && kernel_wait_record_interruptible(&task->wait))
        scheduler_load_change(-1);
#if BOAROS_USER_SMP
    __atomic_store_n(&task->state,KERNEL_THREAD_STATE_BLOCKED,__ATOMIC_RELAXED);
#else
    task->state=KERNEL_THREAD_STATE_BLOCKED;
#endif
}

#if BOAROS_USER_SMP
int kernel_wait_backend_park_local(const struct kernel_wait_token *token,
    enum kernel_scheduler_status *status)
{
    struct kernel_task *task=token->task;
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (cpu->preempt_depth) return 0;
    struct kernel_task *next=0;
    uint64_t deadline;
    int claimed;
    {
        KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
        /* vfork cancellation also detaches the parent/child relationship
         * under the scheduler domain; leave that commit with its owner. */
        if (task!=cpu->current || task->state!=KERNEL_THREAD_STATE_RUNNING ||
            !scheduler_local_task(task,cpu) ||
            __atomic_load_n(&task->default_wait_node.queue,__ATOMIC_ACQUIRE)==&task->vfork_done_queue)
            return 0;
        if (!task->wait.on_cpu || task->wait.ready_pending) __builtin_trap();
        if (task->wait.deadline && (task->wait.convert_deadline ||
            task->wait.interruptible!=KERNEL_WAIT_BLOCK_IO ||
            (int64_t)(kernel_wait_backend_time()-task->wait.deadline)>=0)) return 0;
        /* A remote signal takes this queue after publishing pending state.
         * It either precedes this sample or sees the committed wait. Resolve
         * a positive sample in the signal domain, which owns group state. */
        if (kernel_wait_record_interruptible(&task->wait) && kernel_wait_backend_signal(task)) return 0;
        if (!kernel_wait_try_commit(&task->wait,token->generation)) {
            *status=KERNEL_SCHEDULER_STATUS_OK;
            return 1;
        }
        if (task->wait.deadline) insert_waiter(task,io_deadline_index(cpu->logical_id));
        publish_blocked(task);
        claimed=scheduler_select_queued_after_park_locked(cpu,&next,&deadline);
    }
    if (claimed || scheduler_select_local(1,0,0,&next,&deadline)) {
        scheduler_arm_timer(deadline);
        *status=next?scheduler_switch_claimed(task,next):KERNEL_SCHEDULER_STATUS_OK;
    } else *status=scheduler_switch_current_away(task);
    return 1;
}
#endif

void kernel_wait_backend_commit(struct kernel_task *task, uint64_t deadline, int interruptible)
{
#if BOAROS_USER_SMP
    scheduler_user_reservation_release_locked(task);
    KERNEL_RAW_SCOPE(run,kernel_run_lock(kernel_cpu_current()));
#endif
    if (task->wait.deadline != deadline || task->wait.interruptible != (uint32_t)interruptible) __builtin_trap();
    if (deadline) {
        unsigned cpu = 0;
#if BOAROS_USER_SMP
        /* The blocking switch programs this CPU's next event. Other clock
         * domains share CPU0 with the wall-clock adjustment path. */
        if (task->wait.convert_deadline == kernel_time_deadline_from_monotonic)
            cpu = kernel_cpu_current()->logical_id;
#endif
        int advanced=insert_waiter(task,cpu);
#if BOAROS_MAX_CPUS > 1
        /* An already-armed earlier deadline will process this waiter too.
         * Only the first insertion or a strictly earlier one needs an IPI. */
        if (advanced && !cpu && kernel_cpu_current()->logical_id)
            kernel_cpu_notify(arch_smp_cpu(0), ARCH_IPI_DEADLINE);
#else
        (void)advanced;
#endif
    }
    publish_blocked(task);
}
void kernel_wait_backend_notify(struct kernel_task *task, uint32_t reason)
{
    if(__builtin_expect(kernel_bpf_event_active(KERNEL_TRACE_SCHED_WAKEUP),0))
        task->wait.ready_flags |= SCHED_READY_TRACE_WAKEUP;
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_wake(&task->cost);
    if (reason == KERNEL_WAIT_TIMEOUT && task->wait.deadline)
        kernel_cost_timeout(&task->cost, task->wait.deadline);
#endif
    deadline_index_remove(task);
    kernel_wait_queue_remove(&task->default_wait_node);
    if (task->accounted && kernel_wait_record_interruptible(&task->wait))
        scheduler_load_change(1);
    (void)reason; /* 通知者在摘除期限索引后发布record.reason/phase。 */
#if BOAROS_USER_SMP
    __atomic_store_n(&task->state,KERNEL_THREAD_STATE_READY,__ATOMIC_RELAXED);
#else
    task->state = KERNEL_THREAD_STATE_READY;
#endif
}
void kernel_wait_backend_ready(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    struct kernel_cpu *cpu=task->cpu;
    if (cpu && kernel_raw_lock_owned(kernel_run_lock(cpu)) && scheduler_local_task(task,cpu)) {
        scheduler_ready_local_locked(task,cpu);
        return;
    }
#endif
    ready_enqueue_locked(task, task->wait.ready_flags);
}
#if BOAROS_USER_SMP
int kernel_wait_backend_lock_local(const struct kernel_wait_token *token,struct kernel_raw_guard *run,int domain,
    struct kernel_raw_guard *waker)
{
    struct kernel_task *task=token->task;
    struct kernel_cpu *cpu=__atomic_load_n(&task->cpu,__ATOMIC_ACQUIRE);
    if (!cpu) return -1;
    /* A queue vector can be routed to a different CPU. Lock the idle
     * completion CPU first only when the pair is in ascending order. */
    if (waker) {
        struct kernel_cpu *here=kernel_cpu_current();
        if (here->logical_id && here->logical_id<cpu->logical_id && !here->raw_locks &&
            here->current==here->idle && !kernel_cpu_schedule_requested(here))
            kernel_raw_lock_acquire(kernel_run_lock(here),waker);
    }
    struct kernel_raw_lock *lock=kernel_run_lock(cpu);
    if (!domain || !kernel_raw_lock_owned(lock)) kernel_raw_lock_acquire(lock,run);
    /* 改归属后不能用原核的队列锁保护；慢路径重查代次和实际资格。 */
    int result=-1;
    if (__atomic_load_n(&task->cpu,__ATOMIC_RELAXED)==cpu) {
        uint64_t state=kernel_wait_record_load(&task->wait);
        unsigned phase=(unsigned)(state&3U);
        if (kernel_wait_state_generation(state)!=token->generation || phase==KERNEL_WAIT_FINISHED || phase==KERNEL_WAIT_NOTIFIED) result=0;
        else if (phase==KERNEL_WAIT_COMMITTED && task->state==KERNEL_THREAD_STATE_BLOCKED &&
            (domain || !task->wait.deadline || task->deadline_indexed==io_deadline_index(cpu->logical_id)+1U) &&
            scheduler_local_task(task,cpu)) return 1;
    }
    if (run->lock) kernel_raw_lock_release(run);
    return result;
}
#endif
enum kernel_scheduler_status kernel_wait_backend_switch(struct kernel_task *task)
{ return scheduler_switch_current_away(task); }
#if BOAROS_MAX_CPUS > 1
enum kernel_scheduler_status kernel_wait_backend_switch_locked(struct kernel_task *task,
    struct kernel_raw_guard *guard)
{ return scheduler_switch_current_away_locked(task, guard); }
#endif
void kernel_wait_backend_quiesce(void)
{
    uintptr_t irq = arch_interrupt_save();
    if (kernel_scheduler_yield_current() != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    arch_interrupt_restore(irq);
}
void scheduler_wake_task(struct kernel_task *task, uint32_t reason)
{
    struct kernel_wait_token token = { task, kernel_wait_record_generation(&task->wait) };
    (void)kernel_wait_notify(&token, reason);
}

#if BOAROS_USER_SMP
void scheduler_expire_io_waiters(struct kernel_cpu *cpu, uint64_t now)
{
    unsigned index=io_deadline_index(cpu->logical_id);
    for (;;) {
        struct kernel_wait_token token;
        {
            KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
            struct kernel_task *task=first_waiter(index);
            if (!task || (int64_t)(now-task->wait.deadline)<0) return;
            /* A concurrent completion can resume the owner immediately.
             * Keep the original generation across the notification, which
             * may also need a different queue after an affinity change. */
            kernel_wait_task_pin(task);
            token=(struct kernel_wait_token){task,kernel_wait_record_generation(&task->wait)};
        }
        if (kernel_wait_notify(&token,KERNEL_WAIT_TIMEOUT)) __builtin_trap();
        kernel_wait_task_unpin(token.task);
    }
}
#endif

void scheduler_expire_waiters(unsigned cpu, uint64_t now)
{
#if BOAROS_USER_SMP
    if (!__atomic_load_n(&scheduler.deadlines[cpu].first,__ATOMIC_ACQUIRE)) return;
#endif
    for (;;) {
        int done = 0;
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            for (unsigned n = 0; n < 16; n++) {
                struct kernel_task *task = first_waiter(cpu);
                if (!task) { done = 1; break; }
                /* At an existing timer interrupt also expire eligible sleeps
                 * at the head. Compare in the original clock domain so clock
                 * adjustments cannot move a wake before its requested time. */
                if ((int64_t)(now - task->wait.deadline) < 0) {
                    uint64_t unused;
                    if (!task->wait.sleep_earliest_ns ||
                        task->wait.convert_deadline(task->wait.sleep_earliest_ns, &unused)
                            != KERNEL_TIME_STATUS_DEADLINE_PASSED) {
                        done = 1;
                        break;
                    }
                }
                struct kernel_wait_token token = {task, kernel_wait_record_generation(&task->wait)};
                COST_ADD(DEADLINE_VISITS, 1);
                if (!kernel_wait_notify_locked(&token, KERNEL_WAIT_TIMEOUT)) __builtin_trap();
            }
        }
        if (done) break;
    }
}

enum kernel_scheduler_status kernel_scheduler_expire_deadlines(uint64_t now)
{
    COST_SCOPE(cost_deadline, DEADLINE_TICKS);
    COST_ADD(DEADLINE_PASSES, 1);
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (arch_interrupt_is_enabled()) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    scheduler_expire_waiters(0,now);
    /* 协议和信号业务回调不能进入调度raw域。 */
    uint64_t event=kernel_timer_fd_deadline();
    if (event && (int64_t)(now-event)>=0) kernel_timer_fd_expire(now);
    event=kernel_posix_timer_deadline();
    if(event&&(int64_t)(now-event)>=0)kernel_posix_timer_expire(now);
    kernel_signal_timer_expire(now);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_scheduler_block_current(struct kernel_wait_queue *queue,
    uint64_t deadline, int interruptible, enum kernel_wait_wake_reason *reason)
{
    kernel_assert_can_block();
    if (arch_interrupt_is_enabled()) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (!reason) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    struct kernel_wait_token token;
    enum kernel_scheduler_status status = kernel_wait_prepare(queue, deadline, interruptible, &token);
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    status = kernel_wait_park(&token, reason);
    enum kernel_scheduler_status finish = kernel_wait_finish(&token);
    return status == KERNEL_SCHEDULER_STATUS_OK ? finish : status;
}
#if BOAROS_USER_SMP
void kernel_wait_interrupt_locked(struct kernel_task *task)
{
    int terminating=__atomic_load_n(&task->terminate_requested,__ATOMIC_RELAXED);
    for (;;) {
        struct kernel_cpu *cpu=__atomic_load_n(&task->cpu,__ATOMIC_ACQUIRE);
        if (!cpu) break;
        KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
        if (__atomic_load_n(&task->cpu,__ATOMIC_RELAXED)!=cpu) continue;
        uint64_t generation=kernel_wait_signal_generation(&task->wait,terminating);
        if (!generation) return;
        /* Holding the queue excludes a new commit. For a committed ordinary
         * task this is also the actual protection used by notify_locked. */
        if (kernel_wait_record_phase(&task->wait)!=KERNEL_WAIT_COMMITTED ||
            scheduler_local_task(task,cpu)) {
            struct kernel_wait_token token={task,generation};
            (void)kernel_wait_notify_locked(&token,KERNEL_WAIT_SIGNALLED);
            return;
        }
        break;
    }
    uint64_t generation=kernel_wait_signal_generation(&task->wait,terminating);
    if (generation) {
        struct kernel_wait_token token={task,generation};
        (void)kernel_wait_notify_locked(&token,KERNEL_WAIT_SIGNALLED);
    }
}
#endif
enum kernel_scheduler_status kernel_scheduler_wake_signal(struct kernel_task *task)
{
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (!task) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    kernel_wait_interrupt_locked(task);
    return KERNEL_SCHEDULER_STATUS_OK;
}

void kernel_thread_interrupt_joinable_wait(struct kernel_thread_join *join)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_task *task=join->task;
    if (!task) return;
    uint64_t generation=kernel_wait_signal_generation(&task->wait,1);
    if (generation) {
        const struct kernel_wait_token token={task,generation};
        (void)kernel_wait_notify_locked(&token,KERNEL_WAIT_SIGNALLED);
    }
}

/* Only the rare clock-control path walks tasks. Normal waits retain the
 * deadline AVL and do not acquire an extra clock lock. PREPARED requests are
 * owned by their caller and recompute under this same domain at commit. */
static void reindex_clock_waits_locked(
    enum kernel_time_status (*only)(uint64_t, uint64_t *))
{
    KERNEL_RUN_SET(runs);
    for (struct kernel_task *task=scheduler.all_tasks;task;task=task->all_next) {
        if (!task->deadline_indexed || !task->wait.convert_deadline ||
            (only && task->wait.convert_deadline != only)) continue;
        deadline_index_remove(task);
        enum kernel_time_status status=task->wait.convert_deadline(
            task->wait.clock_deadline,&task->wait.deadline);
        if (status==KERNEL_TIME_STATUS_DEADLINE_PASSED) task->wait.deadline=arch_time_read()+1;
        else if (status!=KERNEL_TIME_STATUS_OK) __builtin_trap();
        /* Clock changes rearm the shared timer; fold changed waits back
         * into that index. A stale local timer will find no such waiter. */
        deadline_index_insert(task);
    }
}

int kernel_scheduler_set_realtime(uint64_t ns)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if (kernel_time_set_realtime(ns)!=KERNEL_TIME_STATUS_OK) return -KERNEL_EINVAL;
    signal_real_timer_reindex_locked();
    reindex_clock_waits_locked(0);
    return 0;
}

int kernel_scheduler_adjust_time(struct kernel_timex *tx,enum kernel_clock_change *change)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    int result=kernel_time_adjust(tx,change);
    if (result>=0 && (*change & (KERNEL_CLOCK_RATE|KERNEL_CLOCK_STEP)))
        signal_real_timer_reindex_locked();
    if (result >= 0 && *change != KERNEL_CLOCK_UNCHANGED)
        reindex_clock_waits_locked(*change == KERNEL_CLOCK_TAI_OFFSET ?
                                   kernel_time_deadline_from_tai : 0);
    return result;
}
