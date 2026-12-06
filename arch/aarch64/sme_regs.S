    .text
    .arch_extension sme2

    .global aarch64_sme_hw_length
    .type aarch64_sme_hw_length, %function
aarch64_sme_hw_length:
    rdsvl   x0, #1
    ret
    .size aarch64_sme_hw_length, . - aarch64_sme_hw_length

    /* Linux stores ZA as VL consecutive horizontal rows, each VL bytes. */
    .macro za_transfer name, instruction
    .global \name
    .type   \name, %function
\name:
    mov     w12, wzr
1:
    \instruction za[w12, #0], [x0]
    add     x0, x0, x1
    add     w12, w12, #1
    cmp     w12, w1
    b.lo    1b
    cbz     w2, 2f
    \instruction zt0, [x0]
2:
    ret
    .size   \name, . - \name
    .endm

    za_transfer aarch64_sme_save_za, str
    za_transfer aarch64_sme_restore_za, ldr

    .section .note.GNU-stack,"",%progbits
