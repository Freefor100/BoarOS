    .text
    .global _start
    .type _start, %function
_start:
#if defined(BTI_JUMP_TO_ENTRY)
    // Start just after argv[] and skip envp[] to find AT_ENTRY.
    ldr     x0, [sp]
    add     x1, sp, x0, lsl #3
    add     x1, x1, #16
1:  ldr     x0, [x1], #8
    cbnz    x0, 1b
2:  ldp     x0, x16, [x1], #16
    cmp     x0, #9
    b.eq    3f
    cbnz    x0, 2b
    mov     x0, #43
    b       .Lexit
3:  br      x16
#else
    adr     x16, .Lordinary
    blr     x16
    mov     x0, #42
#endif
.Lexit:
    mov     x8, #93
    svc     #0
    brk     #0
.Lordinary:
    mov     x0, #7 // No compatible landing instruction here.
    ret
    .size _start, . - _start

#if defined(BTI_PROPERTY)
    .section .note.gnu.property, "a", %note
    .balign 8
    .long   4, 16, 5
    .asciz  "GNU"
    .long   0xc0000000, 4, 1, 0
#endif
    .section .note.GNU-stack, "", %progbits
