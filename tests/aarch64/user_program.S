    .text
    .global _start
_start:
    mrs     x4, tpidr_el0
    cmp     x4, #0x234
    b.ne    .Lbad
    umov    w4, v0.b[0]
    cbnz    w4, .Lbad
    mrs     x4, fpcr
    cbnz    x4, .Lbad
    mrs     x4, fpsr
    cbnz    x4, .Lbad
    bl      .Lnext_text_page
    cmp     x4, #0x321
    b.ne    .Lbad
    dup     v0.16b, w6
    dup     v31.16b, w6
    and     x27, x6, #3
    lsl     x27, x27, #22
    msr     fpcr, x27
    and     x26, x6, #0x1f
    msr     fpsr, x26
    ldr     x4, [x9]                 // user mapping at the former kernel address
    cmp     x4, x6
    b.ne    .Lbad
    adr     x19, .Ldata
    ldp     x0, x1, [x19]
    cmp     x0, #0x123
    b.ne    .Lbad
    cbnz    x1, .Lbad
    mov     x28, #0x456
    str     x28, [x19, #8]
    stp     x19, x28, [sp, #-16]!
    mov     x8, #0x10
    mov     x1, #1
    mov     x2, #2
    mov     x3, #3
    mov     x4, #4
    mov     x5, #5
    svc     #0
    cmp     x0, #0x567
    b.ne    .Lbad
    ldp     x1, x2, [sp], #16
    cmp     x1, x19
    b.ne    .Lbad
    cmp     x2, x28
    b.ne    .Lbad
    ldr     x2, [x19, #8]
    cmp     x2, #0x456
    b.ne    .Lbad
    umov    w4, v0.b[0]
    cmp     w4, w6
    b.ne    .Lbad
    umov    w4, v31.b[15]
    cmp     w4, w6
    b.ne    .Lbad
    mrs     x4, fpcr
    cmp     x4, x27
    b.ne    .Lbad
    mrs     x4, fpsr
    cmp     x4, x26
    b.ne    .Lbad

    adr     x3, _start
    str     w0, [x3]                 // the text page is read-only at EL0
    ldr     x0, [x7]                 // high kernel text is inaccessible at EL0
    sub     x3, sp, #1, lsl #12
    ldr     x0, [x3, #-8]            // guard page below the user stack
    adr     x4, .Lafter_execute
    br      x19                     // user data is non-executable
.Lafter_execute:
    mov     x8, #0x30
    svc     #0
    ldr     x4, [x9]                 // warm the active root's translation
    cmp     x4, x6
    b.ne    .Lbad
    mov     x8, #0x31
    svc     #0
    str     xzr, [x9]                // an EL1 update made this page read-only
    ldr     x4, [x9]                 // faults with no access, then succeeds on retry
    cmp     x4, x6
    b.ne    .Lbad
    mov     x8, #0x32
    svc     #0
    ldr     x4, [x9]                 // EL1 unmapped the page
    cbnz    x4, .Lbad                // retry sees the newly zeroed frame
    mov     x8, #0x33
    svc     #0
    ldr     x4, [x10]                // missing page, then retry with the new mapping
    cmp     x4, x11
    b.ne    .Lbad
    mov     x8, #0x34
    svc     #0
    ldr     x4, [x10, #8192]         // two pages inserted in one batch
    cmp     x4, x11
    b.ne    .Lbad
    ldr     x4, [x10, #16384]
    cmp     x4, x6
    b.ne    .Lbad
    cbnz    x12, .Lchild
    str     x6, [x10]                // retry on the private copy
    mov     x8, #0x35
    svc     #0
    ldr     x4, [x10]                // source address faults after relocation
    ldr     x4, [x13]                // destination still reads the same frame
    cmp     x4, x6
    b.ne    .Lbad
    mov     x8, #0x38
    svc     #0
    ldr     x4, [x14]                // initial read within a 2 MiB block
    cmp     x4, x6
    b.ne    .Lbad
    mov     x8, #0x39
    svc     #0
    cbnz    x12, .Lhuge_child
    str     xzr, [x14]               // block write protection, then private replacement
    mov     x8, #0x3a
    svc     #0
    ldr     x4, [x14]                // faults while the block is withdrawn
    cbnz    x4, .Lbad                // retries after the block is split into base pages
    ldr     x4, [x15]
    cmp     x4, x6
    b.ne    .Lbad
    str     xzr, [x15]
    mov     x8, #0x3b
    svc     #0
    ldr     x4, [x14]                // this base page was removed independently
    blr     x16                     // kernel-written code made executable
    cmp     w0, #11
    b.ne    .Lbad
    mov     x8, #0x3d
    svc     #0
    str     w17, [x16]               // a user mapping can request both W and X
    blr     x16                     // kernel updated the instruction at the same address
    cmp     w0, #22
    b.ne    .Lbad
    mov     x8, #0x3e
    svc     #0
    blr     x18                     // execute a page installed by the batch mapper
    cmp     w0, #33
    b.ne    .Lbad
    mov     x8, #0x3f
    svc     #0
    b       .Lbad
.Lhuge_child:
    ldr     x4, [x14]
    cmp     x4, x6
    b.ne    .Lbad
    mov     x8, #0x3c
    svc     #0
    b       .Lbad
.Lchild:
    ldr     x4, [x10]                // the child still reads the pre-fork value
    cmp     x4, x11
    b.ne    .Lbad
    mov     x8, #0x36
    svc     #0
    str     xzr, [x10]               // sole owner regains write access in place
    mov     x8, #0x37
    svc     #0
.Lbad:
    brk     #0

    .balign 4096
.Lnext_text_page:
    mov     x4, #0x321
    ret

    .data
    .balign 8
.Ldata:
    .quad   0x123
    .bss
    .balign 8
    .space  8
