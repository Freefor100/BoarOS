#ifndef BOAROS_AARCH64_PMU_H
#define BOAROS_AARCH64_PMU_H

#include <stdint.h>

enum {
    AARCH64_PMU_USER_CYCLES = 1U << 0,
    AARCH64_PMU_KERNEL_CYCLES = 1U << 1,
    AARCH64_PMU_USER_INSTRUCTIONS = 1U << 2,
    AARCH64_PMU_KERNEL_INSTRUCTIONS = 1U << 3,
    AARCH64_PMU_LANES = 4,
    AARCH64_PMU_MIN_SAMPLE_PERIOD = 4096,
};

struct kernel_task;
struct arch_trap_frame;

struct aarch64_pmu_sample {
    void (*overflow)(struct aarch64_pmu_sample *, uint64_t pc, const struct arch_trap_frame *);
    uint64_t value, missed;
    uint32_t period, remaining, event_type;
};

struct aarch64_pmu_counts {
    uint64_t values[AARCH64_PMU_LANES];
    unsigned readers[AARCH64_PMU_LANES];
    unsigned mask;
    struct aarch64_pmu_sample *sample;
};

void aarch64_pmu_discover_cpu(unsigned logical);
int aarch64_pmu_available(unsigned mask);
void aarch64_pmu_subscribe(struct kernel_task *, int cpu, unsigned mask, int add);
uint64_t aarch64_pmu_value(struct kernel_task *, int cpu, unsigned mask);
int aarch64_pmu_reserve_sample(struct kernel_task *, int cpu, struct aarch64_pmu_sample *,
    unsigned mask);
void aarch64_pmu_release_sample(struct kernel_task *, int cpu, struct aarch64_pmu_sample *);
void aarch64_pmu_enable_sample(struct kernel_task *, int cpu, int enabled);
uint64_t aarch64_pmu_sample_value(struct kernel_task *, int cpu, struct aarch64_pmu_sample *);
void aarch64_pmu_interrupt(uint64_t pc, const struct arch_trap_frame *user_frame);
/* Only the owning CPU updates its hardware while local interrupts are masked. */
void aarch64_pmu_refresh(void);
void aarch64_pmu_tick(void);

#endif
