    .text
    .arch_extension sve

    .global probe_sve_vl
probe_sve_vl:
    rdvl    x0, #1
    ret

    .global probe_sve_switch
probe_sve_switch:
    ptrue   p0.b
    ptrue   p15.b
    setffr
    dup     z0.b, w1
    dup     z31.b, w1
1:  ldaxr   w9, [x0]
    orr     w9, w9, w2
    stlxr   w10, w9, [x0]
    cbnz    w10, 1b
    // Both tasks are pinned to the same CPU. At least one task must be
    // switched out with live SVE state before this loop can finish.
2:  ldar    w9, [x0]
    cmp     w9, #3
    b.ne    2b
    lastb   w9, p0, z0.b
    cmp     w9, w1
    b.ne    .Lbad
    lastb   w9, p0, z31.b
    cmp     w9, w1
    b.ne    .Lbad
    rdvl    x10, #1
    cntp    x9, p0, p15.b
    cmp     x9, x10
    b.ne    .Lbad
    rdffr   p1.b
    cntp    x9, p0, p1.b
    cmp     x9, x10
    cset    w0, ne
    ret

    .global probe_sve_migrate
probe_sve_migrate:
    ptrue   p0.b
    setffr
    dup     z0.b, #0x29
    dup     z31.b, #0x67
    mov     w9, #1
    stlr    w9, [x1]
1:  ldar    w9, [x0]             // rseq.cpu_id, updated on migration to userspace
    cmp     w9, w2
    b.ne    1b
    lastb   w9, p0, z0.b
    cmp     w9, #0x29
    b.ne    .Lbad
    lastb   w9, p0, z31.b
    cmp     w9, #0x67
    b.ne    .Lbad
    rdffr   p1.b
    cntp    x9, p0, p1.b
    rdvl    x10, #1
    cmp     x9, x10
    cset    w0, ne
    ret

    .global probe_sve_syscall
probe_sve_syscall:
    ptrue   p0.b
    setffr
    dup     z0.b, #0x35
    dup     z31.b, #0x7a
    mov     x1, x0
    mov     x8, #172             // getpid
    svc     #0
    str     z0, [x1]
    str     z31, [x1, #1, mul vl]
    addvl   x1, x1, #2
    str     p0, [x1]
    rdffr   p0.b
    str     p0, [x1, #1, mul vl]
    ret

    .global probe_sve_signal
probe_sve_signal:
    ptrue   p0.b
    dup     z0.b, #0x35
    dup     z31.b, #0x7a
    brk     #0
    lastb   w0, p0, z0.b
    lastb   w1, p0, z31.b
    orr     w0, w0, w1, lsl #8
    ret

    .global probe_sve_clobber
probe_sve_clobber:
    pfalse  p0.b
    dup     z0.b, #0
    dup     z31.b, #0
    ret

.Lbad:
    mov     w0, #1
    ret

    .section .note.GNU-stack,"",%progbits
