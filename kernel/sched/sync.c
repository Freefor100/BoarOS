#include <arch/context.h>
#include <arch/timer.h>
#if defined(__loongarch__) && BOAROS_MAX_CPUS > 1
#include <arch/loongarch/smp.h>
#endif
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/wait_internal.h>
#include "private.h"

struct kernel_lock_waiter {
    struct kernel_lock_waiter *next;
    struct kernel_io_context *owner;
    unsigned write, granted;
    struct kernel_wait_token token;
#if BOAROS_USER_SMP
    struct kernel_lock_offer *offer;
#endif
#if BOAROS_COST_DIAGNOSTICS
    uint64_t grant_ticks;
#endif
};
struct kernel_io_context *kernel_io_context_current(void)
{
    /* I/O ownership follows the executing stack/tp, including the interval
     * after cpu.current publishes the next task but before the stack switch.
     * It needs no borrowed CPU record or interrupt-masked task lookup. */
    struct kernel_task *task = arch_current_thread_get();
    return task ? &task->io_context : kernel_cpu_current()->bootstrap_io;
}

void kernel_rwlock_init(struct kernel_rwlock *lock, uint32_t rank, uintptr_t key)
{
    *lock = (struct kernel_rwlock){0};
    kernel_rwlock_init_zeroed(lock, rank, key);
}

static inline struct kernel_raw_lock *lock_metadata(struct kernel_rwlock *lock)
{
    return lock->shared_metadata ? lock->shared_metadata : &lock->metadata;
}
/* The object lock protects both the FIFO position and later wait registration. */
static __attribute__((noinline)) void enqueue_waiter(struct kernel_rwlock *lock,
    struct kernel_lock_waiter *waiter)
{
    if (BOAROS_MAX_CPUS == 1 &&
        kernel_wait_prepare(&lock->waiters, 0, 0, &waiter->token) != KERNEL_SCHEDULER_STATUS_OK)
        __builtin_trap();
    if (lock->pending_tail) lock->pending_tail->next = waiter;
    else lock->pending_head = waiter;
    lock->pending_tail = waiter;
}
#if BOAROS_MAX_CPUS > 1
static uint64_t queued_spin_budget(struct kernel_rwlock *lock,struct kernel_lock_waiter *waiter)
{
    /* Count only the prefix that could run alongside the writer. Each
     * waiter polls its own grant, in the same order as sleeping waiters. */
    unsigned depth = 0;
    if (lock->pending_head != waiter) {
        for (const struct kernel_lock_waiter *w = lock->pending_head; w && w != waiter; w = w->next)
            if (++depth + 2U > BOAROS_MAX_CPUS) return 0;
    }
#if BOAROS_USER_SMP
    /* CPU records are published once and never unlinked. Object metadata
     * pins the writer until release. Never follow a foreign task pointer
     * merely because it appeared in a remote CPU's current slot. */
    struct kernel_cpu *first=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);
#else
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_cpu *first=scheduler.cpus;
#endif
    unsigned online=0;
    unsigned local=kernel_cpu_current()->logical_id;
    int running_writer=0;
    for(struct kernel_cpu *cpu=first;cpu;cpu=cpu->scheduler_next) {
        if(!kernel_cpu_online(cpu))continue;
        online++;
        struct kernel_task *task=__atomic_load_n(&cpu->current,__ATOMIC_ACQUIRE);
        if (lock->writer && cpu->logical_id!=local && task &&
            (uintptr_t)task+__builtin_offsetof(struct kernel_task,io_context)==(uintptr_t)lock->writer &&
            __atomic_load_n(&task->state,__ATOMIC_RELAXED)==KERNEL_THREAD_STATE_RUNNING &&
            __atomic_load_n(&task->wait.on_cpu,__ATOMIC_RELAXED)) running_writer=1;
        if (running_writer && depth+2U<=online) return UINT64_C(1000000);
    }
    /* CPU current can name the next stack before its switch. This snapshot
     * only selects a bounded wait, never grants ownership or pins that task. */
    if (online < 2U || depth + 2U > online) return 0;
    /* This writer already owns the FIFO grant, and an idle remote CPU can
     * run it next. Let the queued writers keep polling through the handoff. */
    const struct kernel_task *woken = lock->woken_writer;
    if (woken && __atomic_load_n(&woken->state,__ATOMIC_RELAXED)==KERNEL_THREAD_STATE_READY &&
        !__atomic_load_n(&woken->wait.on_cpu,__ATOMIC_RELAXED)) {
        const struct kernel_cpu *target = __atomic_load_n(&woken->ready_cpu,__ATOMIC_ACQUIRE);
        if (target && target->logical_id != local && kernel_cpu_online(target) &&
            __atomic_load_n(&target->current,__ATOMIC_ACQUIRE) == target->idle)
            return UINT64_C(1000000);
    }
    /* A short reader has no writer identity to poll. Allow the same
     * bounded FIFO handoff while the readers finish their snapshots. */
    if (lock->readers && lock->short_reads) return UINT64_C(1000000);
    return (depth && !lock->readers) ? 0 : UINT64_C(50000);
}
static void poll_grant(struct kernel_rwlock *lock,struct kernel_lock_waiter *waiter,
    struct kernel_raw_guard *metadata,uintptr_t irq,uint64_t budget)
{
    if (!budget) return;
    COST_SCOPE(spin_cost, LOCK_SPIN_TICKS);
    kernel_raw_lock_release(metadata);
    arch_interrupt_restore(irq);
    uint64_t now=kernel_time_monotonic_ns(),deadline;
    if(now<=UINT64_MAX-budget && kernel_time_deadline_from_monotonic(
        now+budget,&deadline)==KERNEL_TIME_STATUS_OK) {
        /* Poll the private grant on every iteration. Only the decision
         * to switch from polling to sleep needs a clock sample. */
        unsigned polls=0;
        while (!__atomic_load_n(&waiter->granted,__ATOMIC_ACQUIRE)) {
            if (!(polls++ & 31U) && (int64_t)(arch_time_read()-deadline)>=0) break;
#if defined(__loongarch__)
            /* The writer may be waiting for this CPU to invalidate a
             * translation before returning a page and releasing the lock. */
            if (!(irq & ARCH_INTERRUPT_ENABLE_MASK) &&
                (__atomic_load_n(&kernel_cpu_current()->events,__ATOMIC_ACQUIRE) & LA_IPI_TLB))
                la_smp_poll_fences();
#endif
        }
    }
    (void)arch_interrupt_save();
    kernel_raw_lock_acquire(lock_metadata(lock), metadata);
}

/* The preceding writer still owns the lock. Only wake the new head when
 * there is an idle CPU to overlap its dispatch with the current operation.
 * The waiting stack owns a copy of this token, which it must finish even
 * if the real grant arrives before it leaves kernel_wait_park(). */
static inline void prepare_next_writer(struct kernel_lock_waiter *head)
{
    if (!head || !head->write || !head->token.task) return;
    struct kernel_cpu *cpu=__atomic_load_n(&head->token.task->cpu,__ATOMIC_ACQUIRE);
    if (!cpu || cpu==kernel_cpu_current() || !kernel_cpu_online(cpu) || !cpu->idle ||
        __atomic_load_n(&cpu->current,__ATOMIC_ACQUIRE)!=cpu->idle) return;
    if (kernel_wait_notify(&head->token,KERNEL_WAIT_WOKEN)!=KERNEL_SCHEDULER_STATUS_OK)
        __builtin_trap();
    head->token.task=NULL;
}
#endif
/* The FIFO entry lives on this stack. Return with the object lock held. */
static __attribute__((noinline)) uint64_t acquire_waiter(struct kernel_rwlock *lock,
    struct kernel_io_context *owner, int write, struct kernel_raw_guard *metadata,uintptr_t irq,
    struct kernel_lock_offer *offer
#if BOAROS_COST_DIAGNOSTICS
    , unsigned rank, enum kernel_cost_metric metric
#endif
    )
{
    struct kernel_lock_waiter waiter = {.owner = owner, .write = write};
#if BOAROS_USER_SMP
    waiter.offer=offer;
    if (offer) offer->queued=true;
#else
    (void)offer;
#endif
    enqueue_waiter(lock, &waiter);
#if BOAROS_MAX_CPUS > 1
    const bool direct=lock->pipeline_writers && write;
    if (!direct || lock->pending_head==&waiter)
        poll_grant(lock,&waiter,metadata,irq,queued_spin_budget(lock,&waiter));
#else
    (void)irq;
    const bool direct=false;
#endif
    while (!waiter.granted) {
#if BOAROS_MAX_CPUS > 1
        /* Both early wake and grant address directory writers through the
         * FIFO token. A second list entry on the generic queue is redundant.
         * Publish a fresh generation under metadata on each retry. */
        if (kernel_wait_prepare(direct ? NULL : &lock->waiters, 0, 0, &waiter.token) !=
            KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
#endif
        struct kernel_wait_token parked = waiter.token;
        kernel_raw_lock_release(metadata);
        enum kernel_wait_wake_reason reason;
#if BOAROS_COST_DIAGNOSTICS
        uint64_t cost_irq=kernel_cost_lock();
        struct kernel_cost_task *task = kernel_cost_current();
        if (task) {
            if (task->wait_flags & 1) kernel_cost_add((enum kernel_cost_metric)(metric+4),1);
            task->wait_flags &= (uint8_t)~1U; task->wait_rank = (uint8_t)(rank+1);
        }
        kernel_cost_add((enum kernel_cost_metric)(metric+2),1);
        kernel_cost_unlock(cost_irq);
#endif
        /* Finish the local copy. The grant can arrive while this wake is
         * being consumed, before the waiter reacquires metadata. */
        if (direct) {
            if (kernel_wait_park_and_finish(&parked, &reason)) __builtin_trap();
        } else if (kernel_wait_park(&parked, &reason) || kernel_wait_finish(&parked))
            __builtin_trap();
        kernel_raw_lock_acquire(lock_metadata(lock), metadata);
#if BOAROS_MAX_CPUS > 1
        /* An early notification never grants the lock. Poll only while
         * first in line, then register a fresh token if the writer stalls. */
        if (!waiter.granted && !waiter.token.task)
            poll_grant(lock,&waiter,metadata,irq,queued_spin_budget(lock,&waiter));
#endif
        if (BOAROS_MAX_CPUS == 1 && !waiter.granted &&
            kernel_wait_prepare(&lock->waiters, 0, 0, &waiter.token) !=
            KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    }
    /* 资格授予同时摘pending；局部waiter不得逃出慢路径的存活区间。 */
    if (lock->pending_head == &waiter || lock->pending_tail == &waiter) __builtin_trap();
#if BOAROS_COST_DIAGNOSTICS
#if BOAROS_USER_SMP
    if (waiter.offer && waiter.offer->completed) return 0;
#endif
    COST_SAMPLE(LOCK_GRANT_RUN_TICKS, kernel_cost_clock() - waiter.grant_ticks);
    return waiter.grant_ticks;
#else
    return 0;
#endif
}

static inline void grant_available(struct kernel_rwlock *lock,
    struct kernel_io_context *owner, int write)
{
    if (write) lock->writer = owner;
    else {
        if (lock->readers == UINT32_MAX) __builtin_trap();
        lock->readers++;
    }
}

static inline void install_guard(struct kernel_rwlock *lock,
    struct kernel_lock_guard *guard, struct kernel_io_context *owner, int write)
{
    *guard = (struct kernel_lock_guard){.lock=lock, .owner=owner,
        .previous=owner->locks, .write=write};
    owner->locks = guard;
}

static inline __attribute__((always_inline)) int acquire_with_metadata(
    struct kernel_rwlock *lock, struct kernel_lock_guard *guard, int write, int try_only,
    struct kernel_raw_guard *retained, struct kernel_lock_offer *submission)
{
    const int metadata_held = retained && retained->lock;
    if (metadata_held && (retained->previous || retained->previous_depth ||
        retained->lock!=lock_metadata(lock))) __builtin_trap();
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    uintptr_t local_irq = retained ? 0 : arch_interrupt_save();
    if (!metadata_held) kernel_assert_can_block_local();
#else
    if (!metadata_held) kernel_assert_can_block();
#endif
    COST_SCOPE(acquire_cost, OPERATION_TICKS);
    struct kernel_io_context *owner = kernel_io_context_current();
    if (!lock || !guard || guard->lock || !lock->waiters.initialized) __builtin_trap();
    /* Held keys increase strictly. The top check also rejects reacquiring
     * any earlier lock, so acquisition never needs another full-stack scan. */
    if (owner->locks) {
        const struct kernel_rwlock *outer = owner->locks->lock;
        if (outer->rank > lock->rank ||
            (outer->rank == lock->rank && outer->key >= lock->key)) __builtin_trap();
    }
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    /* No other CPU can touch metadata, and the immediate grant cannot sleep. */
    if (!retained) {
        int available = !kernel_rwlock_busy_locked(lock, write);
        if (available) {
            grant_available(lock, owner, write);
            install_guard(lock, guard, owner, write);
        }
        arch_interrupt_restore(local_irq);
        if (available || try_only) return available;
    }
#endif
#if BOAROS_COST_DIAGNOSTICS
    unsigned rank = kernel_cost_rank(lock->rank);
    enum kernel_cost_metric metric = kernel_cost_lock_metric(rank);
    uint64_t wait_start = kernel_cost_clock();
    kernel_cost_add(metric,1);
#endif
    struct kernel_raw_guard local_metadata;
    local_metadata.lock=NULL;
    struct kernel_raw_guard *metadata = retained ? retained : &local_metadata;
    if (!metadata_held) kernel_raw_lock_acquire(lock_metadata(lock), metadata);
    int busy = kernel_rwlock_busy_locked(lock, write);
    if (try_only && busy) {
        kernel_raw_lock_release(metadata);
        return 0;
    }
#if BOAROS_COST_DIAGNOSTICS
    uint64_t grant_ticks;
#endif
    uintptr_t irq=metadata->interrupts;
    if (busy) {
        /* Only the queued path keeps IRQ disabled between metadata scopes.
         * The uncontended path reuses the raw guard's one IRQ transition. */
        metadata->interrupts=irq & ~ARCH_INTERRUPT_ENABLE_MASK;
        uint64_t granted=acquire_waiter(lock,owner,write,metadata,irq,submission
#if BOAROS_COST_DIAGNOSTICS
            ,rank,metric
#endif
        );
#if BOAROS_COST_DIAGNOSTICS
        grant_ticks=granted;
#else
        (void)granted;
#endif
#if BOAROS_USER_SMP
        if (submission && submission->completed) {
            kernel_raw_lock_release(metadata);
#if BOAROS_COST_DIAGNOSTICS
            struct kernel_cost_task *task=kernel_cost_current();
            if (task) { task->wait_rank=0; task->wait_flags&=(uint8_t)~1U; }
#endif
            arch_interrupt_restore(irq);
            return 0;
        }
#endif
#if BOAROS_MAX_CPUS > 1
        if (write) lock->woken_writer = NULL;
#endif
    } else {
        grant_available(lock, owner, write);
#if BOAROS_COST_DIAGNOSTICS
        grant_ticks = kernel_cost_clock();
#endif
    }
    /* The raw unlock may enable IRQ/preemption: publish the actual owner
     * chain first, not in a second surrounding IRQ-disabled region. */
    install_guard(lock, guard, owner, write);
    if (retained) {
        metadata->interrupts = irq;
        return 1;
    }
    kernel_raw_lock_release(metadata);
#if BOAROS_COST_DIAGNOSTICS
    uint64_t cost_irq=kernel_cost_lock();
    struct kernel_cost_task *task = kernel_cost_current();
    if (task) { task->wait_rank = 0; task->wait_flags &= (uint8_t)~1U; }
    kernel_cost_add((enum kernel_cost_metric)(metric+1),1);
    kernel_cost_sample((enum kernel_cost_metric)(metric+5),grant_ticks-wait_start);
    struct kernel_cost_scope hold = kernel_cost_enter((enum kernel_cost_metric)(metric+6));
    guard->cost_start = grant_ticks; guard->cost_registered = hold.actor != 0;
    kernel_cost_unlock(cost_irq);
#endif
    if (busy) arch_interrupt_restore(irq);
    return 1;
}
static int acquire(struct kernel_rwlock *lock, struct kernel_lock_guard *guard, int write, int try_only)
{ return acquire_with_metadata(lock, guard, write, try_only, NULL, NULL); }
#if !BOAROS_COST_DIAGNOSTICS
int kernel_rwlock_try_read_metadata(struct kernel_rwlock *lock, struct kernel_lock_guard *guard,
    struct kernel_raw_guard *metadata)
{
    return acquire_with_metadata(lock, guard, 0, 1, metadata, NULL);
}
void kernel_mutex_lock_metadata(struct kernel_mutex *mutex, struct kernel_lock_guard *guard,
    struct kernel_raw_guard *metadata)
{
    (void)acquire_with_metadata(&mutex->lock, guard, 1, 0, metadata, NULL);
}
#endif
int kernel_rwlock_try_read(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{ return acquire(lock, guard, 0, 1); }
int kernel_rwlock_try_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{ return acquire(lock, guard, 1, 1); }
int kernel_rwlock_try_upgrade(struct kernel_lock_guard *guard)
{
    struct kernel_io_context *owner=kernel_io_context_current();
    if (!guard || !guard->lock || guard->owner!=owner || owner->locks!=guard || guard->write)
        __builtin_trap();
    struct kernel_rwlock *lock=guard->lock;
    KERNEL_RAW_SCOPE(metadata,lock_metadata(lock));
    if (lock->readers!=1 || lock->pending_head || lock->handoff_owner) return 0;
    lock->readers=0;
    lock->writer=owner;
    guard->write=1;
    return 1;
}
void kernel_rwlock_read(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{ (void)acquire(lock, guard, 0, 0); }
void kernel_rwlock_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{ (void)acquire(lock, guard, 1, 0); }

#if BOAROS_USER_SMP
void kernel_rwlock_write_offer(struct kernel_rwlock *lock,struct kernel_lock_guard *guard,
                               struct kernel_lock_offer *offer)
{
    *offer=(struct kernel_lock_offer){0};
    (void)acquire_with_metadata(lock,guard,1,0,NULL,offer);
}

/* Stack waiters cannot leave the FIFO while this writer owns the lock.
 * A reader or an ordinary writer is an ordering boundary. */
unsigned kernel_rwlock_peek_offers(struct kernel_lock_guard *guard,
    struct kernel_lock_offer **offers,unsigned limit)
{
    struct kernel_rwlock *lock=guard->lock;
    unsigned n=0;
    KERNEL_RAW_SCOPE(metadata,lock_metadata(lock));
    struct kernel_lock_waiter *w=lock->pending_head;
    for (;w && n<limit && w->offer;w=w->next)
        offers[n++]=w->offer;
    return n;
}

void kernel_rwlock_prepare_successor(struct kernel_lock_guard *guard,unsigned count)
{
    struct kernel_rwlock *lock=guard->lock;
    KERNEL_RAW_SCOPE(metadata,lock_metadata(lock));
    /* The borrowed prefix is stable until complete_offers(). The next
     * writer can have arrived while the holder was preparing the edit. */
    struct kernel_lock_waiter *w=lock->pending_head;
    while (count--) w=w->next;
    prepare_next_writer(w);
}

void kernel_rwlock_complete_offers(struct kernel_lock_guard *guard,
    struct kernel_lock_offer **offers,unsigned count)
{
    struct kernel_rwlock *lock=guard->lock;
    KERNEL_RAW_SCOPE(metadata,lock_metadata(lock));
    for (unsigned i=0;i<count;i++) {
        struct kernel_lock_waiter *w=lock->pending_head;
        if (!w || w->offer!=offers[i]) __builtin_trap();
        lock->pending_head=w->next;
        if (!w->next) lock->pending_tail=NULL;
        w->offer->completed=true;
        __atomic_store_n(&w->granted,1,__ATOMIC_RELEASE);
        if (w->token.task && kernel_wait_notify(&w->token,KERNEL_WAIT_WOKEN)) __builtin_trap();
    }
}
#endif

static inline void drop_grant(struct kernel_rwlock *lock,
    struct kernel_lock_guard *guard, struct kernel_io_context *owner)
{
    if (guard->write) {
        if (lock->writer != owner || lock->readers) __builtin_trap();
        lock->writer = 0;
    } else {
        if (lock->writer || !lock->readers) __builtin_trap();
        lock->readers--;
    }
    owner->locks = guard->previous;
    *guard = (struct kernel_lock_guard){0};
}

static inline struct kernel_io_context *release_owner(const struct kernel_lock_guard *guard)
{
    struct kernel_io_context *owner = kernel_io_context_current();
    if (!guard || !guard->lock || guard->owner != owner || owner->locks != guard)
        __builtin_trap();
    return owner;
}

#if !BOAROS_COST_DIAGNOSTICS
int kernel_mutex_try_release_metadata(struct kernel_lock_guard *guard,
    const struct kernel_raw_guard *metadata)
{
    struct kernel_io_context *owner = release_owner(guard);
    struct kernel_rwlock *lock = guard->lock;
    if (!guard->write || metadata->lock != lock_metadata(lock)) __builtin_trap();
    if (lock->pending_head) return 0;
    drop_grant(lock, guard, owner);
    return 1;
}
#endif

/* Keep the FIFO wakeup loop and its register spills off the uncontended
 * release path. The caller holds metadata on both entry and return. */
static __attribute__((noinline)) void grant_waiters(struct kernel_rwlock *lock,
    struct kernel_io_context *owner, struct kernel_raw_guard *metadata)
{
    lock->handoff_owner = owner;
    struct kernel_lock_waiter *boundary = lock->pending_tail;
    for (;;) {
        for (unsigned n = 0; n < 16; n++) {
            struct kernel_lock_waiter *next = lock->pending_head;
            if (!next) __builtin_trap();
            lock->pending_head = next->next;
            if (!lock->pending_head) lock->pending_tail = 0;
            if (next->write) {
                if (lock->readers || lock->writer) __builtin_trap();
                lock->writer = next->owner;
#if BOAROS_MAX_CPUS > 1
                lock->woken_writer = next->token.task;
#endif
            } else {
                if (lock->readers == UINT32_MAX) __builtin_trap();
                lock->readers++;
            }
#if BOAROS_COST_DIAGNOSTICS
            next->grant_ticks = kernel_cost_clock();
#endif
            __atomic_store_n(&next->granted,1,__ATOMIC_RELEASE);
            /* A polling waiter observes the grant directly. */
            if ((BOAROS_MAX_CPUS == 1 || next->token.task) &&
                kernel_wait_notify(&next->token, KERNEL_WAIT_WOKEN) != KERNEL_SCHEDULER_STATUS_OK)
                __builtin_trap();
#if BOAROS_MAX_CPUS > 1
            if (next->write && lock->pipeline_writers) {
                struct kernel_lock_waiter *head=lock->pending_head;
#if BOAROS_USER_SMP
                if (!next->offer || !head || !head->offer)
#endif
                    prepare_next_writer(head);
            }
#endif
            if (next->write || next == boundary || (lock->pending_head && lock->pending_head->write)) {
                lock->handoff_owner = 0;
                return;
            }
        }
        kernel_raw_lock_release(metadata);
        /* handoff_owner keeps the FIFO boundary while raw unlock/lock
         * restores the caller's IRQ state between bounded segments. */
        kernel_raw_lock_acquire(lock_metadata(lock), metadata);
        if (lock->handoff_owner != owner) __builtin_trap();
    }
}

/* RV/LA 函数体不足 1 KiB；入口对齐避免频繁释放时跨代码页拆分短指令序列。 */
__attribute__((aligned(1024))) void kernel_lock_release(struct kernel_lock_guard *guard)
{
    struct kernel_io_context *owner = release_owner(guard);
    struct kernel_rwlock *lock = guard->lock;
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    uintptr_t local_irq = arch_interrupt_save();
    int empty = !lock->pending_head;
    if (empty) drop_grant(lock, guard, owner);
    arch_interrupt_restore(local_irq);
    if (empty) return;
#endif
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_scope hold = {
        .start=guard->cost_start,
        .actor=guard->cost_registered ? kernel_cost_current() : 0,
        .metric=(enum kernel_cost_metric)(kernel_cost_lock_metric(kernel_cost_rank(lock->rank))+6)};
    uint64_t released;
#endif
    struct kernel_raw_guard metadata;
    metadata.lock=NULL;
    struct kernel_raw_lock *state_lock = lock_metadata(lock);
    kernel_raw_lock_acquire(state_lock, &metadata);
    drop_grant(lock, guard, owner);
#if BOAROS_COST_DIAGNOSTICS
    released = kernel_cost_clock();
#endif
    if (!lock->writer && !lock->readers && !lock->handoff_owner && lock->pending_head)
        grant_waiters(lock, owner, &metadata);
    kernel_raw_lock_release(&metadata);
#if BOAROS_COST_DIAGNOSTICS
    /* Qualification has ended; observer publication must not extend its hold. */
    kernel_cost_leave_at(&hold,released);
#endif
}

int kernel_lock_held(const struct kernel_rwlock *lock, int write)
{
    for (struct kernel_lock_guard *g = kernel_io_context_current()->locks; g; g = g->previous) {
        if (g->lock == lock) {
            if (write && !g->write) __builtin_trap();
            return 1;
        }
        /* acquire enforces strictly increasing (rank,key). Earlier guards
         * cannot own a lock ordered above this one. */
        if (g->lock->rank < lock->rank ||
            (g->lock->rank == lock->rank && g->lock->key <= lock->key)) break;
    }
    return 0;
}
