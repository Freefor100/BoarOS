    .text
    .global user_smp_register_probe
    .type user_smp_register_probe, %function
user_smp_register_probe:
    sub     sp, sp, #672
    stp     x19, x20, [sp]
    mrs     x9, fpcr
    mrs     x10, fpsr
    stp     x9, x10, [sp, #16]
    stp     q8, q9, [sp, #32]
    stp     q10, q11, [sp, #64]
    stp     q12, q13, [sp, #96]
    stp     q14, q15, [sp, #128]
    mov     w19, w0
    mrs     x20, tpidr_el0
    .irp reg,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    movi    v\reg\().16b, #(\reg + 1)
    .endr
    mov     x9, #0x400000
    msr     fpcr, x9
    mov     x9, #0x10
    msr     fpsr, x9
    ldr     w9, =10000000
.Lspin:
    subs    w9, w9, #1
    b.ne    .Lspin
    cbz     w19, .Lcheck
    mov     x8, #178                 // gettid
    svc     #0
    mov     x1, x0
    mov     x8, #172                 // getpid
    svc     #0
    mov     x2, #10                  // SIGUSR1
    mov     x8, #131                 // tgkill
    svc     #0
    cbnz    x0, .Lbad
.Lcheck:
    mrs     x9, tpidr_el0
    cmp     x9, x20
    b.ne    .Lbad
    mrs     x9, fpcr
    cmp     x9, #0x400, lsl #12
    b.ne    .Lbad
    mrs     x9, fpsr
    cmp     x9, #0x10
    b.ne    .Lbad
    .irp reg,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    str     q\reg, [sp, #(160 + 16 * \reg)]
    .endr
    add     x9, sp, #160
    mov     x10, #0x0101010101010101
    mov     x11, x10
    mov     w0, #32
.Lvector:
    ldp     x12, x13, [x9], #16
    cmp     x12, x11
    ccmp    x13, x11, #0, eq
    b.ne    .Lbad
    add     x11, x11, x10
    subs    w0, w0, #1
    b.ne    .Lvector
    b       .Lrestore
.Lbad:
    mov     w0, #1
.Lrestore:
    ldp     x9, x10, [sp, #16]
    msr     fpcr, x9
    msr     fpsr, x10
    ldp     q8, q9, [sp, #32]
    ldp     q10, q11, [sp, #64]
    ldp     q12, q13, [sp, #96]
    ldp     q14, q15, [sp, #128]
    ldp     x19, x20, [sp]
    add     sp, sp, #672
    ret
    .size user_smp_register_probe, . - user_smp_register_probe
    .ltorg
    .section .note.GNU-stack, "", %progbits
