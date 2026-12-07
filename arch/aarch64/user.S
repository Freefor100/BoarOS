#include <arch/aarch64/user.h>
#include <arch/aarch64/hwdebug.h>

    .equ KERNEL_FRAME_POINTER, 96
    .equ KERNEL_FRAME_USER_APIA, 104
    .equ KERNEL_FRAME_DAIF, 112
    .equ KERNEL_FRAME_APIA, 120
    .equ KERNEL_FRAME_SIZE, 128
    .equ DAIF_ALL_MASKED, 0x3c0

    .text
    .macro install_kernel_apia key, tmp, hi
    cbz     \key, .Lno_apia\@
    ldr     \tmp, [sp, #KERNEL_FRAME_USER_APIA]
    cbz     \tmp, .Lenable_apia\@
    ldp     \tmp, \hi, [\key]
    msr     S3_0_C2_C1_0, \tmp   // APIAKeyLo_EL1
    msr     S3_0_C2_C1_1, \hi    // APIAKeyHi_EL1
    b       .Lsync_apia\@
.Lenable_apia\@:
    // A task with instruction key A disabled left the kernel's key installed.
    mrs     \tmp, sctlr_el1
    orr     \tmp, \tmp, #(1 << 31)
    msr     sctlr_el1, \tmp
.Lsync_apia\@:
    isb
.Lno_apia\@:
    .endm

    .global aarch64_user_enter
    .type aarch64_user_enter, %function
aarch64_user_enter:
    mrs     x4, daif
    cmp     x4, #DAIF_ALL_MASKED
    b.eq    .Lenter_masked
    msr     daifset, #15
.Lenter_masked:
    cbz     x2, .Lsave_kernel_frame
    hint    #25                   // PACIASP with the current kernel key
.Lsave_kernel_frame:
    sub     sp, sp, #KERNEL_FRAME_SIZE
    stp     x19, x20, [sp, #0]
    stp     x21, x22, [sp, #16]
    stp     x23, x24, [sp, #32]
    stp     x25, x26, [sp, #48]
    stp     x27, x28, [sp, #64]
    stp     x29, x30, [sp, #80]
    stp     x0, x1, [sp, #KERNEL_FRAME_POINTER]
    // DAIF[1:0] are reserved. Remember the user debug controls in the saved
    // copy so the exception vector clears them before restoring kernel DAIF.
    orr     x4, x4, x3
    stp     x4, x2, [sp, #KERNEL_FRAME_DAIF]
    cbz     x3, .Luser_debug_ready
    mrs     x5, mdscr_el1
    and     x4, x3, #AARCH64_DEBUG_STEP
    orr     x5, x5, x4
    tbz     x3, #1, .Lwrite_user_debug
    orr     x5, x5, #(1 << 15)       // MDE, enable address debug events
.Lwrite_user_debug:
    msr     mdscr_el1, x5
    isb
.Luser_debug_ready:

    cbz     x2, .Lload_user_frame
    cbz     x1, .Ldisable_user_apia
    ldp     x3, x4, [x1]
    msr     S3_0_C2_C1_0, x3      // APIAKeyLo_EL1
    msr     S3_0_C2_C1_1, x4      // APIAKeyHi_EL1
    b       .Lload_user_frame
.Ldisable_user_apia:
    mrs     x3, sctlr_el1
    bic     x3, x3, #(1 << 31)    // EnIA
    msr     sctlr_el1, x3
    // SCTLR_EL1.EOS makes the final ERET synchronize user key changes.
.Lload_user_frame:

    ldp     x1, x2, [x0, #AARCH64_USER_FRAME_SP]
    ldp     x3, x4, [x0, #AARCH64_USER_FRAME_PSTATE]
    msr     sp_el0, x1
    msr     elr_el1, x2
    msr     spsr_el1, x3
    // Kernel per-CPU state uses TPIDR_EL1. Keep the last user TLS value
    // resident and replace it only if the next user frame has another value.
    mrs     x5, tpidr_el0
    cmp     x5, x4
    b.eq    .Luser_tls_ready
    msr     tpidr_el0, x4
.Luser_tls_ready:
    ldp     x2, x3, [x0, #16]
    ldp     x4, x5, [x0, #32]
    ldp     x6, x7, [x0, #48]
    ldp     x8, x9, [x0, #64]
    ldp     x10, x11, [x0, #80]
    ldp     x12, x13, [x0, #96]
    ldp     x14, x15, [x0, #112]
    ldp     x16, x17, [x0, #128]
    ldp     x18, x19, [x0, #144]
    ldp     x20, x21, [x0, #160]
    ldp     x22, x23, [x0, #176]
    ldp     x24, x25, [x0, #192]
    ldp     x26, x27, [x0, #208]
    ldp     x28, x29, [x0, #224]
    ldr     x30, [x0, #240]
    ldp     x0, x1, [x0]
    eret
    .size aarch64_user_enter, . - aarch64_user_enter

    .global aarch64_user_sync
    .type aarch64_user_sync, %function
aarch64_user_sync:
    stp     x0, x1, [sp, #-16]!
    ldr     x0, [sp, #(KERNEL_FRAME_POINTER + 16)]
    mrs     x1, esr_el1
    str     x1, [x0, #AARCH64_USER_FRAME_ESR]
    mrs     x1, far_el1
    str     x1, [x0, #AARCH64_USER_FRAME_FAR]
    b       .Lsave_user_frame
    .size aarch64_user_sync, . - aarch64_user_sync

    .global aarch64_user_irq
    .type aarch64_user_irq, %function
aarch64_user_irq:
    stp     x0, x1, [sp, #-16]!
    ldr     x0, [sp, #(KERNEL_FRAME_POINTER + 16)]
    mov     x1, #AARCH64_USER_IRQ_SYNDROME
    str     x1, [x0, #AARCH64_USER_FRAME_ESR]
    str     xzr, [x0, #AARCH64_USER_FRAME_FAR]
.Lsave_user_frame:
    stp     x2, x3, [x0, #16]
    stp     x4, x5, [x0, #32]
    stp     x6, x7, [x0, #48]
    stp     x8, x9, [x0, #64]
    stp     x10, x11, [x0, #80]
    stp     x12, x13, [x0, #96]
    stp     x14, x15, [x0, #112]
    stp     x16, x17, [x0, #128]
    stp     x18, x19, [x0, #144]
    stp     x20, x21, [x0, #160]
    stp     x22, x23, [x0, #176]
    stp     x24, x25, [x0, #192]
    stp     x26, x27, [x0, #208]
    stp     x28, x29, [x0, #224]
    str     x30, [x0, #240]
    ldp     x1, x2, [sp], #16
    stp     x1, x2, [x0]
    mrs     x1, sp_el0
    mrs     x2, elr_el1
    stp     x1, x2, [x0, #AARCH64_USER_FRAME_SP]
    mrs     x1, spsr_el1
    mrs     x2, tpidr_el0
    stp     x1, x2, [x0, #AARCH64_USER_FRAME_PSTATE]
    ldr     x4, [sp, #KERNEL_FRAME_APIA]
    install_kernel_apia x4, x2, x3
    ldr     x2, [sp, #KERNEL_FRAME_DAIF]
    ldp     x19, x20, [sp, #0]
    ldp     x21, x22, [sp, #16]
    ldp     x23, x24, [sp, #32]
    ldp     x25, x26, [sp, #48]
    ldp     x27, x28, [sp, #64]
    ldp     x29, x30, [sp, #80]
    add     sp, sp, #KERNEL_FRAME_SIZE
    cbz     x4, .Lrestore_kernel_daif
    hint    #29                   // AUTIASP after reinstalling the kernel key
.Lrestore_kernel_daif:
    tst     x2, #(AARCH64_DEBUG_STEP | AARCH64_DEBUG_MONITOR)
    b.eq    .Luser_debug_disabled
    mrs     x5, mdscr_el1
    bic     x5, x5, #1
    bic     x5, x5, #(1 << 15)
    msr     mdscr_el1, x5
    isb
    bic     x2, x2, #(AARCH64_DEBUG_STEP | AARCH64_DEBUG_MONITOR)
.Luser_debug_disabled:
    // Taking the exception already set all four masks.
    cmp     x2, #DAIF_ALL_MASKED
    b.eq    .Lreturn_to_kernel
    msr     daif, x2
.Lreturn_to_kernel:
    ret
    .size aarch64_user_irq, . - aarch64_user_irq

    .global aarch64_user_fatal
    .type aarch64_user_fatal, %function
aarch64_user_fatal:
    ldr     x0, [sp, #KERNEL_FRAME_APIA]
    install_kernel_apia x0, x1, x2
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    b       aarch64_boot_exception
    .size aarch64_user_fatal, . - aarch64_user_fatal

    .macro fpsimd_vectors op
    \op     q0,  q1,  [x0, #0]
    \op     q2,  q3,  [x0, #32]
    \op     q4,  q5,  [x0, #64]
    \op     q6,  q7,  [x0, #96]
    \op     q8,  q9,  [x0, #128]
    \op     q10, q11, [x0, #160]
    \op     q12, q13, [x0, #192]
    \op     q14, q15, [x0, #224]
    \op     q16, q17, [x0, #256]
    \op     q18, q19, [x0, #288]
    \op     q20, q21, [x0, #320]
    \op     q22, q23, [x0, #352]
    \op     q24, q25, [x0, #384]
    \op     q26, q27, [x0, #416]
    \op     q28, q29, [x0, #448]
    \op     q30, q31, [x0, #480]
    .endm

    .global aarch64_fpsimd_save
    .type aarch64_fpsimd_save, %function
aarch64_fpsimd_save:
    fpsimd_vectors stp
    mrs     x1, fpcr
    mrs     x2, fpsr
    str     x1, [x0, #512]
    str     x2, [x0, #520]
    ret
    .size aarch64_fpsimd_save, . - aarch64_fpsimd_save

    .global aarch64_fpsimd_restore
    .type aarch64_fpsimd_restore, %function
aarch64_fpsimd_restore:
    fpsimd_vectors ldp
    ldr     x1, [x0, #512]
    ldr     x2, [x0, #520]
    msr     fpcr, x1
    msr     fpsr, x2
    ret
    .size aarch64_fpsimd_restore, . - aarch64_fpsimd_restore
