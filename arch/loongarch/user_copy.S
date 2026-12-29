/* Local-MM copies fault only at the annotated user accesses. Recovery returns
 * the completed prefix to C; page resolution runs after the trap frame is gone.
 * Kernel operands are not annotated: a bad kernel pointer is still fatal.
 * LoongArch user PTEs encode PLV=3 with RPLV=0, so PLV0 accesses them directly. */

    .macro recover instruction, target
    .pushsection .rodata.la_uaccess_fixups,"a",@progbits
    .dword \instruction, \target
    .popsection
    .endm

    .pushsection .rodata.la_uaccess_fixups,"a",@progbits
    .balign 8
    .globl la_uaccess_fixups_start
la_uaccess_fixups_start:
    .popsection

    .macro copy name, to_user
    .section .text.\name,"ax",@progbits
    .balign 4
    .globl \name
    .type \name,@function
\name:
    beqz $a2, .Ldone\@
    .if !\to_user
    addi.d $t1, $a2, -1
    bnez $t1, .Lnot_one\@
.Lread_one\@:
    ld.bu $t0, $a1, 0
    st.b $t0, $a0, 0
    move $a0, $zero
    move $a1, $zero
    jr $ra
.Lnot_one\@:
    .endif
    xor $t1, $a0, $a1
    andi $t1, $t1, 7
    .if \to_user
    bnez $t1, .Ldst_align\@
    .else
    bnez $t1, .Lbytes\@
    .endif
.Lalign\@:
    andi $t1, $a0, 7
    beqz $t1, .Lbatch\@
.Lread_align\@:
    ld.bu $t0, $a1, 0
.Lwrite_align\@:
    st.b $t0, $a0, 0
    addi.d $a0, $a0, 1
    addi.d $a1, $a1, 1
    addi.d $a2, $a2, -1
    beqz $a2, .Ldone\@
    b .Lalign\@
.Lbatch\@:
    li.w $t1, 32
    bltu $a2, $t1, .Lwords\@
    /* Both addresses are word aligned. Each faulting user word has its
     * own recovery point, including words on the next page. */
    li.w $t1, 128
    bltu $a2, $t1, .Lcheck64\@
    .balign 16
.Lgroup128\@:
    .if \to_user
    ld.d $t0, $a1, 0
    ld.d $t2, $a1, 8
    ld.d $t3, $a1, 16
    ld.d $t4, $a1, 24
    ld.d $a3, $a1, 32
    ld.d $a4, $a1, 40
    ld.d $a5, $a1, 48
    ld.d $a6, $a1, 56
.Lwide128_store0:
    st.d $t0, $a0, 0
.Lwide128_store8:
    st.d $t2, $a0, 8
.Lwide128_store16:
    st.d $t3, $a0, 16
.Lwide128_store24:
    st.d $t4, $a0, 24
.Lwide128_store32:
    st.d $a3, $a0, 32
.Lwide128_store40:
    st.d $a4, $a0, 40
.Lwide128_store48:
    st.d $a5, $a0, 48
.Lwide128_store56:
    st.d $a6, $a0, 56
    ld.d $t0, $a1, 64
    ld.d $t2, $a1, 72
    ld.d $t3, $a1, 80
    ld.d $t4, $a1, 88
    ld.d $a3, $a1, 96
    ld.d $a4, $a1, 104
    ld.d $a5, $a1, 112
    ld.d $a6, $a1, 120
.Lwide128_store64:
    st.d $t0, $a0, 64
.Lwide128_store72:
    st.d $t2, $a0, 72
.Lwide128_store80:
    st.d $t3, $a0, 80
.Lwide128_store88:
    st.d $t4, $a0, 88
.Lwide128_store96:
    st.d $a3, $a0, 96
.Lwide128_store104:
    st.d $a4, $a0, 104
.Lwide128_store112:
    st.d $a5, $a0, 112
.Lwide128_store120:
    st.d $a6, $a0, 120
    .else
.Lwide128_read0:
    ld.d $t0, $a1, 0
.Lwide128_read8:
    ld.d $t2, $a1, 8
.Lwide128_read16:
    ld.d $t3, $a1, 16
.Lwide128_read24:
    ld.d $t4, $a1, 24
.Lwide128_read32:
    ld.d $a3, $a1, 32
.Lwide128_read40:
    ld.d $a4, $a1, 40
.Lwide128_read48:
    ld.d $a5, $a1, 48
.Lwide128_read56:
    ld.d $a6, $a1, 56
    st.d $t0, $a0, 0
    st.d $t2, $a0, 8
    st.d $t3, $a0, 16
    st.d $t4, $a0, 24
    st.d $a3, $a0, 32
    st.d $a4, $a0, 40
    st.d $a5, $a0, 48
    st.d $a6, $a0, 56
.Lwide128_read64:
    ld.d $t0, $a1, 64
.Lwide128_read72:
    ld.d $t2, $a1, 72
.Lwide128_read80:
    ld.d $t3, $a1, 80
.Lwide128_read88:
    ld.d $t4, $a1, 88
.Lwide128_read96:
    ld.d $a3, $a1, 96
.Lwide128_read104:
    ld.d $a4, $a1, 104
.Lwide128_read112:
    ld.d $a5, $a1, 112
.Lwide128_read120:
    ld.d $a6, $a1, 120
    st.d $t0, $a0, 64
    st.d $t2, $a0, 72
    st.d $t3, $a0, 80
    st.d $t4, $a0, 88
    st.d $a3, $a0, 96
    st.d $a4, $a0, 104
    st.d $a5, $a0, 112
    st.d $a6, $a0, 120
    .endif
    addi.d $a0, $a0, 128
    addi.d $a1, $a1, 128
    addi.d $a2, $a2, -128
    bgeu $a2, $t1, .Lgroup128\@
.Lcheck64\@:
    li.w $t1, 64
    bltu $a2, $t1, .Lcheck32\@
    .if \to_user
    ld.d $t0, $a1, 0
    ld.d $t2, $a1, 8
    ld.d $t3, $a1, 16
    ld.d $t4, $a1, 24
    ld.d $a3, $a1, 32
    ld.d $a4, $a1, 40
    ld.d $a5, $a1, 48
    ld.d $a6, $a1, 56
.Lwide_store0:
    st.d $t0, $a0, 0
.Lwide_store8:
    st.d $t2, $a0, 8
.Lwide_store16:
    st.d $t3, $a0, 16
.Lwide_store24:
    st.d $t4, $a0, 24
.Lwide_store32:
    st.d $a3, $a0, 32
.Lwide_store40:
    st.d $a4, $a0, 40
.Lwide_store48:
    st.d $a5, $a0, 48
.Lwide_store56:
    st.d $a6, $a0, 56
    .else
.Lwide_read0:
    ld.d $t0, $a1, 0
.Lwide_read8:
    ld.d $t2, $a1, 8
.Lwide_read16:
    ld.d $t3, $a1, 16
.Lwide_read24:
    ld.d $t4, $a1, 24
.Lwide_read32:
    ld.d $a3, $a1, 32
.Lwide_read40:
    ld.d $a4, $a1, 40
.Lwide_read48:
    ld.d $a5, $a1, 48
.Lwide_read56:
    ld.d $a6, $a1, 56
    st.d $t0, $a0, 0
    st.d $t2, $a0, 8
    st.d $t3, $a0, 16
    st.d $t4, $a0, 24
    st.d $a3, $a0, 32
    st.d $a4, $a0, 40
    st.d $a5, $a0, 48
    st.d $a6, $a0, 56
    .endif
    addi.d $a0, $a0, 64
    addi.d $a1, $a1, 64
    addi.d $a2, $a2, -64
.Lcheck32\@:
    li.w $t1, 32
    bltu $a2, $t1, .Lwords\@
.Lgroup32\@:
    li.w $t1, 32
.Lread0\@:
    ld.d $t0, $a1, 0
    .if \to_user
    ld.d $t2, $a1, 8
    ld.d $t3, $a1, 16
    ld.d $t4, $a1, 24
.Lwrite0\@:
    st.d $t0, $a0, 0
.Lwrite8\@:
    st.d $t2, $a0, 8
.Lwrite16\@:
    st.d $t3, $a0, 16
.Lwrite24\@:
    st.d $t4, $a0, 24
    .else
.Lread8\@:
    ld.d $t2, $a1, 8
.Lread16\@:
    ld.d $t3, $a1, 16
.Lread24\@:
    ld.d $t4, $a1, 24
.Lwrite0\@:
    st.d $t0, $a0, 0
.Lwrite8\@:
    st.d $t2, $a0, 8
.Lwrite16\@:
    st.d $t3, $a0, 16
.Lwrite24\@:
    st.d $t4, $a0, 24
    .endif
    addi.d $a0, $a0, 32
    addi.d $a1, $a1, 32
    addi.d $a2, $a2, -32
    bgeu $a2, $t1, .Lread0\@
.Lwords\@:
    li.w $t1, 8
    bltu $a2, $t1, .Lbytes\@
.Lword\@:
.Lread_word\@:
    ld.d $t0, $a1, 0
.Lwrite_word\@:
    st.d $t0, $a0, 0
    addi.d $a0, $a0, 8
    addi.d $a1, $a1, 8
    addi.d $a2, $a2, -8
    bgeu $a2, $t1, .Lword\@
    .if \to_user
    b .Lbytes\@
/* Align user stores, then assemble each word from aligned in-range kernel
 * loads so every recovered store reports exact remaining bytes in $a2. */
.Ldst_align\@:
    andi $t1, $a0, 7
    beqz $t1, .Lshift_prepare\@
    ld.bu $t0, $a1, 0
.Lwrite_dst_align\@:
    st.b $t0, $a0, 0
    addi.d $a0, $a0, 1
    addi.d $a1, $a1, 1
    addi.d $a2, $a2, -1
    bnez $a2, .Ldst_align\@
    b .Ldone\@
.Lshift_prepare\@:
    li.w $t1, 16
    bltu $a2, $t1, .Lbytes\@
    andi $t3, $a1, 7
    sub.d $t4, $zero, $a1
    andi $t4, $t4, 7
    add.d $a3, $a1, $t4
    addi.d $a4, $t4, 8
    slli.d $t3, $t3, 3
    slli.d $t4, $t4, 3
    move $a5, $a1
    move $t2, $zero
    move $a6, $zero
.Lshift_prefix\@:
    ld.bu $t0, $a5, 0
    sll.d $t0, $t0, $a6
    or $t2, $t2, $t0
    addi.d $a6, $a6, 8
    addi.d $a5, $a5, 1
    bne $a5, $a3, .Lshift_prefix\@
    addi.d $t6, $a4, 24
    bgeu $a2, $t6, .Lshift_batch\@
.Lshift_words\@:
    ld.d $a5, $a3, 0
    sll.d $t0, $a5, $t4
    or $t0, $t0, $t2
.Lwrite_shift_word\@:
    st.d $t0, $a0, 0
    srl.d $t2, $a5, $t3
    addi.d $a0, $a0, 8
    addi.d $a1, $a1, 8
    addi.d $a2, $a2, -8
    addi.d $a3, $a3, 8
    bgeu $a2, $a4, .Lshift_words\@
    .endif
.Lbytes\@:
    beqz $a2, .Ldone\@
.Lread_byte\@:
    ld.bu $t0, $a1, 0
.Lwrite_byte\@:
    st.b $t0, $a0, 0
    addi.d $a0, $a0, 1
    addi.d $a1, $a1, 1
    addi.d $a2, $a2, -1
    b .Lbytes\@
.Ldone\@:
    move $a0, $zero
    move $a1, $zero
    jr $ra
    .if \to_user
    .balign 16
.Lshift_batch\@:
    ld.d $a5, $a3, 0
    ld.d $a6, $a3, 8
    ld.d $a7, $a3, 16
    ld.d $t1, $a3, 24
    sll.d $t0, $a5, $t4
    or $t2, $t2, $t0
    srl.d $t0, $a5, $t3
    sll.d $a5, $a6, $t4
    or $a5, $a5, $t0
    srl.d $t0, $a6, $t3
    sll.d $a6, $a7, $t4
    or $a6, $a6, $t0
    srl.d $t0, $a7, $t3
    sll.d $a7, $t1, $t4
    or $a7, $a7, $t0
.Lwrite_shift0\@:
    st.d $t2, $a0, 0
.Lwrite_shift8\@:
    st.d $a5, $a0, 8
.Lwrite_shift16\@:
    st.d $a6, $a0, 16
.Lwrite_shift24\@:
    st.d $a7, $a0, 24
    srl.d $t2, $t1, $t3
    addi.d $a0, $a0, 32
    addi.d $a1, $a1, 32
    addi.d $a2, $a2, -32
    addi.d $a3, $a3, 32
    bgeu $a2, $t6, .Lshift_batch\@
    bgeu $a2, $a4, .Lshift_words\@
    b .Lbytes\@
    .endif
.Lfail24\@:
    .if !\to_user
    st.d $t3, $a0, 16
    st.d $t2, $a0, 8
    st.d $t0, $a0, 0
    .endif
    addi.d $a2, $a2, -24
    b .Lfail\@
.Lfail16\@:
    .if !\to_user
    st.d $t2, $a0, 8
    st.d $t0, $a0, 0
    .endif
    addi.d $a2, $a2, -16
    b .Lfail\@
.Lfail8\@:
    .if !\to_user
    st.d $t0, $a0, 0
    .endif
    addi.d $a2, $a2, -8
.Lfail\@:
    move $a0, $a2
    move $a1, $t5
    jr $ra
    .if \to_user
    recover .Lwrite_align\@, .Lfail\@
    .irp n, 0, 8, 16, 24, 32, 40, 48, 56
.Lwide_fault\n:
    addi.d $a2, $a2, -\n
    b .Lwide_fault_done
    recover .Lwide_store\n, .Lwide_fault\n
    recover .Lwide128_store\n, .Lwide_fault\n
    .endr
    .irp n, 64, 72, 80, 88, 96, 104, 112, 120
.Lwide_fault\n:
    addi.d $a2, $a2, -\n
    b .Lwide_fault_done
    recover .Lwide128_store\n, .Lwide_fault\n
    .endr
.Lwide_fault_done:
    b .Lfail\@
    recover .Lwrite0\@, .Lfail\@
    recover .Lwrite8\@, .Lfail8\@
    recover .Lwrite16\@, .Lfail16\@
    recover .Lwrite24\@, .Lfail24\@
    recover .Lwrite_word\@, .Lfail\@
    recover .Lwrite_dst_align\@, .Lfail\@
    recover .Lwrite_shift_word\@, .Lfail\@
    recover .Lwrite_shift0\@, .Lfail\@
    recover .Lwrite_shift8\@, .Lfail8\@
    recover .Lwrite_shift16\@, .Lfail16\@
    recover .Lwrite_shift24\@, .Lfail24\@
    recover .Lwrite_byte\@, .Lfail\@
    .else
.Lrf56:
    st.d $a5, $a0, 48
    addi.d $a2, $a2, -8
.Lrf48:
    st.d $a4, $a0, 40
    addi.d $a2, $a2, -8
.Lrf40:
    st.d $a3, $a0, 32
    addi.d $a2, $a2, -8
.Lrf32:
    st.d $t4, $a0, 24
    addi.d $a2, $a2, -8
    b .Lfail24\@
.Lrf120:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lrf56
.Lrf112:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lrf48
.Lrf104:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lrf40
.Lrf96:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lrf32
.Lrf88:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lfail24\@
.Lrf80:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lfail16\@
.Lrf72:
    addi.d $a0, $a0, 64
    addi.d $a2, $a2, -64
    b .Lfail8\@
.Lrf64:
    addi.d $a2, $a2, -64
    b .Lfail\@
    recover .Lread_one\@, .Lfail\@
    recover .Lread_align\@, .Lfail\@
    recover .Lwide128_read0, .Lfail\@
    recover .Lwide128_read8, .Lfail8\@
    recover .Lwide128_read16, .Lfail16\@
    recover .Lwide128_read24, .Lfail24\@
    recover .Lwide128_read32, .Lrf32
    recover .Lwide128_read40, .Lrf40
    recover .Lwide128_read48, .Lrf48
    recover .Lwide128_read56, .Lrf56
    recover .Lwide128_read64, .Lrf64
    recover .Lwide128_read72, .Lrf72
    recover .Lwide128_read80, .Lrf80
    recover .Lwide128_read88, .Lrf88
    recover .Lwide128_read96, .Lrf96
    recover .Lwide128_read104, .Lrf104
    recover .Lwide128_read112, .Lrf112
    recover .Lwide128_read120, .Lrf120
    recover .Lwide_read0, .Lfail\@
    recover .Lwide_read8, .Lfail8\@
    recover .Lwide_read16, .Lfail16\@
    recover .Lwide_read24, .Lfail24\@
    recover .Lwide_read32, .Lrf32
    recover .Lwide_read40, .Lrf40
    recover .Lwide_read48, .Lrf48
    recover .Lwide_read56, .Lrf56
    recover .Lread0\@, .Lfail\@
    recover .Lread8\@, .Lfail8\@
    recover .Lread16\@, .Lfail16\@
    recover .Lread24\@, .Lfail24\@
    recover .Lread_word\@, .Lfail\@
    recover .Lread_byte\@, .Lfail\@
    .endif
    .size \name, .-\name
    .endm

    copy la_copy_to_user, 1
    copy la_copy_from_user, 0

    .section .text.la_copy_string_from_user,"ax",@progbits
    .balign 4
    .globl la_copy_string_from_user
    .type la_copy_string_from_user,@function
la_copy_string_from_user:
    /* Stop at NUL without reading the next byte, even across a page boundary. */
    li.w $t1, 4
    bltu $a2, $t1, .Lstring_tail
.Lstring_read0:
    ld.bu $t0, $a1, 0
    st.b $t0, $a0, 0
    beqz $t0, .Lstring_done
.Lstring_read1:
    ld.bu $t0, $a1, 1
    st.b $t0, $a0, 1
    beqz $t0, .Lstring_done1
.Lstring_read2:
    ld.bu $t0, $a1, 2
    st.b $t0, $a0, 2
    beqz $t0, .Lstring_done2
.Lstring_read3:
    ld.bu $t0, $a1, 3
    st.b $t0, $a0, 3
    beqz $t0, .Lstring_done3
    addi.d $a0, $a0, 4
    addi.d $a1, $a1, 4
    addi.d $a2, $a2, -4
    bgeu $a2, $t1, .Lstring_read0
.Lstring_tail:
    beqz $a2, .Lstring_done
.Lstring_read:
    ld.bu $t0, $a1, 0
    st.b $t0, $a0, 0
    beqz $t0, .Lstring_done
    addi.d $a0, $a0, 1
    addi.d $a1, $a1, 1
    addi.d $a2, $a2, -1
    bnez $a2, .Lstring_read
    b .Lstring_done
.Lstring_done3:
    addi.d $a2, $a2, -1
.Lstring_done2:
    addi.d $a2, $a2, -1
.Lstring_done1:
    addi.d $a2, $a2, -1
.Lstring_done:
    move $a0, $a2
    move $a1, $zero
    jr $ra
.Lstring_fault3:
    addi.d $a2, $a2, -1
.Lstring_fault2:
    addi.d $a2, $a2, -1
.Lstring_fault1:
    addi.d $a2, $a2, -1
.Lstring_fault:
    move $a0, $a2
    move $a1, $t5
    jr $ra
    recover .Lstring_read0, .Lstring_fault
    recover .Lstring_read1, .Lstring_fault1
    recover .Lstring_read2, .Lstring_fault2
    recover .Lstring_read3, .Lstring_fault3
    recover .Lstring_read, .Lstring_fault
    .size la_copy_string_from_user, .-la_copy_string_from_user

    .section .text.la_try_load_user_byte,"ax",@progbits
    .balign 4
    .globl la_try_load_user_byte
    .type la_try_load_user_byte,@function
la_try_load_user_byte:
.Lbyte_load:
    ld.bu $a0, $a0, 0
    jr $ra
.Lbyte_fault:
    addi.d $a0, $zero, -1
    jr $ra
    .size la_try_load_user_byte, .-la_try_load_user_byte
    recover .Lbyte_load, .Lbyte_fault

    /* A futex word is one aligned load. Never expose a partial value
     * to the waiter if translation or read permission fails. */
    .section .text.la_try_load_user_u32,"ax",@progbits
    .balign 4
    .globl la_try_load_user_u32
    .type la_try_load_user_u32,@function
la_try_load_user_u32:
.Lfutex_load:
    ld.wu $t0, $a0, 0
    dbar 0x14
    st.w $t0, $a1, 0
    addi.d $a0, $zero, 1
    jr $ra
.Lfutex_fault:
    move $a0, $zero
    jr $ra
    .size la_try_load_user_u32, .-la_try_load_user_u32
    recover .Lfutex_load, .Lfutex_fault

    /* A time result is two separately faultable user stores. */
    .section .text.la_put_user_pair,"ax",@progbits
    .balign 4
    .globl la_put_user_pair
    .type la_put_user_pair,@function
la_put_user_pair:
.Lpair_first:
    st.d $a1, $a0, 0
.Lpair_second:
    st.d $a2, $a0, 8
    move $a0, $zero
    move $a1, $zero
    jr $ra
.Lpair_first_fault:
    li.w $a0, 16
    move $a1, $t5
    jr $ra
.Lpair_second_fault:
    li.w $a0, 8
    move $a1, $t5
    jr $ra
    .size la_put_user_pair, .-la_put_user_pair
    recover .Lpair_first, .Lpair_first_fault
    recover .Lpair_second, .Lpair_second_fault

    .pushsection .rodata.la_uaccess_fixups,"a",@progbits
    .globl la_uaccess_fixups_end
la_uaccess_fixups_end:
    .popsection
