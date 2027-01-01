#include <arch/task.h>
#ifndef BOAROS_KERNEL_SCHED_PRIVATE_H
#define BOAROS_KERNEL_SCHED_PRIVATE_H

#include <kernel/cost.h>
#include <kernel/accounting.h>
#include <kernel/cpu.h>
#include <kernel/wait_internal.h>
#include <arch/context.h>
#include <kernel/files.h>
#include <kernel/futex.h>
#include <kernel/heap.h>
#include <kernel/fs_context.h>
#include <kernel/mm.h>
#include <kernel/physical_page.h>
#include <kernel/stack.h>
#include <kernel/pid.h>
#include <kernel/scheduler.h>
#include <kernel/sched_policy.h>
#include <kernel/sched_runqueue.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/sync.h>

#include <stdint.h>

#if !BOAROS_USER_SMP
static inline void kernel_wait_interrupt_locked(struct kernel_task *task)
{
    uint64_t generation=kernel_wait_signal_generation(&task->wait,
        __atomic_load_n(&task->terminate_requested,__ATOMIC_RELAXED));
    if (generation) {
        struct kernel_wait_token token={task,generation};
        (void)kernel_wait_notify_locked(&token,KERNEL_WAIT_SIGNALLED);
    }
}
#endif

#define KERNEL_SCHEDULER_INITIALIZED UINT32_C(0x53434844)
#define KERNEL_THREAD_MAGIC UINT64_C(0x424f415254485244)
#define KERNEL_STACK_CANARY UINT64_C(0x535441434b4f4b21)
#define KERNEL_THREAD_NO_PAGE UINT64_MAX
#define KERNEL_STACK_FILL 0xa5U
#define KERNEL_PID_LIMIT 32768U

struct kernel_scheduler {
    uint32_t initialized;
    uint32_t shutdown_waiting;
    /* Last disposal may notify before cleanup registers: retain progress until
     * its next stop_users scan, without mistaking it for user quiescence. */
    uint32_t shutdown_progress;
    uint64_t kernel_context;
    struct kernel_cpu *cpus;
    struct kernel_task *all_tasks;
    struct kernel_task *retired_tasks;
    uint64_t retired_pending, task_count;
#if BOAROS_MAX_CPUS > 1
    uint32_t controlled_owners;
#endif
    uint64_t loads[3], load_ticks;
    struct kernel_pid_registry identities;
    struct kernel_pid_registry *pid_shutdowns;
    struct kernel_heap identity_heap;
    struct physical_page_allocator *allocator;
    struct kernel_pid_allocator pid_allocator;
    uint64_t pid_bitmap[KERNEL_PID_BITMAP_WORDS(KERNEL_PID_LIMIT)];
    struct kernel_task boot_idle;
    struct kernel_task *cleanup_task;
    struct kernel_wait_queue cleanup_queue;
#if BOAROS_MAX_CPUS == 1
    struct kernel_sched_runqueue runqueue;
#endif
#if BOAROS_USER_SMP
    struct kernel_sched_runqueue rt_services;
#endif
    struct kernel_rt_configuration rt_configuration;
    struct kernel_task *exited_head;
    struct kernel_task *exited_tail;
    /* Clock-converted deadlines use the wait domain. Fixed device ticks
     * in the second bank belong to the blocking CPU's runqueue lock. */
    struct {
        struct kernel_task *root;
#if BOAROS_USER_SMP
        uint64_t first;
#endif
    } deadlines[BOAROS_MAX_CPUS * (1 + BOAROS_USER_SMP)];
    struct kernel_task *stopped_head;
    struct kernel_task *stopped_tail;
    struct kernel_task *init_task;
    enum kernel_scheduler_status fatal_status;
    struct kernel_stack_statistics stack_statistics;
};
struct signal_queue_record;
int kernel_ioprio_clone(struct kernel_task *,struct kernel_task *,int);
void kernel_ioprio_exit(struct kernel_task *);
void signal_timer_notify(struct kernel_task *,unsigned);
int signal_timer_post_locked(struct kernel_pid *,int,struct signal_queue_record *,struct kernel_wait_cursor *,struct kernel_task **);
int signal_timer_disposition_ignored_locked(struct kernel_pid *,int,unsigned);
struct scheduler_cpu_clock {
    struct kernel_pid *identity;
    uint32_t kind, thread;
};
int scheduler_cpu_clock_resolve(struct kernel_task *,int32_t,int,struct scheduler_cpu_clock *);
int scheduler_cpu_clock_sample(const struct scheduler_cpu_clock *,struct kernel_task_usage *);
void scheduler_cpu_timer_update_locked(struct kernel_task *,unsigned);
void scheduler_cpu_timer_expire(void);
void scheduler_rt_watchdog_locked(struct kernel_task *,uint64_t stamp);
unsigned scheduler_rt_limit_check_locked(struct kernel_task *);
unsigned signal_cpu_timer_check_locked(struct kernel_task *,const struct kernel_task_usage *);
void signal_cpu_timer_notify(struct kernel_task *,unsigned);

extern struct kernel_scheduler scheduler;

static inline int scheduler_load_active(const struct kernel_task *task, unsigned state)
{
    return (state == KERNEL_THREAD_STATE_READY || state == KERNEL_THREAD_STATE_RUNNING ||
        (state == KERNEL_THREAD_STATE_BLOCKED && !kernel_wait_record_interruptible(&task->wait)));
}

/* Each CPU owns its delta with IRQs disabled. A later transition can occur
 * on another CPU, so the sample sums all deltas modulo 2^64. */
static inline void scheduler_load_change(int delta)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t previous = __atomic_load_n(&cpu->load_delta, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu->load_delta, previous + (uint64_t)delta, __ATOMIC_RELAXED);
}

static inline void scheduler_change_load_state(struct kernel_task *task, unsigned state)
{
    if (task->accounted) {
        unsigned old = __atomic_load_n(&task->state, __ATOMIC_RELAXED);
        int delta = scheduler_load_active(task, state) - scheduler_load_active(task, old);
        if (delta) scheduler_load_change(delta);
    }
    __atomic_store_n(&task->state, state, __ATOMIC_RELAXED);
}
/* Boot-only initialization before secondary/task publication. */
void kernel_futex_init(void);
void kernel_kcmp_initialize(void);
uint64_t kernel_signal_identity_locked(const struct kernel_task *);
/* 已持调度域；变更资格不修改用户请求affinity，也不结束执行owner。 */
void scheduler_user_service_set_locked(struct kernel_task *, int);
void scheduler_user_request_locked(struct kernel_task *);
void scheduler_signal_request_locked(struct kernel_task *);
/* 同一调度域内结束逻辑实时资格；不结束任务执行或存储owner。 */
void scheduler_user_reservation_release_locked(struct kernel_task *);
static inline unsigned scheduler_base_priority(const struct kernel_task *task)
{ return task->sched_deadline ? 0U : task->pi_base_priority ? task->pi_base_priority-1U : (unsigned)task->scheduling.priority; }
struct kernel_sched_deadline {
    struct kernel_cpu *home;
    uint64_t runtime, deadline, period;
    uint64_t absolute, remaining;
    uint32_t reservation;
    uint8_t dormant;
};
void scheduler_dl_exit_locked(struct kernel_task *);
void scheduler_dl_terminate_locked(struct kernel_task *);
void scheduler_pi_priority_locked(struct kernel_task *,unsigned base,unsigned inherited);
void kernel_futex_pi_recalculate_locked(struct kernel_task *,int base);
static inline enum kernel_scheduler_status scheduler_failure(void)
{ return __atomic_load_n(&scheduler.fatal_status, __ATOMIC_RELAXED); }

/* Locked variants require kernel_wait_domain; a lookup borrow is obtained
 * under the same domain as discovery and lasts through task_put(). */
struct kernel_task *scheduler_task_lookup_in_locked(struct kernel_pid_registry *, kernel_pid_t, enum kernel_pid_role, uint64_t);
struct kernel_task *scheduler_task_lookup_locked(kernel_pid_t, enum kernel_pid_role, uint64_t);
struct kernel_task *scheduler_task_lookup(kernel_pid_t, enum kernel_pid_role, uint64_t);
/* Shared exec credential/image exclusion; scheduler domain held. */
int kernel_task_exec_busy_locked(struct kernel_task *);
void scheduler_task_get_locked(struct kernel_task *);
void scheduler_task_put(struct kernel_task *);
static inline void scheduler_task_borrow_end(struct kernel_task **task)
{ if (*task) scheduler_task_put(*task); }
#define SCHEDULER_TASK_BORROW(name, expression) \
    struct kernel_task *name __attribute__((cleanup(scheduler_task_borrow_end))) = (expression)
void scheduler_task_publish_locked(struct kernel_task *);
void scheduler_task_unlink_locked(struct kernel_task *);
void scheduler_task_retire(struct kernel_task *);
/* 已持调度域；资源清理已结束，跨解锁使用仍须存储borrow。 */
void scheduler_task_retire_locked(struct kernel_task *);
void scheduler_task_collect(void);
void scheduler_task_claim_release_locked(struct kernel_task *);
/* wait4 owns task storage through this call; release can expose an unconsumed
 * event or exited task, and notifies existing queue owners outside the domain. */
void scheduler_task_wait_claim_release(struct kernel_task *);
int scheduler_cleanup_ready_locked(void);
void exited_append_locked(struct kernel_task *);
void exited_remove_locked(struct kernel_task *);
enum kernel_scheduler_status scheduler_task_claim_exit_locked(struct kernel_task *);
enum kernel_scheduler_status scheduler_join_claim_locked(struct kernel_thread_join *, struct kernel_task **);
void scheduler_task_disposal_notify(void);
struct scheduler_group_cursor {
    struct kernel_task *leader, *task;
    uint64_t epoch;
    uint32_t member_owned, steps;
};
void scheduler_group_cursor_begin(struct kernel_task *, struct scheduler_group_cursor *);
void scheduler_group_cursor_next(struct scheduler_group_cursor *);
void scheduler_group_cursor_end(struct scheduler_group_cursor *);
struct scheduler_task_cursor { struct kernel_task *task; };
int scheduler_task_descends_from(struct kernel_task *, const struct kernel_task *, uint64_t);
void scheduler_task_cursor_begin(struct scheduler_task_cursor *);
void scheduler_task_cursor_next(struct scheduler_task_cursor *);
void scheduler_task_cursor_end(struct scheduler_task_cursor *);
void kernel_task_namespaces_initial(struct kernel_task *);
void kernel_task_namespaces_release(struct kernel_task *);
void process_identity_commit_locked(struct kernel_task *);
void process_identity_inherit_groups_locked(struct kernel_task *, const struct kernel_task *);
void process_identity_sync_locked(struct kernel_task *);
void process_identity_release_locked(struct kernel_task *);

void kernel_proc_task_update_comm(struct kernel_task *task);

void scheduler_wake_task(struct kernel_task *thread, uint32_t reason);
/* Creation/snapshot callers retain the source registry across sleeping allocation.
 * Returned registry owners are put under the identity lock, then collected. */
int process_pid_namespace_create(struct kernel_pid_registry *, struct kernel_heap *,
    struct kernel_pid_registry **);
int process_pid_namespace_snapshot(struct kernel_pid_registry *, struct kernel_heap *,
    struct kernel_namespace **);
struct kernel_pid_registry *process_pid_namespace_registry(struct kernel_namespace *);
struct kernel_pid_registry *process_pid_active(const struct kernel_task *);
struct kernel_pid_registry *process_pid_children_locked(const struct kernel_task *);
int process_pid_children_check_locked(struct kernel_task *, struct kernel_pid_registry *);
int process_clone_admit(struct kernel_task *, struct kernel_task *, uint64_t flags);
int process_pid_children_install_locked(struct kernel_task *, struct kernel_pid_registry *);
struct kernel_task *process_pid_reaper_locked(struct kernel_pid_registry *);
int process_identity_admit_locked(const struct kernel_task *);
void process_pid_reaper_disable_locked(struct kernel_task *);
struct kernel_task *process_pid_namespace_kill_target_locked(struct kernel_pid_registry *, kernel_pid_t *);
int process_pid_namespace_defer_locked(struct kernel_task *);
void kernel_signal_ignore_sigchld(struct kernel_task *);

enum kernel_pid_status process_identity_create_new_namespace(struct kernel_task *,
    struct kernel_task *, const kernel_pid_t *, size_t, int may_set_tid);
enum kernel_pid_status process_identity_create_numbers(struct kernel_task *,
    struct kernel_task *, int, const kernel_pid_t *, size_t, int may_set_tid);
enum kernel_pid_status process_identity_create(struct kernel_task *task,
    struct kernel_task *parent, int thread_clone);
void process_identity_release(struct kernel_task *task);
void process_identity_collect(void);
static inline int process_identity_pending_locked(void)
{
    return scheduler.identities.retired || scheduler.identities.retired_namespaces ||
        scheduler.pid_shutdowns;
}
void kernel_task_identity_put(struct kernel_pid *);
int process_group_is_orphaned(const struct kernel_task *task);
void process_orphan_notify(struct kernel_task *task, struct kernel_task *old_parent);
enum kernel_signal_status signal_send_kernel_group(struct kernel_task *task, uint32_t sig);
struct kernel_task *process_find_identity_in(kernel_pid_t, enum kernel_pid_role,
    struct kernel_pid_registry *);
struct kernel_task *process_find_identity(kernel_pid_t number, enum kernel_pid_role role);
struct kernel_pid *process_identity(const struct kernel_task *task, enum kernel_pid_role role);
kernel_pid_t process_identity_number(const struct kernel_task *task, enum kernel_pid_role role);
uint64_t process_identity_generation(const struct kernel_task *task);
void process_group_initialize(struct kernel_task *task);
int process_core_dump(struct kernel_task *, unsigned);
void process_core_rendezvous(struct kernel_task *);
void process_oom_kill_locked(struct kernel_task *);
void process_group_request_exit(struct kernel_task *task,
                                enum kernel_thread_exit_reason reason,
                                uint64_t status, uint64_t detail);
enum kernel_scheduler_status process_group_exec_current(void);

/* 调用者独占从allocator取得的页对齐存储，完整清零后才发布对象。 */
void clear_page(void *pointer);
enum kernel_scheduler_status allocate_task_pages(struct kernel_task **task);
enum kernel_scheduler_status map_task_stack(struct kernel_task *task);
enum kernel_scheduler_status allocate_task_storage(struct kernel_task **task);
enum kernel_scheduler_status release_task_stack(struct kernel_task *task);
void kernel_task_release_io_scratch(struct kernel_task *task);
/* These exit handles can refer to live objects on the old kernel stack.
 * Keep this predicate paired with cleanup_task_io_requests(). In particular
 * an I/O buffer may still require erasure before its registration is gone. */
static inline int task_has_stack_requests(const struct kernel_task *task)
{
    return task->remote_memory_request || task->flock_file || task->pi_request ||
        task->futex_request || task->cpu_sleep || task->mqueue_request ||
        task->msg_request || task->sem_request || task->epoll_wait_request ||
        task->socket_write_request || task->socket_read_request || task->socket_call ||
        task->tty_request || task->fanotify_read || task->io_buffer ||
        task->io_uring_call || task->seccomp_call;
}
enum kernel_scheduler_status release_task_storage(struct kernel_task *task,
    enum kernel_scheduler_status original_status);
void ready_remove(struct kernel_task *task);
void ready_enqueue(struct kernel_task *task, int head);
void scheduler_account_runtime(void);
void scheduler_account_runtime_locked(void);
struct kernel_task *scheduler_select_next_locked(struct kernel_cpu *cpu,
    struct kernel_task *previous, int ready_allowed);
enum kernel_scheduler_status scheduler_switch_claimed(
    struct kernel_task *previous, struct kernel_task *next);
void scheduler_cpu_initialize(struct kernel_cpu *cpu, struct kernel_task *idle,
                              uint64_t now_ns);
uint64_t scheduler_deadline_locked(struct kernel_cpu *cpu);
uint64_t scheduler_cpu_execution_ns(struct kernel_cpu *,const struct kernel_task *);
void scheduler_fair_account(struct kernel_task *,uint64_t total_ns);
void scheduler_arm_timer(uint64_t deadline);
uint64_t signal_real_timer_deadline(void);
void signal_real_timer_reindex_locked(void);
void scheduler_rearm_timer(void);
void scheduler_rearm_timer_return(void);
/* IRQ关闭；CPU/current借用只覆盖决策，架构切换后不得继续使用缓存值。 */
enum kernel_scheduler_status scheduler_reschedule(int rotate_other, int voluntary, int check_queues);
void scheduler_cpu_time_switch_begin(struct kernel_task *, struct kernel_task *);
void scheduler_cpu_time_switch_finish(struct kernel_cpu *);
#if BOAROS_USER_SMP
int scheduler_local_task(const struct kernel_task *, const struct kernel_cpu *);
void scheduler_ready_local_locked(struct kernel_task *, struct kernel_cpu *);
int scheduler_select_local(int, int, int, struct kernel_task **, uint64_t *);
int scheduler_select_queued_after_park_locked(struct kernel_cpu *,struct kernel_task **,uint64_t *);
/* 运行在已恢复的新栈上；复用外层guard，不能再为交接叠一层深栈。 */
static inline __attribute__((always_inline)) int scheduler_finish_local_locked(struct kernel_cpu *cpu)
{
    struct kernel_task *previous=cpu->switch_previous;
    if (!previous || previous==cpu->current ||
        !__atomic_load_n(&cpu->current->wait.on_cpu,__ATOMIC_RELAXED)) __builtin_trap();
    if (__atomic_load_n(&previous->ptrace,__ATOMIC_ACQUIRE)) return 0;
    unsigned state=__atomic_load_n(&previous->state,__ATOMIC_RELAXED);
    if (!previous->idle && (!scheduler_local_task(previous,cpu) ||
        (state!=KERNEL_THREAD_STATE_READY && state!=KERNEL_THREAD_STATE_BLOCKED))) return 0;
    scheduler_cpu_time_switch_finish(cpu);
    cpu->switch_previous=0;
    kernel_wait_switch_finish_locked(previous);
    return 1;
}
#endif
void ready_append(struct kernel_task *thread);
int scheduler_forget_task_locked(struct kernel_task *, struct kernel_wait_cursor *);
void scheduler_forget_task(struct kernel_task *thread);
int deadline_index_insert(struct kernel_task *task);
void scheduler_expire_waiters(unsigned cpu, uint64_t now);
#if BOAROS_USER_SMP
static inline unsigned io_deadline_index(unsigned cpu) { return BOAROS_MAX_CPUS+cpu; }
void scheduler_expire_io_waiters(struct kernel_cpu *cpu, uint64_t now);
#endif
void deadline_index_remove(struct kernel_task *task);
struct kernel_task *deadline_index_first(void);
enum kernel_scheduler_status scheduler_switch_current_away(
    struct kernel_task *previous);
enum kernel_scheduler_status scheduler_switch_current_away_locked(
    struct kernel_task *, struct kernel_raw_guard *);
void scheduler_policy_snapshot_locked(const struct kernel_task *,
                                      struct kernel_sched_policy *);
void process_complete_vfork(struct kernel_task *thread);
enum kernel_scheduler_status activate_thread_address_space(
    const struct kernel_task *thread);
enum kernel_scheduler_status validate_queues(void);
/* Caller holds the scheduler domain; checks and selection observe one state. */
enum kernel_scheduler_status validate_queues_locked(void);
enum kernel_scheduler_status release_after_create_failure(
    uint64_t physical_address,
    enum kernel_scheduler_status original_status);
enum kernel_scheduler_status validate_current(void);
/* CPU obtained at this IRQ-off entry; never retain it across switch/sleep. */
enum kernel_scheduler_status validate_current_on_cpu(struct kernel_cpu *cpu);
static inline enum kernel_scheduler_status check_running_on_cpu(struct kernel_cpu *cpu)
{
    if (BOAROS_LOCK_DEBUG) return validate_current_on_cpu(cpu);
    const struct kernel_task *task=cpu->current;
    if (!task || arch_current_thread_get()!=task || task->magic!=KERNEL_THREAD_MAGIC)
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (task->idle ? task!=cpu->idle || task->state!=KERNEL_THREAD_STATE_IDLE :
                    task->state!=KERNEL_THREAD_STATE_RUNNING)
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_task_status validate_task_resource_borrow(
    const struct kernel_task *task);
void wake_waiting_parent(struct kernel_task *child);
void stopped_append_locked(struct kernel_task *);
void stopped_unlink_locked(struct kernel_task *);
void stopped_append(struct kernel_task *thread);
void stopped_unlink(struct kernel_task *thread);
enum kernel_signal_status kernel_signal_release_table(
    struct kernel_task *task);
/* proc_exiting已在调度域发布，组身份仍附着；转交该退出者未消费的组信号。 */
void kernel_signal_task_exit(struct kernel_task *task);


void ready_enqueue_locked(struct kernel_task *task, int flags);
struct kernel_task *ready_best_locked(void);
void ready_remove_locked(struct kernel_task *task);
void scheduler_wake_local_cleanup_locked(void);
#if BOAROS_MAX_CPUS == 1
/* Local return work. A scheduling decision before that return gives the
 * work back to the cleanup waiter before choosing a task. */
#define SCHED_REAP_ON_RETURN 8U
_Static_assert(!(SCHED_REAP_ON_RETURN & (KERNEL_CPU_RESCHED_SCHEDULE |
    KERNEL_CPU_RESCHED_TIMER | KERNEL_CPU_RESCHED_READ)), "distinct return work");
#endif
/* 调度域固定task与CPU owner；CPU片段数值由本CPU序列发布，快照返回纳秒。 */
void scheduler_task_cpu_time_locked(const struct kernel_task *, uint64_t *, uint64_t *);

void scheduler_group_usage_snapshot(struct kernel_task *, int, struct kernel_task_usage *);
void scheduler_usage_add(struct kernel_task_usage *, const struct kernel_task_usage *);
void scheduler_usage_thread_locked(const struct kernel_task *, struct kernel_task_usage *);
void scheduler_usage_snapshot(const struct kernel_task *, int, struct kernel_task_usage *);
void scheduler_usage_snapshot_mm(const struct kernel_task *, int, struct kernel_task_usage *);
void scheduler_usage_format(const struct kernel_task_usage *, struct kernel_linux_rusage *);
void scheduler_usage_save_mm(struct kernel_task *);
#endif
