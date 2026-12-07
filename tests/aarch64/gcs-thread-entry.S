    .text
    .global aarch64_test_gcs_run
    .type aarch64_test_gcs_run, %function
aarch64_test_gcs_run:
    /* This call predates enablement, so it must disable before its RET. */
    stp     x29, x30, [sp, #-32]!
    stp     x19, x20, [sp, #16]
    mov     x19, x1
    mov     x20, x2
    mov     x1, x0
    mov     x0, #75
    mov     x2, xzr
    mov     x3, xzr
    mov     x4, xzr
    mov     x8, #167
    svc     #0
    cbnz    x0, 1f
    mov     x0, x20
    blr     x19
    mov     x0, #75
    mov     x1, xzr
    mov     x2, xzr
    mov     x3, xzr
    mov     x4, xzr
    mov     x8, #167
    svc     #0
    cbnz    x0, 2f
1:
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp], #32
    ret
2:
    mov     x0, #97
    mov     x8, #94
    svc     #0
    brk     #0
    .size aarch64_test_gcs_run, . - aarch64_test_gcs_run
    .section .note.GNU-stack, "", %progbits
