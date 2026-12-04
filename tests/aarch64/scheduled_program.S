    .section .rodata.aarch64_scheduled_program, "a", %progbits
    .balign 4
    .global aarch64_scheduled_program, aarch64_scheduled_program_end
aarch64_scheduled_program:
    mov     x25, #1
    mov     x19, #0x20000
    ldr     x1, [x19]                // demand-zero read fault
    cbnz    x1, .Lfailure
    mov     x25, #2
    mov     x8, #172                 // getpid
    svc     #0
    cmp     x0, #0
    b.le    .Lfailure
    mov     x24, x0
    mov     x25, #3
    mov     x8, #259                 // RISC-V private syscall absent on arm64
    svc     #0
    cmn     x0, #38                  // ENOSYS
    b.ne    .Lfailure

    mov     x25, #10
    sub     sp, sp, #32
    adr     x1, .Lsignal_handler
    mov     x2, #4                  // SA_SIGINFO
    stp     x1, x2, [sp]
    stp     xzr, xzr, [sp, #16]
    mov     x0, #10                 // SIGUSR1
    mov     x1, sp
    mov     x2, #0
    mov     x3, #8
    mov     x8, #134                 // rt_sigaction
    svc     #0
    cbnz    x0, .Lfailure
    add     sp, sp, #32
    mov     x0, x24
    mov     x1, #10
    movi    v0.16b, #0x31
    mov     x2, #(1 << 22)
    msr     fpcr, x2
    mov     x2, #1
    msr     fpsr, x2
    mov     x8, #129                 // kill(getpid(), SIGUSR1)
    svc     #0
    cbnz    x0, .Lfailure
    ldr     x1, [x19, #8]
    cmp     x1, #10
    b.ne    .Lfailure
    umov    w1, v0.b[0]             // rt_sigreturn restored interrupted FP/SIMD
    cmp     w1, #0x31
    b.ne    .Lfailure
    mrs     x1, fpcr
    cmp     x1, #(1 << 22)
    b.ne    .Lfailure
    mrs     x1, fpsr
    cmp     x1, #1
    b.ne    .Lfailure

    mov     x25, #4

    mov     x0, #17                  // SIGCHLD
    mov     x1, #0
    mov     x2, #0
    mov     x3, #0
    mov     x4, #0
    mov     x8, #220                 // clone
    svc     #0
    cbz     x0, .Lchild
    cmp     x0, #0
    b.lt    .Lfailure
    mov     x20, x0
    mov     x21, #55
    str     x21, [x19]              // private write after clone
    mov     x25, #5
    mov     x0, x20
    sub     x1, sp, #16
    mov     x2, #0
    mov     x3, #0
    mov     x8, #260                 // wait4
    svc     #0
    cmp     x0, x20
    b.ne    .Lfailure
    mov     x25, #6
    ldur    w1, [sp, #-16]
    cmp     w1, #0x900
    b.ne    .Lfailure
    mov     x25, #7
    ldr     x1, [x19]
    cmp     x1, x21
    b.ne    .Lfailure
    mov     x0, #0
    b       .Lexit
.Lchild:
    mov     x25, #8
    ldr     x1, [x19]
    cbnz    x1, .Lfailure
    mov     x1, #42
    str     x1, [x19]
    mov     x0, #9
    b       .Lexit
.Lfailure:
    mov     x0, x25
.Lexit:
    mov     x8, #93                  // exit
    svc     #0
    brk     #0
.Lsignal_handler:
    ldr     w2, [x1]                 // siginfo.si_signo
    cmp     w2, w0
    b.ne    .Lfailure
    str     x0, [x19, #8]
    movi    v0.16b, #0x42
    msr     fpcr, xzr
    msr     fpsr, xzr
    ret                              // vDSO rt_sigreturn
aarch64_scheduled_program_end:

    .section .note.GNU-stack, "", %progbits
