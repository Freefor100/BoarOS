#ifndef BOAROS_ARCH_AARCH64_SWITCH_H
#define BOAROS_ARCH_AARCH64_SWITCH_H

#define AARCH64_SWITCH_SP 0
#define AARCH64_SWITCH_LR 8
#define AARCH64_SWITCH_SAVED 16

#ifndef __ASSEMBLER__
#include <arch/switch_context.h>
#include <stddef.h>

_Static_assert(offsetof(struct arch_switch_context, sp) == AARCH64_SWITCH_SP, "switch SP");
_Static_assert(offsetof(struct arch_switch_context, lr) == AARCH64_SWITCH_LR, "switch LR");
_Static_assert(offsetof(struct arch_switch_context, x19_x29) == AARCH64_SWITCH_SAVED, "switch registers");

void aarch64_kernel_context_switch(struct arch_switch_context *,
                                   const struct arch_switch_context *, const struct aarch64_pauth_key *);
void aarch64_kernel_context_prepare(struct arch_switch_context *, uintptr_t,
                                    void (*)(void *), void *);
/* The scheduler disables interrupts until the incoming stack owns execution. */
void arch_context_switch(struct arch_switch_context *, const struct arch_switch_context *);
#endif
#endif
