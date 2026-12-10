#include "private.h"
#include <kernel/time.h>
#include <arch/timer.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/accounting.h>
#include <kernel/credentials.h>
#include "../../fs/cgroup_internal.h"
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_cgroup_cpu_charge
#endif

enum { ACCOUNT_KERNEL, ACCOUNT_USER, ACCOUNT_INTERRUPT, ACCOUNT_NICE };

static inline uint64_t accounting_counter(void)
{
#if BOAROS_MAX_CPUS > 1
    return arch_time_read_ordered();
#else
    return arch_time_read();
#endif
}

/* 只有实际执行本栈的CPU能写执行片段，入口/返回/切栈均已关闭IRQ。
 * 远端查询持调度域固定owner及task存储；序列只覆盖数值发布，写者不等待。 */
static inline void accounting_write_start(struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    uint64_t sequence=__atomic_load_n(&cpu->accounting_sequence,__ATOMIC_RELAXED);
    __atomic_store_n(&cpu->accounting_sequence,sequence+1,__ATOMIC_RELAXED);
#else
    (void)cpu;
#endif
}

static inline void accounting_write_begin(struct kernel_cpu *cpu)
{
    accounting_write_start(cpu);
#if BOAROS_MAX_CPUS > 1
    __atomic_thread_fence(__ATOMIC_RELEASE);
#endif
}

static inline uint64_t accounting_write_begin_at_counter(struct kernel_cpu *cpu)
{
#if defined(__riscv) && BOAROS_MAX_CPUS > 1
    /* TIME is a device input. Order the odd sequence store before both
     * the timestamp and the counter updates with one fence. */
    accounting_write_start(cpu);
    uint64_t now;
    __asm__ volatile("fence rw, iw\n\trdtime %0\n\tfence i, r" : "=r"(now) :: "memory");
    return now;
#elif defined(__loongarch__) && BOAROS_MAX_CPUS > 1
    /* The counter read starts with a full dbar. It also orders the odd
     * sequence before all counter stores in this interval. */
    accounting_write_start(cpu);
    return arch_time_read_ordered();
#else
    accounting_write_begin(cpu);
    return accounting_counter();
#endif
}
static inline void accounting_write_end(struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    uint64_t sequence=__atomic_load_n(&cpu->accounting_sequence,__ATOMIC_RELAXED);
    __atomic_store_n(&cpu->accounting_sequence,sequence+1,__ATOMIC_RELEASE);
#else
    (void)cpu;
#endif
}
static inline void accounting_add(uint64_t *counter, uint64_t ticks)
{
    __atomic_store_n(counter, __atomic_load_n(counter, __ATOMIC_RELAXED) + ticks, __ATOMIC_RELAXED);
}

static inline int accounting_user_mode(uint32_t mode)
{
    return mode == ACCOUNT_USER || mode == ACCOUNT_NICE;
}

static inline void account_interval(struct kernel_cpu *cpu, uint64_t now, uint64_t *counter)
{
    uint64_t started=__atomic_load_n(&cpu->accounting_started_ticks,__ATOMIC_RELAXED);
    if (now<started) __builtin_trap();
    accounting_add(counter, now - started);
    __atomic_store_n(&cpu->accounting_started_ticks,now,__ATOMIC_RELAXED);
}

static __attribute__((always_inline)) inline void account_time(struct kernel_cpu *cpu,uint64_t now)
{
    struct kernel_task *task=cpu->accounting_owner;
    uint32_t mode=__atomic_load_n(&task->accounting_mode,__ATOMIC_RELAXED);
    uint64_t *counter;
    if (mode == ACCOUNT_INTERRUPT)
        counter = &cpu->statistics.ticks[KERNEL_CPU_TIME_IRQ];
    else if (task->idle || task == cpu->idle)
        counter = &cpu->statistics.ticks[KERNEL_CPU_TIME_IDLE];
    else if (mode == ACCOUNT_USER)
        counter = &cpu->accounting_user_ticks;
    else if (mode == ACCOUNT_NICE)
        counter = &cpu->accounting_nice_ticks;
    else
        counter = &cpu->accounting_kernel_ticks;
    account_interval(cpu, now, counter);
}

static inline uint64_t accounting_user_ticks(const struct kernel_cpu *cpu)
{
    return __atomic_load_n(&cpu->accounting_user_ticks,__ATOMIC_RELAXED) +
           __atomic_load_n(&cpu->accounting_nice_ticks,__ATOMIC_RELAXED);
}
/* 首次绑定有独立的控制资格和失败分支，保持在常规trap及用户返回的记账路径之外。 */
static __attribute__((noinline)) int accounting_initialize(struct kernel_cpu *cpu)
{
    if (scheduler.initialized!=KERNEL_SCHEDULER_INITIALIZED || !kernel_time_is_initialized()) return 0;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if (!cpu->current) return 0;
    cpu->accounting_owner=cpu->current;
    uint64_t now=accounting_counter();
    cpu->accounting_dispatch_ticks=now;
    __atomic_store_n(&cpu->accounting_started_ticks,now,__ATOMIC_RELAXED);
    return 1;
}
/* Scheduling consumes the same real execution counters as CPU clocks, not
 * wall time between decisions (which can include interrupts or sleep). */
uint64_t scheduler_cpu_execution_ns(struct kernel_cpu *cpu,const struct kernel_task *task)
{
    for (;;) {
#if BOAROS_MAX_CPUS > 1
        uint64_t seq=__atomic_load_n(&cpu->accounting_sequence,__ATOMIC_ACQUIRE);
        if(seq&1U)continue;
#endif
        uint64_t total=task->usage.user_ns+task->usage.kernel_ns;
        if(cpu->accounting_owner==task) {
            uint64_t u=accounting_user_ticks(cpu);
            uint64_t k=__atomic_load_n(&cpu->accounting_kernel_ticks,__ATOMIC_RELAXED);
            uint64_t started=__atomic_load_n(&cpu->accounting_started_ticks,__ATOMIC_RELAXED);
            uint32_t mode=__atomic_load_n(&task->accounting_mode,__ATOMIC_RELAXED);
            uint64_t now=accounting_counter();
            if(now<started)__builtin_trap();
            if(accounting_user_mode(mode))u+=now-started;
            else if(mode==ACCOUNT_KERNEL)k+=now-started;
            total+=kernel_time_ticks_to_ns(u)+kernel_time_ticks_to_ns(k);
        }
#if BOAROS_MAX_CPUS > 1
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if(seq!=__atomic_load_n(&cpu->accounting_sequence,__ATOMIC_RELAXED))continue;
#endif
        return total;
    }
}
void scheduler_fair_account(struct kernel_task *task,uint64_t total)
{
    if(total<task->fair_runtime_seen)__builtin_trap();
    uint64_t delta=total-task->fair_runtime_seen;task->fair_runtime_seen=total;
    struct kernel_sched_deadline *dl=task->sched_deadline;
    if(dl) {
        dl->remaining=delta>=dl->remaining?0:dl->remaining-delta;
        return;
    }
    if(task->scheduling.policy==KERNEL_SCHED_FIFO||task->scheduling.policy==KERNEL_SCHED_RR)return;
    if (task->cgroup && kernel_cgroup_cpu_active())kernel_cgroup_cpu_charge(task,delta);
    uint64_t advance=kernel_sched_fair_delta(&task->scheduling,delta);
    if(advance>UINT64_MAX-task->ready_node.fair.key)__builtin_trap();
    task->ready_node.fair.key+=advance;
    uint32_t used=task->scheduling.fair_slice_used;
    task->scheduling.fair_slice_used=delta>=KERNEL_SCHED_FAIR_MAX_NS-used
        ? KERNEL_SCHED_FAIR_MAX_NS : used+(uint32_t)delta;
}
static void settle_switch(struct kernel_cpu *cpu,struct kernel_task *previous,
    struct kernel_task *next)
{
    uint64_t now=accounting_write_begin_at_counter(cpu);
    if (!cpu->accounting_owner) {
        cpu->accounting_owner=previous;
        cpu->accounting_started_ticks=now;
        cpu->accounting_dispatch_ticks=now;
    }
    if (cpu->accounting_owner!=previous) __builtin_trap();
    account_time(cpu,now);
    /* Both the old task and CPU statistics consume the same closed interval. */
    uint64_t user=__atomic_load_n(&cpu->accounting_user_ticks,__ATOMIC_RELAXED);
    uint64_t nice=__atomic_load_n(&cpu->accounting_nice_ticks,__ATOMIC_RELAXED);
    uint64_t kernel=__atomic_load_n(&cpu->accounting_kernel_ticks,__ATOMIC_RELAXED);
    uint64_t user_ns=__atomic_load_n(&previous->usage.user_ns,__ATOMIC_RELAXED) +
        kernel_time_ticks_to_ns(user+nice);
    uint64_t kernel_ns=__atomic_load_n(&previous->usage.kernel_ns,__ATOMIC_RELAXED) +
        kernel_time_ticks_to_ns(kernel);
    __atomic_store_n(&previous->usage.user_ns,user_ns,__ATOMIC_RELAXED);
    __atomic_store_n(&previous->usage.kernel_ns,kernel_ns,__ATOMIC_RELAXED);
    accounting_add(&cpu->statistics.ticks[KERNEL_CPU_TIME_USER], user);
    accounting_add(&cpu->statistics.ticks[KERNEL_CPU_TIME_NICE], nice);
    accounting_add(&cpu->statistics.ticks[KERNEL_CPU_TIME_SYSTEM], kernel);
    accounting_add(&cpu->statistics.switches, 1U);
    __atomic_store_n(&cpu->accounting_nice_ticks,0,__ATOMIC_RELAXED);
    if(!previous->idle)scheduler_fair_account(previous,user_ns+kernel_ns);
    __atomic_store_n(&cpu->accounting_user_ticks,0,__ATOMIC_RELAXED);
    __atomic_store_n(&cpu->accounting_kernel_ticks,0,__ATOMIC_RELAXED);
    /* The scheduler still holds the old stack owner while closing this interval. */
    if (previous->arch.user_mode) {
        if (cpu->accounting_switch_voluntary) accounting_add(&previous->usage.voluntary, 1);
        else accounting_add(&previous->usage.involuntary, 1);
    }
    /* PERF_COUNT_SW_CPU_CLOCK includes the whole dispatched interval. User
     * and system time above deliberately exclude interrupt handling. */
    accounting_add(&previous->scheduled_ticks, now-cpu->accounting_dispatch_ticks);
    cpu->accounting_dispatch_ticks=now;
    cpu->accounting_owner=next;
    accounting_write_end(cpu);
}

void scheduler_cpu_time_switch_begin(struct kernel_task *previous,struct kernel_task *next)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    unsigned state=__atomic_load_n(&previous->state,__ATOMIC_RELAXED);
    cpu->accounting_switch_voluntary=state==KERNEL_THREAD_STATE_BLOCKED ||
        state==KERNEL_THREAD_STATE_STOPPED || state==KERNEL_THREAD_STATE_EXITED;
#if defined(BOAROS_ARCH_AARCH64)
    /* Hardware counter ownership must change while the old stack still
     * holds the old task, before its PMU storage can be retired. */
    if (__builtin_expect(cpu->pmu_task_mask || __atomic_load_n(&next->arch.pmu.mask, __ATOMIC_ACQUIRE), 0)) {
        {
#if BOAROS_USER_SMP
            KERNEL_RAW_SCOPE(guard,kernel_run_lock(cpu));
#else
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
#endif
            settle_switch(cpu,previous,next);
        }
        aarch64_pmu_refresh();
    }
#else
    (void)next;
#endif
}

void scheduler_cpu_time_switch_finish(struct kernel_cpu *cpu)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (cpu->accounting_owner==cpu->current) return;
#endif
    settle_switch(cpu,cpu->switch_previous,cpu->current);
}

int kernel_task_perf_clock_authorize_locked(const struct kernel_task *caller,
    const struct kernel_task *target, int perfmon)
{
    if (!target->accounted || target->retirement || target->proc_exiting || !target->arch.user_mode ||
        target->state==KERNEL_THREAD_STATE_EXITED ||
        target->state==KERNEL_THREAD_STATE_ZOMBIE ||
        target->state==KERNEL_THREAD_STATE_GROUP_DEAD) return -KERNEL_ESRCH;
    return perfmon || kernel_credentials_may_access_locked(caller,target,0)
        ? 0 : -KERNEL_EACCES;
}

int kernel_task_perf_clock_authorize(const struct kernel_task *caller,
    const struct kernel_task *target, int perfmon)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    return kernel_task_perf_clock_authorize_locked(caller,target,perfmon);
}

/* A task's last CPU retains its accounting owner through the old-stack
 * handoff. The task cannot next execute elsewhere until that handoff settles
 * the previous interval. Use only that CPU's queue for the active interval. */
static struct kernel_cpu *task_accounting_cpu(const struct kernel_task *task,
                                             struct kernel_raw_guard *guard)
{
#if BOAROS_USER_SMP
    for (;;) {
        struct kernel_cpu *cpu = __atomic_load_n(&task->cpu, __ATOMIC_ACQUIRE);
        if (!cpu || cpu == kernel_cpu_current()) return cpu;
        struct kernel_raw_lock *lock = kernel_run_lock(cpu);
        if (!kernel_raw_lock_owned(lock)) kernel_raw_lock_acquire(lock, guard);
        if (cpu == __atomic_load_n(&task->cpu, __ATOMIC_ACQUIRE)) return cpu;
        if (guard->lock) kernel_raw_lock_release(guard);
    }
#else
    (void)guard;
    return task->cpu;
#endif
}

static inline int task_accounting_stayed(const struct kernel_task *task,
                                         const struct kernel_cpu *cpu)
{
#if BOAROS_USER_SMP
    /* A reader seeing a newly settled interval also sees the destination
     * CPU published before accounting_write_begin() on that CPU. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return cpu == __atomic_load_n(&task->cpu, __ATOMIC_RELAXED);
#else
    (void)task;
    (void)cpu;
    return 1;
#endif
}

uint64_t kernel_task_scheduled_ns(const struct kernel_task *task)
{
    KERNEL_RAW_SCOPE(domain, &kernel_wait_domain);
    for (;;) {
        struct kernel_raw_guard owner __attribute__((cleanup(kernel_raw_scope_release))) = {0};
        const struct kernel_cpu *cpu = task_accounting_cpu(task, &owner);
        uint64_t elapsed = __atomic_load_n(&task->scheduled_ticks, __ATOMIC_RELAXED);
        /* Only the protected switch writer changes owner and dispatch time. */
        if (cpu && cpu->accounting_owner == task)
            elapsed += accounting_counter() - cpu->accounting_dispatch_ticks;
        if (task_accounting_stayed(task, cpu)) return kernel_time_ticks_to_ns(elapsed);
    }
}

static void task_cpu_time(const struct kernel_task *task, const struct kernel_cpu *cpu,
                         uint64_t *user, uint64_t *system)
{
    for (;;) {
#if BOAROS_MAX_CPUS > 1
        uint64_t sequence = cpu ? __atomic_load_n(&cpu->accounting_sequence, __ATOMIC_ACQUIRE) : 0;
        if (sequence & 1U) continue;
#endif
        uint64_t u = __atomic_load_n(&task->usage.user_ns, __ATOMIC_RELAXED);
        uint64_t k = __atomic_load_n(&task->usage.kernel_ns, __ATOMIC_RELAXED);
        if (cpu && cpu->accounting_owner == task && !task->idle && task != cpu->idle) {
            uint64_t user_ticks = accounting_user_ticks(cpu);
            uint64_t system_ticks = __atomic_load_n(&cpu->accounting_kernel_ticks, __ATOMIC_RELAXED);
            uint64_t started = __atomic_load_n(&cpu->accounting_started_ticks, __ATOMIC_RELAXED);
            uint32_t mode = __atomic_load_n(&task->accounting_mode, __ATOMIC_RELAXED);
            uint64_t now = accounting_counter();
#if BOAROS_MAX_CPUS > 1
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (sequence != __atomic_load_n(&cpu->accounting_sequence, __ATOMIC_RELAXED)) continue;
#endif
            if (now < started) __builtin_trap();
            uint64_t elapsed = now - started;
            u += kernel_time_ticks_to_ns(user_ticks + (accounting_user_mode(mode) ? elapsed : 0));
            k += kernel_time_ticks_to_ns(system_ticks + (mode == ACCOUNT_KERNEL ? elapsed : 0));
        }
        *user = u;
        *system = k;
        return;
    }
}

void scheduler_task_cpu_time_locked(const struct kernel_task *task, uint64_t *user, uint64_t *system)
{
    for (;;) {
        struct kernel_raw_guard owner __attribute__((cleanup(kernel_raw_scope_release))) = {0};
        const struct kernel_cpu *cpu = task_accounting_cpu(task, &owner);
        task_cpu_time(task, cpu, user, system);
        if (task_accounting_stayed(task, cpu)) return;
    }
}
void kernel_cpu_account_user_trap_begin(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct kernel_task *task = cpu->accounting_owner;
    if (__builtin_expect(!task, 0)) {
        if (!accounting_initialize(cpu)) return;
        task = cpu->accounting_owner;
    }
    uint64_t now = accounting_write_begin_at_counter(cpu);
    uint64_t started = __atomic_load_n(&cpu->accounting_started_ticks, __ATOMIC_RELAXED);
    if (__builtin_expect(now < started, 0)) __builtin_trap();
    uint64_t elapsed = now - started;
    uint64_t *counter = task->accounting_mode == ACCOUNT_NICE
        ? &cpu->accounting_nice_ticks : &cpu->accounting_user_ticks;
    accounting_add(counter, elapsed);
    __atomic_store_n(&cpu->accounting_started_ticks, now, __ATOMIC_RELAXED);
    __atomic_store_n(&task->accounting_mode, ACCOUNT_KERNEL, __ATOMIC_RELAXED);
    accounting_write_end(cpu);
}
void kernel_cpu_account_trap_begin(struct kernel_cpu_account_scope *scope,int user,int interrupt)
{
    scope->task=0;
    if (!user && !interrupt) return;
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (!cpu->accounting_owner && !accounting_initialize(cpu)) return;
    struct kernel_task *task=cpu->accounting_owner;
    uint64_t now = accounting_write_begin_at_counter(cpu);
    if (user) {
        uint64_t *counter = task->accounting_mode == ACCOUNT_NICE
            ? &cpu->accounting_nice_ticks : &cpu->accounting_user_ticks;
        account_interval(cpu, now, counter);
    } else account_time(cpu, now);
    /* Synchronous traps stay in kernel accounting through return preparation.
     * Only an interrupt needs a saved mode and an end-of-handler transition. */
    if (interrupt) {
        scope->task = task;
        scope->restore_mode = user ? ACCOUNT_KERNEL : task->accounting_mode;
    }
    __atomic_store_n(&task->accounting_mode,interrupt ? ACCOUNT_INTERRUPT : ACCOUNT_KERNEL,__ATOMIC_RELAXED);
    accounting_write_end(cpu);
}
void kernel_cpu_account_interrupt_end(struct kernel_cpu_account_scope *scope)
{
    if (scope->task->accounting_mode==scope->restore_mode) return;
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (cpu->accounting_owner!=scope->task) __builtin_trap();
    accounting_write_begin(cpu);
    account_time(cpu,accounting_counter());
    __atomic_store_n(&scope->task->accounting_mode,scope->restore_mode,__ATOMIC_RELAXED);
    accounting_write_end(cpu);
}
void kernel_cpu_account_user_return(void)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_task *task = cpu->accounting_owner;
    if (__builtin_expect(!task, 0)) {
        if (!accounting_initialize(cpu)) __builtin_trap();
        task = cpu->accounting_owner;
    }
    uint64_t now = accounting_write_begin_at_counter(cpu);
    uint64_t started = __atomic_load_n(&cpu->accounting_started_ticks, __ATOMIC_RELAXED);
    if (__builtin_expect(now < started, 0)) __builtin_trap();
    accounting_add(&cpu->accounting_kernel_ticks, now - started);
    __atomic_store_n(&cpu->accounting_started_ticks, now, __ATOMIC_RELAXED);
    /* Only the published nice value determines this user-time bucket. */
    uint64_t priority = __atomic_load_n(&task->scheduling.execution_priority, __ATOMIC_RELAXED);
    _Static_assert(ACCOUNT_NICE - ACCOUNT_USER == 2, "branchless nice mode offset");
    uint32_t mode = ACCOUNT_USER + ((uint32_t)((int32_t)(priority >> 32) > 0) << 1);
    __atomic_store_n(&task->accounting_mode, mode, __ATOMIC_RELAXED);
    accounting_write_end(cpu);
}

static void cpu_statistics_read(const struct kernel_cpu *cpu, struct kernel_cpu_statistics *out)
{
    /* The scheduler locks pin accounting_owner. Trap writers only need the
     * local IRQ scope, and the sequence includes their active interval. */
    for (;;) {
#if BOAROS_MAX_CPUS > 1
        uint64_t sequence = __atomic_load_n(&cpu->accounting_sequence, __ATOMIC_ACQUIRE);
        if (sequence & 1U) continue;
#endif
        for (unsigned i = 0; i < KERNEL_CPU_TIME_COUNT; i++)
            out->ticks[i] = __atomic_load_n(&cpu->statistics.ticks[i], __ATOMIC_RELAXED);
        out->ticks[KERNEL_CPU_TIME_USER] += __atomic_load_n(&cpu->accounting_user_ticks, __ATOMIC_RELAXED);
        out->ticks[KERNEL_CPU_TIME_NICE] += __atomic_load_n(&cpu->accounting_nice_ticks, __ATOMIC_RELAXED);
        out->ticks[KERNEL_CPU_TIME_SYSTEM] += __atomic_load_n(&cpu->accounting_kernel_ticks, __ATOMIC_RELAXED);
        const struct kernel_task *task = cpu->accounting_owner;
        if (task) {
            uint64_t started = __atomic_load_n(&cpu->accounting_started_ticks, __ATOMIC_RELAXED);
            uint32_t mode = __atomic_load_n(&task->accounting_mode, __ATOMIC_RELAXED);
            unsigned bucket = mode == ACCOUNT_INTERRUPT ? KERNEL_CPU_TIME_IRQ :
                task->idle || task == cpu->idle ? KERNEL_CPU_TIME_IDLE :
                mode == ACCOUNT_USER ? KERNEL_CPU_TIME_USER :
                mode == ACCOUNT_NICE ? KERNEL_CPU_TIME_NICE : KERNEL_CPU_TIME_SYSTEM;
            out->ticks[bucket] += accounting_counter() - started;
        }
#if BOAROS_MAX_CPUS > 1
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (sequence != __atomic_load_n(&cpu->accounting_sequence, __ATOMIC_RELAXED)) continue;
#endif
        out->interrupts = __atomic_load_n(&cpu->statistics.interrupts, __ATOMIC_RELAXED);
        out->switches = cpu->statistics.switches;
        out->tasks = cpu->statistics.tasks;
        return;
    }
}

unsigned kernel_cpu_statistics_snapshot(struct kernel_cpu_statistics *statistics)
{
    unsigned online = 0;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    KERNEL_RUN_SET(runs);
    for (const struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next) {
#if BOAROS_MAX_CPUS > 1
        if (!kernel_cpu_online(cpu)) continue;
        unsigned index = cpu->logical_id;
#else
        unsigned index = 0;
#endif
        cpu_statistics_read(cpu, &statistics[index]);
        online |= 1U << index;
    }
    return online;
}

void kernel_scheduler_task_statistics(uint64_t *runnable, uint64_t *io_waiters)
{
    *runnable = 0;
    *io_waiters = 0;
    struct scheduler_task_cursor cursor;
    scheduler_task_cursor_begin(&cursor);
    while (cursor.task) {
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            const struct kernel_task *task = cursor.task;
            if (task->accounted && !task->idle) {
                unsigned state = __atomic_load_n(&task->state, __ATOMIC_RELAXED);
                if (state == KERNEL_THREAD_STATE_READY || state == KERNEL_THREAD_STATE_RUNNING)
                    (*runnable)++;
                if (state == KERNEL_THREAD_STATE_BLOCKED && kernel_wait_record_io_blocked(&task->wait))
                    (*io_waiters)++;
            }
        }
        scheduler_task_cursor_next(&cursor);
    }
}

void scheduler_usage_add(struct kernel_task_usage *to, const struct kernel_task_usage *from)
{
    to->user_ns += from->user_ns; to->kernel_ns += from->kernel_ns;
    to->minor_faults += from->minor_faults; to->major_faults += from->major_faults;
    to->voluntary += from->voluntary; to->involuntary += from->involuntary;
    to->read_bytes += from->read_bytes; to->write_bytes += from->write_bytes;
    to->rchar += from->rchar; to->wchar += from->wchar;
    to->syscr += from->syscr; to->syscw += from->syscw;
    to->cancelled_write_bytes += from->cancelled_write_bytes;
    if (to->maxrss_pages < from->maxrss_pages) to->maxrss_pages = from->maxrss_pages;
}

void scheduler_usage_thread_locked(const struct kernel_task *task, struct kernel_task_usage *usage)
{
    for (;;) {
        struct kernel_raw_guard owner __attribute__((cleanup(kernel_raw_scope_release))) = {0};
        const struct kernel_cpu *cpu = task_accounting_cpu(task, &owner);
        *usage = (struct kernel_task_usage){
            .minor_faults = __atomic_load_n(&task->usage.minor_faults, __ATOMIC_RELAXED),
            .major_faults = __atomic_load_n(&task->usage.major_faults, __ATOMIC_RELAXED),
            .read_bytes = __atomic_load_n(&task->usage.read_bytes, __ATOMIC_RELAXED),
            .write_bytes = __atomic_load_n(&task->usage.write_bytes, __ATOMIC_RELAXED),
            .rchar = __atomic_load_n(&task->usage.rchar, __ATOMIC_RELAXED),
            .wchar = __atomic_load_n(&task->usage.wchar, __ATOMIC_RELAXED),
            .syscr = __atomic_load_n(&task->usage.syscr, __ATOMIC_RELAXED),
            .syscw = __atomic_load_n(&task->usage.syscw, __ATOMIC_RELAXED),
            .cancelled_write_bytes = __atomic_load_n(&task->usage.cancelled_write_bytes, __ATOMIC_RELAXED),
            .maxrss_pages = task->usage.maxrss_pages,
            .voluntary = __atomic_load_n(&task->usage.voluntary, __ATOMIC_RELAXED),
            .involuntary = __atomic_load_n(&task->usage.involuntary, __ATOMIC_RELAXED),
        };
        task_cpu_time(task, cpu, &usage->user_ns, &usage->kernel_ns);
        if (task_accounting_stayed(task, cpu)) return;
    }
}

void scheduler_usage_save_mm(struct kernel_task *task)
{
    if (task->mm.state != KERNEL_MM_LIVE && task->mm.state != KERNEL_MM_CLEANUP) return;
    uint64_t peak = kernel_mm_peak_resident_pages(&task->mm);
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    if (task->usage.maxrss_pages < peak) task->usage.maxrss_pages = peak;
}

/* 显式group容器由调用者借用。退出/exec可清除其group_leader；
 * 此时只读该容器已保留的数值，由PID查询者检查身份并决定重试。 */
void scheduler_group_usage_snapshot(struct kernel_task *leader, int children,
                                   struct kernel_task_usage *usage)
{
    struct scheduler_group_cursor cursor = {0};
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        *usage = leader->limits ? leader->limits->dead_usage : (struct kernel_task_usage){0};
        if (children && leader->limits) scheduler_usage_add(usage, &leader->limits->child_usage);
        if (leader->group_members <= 1 || leader->retirement || leader->group_leader != leader) {
            struct kernel_task_usage own;
            scheduler_usage_thread_locked(leader, &own);
            scheduler_usage_add(usage, &own);
            return;
        }
        scheduler_task_get_locked(leader);
        cursor.leader = cursor.task = leader;
        cursor.epoch = leader->group_epoch;
    }
    uint64_t epoch = UINT64_MAX;
    while (cursor.task) {
        struct kernel_task *member = cursor.task;
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            if (epoch != cursor.epoch) {
                *usage = leader->limits ? leader->limits->dead_usage : (struct kernel_task_usage){0};
                if (children && leader->limits) scheduler_usage_add(usage, &leader->limits->child_usage);
                epoch = cursor.epoch;
            }
            if (leader->group_epoch == cursor.epoch && member->group_leader == leader) {
                struct kernel_task_usage part;
                scheduler_usage_thread_locked(member, &part);
                scheduler_usage_add(usage, &part);
            }
        }
        scheduler_group_cursor_next(&cursor);
    }
    scheduler_group_cursor_end(&cursor);
}

/* 数值快照不触及MM句柄，CPU时钟和times可在发起CPU查询。 */
void scheduler_usage_snapshot(const struct kernel_task *task, int who,
                              struct kernel_task_usage *usage)
{
    struct kernel_task *leader;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        leader = task->group_leader;
        if (!leader) __builtin_trap();
        if (who == -1) { *usage = leader->limits ? leader->limits->child_usage : (struct kernel_task_usage){0}; return; }
        if (who == 1) {
            scheduler_usage_thread_locked(task, usage);
            uint64_t peak = leader->limits ? leader->limits->dead_usage.maxrss_pages : 0;
            if (peak < leader->usage.maxrss_pages) peak = leader->usage.maxrss_pages;
            if (usage->maxrss_pages < peak) usage->maxrss_pages = peak;
            return;
        }
    }
    scheduler_group_usage_snapshot(leader, who == -2, usage);
}

/* CPU0与IRQ关闭保证借用中的task MM句柄不会被cleanup并发move/release；
 * MM raw只固定页计数，没有分配、I/O或等待。MM与调度域分别取锁。 */
void scheduler_usage_snapshot_mm(const struct kernel_task *task, int who,
                                 struct kernel_task_usage *usage)
{
    scheduler_usage_snapshot(task, who, usage);
    if (who == -1) return;
    if (who == 1) {
        if (task->mm.state == KERNEL_MM_LIVE) {
            uint64_t peak = kernel_mm_peak_resident_pages(&task->mm);
            if (usage->maxrss_pages < peak) usage->maxrss_pages = peak;
        }
        return;
    }
    struct scheduler_group_cursor cursor;
    scheduler_group_cursor_begin(task->group_leader, &cursor);
    while (cursor.task) {
        if (cursor.task->mm.state == KERNEL_MM_LIVE) {
            uint64_t peak = kernel_mm_peak_resident_pages(&cursor.task->mm);
            if (usage->maxrss_pages < peak) usage->maxrss_pages = peak;
        }
        scheduler_group_cursor_next(&cursor);
    }
    scheduler_group_cursor_end(&cursor);
}

void scheduler_usage_format(const struct kernel_task_usage *usage, struct kernel_linux_rusage *r)
{
    *r = (struct kernel_linux_rusage){
        .ru_utime = {(int64_t)(usage->user_ns / 1000000000U), (int64_t)(usage->user_ns % 1000000000U / 1000U)},
        .ru_stime = {(int64_t)(usage->kernel_ns / 1000000000U), (int64_t)(usage->kernel_ns % 1000000000U / 1000U)},
        .ru_maxrss = (int64_t)(usage->maxrss_pages * (BOAROS_PAGE_SIZE / 1024U)),
        .ru_minflt = (int64_t)usage->minor_faults, .ru_majflt = (int64_t)usage->major_faults,
        .ru_nvcsw = (int64_t)usage->voluntary, .ru_nivcsw = (int64_t)usage->involuntary,
        .ru_inblock = (int64_t)(usage->read_bytes / 512U), .ru_oublock = (int64_t)(usage->write_bytes / 512U),
    };
}

int kernel_task_getrusage(struct kernel_task *task, int32_t who, struct kernel_linux_rusage *r)
{
    if (who != 0 && who != 1 && who != -1) return -KERNEL_EINVAL;
    bool local = (who == -1) || (who == 1 && task == kernel_task_current());
    if (!local && who == 0 && task == kernel_task_current()) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        struct kernel_task *leader = task->group_leader;
        local = leader == task && leader->group_members <= 1U;
    }
    if (local) {
        struct kernel_task_usage usage = {0};
        scheduler_usage_snapshot(task, who, &usage);
        if (who != -1 && task->mm.state == KERNEL_MM_LIVE) {
            uint64_t peak = kernel_mm_peak_resident_pages(&task->mm);
            if (usage.maxrss_pages < peak) usage.maxrss_pages = peak;
        }
        scheduler_usage_format(&usage, r);
        return 0;
    }
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_IRQ_SCOPE(irq);
    struct kernel_task_usage usage = {0};
    scheduler_usage_snapshot_mm(task, who, &usage);
    scheduler_usage_format(&usage, r);
    return 0;
}

static struct kernel_task *io_account_task(void)
{
    struct kernel_task *task = kernel_io_context_current()->account_task;
    if (!task) task = kernel_task_current();
    return task && task->arch.user_mode ? task : 0;
}
void kernel_task_account_read(uint64_t bytes)
{
    struct kernel_task *task = io_account_task();
    if (task) __atomic_fetch_add(&task->usage.read_bytes, bytes, __ATOMIC_RELAXED);
}
void kernel_task_account_write(uint64_t bytes)
{
    struct kernel_task *task = io_account_task();
    if (task) __atomic_fetch_add(&task->usage.write_bytes, bytes, __ATOMIC_RELAXED);
}
void kernel_task_account_cancelled_write(uint64_t bytes)
{
    struct kernel_task *task = io_account_task();
    if (task) __atomic_fetch_add(&task->usage.cancelled_write_bytes, bytes, __ATOMIC_RELAXED);
}

void kernel_task_account_io_return(struct kernel_task *task, int64_t completed, unsigned directions)
{
    if (completed < 0 && !(directions & KERNEL_IO_ACCOUNT_VECTOR)) return;
    /* Only the task returning this system call writes its character and call
     * counters. Remote proc queries take atomic snapshots of these values. */
#define ACCOUNT_CALL(field, value) \
    __atomic_store_n(&task->usage.field, \
        __atomic_load_n(&task->usage.field, __ATOMIC_RELAXED) + (value), __ATOMIC_RELAXED)
    if (directions & KERNEL_IO_ACCOUNT_READ) {
        if (completed > 0) ACCOUNT_CALL(rchar, (uint64_t)completed);
        ACCOUNT_CALL(syscr, 1);
    }
    if (directions & KERNEL_IO_ACCOUNT_WRITE) {
        if (completed > 0) ACCOUNT_CALL(wchar, (uint64_t)completed);
        ACCOUNT_CALL(syscw, 1);
    }
#undef ACCOUNT_CALL
}
uint64_t kernel_task_read_bytes(const struct kernel_task *task)
{ return task ? __atomic_load_n(&task->usage.read_bytes, __ATOMIC_RELAXED) : 0; }
void kernel_task_account_fault(struct kernel_task *task, int major)
{
    if (!task || !task->arch.user_mode) return;
    __atomic_fetch_add(major ? &task->usage.major_faults : &task->usage.minor_faults,
                       1, __ATOMIC_RELAXED);
}
