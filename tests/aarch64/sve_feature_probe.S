    .text
    .arch armv9.4-a+sve2-aes+sve2-bitperm+sve2-sha3+sve2-sm4+bf16+i8mm+f32mm+f64mm+sve-b16b16

    .global probe_sve2
probe_sve2:
    dup     z0.d, #1
    dup     z1.d, #2
    dup     z2.d, #4
    eor3    z0.d, z0.d, z1.d, z2.d
    fmov    x0, d0
    ret

    .global probe_sve2p1
probe_sve2p1:
    ptrue   pn8.b
    cntp    x0, pn8.b, vlx2
    rdvl    x1, #2
    cmp     x0, x1
    cset    x0, eq
    ret

    .global probe_sve_aes
probe_sve_aes:
    dup     z0.b, #0
    dup     z1.b, #0
    aese    z0.b, z0.b, z1.b
    fmov    x0, d0
    ret

    .global probe_sve_pmull
probe_sve_pmull:
    dup     z1.d, #3
    dup     z2.d, #5
    pmullb  z0.q, z1.d, z2.d
    fmov    x0, d0
    ret

    .global probe_sve_bitperm
probe_sve_bitperm:
    dup     z1.d, #7
    dup     z2.d, #5
    bext    z0.d, z1.d, z2.d
    fmov    x0, d0
    ret

    .global probe_sve_sha3
probe_sve_sha3:
    dup     z1.d, #1
    dup     z2.d, #2
    rax1    z0.d, z1.d, z2.d
    fmov    x0, d0
    ret

    .global probe_sve_sm4
probe_sve_sm4:
    dup     z0.s, #0
    dup     z1.s, #0
    sm4e    z0.s, z0.s, z1.s
    fmov    w0, s0
    ret

    .global probe_sve_i8mm
probe_sve_i8mm:
    dup     z0.s, #0
    dup     z1.b, #1
    dup     z2.b, #2
    smmla   z0.s, z1.b, z2.b
    fmov    w0, s0
    ret

    .global probe_sve_f32mm
probe_sve_f32mm:
    dup     z0.s, #0
    fdup    z1.s, #1.0
    fdup    z2.s, #2.0
    fmmla   z0.s, z1.s, z2.s
    fmov    w0, s0
    ret

    .global probe_sve_f64mm
probe_sve_f64mm:
    dup     z0.d, #0
    fdup    z1.d, #1.0
    fdup    z2.d, #2.0
    fmmla   z0.d, z1.d, z2.d
    fmov    x0, d0
    ret

    .global probe_sve_bf16
probe_sve_bf16:
    mov     w1, #0x3f80          // bf16 1.0
    dup     z0.s, #0
    dup     z1.h, w1
    bfdot   z0.s, z1.h, z1.h
    fmov    w0, s0
    ret

    .global probe_sve_ebf16
probe_sve_ebf16:
    mrs     x1, fpcr
    orr     x2, x1, #(1 << 13)   // FPCR.EBF
    msr     fpcr, x2
    mov     w0, #0x3f80
    dup     z0.s, #0
    dup     z1.h, w0
    bfdot   z0.s, z1.h, z1.h
    mrs     x2, fpcr
    msr     fpcr, x1
    fmov    w0, s0
    and     x2, x2, #(1 << 13)
    orr     x0, x0, x2, lsl #32
    ret

    .global probe_sve_b16b16
probe_sve_b16b16:
    mov     w1, #0x3f80
    dup     z0.h, w1
    dup     z1.h, w1
    bfadd   z0.h, z0.h, z1.h
    umov    w0, v0.h[0]
    ret

    .section .note.GNU-stack,"",%progbits
