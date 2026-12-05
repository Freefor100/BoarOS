#ifndef BOAROS_AARCH64_PMU_H
#define BOAROS_AARCH64_PMU_H

#include <stdint.h>

enum {
    AARCH64_PMU_USER_CYCLES = 1U << 0,
    AARCH64_PMU_KERNEL_CYCLES = 1U << 1,
    AARCH64_PMU_USER_INSTRUCTIONS = 1U << 2,
    AARCH64_PMU_KERNEL_INSTRUCTIONS = 1U << 3,
    AARCH64_PMU_LANES = 4,
};

struct kernel_task;

struct aarch64_pmu_counts {
    uint64_t values[AARCH64_PMU_LANES];
    unsigned readers[AARCH64_PMU_LANES];
    unsigned mask;
};

void aarch64_pmu_discover_cpu(unsigned logical);
int aarch64_pmu_available(unsigned mask);
void aarch64_pmu_subscribe(struct kernel_task *, int cpu, unsigned mask, int add);
uint64_t aarch64_pmu_value(struct kernel_task *, int cpu, unsigned mask);
/* Only the owning CPU updates its hardware while local interrupts are masked. */
void aarch64_pmu_refresh(void);
void aarch64_pmu_tick(void);

#endif
