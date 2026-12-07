    .text
    .global _start
_start:
    ldr     x0, [sp]                // argc from the common ELF loader
    cmp     x0, #1
    b.ne    .Lfailure
    ldr     x0, [sp, #8]
    adr     x1, .Linit
    ldr     w2, [x0]
    ldr     w3, [x1]
    cmp     w2, w3
    b.ne    .Lfailure
    ldrh    w2, [x0, #4]
    ldrh    w3, [x1, #4]
    cmp     w2, w3
    b.ne    .Lfailure
    mov     x0, #-100               // AT_FDCWD
    adr     x1, .Lpath
    mov     x2, #0
    mov     x3, #0
    mov     x8, #56                 // openat
    svc     #0
    tbnz    x0, #63, .Lfailure
    mov     x19, x0
    sub     sp, sp, #32
    mov     x1, sp
    mov     x2, #32
    mov     x8, #63                 // read
    svc     #0
    cmp     x0, #(.Lidentity_end - .Lidentity)
    b.ne    .Lfailure
    mov     x1, sp
    adr     x2, .Lidentity
.Lcompare:
    ldrb    w3, [x1], #1
    ldrb    w4, [x2], #1
    cmp     w3, w4
    b.ne    .Lfailure
    subs    x0, x0, #1
    b.ne    .Lcompare
    mov     x0, x19
    mov     x8, #57                 // close
    svc     #0
    cbnz    x0, .Lfailure
    mov     x0, #0
    b       .Lexit
.Lfailure:
    mov     x0, #1
.Lexit:
    mov     x8, #93
    svc     #0
    brk     #0
.Linit:
    .asciz "/init"
.Lpath:
    .asciz "/identity"
.Lidentity:
    .ascii "BoarOS AArch64 ext4 probe\n"
.Lidentity_end:

    .section .note.GNU-stack, "", %progbits
