#include <arch/aarch64/pmu.h>
#include <arch/aarch64/smp.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>
#include <kernel/raw_lock.h>
#include <kernel/task_state.h>

enum { PMU_EVENT_INSTRUCTIONS = 0x08, PMU_EVENT_CYCLES = 0x11 };
#define PMU_EXCLUDE_EL0 (UINT64_C(1) << 30)
#define PMU_EXCLUDE_EL1 (UINT64_C(1) << 31)

static struct kernel_raw_lock subscription_lock = {
    .rank = KERNEL_RAW_RANK_OBJECT, .initialized = KERNEL_RAW_INITIALIZED,
};

/* Register writes run on the owning CPU only. Task counts follow the same
 * execution ownership as scheduler accounting and are readable remotely. */
static struct pmu_cpu {
    struct aarch64_pmu_counts cpu_counts;
    struct kernel_task *task;
    uint64_t last[AARCH64_PMU_LANES];
    unsigned active, task_mask, cpu_mask;
} pmu_cpus[BOAROS_MAX_CPUS];
static unsigned available;

static unsigned cpu_id(const struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return cpu->logical_id;
#else
    (void)cpu;
    return 0;
#endif
}

void aarch64_pmu_discover_cpu(unsigned logical)
{
    uint64_t dfr;
    __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(dfr));
    unsigned version = (dfr >> 8) & 15U;
    unsigned mask = 0;
    if (version && version != 15U) {
        uint64_t control, events;
        __asm__ volatile("mrs %0, pmcr_el0\n\tmrs %1, pmceid0_el0" : "=r"(control), "=r"(events));
        unsigned count = (control >> 11) & 31U;
        uint64_t all = UINT32_MAX;
        __asm__ volatile("msr pmuserenr_el0, xzr\n\tmsr pmcntenclr_el0, %0\n\tmsr pmintenclr_el1, %0\n\t"
                         "msr pmovsclr_el0, %0" :: "r"(all) : "memory");
        mask |= AARCH64_PMU_USER_CYCLES;
        if (count && (events & (UINT64_C(1) << PMU_EVENT_CYCLES)))
            mask |= AARCH64_PMU_KERNEL_CYCLES;
        if (count >= 3 && (events & (UINT64_C(1) << PMU_EVENT_INSTRUCTIONS)))
            mask |= AARCH64_PMU_USER_INSTRUCTIONS | AARCH64_PMU_KERNEL_INSTRUCTIONS;
        /* E enables the unit, LC selects 64-bit cycle overflow behavior,
         * and P/C reset the inactive counters. D stays clear. */
        __asm__ volatile("msr pmcr_el0, %0\n\tisb" :: "r"(UINT64_C(0x47)) : "memory");
    }
    if (logical) __atomic_fetch_and(&available, mask, __ATOMIC_RELAXED);
    else __atomic_store_n(&available, mask, __ATOMIC_RELAXED);
}

int aarch64_pmu_available(unsigned mask)
{
    return mask && (mask & __atomic_load_n(&available, __ATOMIC_RELAXED)) == mask;
}

static uint64_t read_counter(unsigned lane)
{
    uint64_t value;
    switch (lane) {
    case 0: __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(value)); break;
    case 1: __asm__ volatile("mrs %0, pmevcntr0_el0" : "=r"(value)); break;
    case 2: __asm__ volatile("mrs %0, pmevcntr1_el0" : "=r"(value)); break;
    default: __asm__ volatile("mrs %0, pmevcntr2_el0" : "=r"(value)); break;
    }
    return value;
}

static uint64_t register_mask(unsigned lanes)
{
    return ((uint64_t)(lanes & 1U) << 31) | (lanes >> 1);
}

static void program_counter(unsigned lane, int enabled)
{
    static const uint64_t types[AARCH64_PMU_LANES] = {
        PMU_EXCLUDE_EL1, PMU_EXCLUDE_EL0 | PMU_EVENT_CYCLES,
        PMU_EXCLUDE_EL1 | PMU_EVENT_INSTRUCTIONS, PMU_EXCLUDE_EL0 | PMU_EVENT_INSTRUCTIONS,
    };
    uint64_t type = enabled ? types[lane] : 0;
    switch (lane) {
    case 0: __asm__ volatile("msr pmccfiltr_el0, %0" :: "r"(type) : "memory"); break;
    case 1: __asm__ volatile("msr pmevtyper0_el0, %0" :: "r"(type) : "memory"); break;
    case 2: __asm__ volatile("msr pmevtyper1_el0, %0" :: "r"(type) : "memory"); break;
    default: __asm__ volatile("msr pmevtyper2_el0, %0" :: "r"(type) : "memory"); break;
    }
}

static void add_count(uint64_t *value, uint64_t delta)
{
    uint64_t before = __atomic_load_n(value, __ATOMIC_RELAXED);
    __atomic_store_n(value, before + delta, __ATOMIC_RELAXED);
}

void aarch64_pmu_refresh(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct pmu_cpu *state = &pmu_cpus[cpu_id(cpu)];
    struct kernel_task *task = cpu->accounting_owner;
    unsigned task_mask = task ? __atomic_load_n(&task->arch.pmu.mask, __ATOMIC_ACQUIRE) : 0;
    unsigned cpu_mask = __atomic_load_n(&state->cpu_counts.mask, __ATOMIC_ACQUIRE);
    unsigned desired = task_mask | cpu_mask;
    if (!desired && !state->active) return;
    struct kernel_task *old = __atomic_load_n(&state->task, __ATOMIC_RELAXED);

    /* Keep a running counter when ownership changes but its mode is still
     * needed. The snapshot is the boundary between the two owners. */
    unsigned start = desired & ~state->active;
    unsigned stop = state->active & ~desired;
    for (unsigned todo = state->active; todo; todo &= todo - 1U) {
        unsigned lane = __builtin_ctz(todo), bit = 1U << lane;
        uint64_t now = read_counter(lane);
        uint64_t delta = now - state->last[lane];
        if (lane) delta = (uint32_t)delta;
        if (state->cpu_mask & bit) add_count(&state->cpu_counts.values[lane], delta);
        if (state->task_mask & bit) add_count(&old->arch.pmu.values[lane], delta);
        state->last[lane] = now;
    }
    if (stop) {
        __asm__ volatile("msr pmcntenclr_el0, %0\n\tisb" :: "r"(register_mask(stop)) : "memory");
        for (unsigned todo = stop; todo; todo &= todo - 1U) program_counter(__builtin_ctz(todo), 0);
    }
    if (start) {
        for (unsigned todo = start; todo; todo &= todo - 1U) {
            unsigned lane = __builtin_ctz(todo);
            program_counter(lane, 1);
            state->last[lane] = read_counter(lane);
        }
        __asm__ volatile("msr pmcntenset_el0, %0\n\tisb" :: "r"(register_mask(start)) : "memory");
    }
    state->active = desired;
    state->cpu_mask = cpu_mask;
    state->task_mask = task_mask;
    __atomic_store_n(&state->task, task_mask ? task : NULL, __ATOMIC_RELEASE);
    cpu->pmu_task_mask = task_mask;
}

void aarch64_pmu_tick(void)
{
    const struct pmu_cpu *state = &pmu_cpus[cpu_id(kernel_cpu_current())];
    if (state->active & ~AARCH64_PMU_USER_CYCLES) aarch64_pmu_refresh();
}

static void refresh_targets(unsigned targets)
{
    KERNEL_IRQ_SCOPE(irq);
    if (targets & (1U << cpu_id(kernel_cpu_current()))) aarch64_pmu_refresh();
#if BOAROS_MAX_CPUS > 1
    aarch64_smp_sync_pmu_contexts(targets);
#endif
}

static struct aarch64_pmu_counts *counts_for(struct kernel_task *task, int cpu)
{
    return task ? &task->arch.pmu : &pmu_cpus[cpu].cpu_counts;
}

void aarch64_pmu_subscribe(struct kernel_task *task, int cpu, unsigned lanes, int add)
{
    struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    unsigned changed = 0;
    {
        KERNEL_RAW_SCOPE(guard, &subscription_lock);
        for (unsigned mask = lanes; mask; mask &= mask - 1U) {
            unsigned lane = __builtin_ctz(mask);
            unsigned *readers = &counts->readers[lane];
            if (add) {
                if (*readers == UINT32_MAX) __builtin_trap();
                if (!(*readers)++) changed |= 1U << lane;
            } else {
                if (!*readers) __builtin_trap();
                if (!--(*readers)) changed |= 1U << lane;
            }
        }
        unsigned previous = __atomic_load_n(&counts->mask, __ATOMIC_RELAXED);
        __atomic_store_n(&counts->mask, previous ^ changed, __ATOMIC_RELEASE);
    }
    if (changed) {
        /* Installing a task's first lane must also reach a CPU that was
         * already executing the task before it had any PMU state. */
        unsigned targets = task ? (1U << kernel_cpu_get_boot_count()) - 1U : 1U << cpu;
        refresh_targets(targets);
    }
}

uint64_t aarch64_pmu_value(struct kernel_task *task, int cpu, unsigned lanes)
{
    unsigned targets = 0;
    if (task) {
        for (unsigned i = 0; i < BOAROS_MAX_CPUS; ++i)
            if (__atomic_load_n(&pmu_cpus[i].task, __ATOMIC_ACQUIRE) == task) targets |= 1U << i;
    } else {
        targets = 1U << cpu;
    }
    if (targets) refresh_targets(targets);

    uint64_t result = 0;
    const struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    for (unsigned mask = lanes; mask; mask &= mask - 1U)
        result += __atomic_load_n(&counts->values[__builtin_ctz(mask)], __ATOMIC_RELAXED);
    return result;
}
