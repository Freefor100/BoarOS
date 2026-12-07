#ifndef BOAROS_ARCH_AARCH64_PSCI_H
#define BOAROS_ARCH_AARCH64_PSCI_H

#include <stdint.h>

#define AARCH64_PSCI_CPU_ON UINT32_C(0xc4000003)
#define AARCH64_PSCI_SYSTEM_OFF UINT32_C(0x84000008)
#define AARCH64_PSCI_SYSTEM_RESET UINT32_C(0x84000009)

/* QEMU virt uses SMC with EL2 enabled and HVC otherwise. */
static inline int32_t aarch64_psci_call(unsigned entry_level, uint32_t function,
    uint64_t arg0, uint64_t arg1, uint64_t arg2)
{
    register uint64_t x0 __asm__("x0") = function;
    register uint64_t x1 __asm__("x1") = arg0;
    register uint64_t x2 __asm__("x2") = arg1;
    register uint64_t x3 __asm__("x3") = arg2;
#define PSCI_CALL(op) __asm__ volatile(op " #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) :: \
    "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory")
    if (entry_level == 2) PSCI_CALL("smc");
    else PSCI_CALL("hvc");
#undef PSCI_CALL
    return (int32_t)x0;
}

#endif
