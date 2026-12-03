#ifndef BOAROS_ARCH_AARCH64_CONTEXT_H
#define BOAROS_ARCH_AARCH64_CONTEXT_H

#include <stdint.h>

static inline uintptr_t arch_interrupt_save(void)
{
    uintptr_t previous;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #3" : "=r"(previous) :: "memory");
    return previous;
}

static inline void arch_interrupt_restore(uintptr_t previous)
{
    __asm__ volatile("msr daif, %0" :: "r"(previous) : "memory");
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

#endif
