#ifndef BOAROS_ARCH_AARCH64_SMP_H
#define BOAROS_ARCH_AARCH64_SMP_H

#include <kernel/cpu.h>
#include <stdint.h>

#define AARCH64_MPIDR_AFFINITY UINT64_C(0xff00ffffff)
#define AARCH64_IPI_SCHEDULE 1U
#define AARCH64_IPI_DEADLINE 2U

#if BOAROS_MAX_CPUS > 1
int aarch64_smp_discover(const void *dtb);
int aarch64_smp_start(uint32_t frequency, unsigned entry_level);
int aarch64_smp_stop(void);
void aarch64_smp_receive_ipi(void);
void aarch64_smp_receive_context_sync(void);
void aarch64_smp_sync_instruction_contexts(uint32_t targets);
void aarch64_smp_sync_pmu_contexts(uint32_t targets);
void aarch64_smp_drop_borrowed_contexts(uint32_t targets, const void *record);
void aarch64_drop_borrowed_context(const void *record);
struct kernel_cpu *aarch64_smp_cpu(unsigned logical);
#endif

#endif
