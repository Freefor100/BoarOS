#include <arch/aarch64/pmu.h>
#include <arch/aarch64/smp.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/raw_lock.h>
#include <kernel/task_state.h>

enum { PMU_EVENT_INSTRUCTIONS = 0x08, PMU_EVENT_CYCLES = 0x11 };
enum { TASK_SAMPLE_COUNTER = 3, CPU_SAMPLE_COUNTER = 4, FIXED_CYCLE_COUNTER = 31, SAMPLE_COUNTERS = 2 };
enum { SAMPLE_ACTIVE = 1U << AARCH64_PMU_LANES };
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
    struct pmu_sample_slot {
        struct aarch64_pmu_sample *sample;
        unsigned counter;
        uint32_t last;
    } samples[SAMPLE_COUNTERS];
} pmu_cpus[BOAROS_MAX_CPUS];
static unsigned available;
static unsigned sample_slots;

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
    unsigned slots = 0;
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
        if (count > TASK_SAMPLE_COUNTER)
            slots = count > CPU_SAMPLE_COUNTER ? 2 : 1;
        /* E enables the unit, LC selects 64-bit cycle overflow behavior,
         * and P/C reset the inactive counters. D stays clear. */
        __asm__ volatile("msr pmcr_el0, %0\n\tisb" :: "r"(UINT64_C(0x47)) : "memory");
    }
    if (logical) {
        __atomic_fetch_and(&available, mask, __ATOMIC_RELAXED);
        /* The slot count is 0, 1 or 2. Publish the intersection as bits. */
        __atomic_fetch_and(&sample_slots, (1U << slots) - 1, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&available, mask, __ATOMIC_RELAXED);
        __atomic_store_n(&sample_slots, (1U << slots) - 1, __ATOMIC_RELAXED);
    }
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

static void select_sample(unsigned counter)
{
    if (counter != FIXED_CYCLE_COUNTER)
        __asm__ volatile("msr pmselr_el0, %0\n\tisb" :: "r"((uint64_t)counter) : "memory");
}

static uint32_t snapshot_sample(struct pmu_sample_slot *slot)
{
    uint64_t counter;
    if (slot->counter == FIXED_CYCLE_COUNTER)
        __asm__ volatile("mrs %0, pmccntr_el0" : "=r"(counter));
    else
        __asm__ volatile("mrs %0, pmxevcntr_el0" : "=r"(counter));
    uint32_t now = (uint32_t)counter;
    add_count(&slot->sample->value, (uint32_t)(now - slot->last));
    slot->last = now;
    return now;
}

static void arm_sample(struct pmu_sample_slot *slot, uint32_t remaining)
{
    slot->last = 0U - remaining;
    if (slot->counter == FIXED_CYCLE_COUNTER)
        __asm__ volatile("msr pmccntr_el0, %0" :: "r"(0ULL - remaining) : "memory");
    else
        __asm__ volatile("msr pmxevcntr_el0, %0" :: "r"((uint64_t)slot->last) : "memory");
}

/* Counter selection, snapshots and IRQ acknowledgement all run locally with
 * IRQs masked. A task's previous CPU saves the remaining period before the
 * scheduler makes it runnable elsewhere. */
static void stop_sample(struct pmu_sample_slot *slot)
{
    struct aarch64_pmu_sample *old = slot->sample;
    uint64_t bit = UINT64_C(1) << slot->counter, overflow;
    select_sample(slot->counter);
    __asm__ volatile("msr pmcntenclr_el0, %1\n\tmsr pmintenclr_el1, %1\n\tisb\n\t"
                     "mrs %0, pmovsclr_el0" : "=r"(overflow) : "r"(bit) : "memory");
    uint32_t now = snapshot_sample(slot);
    /* A pending interrupt can lose its original PC at a switch. Keep
     * the event total and phase even when there is no PC to record. */
    if (overflow & bit) {
        add_count(&old->missed, 1 + now / old->period);
        old->remaining = old->period - now % old->period;
    } else {
        old->remaining = 0U - now;
    }
    __asm__ volatile("msr pmovsclr_el0, %0\n\tisb" :: "r"(bit) : "memory");
    slot->sample = NULL;
}

static void refresh_sample(struct pmu_sample_slot *slot, unsigned counter,
    struct aarch64_pmu_sample *next)
{
    if (!next) return;
    select_sample(counter);
    if (slot->sample == next) {
        (void)snapshot_sample(slot);
        return;
    }
    slot->sample = next;
    slot->counter = counter;
    if (counter == FIXED_CYCLE_COUNTER) {
        uint64_t filter = next->event_type & (PMU_EXCLUDE_EL0 | PMU_EXCLUDE_EL1);
        __asm__ volatile("msr pmccfiltr_el0, %0" :: "r"(filter) : "memory");
    } else {
        __asm__ volatile("msr pmxevtyper_el0, %0" :: "r"((uint64_t)next->event_type) : "memory");
    }
    arm_sample(slot, next->remaining);
    uint64_t bit = UINT64_C(1) << counter;
    __asm__ volatile("msr pmovsclr_el0, %0\n\tmsr pmintenset_el1, %0\n\tisb\n\t"
                     "msr pmcntenset_el0, %0\n\tisb"
                     :: "r"(bit) : "memory");
}

void aarch64_pmu_interrupt(uint64_t pc, const struct arch_trap_frame *user_frame)
{
    struct pmu_cpu *state = &pmu_cpus[cpu_id(kernel_cpu_current())];
    uint64_t enabled = 0;
    for (unsigned i = 0; i < SAMPLE_COUNTERS; ++i)
        if (state->samples[i].sample) enabled |= UINT64_C(1) << state->samples[i].counter;
    if (!enabled) return;
    uint64_t overflow;
    __asm__ volatile("mrs %0, pmovsclr_el0" : "=r"(overflow));
    overflow &= enabled;
    if (!overflow) return;
    __asm__ volatile("msr pmcntenclr_el0, %0\n\tisb\n\tmsr pmovsclr_el0, %0"
                     :: "r"(overflow) : "memory");
    for (unsigned i = 0; i < SAMPLE_COUNTERS; ++i) {
        struct pmu_sample_slot *slot = &state->samples[i];
        struct aarch64_pmu_sample *sample = slot->sample;
        if (!sample || !(overflow & (UINT64_C(1) << slot->counter))) continue;
        select_sample(slot->counter);
        uint32_t now = snapshot_sample(slot);
        if (now >= sample->period) add_count(&sample->missed, now / sample->period);
        arm_sample(slot, sample->period - now % sample->period);
        sample->overflow(sample, pc, user_frame);
    }
    __asm__ volatile("isb\n\tmsr pmcntenset_el0, %0\n\tisb" :: "r"(overflow) : "memory");
}

static int samples_cycles(const struct aarch64_pmu_sample *sample)
{
    return sample && (sample->event_type & 0xffffU) == PMU_EVENT_CYCLES;
}

void aarch64_pmu_refresh(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct pmu_cpu *state = &pmu_cpus[cpu_id(cpu)];
    struct kernel_task *task = cpu->accounting_owner;
    struct kernel_task *old = __atomic_load_n(&state->task, __ATOMIC_RELAXED);
    unsigned task_mask = task ? __atomic_load_n(&task->arch.pmu.mask, __ATOMIC_ACQUIRE) : 0;
    unsigned cpu_mask = __atomic_load_n(&state->cpu_counts.mask, __ATOMIC_ACQUIRE);
    struct aarch64_pmu_sample *samples[SAMPLE_COUNTERS] = {
        (task_mask & SAMPLE_ACTIVE) ? __atomic_load_n(&task->arch.pmu.sample, __ATOMIC_RELAXED) : NULL,
        (cpu_mask & SAMPLE_ACTIVE) ? __atomic_load_n(&state->cpu_counts.sample, __ATOMIC_RELAXED) : NULL,
    };
    cpu->pmu_task_mask = task_mask;
    task_mask &= ~SAMPLE_ACTIVE;
    cpu_mask &= ~SAMPLE_ACTIVE;
    unsigned desired = task_mask | cpu_mask;
    unsigned counters[SAMPLE_COUNTERS] = {TASK_SAMPLE_COUNTER, CPU_SAMPLE_COUNTER};
    /* Keep the fixed counter with an existing user-cycle count. Otherwise
     * prefer it for sampling: QEMU can schedule a programmable overflow
     * one event early, then defer the IRQ until another guest boundary. */
    if (!(desired & AARCH64_PMU_USER_CYCLES)) {
        if (samples_cycles(samples[0])) counters[0] = FIXED_CYCLE_COUNTER;
        else if (samples_cycles(samples[1])) counters[1] = FIXED_CYCLE_COUNTER;
    }
    for (unsigned i = 0; i < SAMPLE_COUNTERS; ++i) {
        struct pmu_sample_slot *slot = &state->samples[i];
        if (slot->sample && (slot->sample != samples[i] || slot->counter != counters[i]))
            stop_sample(slot);
    }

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
    for (unsigned i = 0; i < SAMPLE_COUNTERS; ++i)
        refresh_sample(&state->samples[i], counters[i], samples[i]);
    __atomic_store_n(&state->task, cpu->pmu_task_mask ? task : NULL, __ATOMIC_RELEASE);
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

static unsigned subscription_targets(struct kernel_task *task, int cpu)
{
    return task ? (1U << kernel_cpu_get_boot_count()) - 1U : 1U << cpu;
}

int aarch64_pmu_reserve_sample(struct kernel_task *task, int cpu,
    struct aarch64_pmu_sample *sample, unsigned mask)
{
    unsigned slot = task ? 1U : 2U;
    if (!(__atomic_load_n(&sample_slots, __ATOMIC_RELAXED) & slot)) return -KERNEL_ENOENT;
    int cycles = (mask & (AARCH64_PMU_USER_CYCLES | AARCH64_PMU_KERNEL_CYCLES)) != 0;
    if (cycles && !aarch64_pmu_available(AARCH64_PMU_KERNEL_CYCLES)) return -KERNEL_ENOENT;
    struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    KERNEL_RAW_SCOPE(guard, &subscription_lock);
    if (__atomic_load_n(&counts->sample, __ATOMIC_RELAXED)) return -KERNEL_EBUSY;
    sample->event_type = cycles ? PMU_EVENT_CYCLES : PMU_EVENT_INSTRUCTIONS;
    if (!(mask & (AARCH64_PMU_USER_CYCLES | AARCH64_PMU_USER_INSTRUCTIONS)))
        sample->event_type |= PMU_EXCLUDE_EL0;
    if (!(mask & (AARCH64_PMU_KERNEL_CYCLES | AARCH64_PMU_KERNEL_INSTRUCTIONS)))
        sample->event_type |= PMU_EXCLUDE_EL1;
    sample->remaining = sample->period;
    __atomic_store_n(&counts->sample, sample, __ATOMIC_RELAXED);
    return 0;
}

void aarch64_pmu_release_sample(struct kernel_task *task, int cpu, struct aarch64_pmu_sample *sample)
{
    struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    KERNEL_RAW_SCOPE(guard, &subscription_lock);
    if ((__atomic_load_n(&counts->mask, __ATOMIC_RELAXED) & SAMPLE_ACTIVE) ||
        __atomic_load_n(&counts->sample, __ATOMIC_RELAXED) != sample) __builtin_trap();
    __atomic_store_n(&counts->sample, NULL, __ATOMIC_RELAXED);
}

void aarch64_pmu_enable_sample(struct kernel_task *task, int cpu, int enabled)
{
    struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    {
        KERNEL_RAW_SCOPE(guard, &subscription_lock);
        unsigned mask = __atomic_load_n(&counts->mask, __ATOMIC_RELAXED);
        mask = enabled ? mask | SAMPLE_ACTIVE : mask & ~SAMPLE_ACTIVE;
        __atomic_store_n(&counts->mask, mask, __ATOMIC_RELEASE);
    }
    refresh_targets(subscription_targets(task, cpu));
}

static unsigned active_targets(struct kernel_task *task, int cpu)
{
    if (!task) return 1U << cpu;
    unsigned targets = 0;
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; ++i)
        if (__atomic_load_n(&pmu_cpus[i].task, __ATOMIC_ACQUIRE) == task) targets |= 1U << i;
    return targets;
}

uint64_t aarch64_pmu_sample_value(struct kernel_task *task, int cpu,
    struct aarch64_pmu_sample *sample)
{
    unsigned targets = active_targets(task, cpu);
    if (targets) refresh_targets(targets);
    return __atomic_load_n(&sample->value, __ATOMIC_RELAXED);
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
        refresh_targets(subscription_targets(task, cpu));
    }
}

uint64_t aarch64_pmu_value(struct kernel_task *task, int cpu, unsigned lanes)
{
    unsigned targets = active_targets(task, cpu);
    if (targets) refresh_targets(targets);

    uint64_t result = 0;
    const struct aarch64_pmu_counts *counts = counts_for(task, cpu);
    for (unsigned mask = lanes; mask; mask &= mask - 1U)
        result += __atomic_load_n(&counts->values[__builtin_ctz(mask)], __ATOMIC_RELAXED);
    return result;
}
