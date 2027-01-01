#include <arch/aarch64/mmu.h>

/* Recover only the unprivileged operands. A bad kernel source or destination
 * remains a kernel fault. C resolves pageable faults after the exception
 * frame has unwound. */
    .macro recover instruction, target
    .pushsection .rodata.uaccess_fixups,"a",%progbits
    .quad   \instruction, \target
    .popsection
    .endm

    .pushsection .rodata.uaccess_fixups,"a",%progbits
    .balign 8
.Lfixups_start:
    .popsection

    .text
    .macro copy name, to_user, user
    .global \name
    .type   \name, %function
\name:
.Lnext\@:
    cbz     x2, .Ldone\@
    /* No single user access crosses a 4 KiB page boundary. */
    tst     \user, #7
    b.ne    .Lbyte\@
    .if \to_user
    cmp     x2, #64
    b.lo    .Lgroup32\@
    sub     x2, x2, #64
.Lgroup64\@:
    ldp     x3, x4, [x1]
    ldp     x5, x6, [x1, #16]
    ldp     x7, x8, [x1, #32]
    ldp     x10, x11, [x1, #48]
.Lwide_store0:
    sttr    x3, [x0]
.Lwide_store8:
    sttr    x4, [x0, #8]
.Lwide_store16:
    sttr    x5, [x0, #16]
.Lwide_store24:
    sttr    x6, [x0, #24]
.Lwide_store32:
    sttr    x7, [x0, #32]
.Lwide_store40:
    sttr    x8, [x0, #40]
.Lwide_store48:
    sttr    x10, [x0, #48]
.Lwide_store56:
    sttr    x11, [x0, #56]
    add     x0, x0, #64
    add     x1, x1, #64
    subs    x2, x2, #64
    b.hs    .Lgroup64\@
    add     x2, x2, #64
.Lgroup32\@:
    .endif
    cmp     x2, #32
    b.lo    .Lwords\@
    /* Bias the count by one group so the loop can subtract and test
     * the next group's availability with the same instruction. */
    sub     x2, x2, #32
.Lbulk\@:
    .if \to_user
    ldp     x3, x4, [x1]
    ldp     x5, x6, [x1, #16]
    .endif
.Lbulk0\@:
    .if \to_user
    sttr    x3, [x0]
    .else
    ldtr    x3, [x1]
    .endif
.Lbulk8\@:
    .if \to_user
    sttr    x4, [x0, #8]
    .else
    ldtr    x4, [x1, #8]
    .endif
.Lbulk16\@:
    .if \to_user
    sttr    x5, [x0, #16]
    .else
    ldtr    x5, [x1, #16]
    .endif
.Lbulk24\@:
    .if \to_user
    sttr    x6, [x0, #24]
    .else
    ldtr    x6, [x1, #24]
    stp     x3, x4, [x0]
    stp     x5, x6, [x0, #16]
    .endif
    add     x0, x0, #32
    add     x1, x1, #32
    subs    x2, x2, #32
    b.hs    .Lbulk\@
    add     x2, x2, #32
.Lwords\@:
    cmp     x2, #8
    b.lo    .Ltail\@
    .if \to_user
    ldr     x3, [x1]
.Lword\@:
    sttr    x3, [x0]
    .else
.Lword\@:
    ldtr    x3, [x1]
    str     x3, [x0]
    .endif
    add     x0, x0, #8
    add     x1, x1, #8
    sub     x2, x2, #8
    b       .Lwords\@
.Ltail\@:
    cbz     x2, .Ldone\@
.Lbyte\@:
    .if \to_user
    ldrb    w3, [x1]
.Luser_byte\@:
    sttrb   w3, [x0]
    .else
.Luser_byte\@:
    ldtrb   w3, [x1]
    strb    w3, [x0]
    .endif
    add     x0, x0, #1
    add     x1, x1, #1
    sub     x2, x2, #1
    b       .Lnext\@
.Ldone\@:
    mov     x0, xzr
    mov     x1, xzr
    ret

    /* Publish all the words loaded before a fault in a read batch. */
.Lpartial24\@:
    .if !\to_user
    str     x5, [x0, #16]
    .endif
    sub     x2, x2, #8
.Lpartial16\@:
    .if !\to_user
    str     x4, [x0, #8]
    .endif
    sub     x2, x2, #8
.Lpartial8\@:
    .if !\to_user
    str     x3, [x0]
    .endif
    sub     x2, x2, #8
.Lbulk_fault\@:
    add     x2, x2, #32
.Lfault\@:
    mov     x0, x2
    mov     x1, x9
    ret
    .if \to_user
    /* x2 excludes the current group. Add the stores from the fault onward. */
    .irp n,0,8,16,24,32,40,48,56
.Lwide_fault\n:
    add     x2, x2, #(64-\n)
    b .Lwide_fault_done
    recover .Lwide_store\n,.Lwide_fault\n
    .endr
.Lwide_fault_done:
    b .Lfault\@
    .endif
    .size   \name, . - \name
    recover .Lbulk0\@, .Lbulk_fault\@
    recover .Lbulk8\@, .Lpartial8\@
    recover .Lbulk16\@, .Lpartial16\@
    recover .Lbulk24\@, .Lpartial24\@
    recover .Lword\@, .Lfault\@
    recover .Luser_byte\@, .Lfault\@
    .endm

    copy aarch64_copy_to_user, 1, x0
    copy aarch64_copy_from_user, 0, x1

    .global aarch64_copy_string_from_user
    .type   aarch64_copy_string_from_user, %function
aarch64_copy_string_from_user:
    mov     x5, #0x0101010101010101
    mov     x6, #0x8080808080808080
.Lstring_next:
    cbz     x2, .Lstring_done
    cmp     x2, #8
    b.lo    .Lstring_byte
    tst     x1, #7
    b.ne    .Lstring_byte
.Lstring_load_word:
    ldtr    x3, [x1]
    sub     x4, x3, x5
    bic     x4, x4, x3
    ands    x4, x4, x6
    b.ne    .Lstring_last
    str     x3, [x0], #8
    add     x1, x1, #8
    sub     x2, x2, #8
    b       .Lstring_next
.Lstring_last:
    /* A borrow can mark a byte after the first zero. Only the lowest
     * marked lane matters on little-endian AArch64. Use the word already
     * read and store exactly the prefix plus NUL, even at the page end. */
    rbit    x4, x4
    clz     x4, x4
    lsr     x4, x4, #3
    sub     x2, x2, x4
    tbz     x4, #2, 1f
    str     w3, [x0], #4
    lsr     x3, x3, #32
1:  tbz     x4, #1, 2f
    strh    w3, [x0], #2
    lsr     x3, x3, #16
2:  tbz     x4, #0, 3f
    strb    w3, [x0], #1
3:  strb    wzr, [x0]
    b       .Lstring_done
.Lstring_byte:
    ldtrb   w3, [x1]
    strb    w3, [x0], #1
    cbz     w3, .Lstring_done
    add     x1, x1, #1
    sub     x2, x2, #1
    b       .Lstring_next
.Lstring_done:
    mov     x0, x2
    mov     x1, xzr
    ret
.Lstring_fault:
    mov     x0, x2
    mov     x1, x9
    ret
    .size   aarch64_copy_string_from_user, . - aarch64_copy_string_from_user
    recover .Lstring_load_word, .Lstring_fault
    recover .Lstring_byte, .Lstring_fault

    .global aarch64_try_load_user_u32
    .type   aarch64_try_load_user_u32, %function
aarch64_try_load_user_u32:
.Lload_user_u32:
    ldtr    w2, [x0]
    dmb     ishld
    str     w2, [x1]
    mov     w0, #1
    ret
.Lload_user_u32_fault:
    mov     w0, #0
    ret
    .size   aarch64_try_load_user_u32, . - aarch64_try_load_user_u32
    recover .Lload_user_u32, .Lload_user_u32_fault

#ifdef BOAROS_AARCH64_SCHEDULER
    .global aarch64_gcs_store_unprivileged
    .type   aarch64_gcs_store_unprivileged, %function
aarch64_gcs_store_unprivileged:
.Lgcs_store:
    .inst   0xd91f1c01            // GCSSTTR x1, [x0]
    mov     x0, xzr
    ret
.Lgcs_fault:
    mov     x0, x9
    ret
    .size   aarch64_gcs_store_unprivileged, . - aarch64_gcs_store_unprivileged
    recover .Lgcs_store, .Lgcs_fault
#endif

    .pushsection .rodata.uaccess_fixups,"a",%progbits
.Lfixups_end:
    .popsection

    .global aarch64_kernel_sync
    .type   aarch64_kernel_sync, %function
aarch64_kernel_sync:
    stp     x0, x1, [sp, #-48]!
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    ubfx    x3, x0, #26, #6
    cmp     x3, #0x25             // Data abort from EL1
    b.ne    .Lfatal
    tbnz    x0, #10, .Lfatal      // FAR not valid
    // TBI0 permits a top byte in FAR. Bits below that byte must still select TTBR0.
    ubfx    x3, x2, #AARCH64_VA_BITS, #(56 - AARCH64_VA_BITS)
    cbnz    x3, .Lfatal
    adrp    x3, .Lfixups_start
    add     x3, x3, :lo12:.Lfixups_start
    adrp    x4, .Lfixups_end
    add     x4, x4, :lo12:.Lfixups_end
.Llookup:
    cmp     x3, x4
    b.hs    .Lfatal
    ldp     x5, x2, [x3], #16
    cmp     x5, x1
    b.ne    .Llookup
    mov     x9, x0               // Reserved scratch in the copy routines
    msr     elr_el1, x2
    ldp     x4, x5, [sp, #32]
    ldp     x2, x3, [sp, #16]
    ldp     x0, x1, [sp], #48
    eret
.Lfatal:
    mrs     x2, far_el1
    add     sp, sp, #48
    b       aarch64_boot_exception
    .size   aarch64_kernel_sync, . - aarch64_kernel_sync

    .section .note.GNU-stack,"",%progbits
