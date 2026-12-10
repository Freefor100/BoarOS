/* Local-MM copies fault only at the annotated user accesses. Recovery returns
 * the completed prefix to C; page resolution runs after the trap frame is gone.
 * Kernel operands are not annotated: a bad kernel pointer is still fatal. */
#define SUM 0x40000
    .macro recover instruction, target
    .pushsection .rodata.riscv_uaccess_fixups,"a",@progbits
    .dword \instruction, \target
    .popsection
    .endm
    .pushsection .rodata.riscv_uaccess_fixups,"a",@progbits
    .balign 8
    .globl riscv_uaccess_fixups_start
riscv_uaccess_fixups_start:
    .popsection

    .macro copy name, to_user
    .section .text.\name,"ax",@progbits
    .balign 4
    .globl \name
    .type \name,@function
\name:
    li t6,SUM
    csrs sstatus,t6
    beqz a2,.Ldone\@
    xor t1,a0,a1
    andi t1,t1,7
    .if \to_user
    bnez t1,.Ldst_align\@
    .else
    bnez t1,.Lbytes\@
    .endif
.Lalign\@:
    andi t1,a0,7
    beqz t1,.Lbatch\@
.Lalign_byte\@:
.Lread_align\@:
    lbu t0,0(a1)
.Lwrite_align\@:
    sb t0,0(a0)
    addi a0,a0,1
    addi a1,a1,1
    addi a2,a2,-1
    beqz a2,.Ldone\@
    j .Lalign\@
.Lbatch\@:
    li t1,32
    bltu a2,t1,.Lwords\@
    .if \to_user
    andi t1,a0,31
    .else
    andi t1,a1,31
    .endif
    bnez t1,.Lword\@
#if BOAROS_MAX_CPUS > 1
    .if \to_user
    li t1,64
    bltu a2,t1,.Lgroup32\@
.Lgroup64\@:
    ld t0,0(a1)
    ld t2,8(a1)
    ld t3,16(a1)
    ld t4,24(a1)
    ld a3,32(a1)
    ld a4,40(a1)
    ld a5,48(a1)
    ld a6,56(a1)
.Lwide_store0:
    sd t0,0(a0)
.Lwide_store8:
    sd t2,8(a0)
.Lwide_store16:
    sd t3,16(a0)
.Lwide_store24:
    sd t4,24(a0)
.Lwide_store32:
    sd a3,32(a0)
.Lwide_store40:
    sd a4,40(a0)
.Lwide_store48:
    sd a5,48(a0)
.Lwide_store56:
    sd a6,56(a0)
    addi a0,a0,64
    addi a1,a1,64
    addi a2,a2,-64
    bgeu a2,t1,.Lgroup64\@
    li t1,32
    bltu a2,t1,.Lwords\@
.Lgroup32\@:
    .endif
#endif
    /* The aligned loop advances by a whole batch, preserving alignment
     * and the fault offsets. Only the remaining length can end it. */
    li t1,32
.Lread0\@:
    ld t0,0(a1)
    .if \to_user
    /* Kernel source words are already in range. Read all four before
     * touching the user mapping so alternating translations cannot evict
     * each other on every word. Each user store has its own fixup. */
    ld t2,8(a1)
    ld t3,16(a1)
    ld t4,24(a1)
.Lwrite0\@:
    sd t0,0(a0)
.Lwrite8\@:
    sd t2,8(a0)
.Lwrite16\@:
    sd t3,16(a0)
.Lwrite24\@:
    sd t4,24(a0)
    .else
.Lread8\@:
    ld t2,8(a1)
.Lread16\@:
    ld t3,16(a1)
.Lread24\@:
    ld t4,24(a1)
.Lwrite0\@:
    sd t0,0(a0)
.Lwrite8\@:
    sd t2,8(a0)
.Lwrite16\@:
    sd t3,16(a0)
.Lwrite24\@:
    sd t4,24(a0)
    .endif
    addi a0,a0,32
    addi a1,a1,32
    addi a2,a2,-32
    bgeu a2,t1,.Lread0\@
.Lwords\@:
    li t1,8
    bltu a2,t1,.Lbytes\@
.Lword\@:
.Lread_word\@:
    ld t0,0(a1)
.Lwrite_word\@:
    sd t0,0(a0)
    addi a0,a0,8
    addi a1,a1,8
    addi a2,a2,-8
    j .Lbatch\@
    .if \to_user
/* Align the user stores, then assemble each word from in-range kernel
 * loads. Each recovered store still has exactly a2 bytes remaining.
 * User reads keep their byte path so a missing next page cannot discard
 * a valid prefix while assembling a word. */
.Ldst_align\@:
    andi t1,a0,7
    beqz t1,.Lshift_prepare\@
    lbu t0,0(a1)
.Lwrite_dst_align\@:
    sb t0,0(a0)
    addi a0,a0,1
    addi a1,a1,1
    addi a2,a2,-1
    bnez a2,.Ldst_align\@
    j .Ldone\@
.Lshift_prepare\@:
    li t1,16
    bltu a2,t1,.Lbytes\@
    andi t3,a1,7
    neg t4,a1
    andi t4,t4,7
    add a3,a1,t4
    addi a4,t4,8
    slli t3,t3,3
    slli t4,t4,3
    mv a5,a1
    li t2,0
    li a6,0
.Lshift_prefix\@:
    lbu t0,0(a5)
    sll t0,t0,a6
    or t2,t2,t0
    addi a6,a6,8
    addi a5,a5,1
    bne a5,a3,.Lshift_prefix\@
    addi t6,a4,24
    bgeu a2,t6,.Lshift_batch\@
.Lshift_words\@:
    ld a5,0(a3)
    sll t0,a5,t4
    or t0,t0,t2
.Lwrite_shift_word\@:
    sd t0,0(a0)
    srl t2,a5,t3
    addi a0,a0,8
    addi a1,a1,8
    addi a2,a2,-8
    addi a3,a3,8
    bgeu a2,a4,.Lshift_words\@
    .endif
.Lbytes\@:
    beqz a2,.Ldone\@
.Lread_byte\@:
    lbu t0,0(a1)
.Lwrite_byte\@:
    sb t0,0(a0)
    addi a0,a0,1
    addi a1,a1,1
    addi a2,a2,-1
    j .Lbytes\@
.Ldone\@:
    li a0,0
    li a1,0
    li t6,SUM
    csrc sstatus,t6
    ret
    .if \to_user
    /* The last aligned kernel load must fit inside the supplied source.
     * t2 carries the bytes preceding a3. All four user stores are aligned;
     * their fixups report the completed prefix independently. */
    .p2align 7
.Lshift_batch\@:
    ld a5,0(a3)
    ld a6,8(a3)
    ld a7,16(a3)
    ld t1,24(a3)
    sll t0,a5,t4
    or t2,t2,t0
    srl t0,a5,t3
    sll a5,a6,t4
    or a5,a5,t0
    srl t0,a6,t3
    sll a6,a7,t4
    or a6,a6,t0
    srl t0,a7,t3
    sll a7,t1,t4
    or a7,a7,t0
.Lwrite_shift0\@:
    sd t2,0(a0)
.Lwrite_shift8\@:
    sd a5,8(a0)
.Lwrite_shift16\@:
    sd a6,16(a0)
.Lwrite_shift24\@:
    sd a7,24(a0)
    srl t2,t1,t3
    addi a0,a0,32
    addi a1,a1,32
    addi a2,a2,-32
    addi a3,a3,32
    bgeu a2,t6,.Lshift_batch\@
    bgeu a2,a4,.Lshift_words\@
    j .Lbytes\@
    .endif
.Lfail24\@:
    .if !\to_user
    sd t3,16(a0)
    sd t2,8(a0)
    sd t0,0(a0)
    .endif
    addi a2,a2,-24
    j .Lfail\@
.Lfail16\@:
    .if !\to_user
    sd t2,8(a0)
    sd t0,0(a0)
    .endif
    addi a2,a2,-16
    j .Lfail\@
.Lfail8\@:
    .if !\to_user
    sd t0,0(a0)
    .endif
    addi a2,a2,-8
.Lfail\@:
    mv a0,a2
    mv a1,t5
    li t6,SUM
    csrc sstatus,t6
    ret
    .if \to_user
    recover .Lwrite_align\@,.Lfail\@
#if BOAROS_MAX_CPUS > 1
    .irp n,0,8,16,24,32,40,48,56
.Lwide_fault\n:
    addi a2,a2,-\n
    j .Lwide_fault_done
    recover .Lwide_store\n,.Lwide_fault\n
    .endr
.Lwide_fault_done:
    j .Lfail\@
#endif
    recover .Lwrite0\@,.Lfail\@
    recover .Lwrite8\@,.Lfail8\@
    recover .Lwrite16\@,.Lfail16\@
    recover .Lwrite24\@,.Lfail24\@
    recover .Lwrite_word\@,.Lfail\@
    recover .Lwrite_dst_align\@,.Lfail\@
    recover .Lwrite_shift_word\@,.Lfail\@
    recover .Lwrite_shift0\@,.Lfail\@
    recover .Lwrite_shift8\@,.Lfail8\@
    recover .Lwrite_shift16\@,.Lfail16\@
    recover .Lwrite_shift24\@,.Lfail24\@
    recover .Lwrite_byte\@,.Lfail\@
    .else
    recover .Lread_align\@,.Lfail\@
    recover .Lread0\@,.Lfail\@
    recover .Lread8\@,.Lfail8\@
    recover .Lread16\@,.Lfail16\@
    recover .Lread24\@,.Lfail24\@
    recover .Lread_word\@,.Lfail\@
    recover .Lread_byte\@,.Lfail\@
    .endif
    .size \name,.-\name
    .endm
    copy riscv_copy_to_user,1
    copy riscv_copy_from_user,0

    .section .text.riscv_try_load_user_u32,"ax",@progbits
    .balign 4
    .globl riscv_try_load_user_u32
    .type riscv_try_load_user_u32,@function
riscv_try_load_user_u32:
    li t6,SUM
    csrs sstatus,t6
.Lload_user_u32:
    lw t0,0(a0)
    csrc sstatus,t6
    fence r,rw
    sw t0,0(a1)
    li a0,1
    ret
.Lload_user_u32_fault:
    /* riscv_uaccess_fault clears SUM in the recovered status. */
    li a0,0
    ret
    recover .Lload_user_u32,.Lload_user_u32_fault
    .size riscv_try_load_user_u32,.-riscv_try_load_user_u32

    .section .text.riscv_try_user_store_load_u64,"ax",@progbits
    .balign 4
    .globl riscv_try_user_store_load_u64
    .type riscv_try_user_store_load_u64,@function
riscv_try_user_store_load_u64:
    li t6,SUM
    csrs sstatus,t6
.Lstore_user_first_word:
    sd a1,0(a0)
.Lload_user_second_word:
    ld t0,8(a0)
    csrc sstatus,t6
    sd t0,0(a2)
    li a0,16
    ret
.Lstore_user_first_fault:
    li a0,0
    ret
.Lload_user_second_fault:
    li a0,8
    ret
    recover .Lstore_user_first_word,.Lstore_user_first_fault
    recover .Lload_user_second_word,.Lload_user_second_fault
    .size riscv_try_user_store_load_u64,.-riscv_try_user_store_load_u64

    .section .text.riscv_try_copy_sized16_to_user,"ax",@progbits
    .balign 4
    .globl riscv_try_copy_sized16_to_user
    .type riscv_try_copy_sized16_to_user,@function
riscv_try_copy_sized16_to_user:
    li t6,SUM
    csrs sstatus,t6
.Lsized16_read_len:
    lw t0,0(a1)
    li t1,16
    bne t0,t1,.Lsized16_retry
    lw t0,0(a2)
    lw t2,4(a2)
    lw t3,8(a2)
    lw t4,12(a2)
.Lsized16_write_len:
    sw t1,0(a1)
.Lsized16_store0:
    sw t0,0(a0)
.Lsized16_store4:
    sw t2,4(a0)
.Lsized16_store8:
    sw t3,8(a0)
.Lsized16_store12:
    sw t4,12(a0)
    li a0,1
    csrc sstatus,t6
    ret
.Lsized16_retry:
    li a0,0
    csrc sstatus,t6
    ret
    recover .Lsized16_read_len,.Lsized16_retry
    recover .Lsized16_write_len,.Lsized16_retry
    recover .Lsized16_store0,.Lsized16_retry
    recover .Lsized16_store4,.Lsized16_retry
    recover .Lsized16_store8,.Lsized16_retry
    recover .Lsized16_store12,.Lsized16_retry
    .size riscv_try_copy_sized16_to_user,.-riscv_try_copy_sized16_to_user

    .section .text.riscv_copy_page,"ax",@progbits
    .balign 4
    .globl riscv_copy_page
    .type riscv_copy_page,@function
riscv_copy_page:
    lui a2,1
    add a2,a2,a0
.Lcopy_page:
    /* Read an entire cache line before storing it, even when the source and
     * destination evict each other's translation. Unroll 256B per loop. */
    ld t0,0(a1)
    ld t1,8(a1)
    ld t2,16(a1)
    ld t3,24(a1)
    ld t4,32(a1)
    ld a3,40(a1)
    ld a4,48(a1)
    ld a5,56(a1)
    sd t0,0(a0)
    sd t1,8(a0)
    sd t2,16(a0)
    sd t3,24(a0)
    sd t4,32(a0)
    sd a3,40(a0)
    sd a4,48(a0)
    sd a5,56(a0)
    ld t0,64(a1)
    ld t1,72(a1)
    ld t2,80(a1)
    ld t3,88(a1)
    ld t4,96(a1)
    ld a3,104(a1)
    ld a4,112(a1)
    ld a5,120(a1)
    sd t0,64(a0)
    sd t1,72(a0)
    sd t2,80(a0)
    sd t3,88(a0)
    sd t4,96(a0)
    sd a3,104(a0)
    sd a4,112(a0)
    sd a5,120(a0)
    ld t0,128(a1)
    ld t1,136(a1)
    ld t2,144(a1)
    ld t3,152(a1)
    ld t4,160(a1)
    ld a3,168(a1)
    ld a4,176(a1)
    ld a5,184(a1)
    sd t0,128(a0)
    sd t1,136(a0)
    sd t2,144(a0)
    sd t3,152(a0)
    sd t4,160(a0)
    sd a3,168(a0)
    sd a4,176(a0)
    sd a5,184(a0)
    ld t0,192(a1)
    ld t1,200(a1)
    ld t2,208(a1)
    ld t3,216(a1)
    ld t4,224(a1)
    ld a3,232(a1)
    ld a4,240(a1)
    ld a5,248(a1)
    sd t0,192(a0)
    sd t1,200(a0)
    sd t2,208(a0)
    sd t3,216(a0)
    sd t4,224(a0)
    sd a3,232(a0)
    sd a4,240(a0)
    sd a5,248(a0)
    addi a0,a0,256
    addi a1,a1,256
    bne a0,a2,.Lcopy_page
    ret
    .size riscv_copy_page,.-riscv_copy_page

    .section .text.riscv_copy_string_from_user,"ax",@progbits
    .balign 4
    .globl riscv_copy_string_from_user
    .type riscv_copy_string_from_user,@function
riscv_copy_string_from_user:
    li t6,SUM
    csrs sstatus,t6
    /* Stop at NUL without reading the next byte, even across a page boundary. */
    li t1,4
    bltu a2,t1,.Lstring_tail
.Lstring_read0:
    lbu t0,0(a1)
    sb t0,0(a0)
    beqz t0,.Lstring_done
.Lstring_read1:
    lbu t0,1(a1)
    sb t0,1(a0)
    beqz t0,.Lstring_done1
.Lstring_read2:
    lbu t0,2(a1)
    sb t0,2(a0)
    beqz t0,.Lstring_done2
.Lstring_read3:
    lbu t0,3(a1)
    sb t0,3(a0)
    beqz t0,.Lstring_done3
    addi a0,a0,4
    addi a1,a1,4
    addi a2,a2,-4
    bgeu a2,t1,.Lstring_read0
.Lstring_tail:
    beqz a2,.Lstring_done
.Lstring_read:
    lbu t0,0(a1)
    sb t0,0(a0)
    beqz t0,.Lstring_done
    addi a0,a0,1
    addi a1,a1,1
    addi a2,a2,-1
    bnez a2,.Lstring_read
    j .Lstring_done
.Lstring_done3:
    addi a2,a2,-1
.Lstring_done2:
    addi a2,a2,-1
.Lstring_done1:
    addi a2,a2,-1
.Lstring_done:
    mv a0,a2
    li a1,0
    li t6,SUM
    csrc sstatus,t6
    ret
.Lstring_fault3:
    addi a2,a2,-1
.Lstring_fault2:
    addi a2,a2,-1
.Lstring_fault1:
    addi a2,a2,-1
.Lstring_fault:
    mv a0,a2
    mv a1,t5
    li t6,SUM
    csrc sstatus,t6
    ret
    recover .Lstring_read0,.Lstring_fault
    recover .Lstring_read1,.Lstring_fault1
    recover .Lstring_read2,.Lstring_fault2
    recover .Lstring_read3,.Lstring_fault3
    recover .Lstring_read,.Lstring_fault
    .size riscv_copy_string_from_user,.-riscv_copy_string_from_user

    .pushsection .rodata.riscv_uaccess_fixups,"a",@progbits
    .globl riscv_uaccess_fixups_end
riscv_uaccess_fixups_end:
    .popsection
