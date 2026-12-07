#include <arch/aarch64/mmu.h>
#include <arch/aarch64/pauth.h>
#include <arch/aarch64/pmu.h>
#include <arch/aarch64/psci.h>
#include <arch/aarch64/smp.h>
#include <arch/aarch64/features.h>
#include <arch/aarch64/smp_boot.h>
#include <arch/timer.h>
#include <kernel/dtb.h>
#include <kernel/membarrier.h>
#include <kernel/mm_backend.h>
#include <kernel/scheduler.h>
#include <kernel/tick.h>
#include <platform/aarch64_virt.h>
#include <stddef.h>

#define AARCH64_IPI_HANDSHAKE 4U
#define AARCH64_IPI_STOP 8U

struct secondary_boot {
    uintptr_t stack_high;
    struct kernel_cpu *cpu;
    uint64_t kernel_root, idle_root;
    uintptr_t stack_low;
    unsigned attached, handshake, stop;
};
_Static_assert(offsetof(struct secondary_boot, stack_high) == AARCH64_SMP_STACK_HIGH, "AP stack ABI");
_Static_assert(offsetof(struct secondary_boot, cpu) == AARCH64_SMP_CPU, "AP CPU ABI");
_Static_assert(offsetof(struct secondary_boot, kernel_root) == AARCH64_SMP_KERNEL_ROOT, "AP kernel root ABI");
_Static_assert(offsetof(struct secondary_boot, idle_root) == AARCH64_SMP_IDLE_ROOT, "AP idle root ABI");

static struct dtb_cpu_info topology;
static struct kernel_cpu *cpus[BOAROS_MAX_CPUS];
static struct kernel_cpu secondary_cpus[BOAROS_MAX_CPUS - 1];
static struct secondary_boot secondary[BOAROS_MAX_CPUS - 1];
static unsigned char stacks[BOAROS_MAX_CPUS - 1][KERNEL_STACK_BYTES]
    __attribute__((aligned(BOAROS_PAGE_SIZE)));
static uint32_t frequency;
extern unsigned char __secondary_entry_high[];

/* One outstanding request per sender. An inbox bit selects that sender;
 * a pending target bit prevents the sender from reusing the request. */
static struct context_sync {
    unsigned incoming, pending, pmu;
    const void *borrowed_record;
} __attribute__((aligned(64))) instruction_sync[BOAROS_MAX_CPUS];

int aarch64_smp_discover(const void *dtb)
{
    if (dtb_read_cpu_info(dtb, kernel_cpu_current()->hardware_id, &topology) ||
        !topology.count || topology.count > BOAROS_MAX_CPUS) return 1;
    kernel_cpu_set_boot_count(topology.count);
    return 0;
}

struct kernel_cpu *aarch64_smp_cpu(unsigned logical)
{
    return logical < topology.count ? cpus[logical] : NULL;
}

void kernel_cpu_flush_notifications(void)
{
    struct kernel_cpu *source = kernel_cpu_current();
    if (source->raw_locks) __builtin_trap();
    unsigned targets = source->outbound;
    source->outbound = 0;
    if (targets) source->ipi_sent += aarch64_virt_send_ipis(targets, AARCH64_SGI_SCHEDULER);
}

void kernel_cpu_notify(struct kernel_cpu *target, unsigned events)
{
    uintptr_t irq = arch_interrupt_save();
    struct kernel_cpu *source = kernel_cpu_current();
    if (!target) __builtin_trap();
    int fresh = kernel_cpu_publish_events(target, events);
    if (target != source) {
        COST_ADD(SCHED_IPI_REQUESTS, 1);
        if (!fresh) { COST_ADD(SCHED_IPI_COALESCED, 1); }
        else if (source->notification_batch) source->notification_batch->targets |= 1U << target->logical_id;
        else source->outbound |= 1U << target->logical_id;
    }
    if (!source->raw_locks && source->outbound) kernel_cpu_flush_notifications();
    arch_interrupt_restore(irq);
}

void aarch64_smp_receive_context_sync(void)
{
    unsigned self = kernel_cpu_current()->logical_id;
    unsigned sources = __atomic_exchange_n(&instruction_sync[self].incoming, 0, __ATOMIC_ACQUIRE);
    if (!sources) return;
    __asm__ volatile("isb" ::: "memory");
    while (sources) {
        unsigned source = __builtin_ctz(sources);
        sources &= sources - 1U;
        if (instruction_sync[source].borrowed_record)
            kernel_mm_drop_borrowed_context(instruction_sync[source].borrowed_record);
        else if (instruction_sync[source].pmu) aarch64_pmu_refresh();
        if (!(__atomic_fetch_and(&instruction_sync[source].pending, ~(1U << self), __ATOMIC_RELEASE) &
              (1U << self))) __builtin_trap();
    }
}

static void sync_contexts(uint32_t targets, unsigned pmu, const void *borrowed_record)
{
    uintptr_t irq = arch_interrupt_save();
    struct kernel_cpu *cpu = kernel_cpu_current();
    unsigned self = cpu->logical_id;
    targets &= ~(1U << self);
    if (targets) {
        unsigned *pending = &instruction_sync[self].pending;
        if (cpu->raw_locks || __atomic_load_n(pending, __ATOMIC_RELAXED)) __builtin_trap();
        instruction_sync[self].pmu = pmu;
        instruction_sync[self].borrowed_record = borrowed_record;
        __atomic_store_n(pending, targets, __ATOMIC_RELAXED);
        unsigned remaining = targets;
        while (remaining) {
            unsigned target = __builtin_ctz(remaining);
            remaining &= remaining - 1U;
            if (!cpus[target] || !kernel_cpu_online(cpus[target])) __builtin_trap();
            __atomic_fetch_or(&instruction_sync[target].incoming, 1U << self, __ATOMIC_RELEASE);
            cpu->rfence_requests++;
        }
        /* The sender waits synchronously. Do not defer this SGI in a
         * scheduler notification batch. */
        aarch64_virt_send_ipis(targets, AARCH64_SGI_CONTEXT_SYNC);
        uint64_t deadline = arch_time_read() + (uint64_t)frequency * 5;
        while (__atomic_load_n(pending, __ATOMIC_ACQUIRE)) {
            /* Service peer requests even with IRQs masked for this wait. */
            aarch64_smp_receive_context_sync();
            if ((int64_t)(arch_time_read() - deadline) >= 0) __builtin_trap();
        }
        aarch64_smp_receive_context_sync();
    }
    arch_interrupt_restore(irq);
}

void aarch64_smp_sync_instruction_contexts(uint32_t targets)
{
    sync_contexts(targets, 0, NULL);
}

void aarch64_smp_sync_pmu_contexts(uint32_t targets)
{
    sync_contexts(targets, 1, NULL);
}

void aarch64_smp_drop_borrowed_contexts(uint32_t targets, const void *record)
{
    sync_contexts(targets, 0, record);
}

void aarch64_smp_receive_ipi(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    kernel_cpu_interrupt_handled();
    cpu->ipi_received++;
    unsigned events = __atomic_exchange_n(&cpu->events, 0, __ATOMIC_ACQ_REL);
    if (events & AARCH64_IPI_SCHEDULE) kernel_cpu_request_schedule(cpu);
    if (events & AARCH64_IPI_DEADLINE) kernel_scheduler_deadline_changed();
    if (events & KERNEL_IPI_MEMBARRIER) kernel_membarrier_receive();
    if (cpu->logical_id) {
        struct secondary_boot *boot = &secondary[cpu->logical_id - 1];
        if (events & AARCH64_IPI_HANDSHAKE) __atomic_store_n(&boot->handshake, 1, __ATOMIC_RELEASE);
        if (events & AARCH64_IPI_STOP) __atomic_store_n(&boot->stop, 1, __ATOMIC_RELEASE);
    }
}

_Noreturn __attribute__((target("branch-protection=none")))
void aarch64_secondary_main(struct secondary_boot *boot)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t affinity;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    if (!cpu->logical_id || cpu->logical_id >= topology.count || cpu != boot->cpu ||
        (affinity & AARCH64_MPIDR_AFFINITY) != cpu->hardware_id) __builtin_trap();
    aarch64_mmu_check_secondary();
    aarch64_kernel_pauth_activate();
    aarch64_enable_user_features();
    kernel_cpu_secondary_attach(cpu, boot->stack_low, boot->stack_high);
    if (!aarch64_virt_local_irq_init()) __builtin_trap();
    if (aarch64_timer_start(frequency, KERNEL_TICKS_PER_SECOND)) __builtin_trap();
    __atomic_store_n(&boot->attached, 1, __ATOMIC_RELEASE);
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    while (!__atomic_load_n(&boot->handshake, __ATOMIC_ACQUIRE) || !aarch64_virt_local_timer_interrupts())
        arch_cpu_wait();
    __atomic_store_n(&cpu->state, KERNEL_CPU_ONLINE, __ATOMIC_RELEASE);

    for (;;) {
        (void)arch_interrupt_save();
        if (__atomic_load_n(&boot->stop, __ATOMIC_ACQUIRE)) {
            if (cpu->current != cpu->idle || cpu->switch_previous || cpu->raw_locks || cpu->preempt_depth)
                __builtin_trap();
            __atomic_store_n(&cpu->state, KERNEL_CPU_QUIESCING, __ATOMIC_RELEASE);
            aarch64_virt_local_irq_stop();
            __atomic_store_n(&cpu->state, KERNEL_CPU_STOPPED, __ATOMIC_RELEASE);
            for (;;) arch_cpu_wait();
        }
        kernel_scheduler_prepare_idle_return();
        if (!kernel_cpu_schedule_requested(cpu)) arch_cpu_wait();
        arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    }
}

int aarch64_smp_start(uint32_t hz, unsigned entry_level)
{
    const struct arch_mmu_page_table *table = aarch64_kernel_page_table();
    frequency = hz;
    cpus[0] = kernel_cpu_current();
    __atomic_store_n(&cpus[0]->state, KERNEL_CPU_ONLINE, __ATOMIC_RELEASE);
    for (unsigned logical = 1; logical < topology.count; ++logical) {
        struct secondary_boot *boot = &secondary[logical - 1];
        struct kernel_cpu *cpu = &secondary_cpus[logical - 1];
        (void)kernel_cpu_secondary_prepare(cpu, topology.hart_ids[logical], logical);
        cpus[logical] = cpu;
        *boot = (struct secondary_boot){
            .stack_high = (uintptr_t)stacks[logical - 1] + KERNEL_STACK_BYTES,
            .cpu = cpu, .kernel_root = table->root_address,
            .idle_root = arch_mmu_current_context(), .stack_low = (uintptr_t)stacks[logical - 1],
        };
        __atomic_store_n(&cpu->state, KERNEL_CPU_STARTING, __ATOMIC_RELEASE);
        /* CPU_ON starts at a physical entry. Its descriptor is ready before
         * the new CPU starts reading it through the high direct map. */
        __asm__ volatile("dsb sy" ::: "memory");
        if (aarch64_psci_call(entry_level, AARCH64_PSCI_CPU_ON, cpu->hardware_id,
                aarch64_direct_physical(__secondary_entry_high), aarch64_direct_physical(boot))) return 0x10 + logical;
        uint64_t end = arch_time_read() + (uint64_t)hz * 5;
        while (!__atomic_load_n(&boot->attached, __ATOMIC_ACQUIRE))
            if ((int64_t)(arch_time_read() - end) >= 0) return 0x20 + logical;
        kernel_cpu_notify(cpu, AARCH64_IPI_HANDSHAKE);
        while (!kernel_cpu_online(cpu))
            if ((int64_t)(arch_time_read() - end) >= 0) return 0x30 + logical;
    }
    char online[] = "AArch64 SMP online=0\n";
    online[sizeof(online) - 3] = '0' + topology.count;
    aarch64_virt_puts(online);
    return 0;
}

int aarch64_smp_stop(void)
{
    for (unsigned logical = 1; logical < topology.count; ++logical) {
        struct kernel_cpu *cpu = cpus[logical];
        if (!kernel_scheduler_core_quiescent(cpu)) return 0x10 + logical;
        kernel_cpu_notify(cpu, AARCH64_IPI_STOP);
        uint64_t end = arch_time_read() + (uint64_t)frequency * 5;
        while (__atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE) != KERNEL_CPU_STOPPED)
            if ((int64_t)(arch_time_read() - end) >= 0) return 0x20 + logical;
    }
    if (topology.count > 1) aarch64_virt_puts("AArch64 secondary CPUs parked\n");
    return 0;
}
