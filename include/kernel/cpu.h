#ifndef BOAROS_KERNEL_CPU_H
#define BOAROS_KERNEL_CPU_H
#include <arch/context.h>
#include <arch/switch_context.h>
#include <kernel/accounting.h>
#include <kernel/sched_policy.h>
#include <kernel/cpu_config.h>
#include <kernel/cost.h>
#if BOAROS_MAX_CPUS > 1
#include <kernel/sched_runqueue.h>
#endif
#include <stdint.h>

#define KERNEL_CPU_INITIALIZED UINT32_C(0x43505531)
struct kernel_task;
struct kernel_io_context;
struct kernel_raw_guard;
#if BOAROS_MAX_CPUS > 1
struct kernel_cpu_notification_batch {
    struct kernel_cpu *cpu;
    uintptr_t interrupts;
    uint32_t previous_depth, targets;
};
enum kernel_cpu_state {
    KERNEL_CPU_PREPARED = 1, KERNEL_CPU_STARTING, KERNEL_CPU_ONLINE,
    KERNEL_CPU_QUIESCING, KERNEL_CPU_STOPPED
};
#endif
/* CPU本地借用须处于IRQ关闭或禁止抢占范围；任务I/O owner不随CPU保存。 */
struct kernel_cpu {
    uint64_t hardware_id;
    struct kernel_task *current;
    /* 定位校验与本地raw状态靠近current；远程请求保留在记录尾部。 */
    struct kernel_raw_guard *raw_locks;
    uint32_t initialized, preempt_depth;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_cpu cost;
#endif
    struct kernel_task *switch_previous;
    /* 由实际栈交接转移；current可提前发布下一任务。 */
    struct kernel_task *accounting_owner;
    uint64_t accounting_started_ticks;
    /* Fixed for the current dispatch; started_ticks changes at traps. */
    uint64_t accounting_dispatch_ticks;
    uint64_t accounting_user_ticks, accounting_kernel_ticks;
#if BOAROS_MAX_CPUS > 1
    /* 本CPU在IRQ关闭下写；远端读者用代次重试，owner仍由调度域转移。 */
    uint64_t accounting_sequence;
#endif
    /* 当前地址空间记录借用由执行task的MM owner覆盖，切换失效后才清旧bit。 */
    void *active_mm_record;
    uint64_t active_mm_generation;
    struct kernel_task *idle;
    struct kernel_cpu *scheduler_next;
    struct kernel_rt_bandwidth rt_bandwidth;
    struct arch_switch_context discard_context;
    uint64_t idle_ticks, timer_deadline;
    unsigned idle_context_saved, accounting_switch_voluntary;
    struct kernel_io_context *bootstrap_io;
    unsigned need_resched;
    unsigned rotate_other;
    uint64_t wait_notification_sequence;
    unsigned wait_notification_depth;
#if BOAROS_MAX_CPUS == 1
    unsigned ready_reads;
#endif
#if BOAROS_MAX_CPUS > 1
    uint32_t logical_id, state, events, outbound;
    struct { uint64_t period, next_deadline; int armed, direct; } timer;
    struct kernel_sched_runqueue runqueue;
    /* Requested affinity may permit a different CPU; service/reservation can
     * narrow it further, so a positive count still requires the real check. */
    uint32_t pullable_ready;
#if BOAROS_USER_SMP
    struct kernel_fair_link fair_candidates;
    uint64_t fair_balance_next_ns;
    unsigned fair_balance_cursor;
#endif
#if BOAROS_USER_SMP
    uint32_t remote_rt_ready;
#endif
    uint64_t ipi_sent, ipi_received, rfence_requests;
#if BOAROS_USER_SMP
    /* 借用任务执行/就绪owner，保留服务往返期间的实时用户资格。 */
    struct kernel_sched_runqueue user_reservations;
    uint64_t user_traps, user_returns, user_local_interrupts;
    uint64_t syscall_dispatches;
#if BOAROS_COST_DIAGNOSTICS
    uint64_t service_migrations, service_queue_ticks;
    uint64_t service_samples, service_elapsed_ticks, service_running_ns;
#endif
#endif
    /* 栈上通知批次只在本CPU禁止抢占、IRQ关闭期间借用。 */
    struct kernel_cpu_notification_batch *notification_batch;
#endif
    /* Kernel execution retains the root and record storage, independently
     * of MM users: VMA, file and user-page lifetimes are not extended. */
    struct physical_page_allocator *borrowed_mm_allocator;
    void *borrowed_mm_record;
    uint64_t active_mm_record_page,borrowed_mm_record_page;
    uint64_t borrowed_mm_root,borrowed_mm_context,borrowed_mm_identity;
    uint64_t borrowed_mm_generation,borrowed_mm_kernel_context;
    uint64_t accounting_nice_ticks;
    uint64_t load_delta;
    uint64_t timer_rearm_ns, timer_deadline_cached, timer_deadline_cached_ns;
#if BOAROS_MAX_CPUS > 1
    uint64_t wait_generation, wait_generation_end;
#endif
    struct kernel_cpu_statistics statistics;
    unsigned bpf_trace_pending;
#if defined(BOAROS_ARCH_AARCH64)
    struct aarch64_fpsimd_state *fpsimd_owner;
    struct kernel_task *executing_task;
    uint64_t pauth_generation;
    uint32_t pauth_enabled;
    const struct aarch64_pauth_key *kernel_apia;
    struct aarch64_pauth_key user_apia;
    unsigned mte_user_control; /* Installed TCF0 and tag mask, expressed in prctl bit positions. */
    unsigned pmu_task_mask;
    uint64_t hwdebug_generation;
    uint16_t hwdebug_slots[2];
    uint8_t hwdebug_replay_banks;
    uint16_t sve_vl;
    uint8_t sve_user_access;
    uint16_t sme_vl;
    uint8_t sme_user_access, sme_tpidr2_access;
    uint8_t fpmr_user_access, mops_user_configured;
#endif
};
#if BOAROS_COST_DIAGNOSTICS
_Static_assert(offsetof(struct kernel_cpu, cost) == 32, "cost assembly CPU prefix");
#endif
#if BOAROS_MAX_CPUS > 1
static inline int kernel_cpu_online(const struct kernel_cpu *cpu)
{ return __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) == KERNEL_CPU_ONLINE; }
#endif
static inline struct kernel_cpu *kernel_cpu_current(void)
{
    struct kernel_cpu *cpu = arch_current_cpu_get();
#if BOAROS_LOCK_DEBUG || (!defined(__riscv) && !defined(__loongarch__) && !defined(BOAROS_ARCH_AARCH64))
    if (!cpu || cpu->initialized != KERNEL_CPU_INITIALIZED) __builtin_trap();
#endif
    return cpu;
}

#if defined(BOAROS_ARCH_AARCH64)
static inline void *arch_current_thread_get(void)
{
    return kernel_cpu_current()->executing_task;
}
#endif

static inline unsigned kernel_cpu_logical_id(void)
{
#if BOAROS_MAX_CPUS > 1
    return kernel_cpu_current()->logical_id;
#else
    return 0;
#endif
}

/* Only the current CPU writes, in a hardware interrupt with local IRQs masked. */
static inline void kernel_cpu_interrupt_handled(void)
{
    uint64_t *count = &kernel_cpu_current()->statistics.interrupts;
    __atomic_store_n(count, __atomic_load_n(count, __ATOMIC_RELAXED) + 1U, __ATOMIC_RELAXED);
}
/* Validated boot topology, published before mounts and unchanged thereafter.
 * This counts configured executors, including secondaries not yet started. */
void kernel_cpu_set_boot_count(unsigned count);
unsigned kernel_cpu_get_boot_count(void);
static inline unsigned kernel_cpu_first_in_mask(unsigned mask)
{
    if (!mask) __builtin_trap();
    unsigned id = 0;
    while (!(mask & 1U)) {
        mask >>= 1;
        id++;
    }
    return id;
}
void kernel_cpu_initialize(struct kernel_cpu *, uint64_t, struct kernel_io_context *);
void kernel_cpu_boot_initialize(uint64_t hardware_id);
void kernel_cpu_boot_rebind(void);
void kernel_preempt_disable(void);
void kernel_preempt_enable(void);
/* The caller keeps local interrupts disabled while inspecting this CPU. */
static inline void kernel_assert_can_block_local(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->raw_locks || cpu->preempt_depth) __builtin_trap();
}
void kernel_assert_can_block(void);
#if BOAROS_MAX_CPUS > 1
/* raw外发送；操作批次先归还对象资格，再提交其中的远端目标。 */
void kernel_cpu_flush_notifications(void);
void kernel_cpu_notify(struct kernel_cpu *, unsigned events);
/* 对象资格取得后begin，全部归还后end；批次内不允许阻塞。 */
void kernel_cpu_notification_batch_begin(struct kernel_cpu_notification_batch *);
void kernel_cpu_notification_batch_end(struct kernel_cpu_notification_batch *);
struct kernel_task *kernel_cpu_secondary_prepare(struct kernel_cpu *, uint64_t, unsigned);
void kernel_cpu_secondary_attach(struct kernel_cpu *, uintptr_t stack_low, uintptr_t stack_high);
void kernel_assert_service_context(void);
#else
struct kernel_cpu_notification_batch {};
static inline void kernel_cpu_notification_batch_begin(struct kernel_cpu_notification_batch *batch)
{ (void)batch; }
static inline void kernel_cpu_notification_batch_end(struct kernel_cpu_notification_batch *batch)
{ (void)batch; }
static inline void kernel_assert_service_context(void) {}
#endif
#if BOAROS_MAX_CPUS > 1
/* The sender masks local interrupts until its queued IPI is sent. Once an event
 * is pending, that sender or the receiver already owns its progress; another
 * publisher needs an interrupt only for bits the receiver has since consumed. */
static inline int kernel_cpu_publish_events(struct kernel_cpu *cpu,unsigned events)
{
    unsigned previous=__atomic_fetch_or(&cpu->events,events,__ATOMIC_RELEASE);
    return (previous&events)!=events;
}
#endif
#define KERNEL_CPU_RESCHED_SCHEDULE 1U
#define KERNEL_CPU_RESCHED_TIMER    2U
#define KERNEL_CPU_RESCHED_READ     4U
/* A buffered write has made progress. Defer selection to the usual
 * reschedule boundary, after dropping any file and cache locks. */
static inline void kernel_cpu_offer_read_turn(void)
{
#if BOAROS_MAX_CPUS == 1
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (__builtin_expect(cpu->ready_reads != 0, 0) &&
        !(__atomic_load_n(&cpu->need_resched, __ATOMIC_RELAXED) & KERNEL_CPU_RESCHED_READ))
        __atomic_fetch_or(&cpu->need_resched, KERNEL_CPU_RESCHED_SCHEDULE | KERNEL_CPU_RESCHED_READ, __ATOMIC_RELEASE);
#endif
}
static inline void kernel_cpu_request_schedule(struct kernel_cpu *cpu)
{
    __atomic_fetch_or(&cpu->need_resched, KERNEL_CPU_RESCHED_SCHEDULE, __ATOMIC_RELEASE);
#if BOAROS_MAX_CPUS > 1
    if (cpu != kernel_cpu_current()) kernel_cpu_notify(cpu, 1U);
#endif
}
static inline void kernel_cpu_request_timer(struct kernel_cpu *cpu)
{
    __atomic_fetch_or(&cpu->need_resched, KERNEL_CPU_RESCHED_TIMER, __ATOMIC_RELEASE);
}
/* Only the local timer driver installs or consumes a comparator. Remote
 * enqueue may rely on an earlier event after the driver has programmed it. */
static inline void kernel_cpu_publish_timer(struct kernel_cpu *cpu, uint64_t deadline)
{
#if BOAROS_USER_SMP
    __atomic_store_n(&cpu->timer_deadline, deadline, __ATOMIC_RELEASE);
#else
    cpu->timer_deadline = deadline;
#endif
}
static inline unsigned kernel_cpu_schedule_requested(struct kernel_cpu *cpu)
{ return __atomic_load_n(&cpu->need_resched, __ATOMIC_ACQUIRE); }
static inline unsigned kernel_cpu_consume_schedule(struct kernel_cpu *cpu)
{ return __atomic_exchange_n(&cpu->need_resched, 0U, __ATOMIC_ACQ_REL); }
static inline unsigned kernel_cpu_consume_timer(struct kernel_cpu *cpu)
{ return __atomic_fetch_and(&cpu->need_resched, ~KERNEL_CPU_RESCHED_TIMER, __ATOMIC_ACQ_REL); }
#endif
