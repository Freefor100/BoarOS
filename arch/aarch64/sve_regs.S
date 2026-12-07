    .text
    .arch_extension sve

    .global aarch64_sve_hw_length
    .type aarch64_sve_hw_length, %function
aarch64_sve_hw_length:
    rdvl    x0, #1
    ret
    .size aarch64_sve_hw_length, . - aarch64_sve_hw_length

    .global aarch64_sve_save_regs
    .type aarch64_sve_save_regs, %function
aarch64_sve_save_regs:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    str     z\n, [x0, #\n, mul vl]
    .endr
    addvl   x2, x0, #31
    addvl   x2, x2, #1
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    str     p\n, [x2, #\n, mul vl]
    .endr
    cbz     w1, 1f
    rdffr   p0.b
    b       2f
1:
    pfalse  p0.b
2:
    str     p0, [x2, #16, mul vl]
    ldr     p0, [x2]
    ret
    .size aarch64_sve_save_regs, . - aarch64_sve_save_regs

    .global aarch64_sve_restore_regs
    .type aarch64_sve_restore_regs, %function
aarch64_sve_restore_regs:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    ldr     z\n, [x0, #\n, mul vl]
    .endr
    addvl   x2, x0, #31
    addvl   x2, x2, #1
    cbz     w1, 1f
    ldr     p0, [x2, #16, mul vl]
    wrffr   p0.b
1:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    ldr     p\n, [x2, #\n, mul vl]
    .endr
    ret
    .size aarch64_sve_restore_regs, . - aarch64_sve_restore_regs

    .global aarch64_sve_clear_upper
    .type aarch64_sve_clear_upper, %function
aarch64_sve_clear_upper:
    cmp     w0, #16
    b.eq    1f
    // A write through Vn clears the upper bits of the overlapping Zn.
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov     v\n\().16b, v\n\().16b
    .endr
1:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15
    pfalse  p\n\().b
    .endr
    wrffr   p0.b
    ret
    .size aarch64_sve_clear_upper, . - aarch64_sve_clear_upper

    .section .note.GNU-stack,"",%progbits
