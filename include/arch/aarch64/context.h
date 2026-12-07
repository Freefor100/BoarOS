#ifndef BOAROS_ARCH_AARCH64_CONTEXT_H
#define BOAROS_ARCH_AARCH64_CONTEXT_H

#include <stdint.h>

#define ARCH_INTERRUPT_ENABLE_MASK (UINT64_C(1) << 7)
#define AARCH64_DAIF_MASK UINT64_C(0x3c0)
#define AARCH64_DAIF_IRQ_FIQ UINT64_C(0xc0)

static inline uintptr_t arch_interrupt_save(void)
{
    uintptr_t previous;
    __asm__ volatile("mrs %0, daif" : "=r"(previous) :: "memory");
    /* Exception entry and outer guards can already have masked both. */
    if ((previous & AARCH64_DAIF_IRQ_FIQ) != AARCH64_DAIF_IRQ_FIQ)
        __asm__ volatile("msr daifset, #3" ::: "memory");
    /* The shared lock code uses an enable bit; DAIF instead holds masks. */
    return previous ^ AARCH64_DAIF_MASK;
}

static inline void arch_interrupt_restore(uintptr_t previous)
{
    uintptr_t restored = previous ^ AARCH64_DAIF_MASK;
    uintptr_t current;
    __asm__ volatile("mrs %0, daif" : "=r"(current) :: "memory");
    if (current != restored)
        __asm__ volatile("msr daif, %0" :: "r"(restored) : "memory");
}

static inline int arch_interrupt_is_enabled(void)
{
    uintptr_t daif;
    __asm__ volatile("mrs %0, daif" : "=r"(daif));
    return !(daif & (1U << 7));
}

static inline uintptr_t arch_current_stack(void)
{
    uintptr_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    return sp;
}

static inline void *arch_current_cpu_get(void)
{
    void *cpu;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(cpu));
    return cpu;
}

static inline void arch_current_cpu_set(void *cpu)
{
    __asm__ volatile("msr tpidr_el1, %0" :: "r"(cpu) : "memory");
}

static inline void arch_cpu_wait(void)
{
    __asm__ volatile("wfi" ::: "memory");
}

void *arch_current_thread_get(void);
void arch_current_thread_set(void *);

#endif
