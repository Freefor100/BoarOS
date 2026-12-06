#include <arch/aarch64/switch.h>

    .text
    .global aarch64_kernel_context_switch
    .type aarch64_kernel_context_switch, %function
aarch64_kernel_context_switch:
    /* The scheduler owns interrupt masking and CPU-local state. */
    mov     x9, x2
    mov     x2, sp
    stp     x2, x30, [x0, #AARCH64_SWITCH_SP]
    stp     x19, x20, [x0, #(AARCH64_SWITCH_SAVED + 0)]
    stp     x21, x22, [x0, #(AARCH64_SWITCH_SAVED + 16)]
    stp     x23, x24, [x0, #(AARCH64_SWITCH_SAVED + 32)]
    stp     x25, x26, [x0, #(AARCH64_SWITCH_SAVED + 48)]
    stp     x27, x28, [x0, #(AARCH64_SWITCH_SAVED + 64)]
    str     x29, [x0, #(AARCH64_SWITCH_SAVED + 80)]

    ldp     x2, x30, [x1, #AARCH64_SWITCH_SP]
    ldp     x19, x20, [x1, #(AARCH64_SWITCH_SAVED + 0)]
    ldp     x21, x22, [x1, #(AARCH64_SWITCH_SAVED + 16)]
    ldp     x23, x24, [x1, #(AARCH64_SWITCH_SAVED + 32)]
    ldp     x25, x26, [x1, #(AARCH64_SWITCH_SAVED + 48)]
    ldp     x27, x28, [x1, #(AARCH64_SWITCH_SAVED + 64)]
    ldr     x29, [x1, #(AARCH64_SWITCH_SAVED + 80)]
    mov     sp, x2
    cbz     x9, 1f
    ldp     x3, x4, [x9]
    msr     S3_0_C2_C1_0, x3      // APIAKeyLo_EL1
    msr     S3_0_C2_C1_1, x4      // APIAKeyHi_EL1
    isb
1:
    ret
    .size aarch64_kernel_context_switch, . - aarch64_kernel_context_switch

    .global aarch64_kernel_context_start
    .type aarch64_kernel_context_start, %function
aarch64_kernel_context_start:
    mov     x0, x20
    blr     x19
    brk     #0
    .size aarch64_kernel_context_start, . - aarch64_kernel_context_start

    .section .text.aarch64_scheduler_kernel_start, "ax", %progbits
    .global aarch64_scheduler_kernel_start
    .type aarch64_scheduler_kernel_start, %function
aarch64_scheduler_kernel_start:
    bl      kernel_scheduler_switch_finish
    msr     daifclr, #2
    mov     x0, x20
    blr     x19
    msr     daifset, #3
    b       kernel_thread_exit
    .size aarch64_scheduler_kernel_start, . - aarch64_scheduler_kernel_start
