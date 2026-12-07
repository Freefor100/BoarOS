#include <arch/aarch64/pauth.h>
#if BOAROS_MAX_CPUS > 1
#include <arch/aarch64/smp_boot.h>
#endif

    .macro lower_to_el1 continuation
    mov     x1, #(1 << 31)           // HCR_EL2.RW: EL1 uses AArch64
    mrs     x2, id_aa64isar1_el1
    tst     x2, #AARCH64_ISAR1_PAUTH_ADDRESS
    b.ne    .Lallow_pauth_el2\@
    tst     x2, #AARCH64_ISAR1_PAUTH_GENERIC
    b.ne    .Lallow_pauth_el2\@
    mrs     x2, S3_0_C0_C6_2          // ID_AA64ISAR2_EL1
    tst     x2, #(AARCH64_ISAR2_PAUTH_ADDRESS | AARCH64_ISAR2_PAUTH_GENERIC)
    b.eq    .Lno_pauth_el2\@
.Lallow_pauth_el2\@:
    orr     x1, x1, #(3 << 40)      // HCR_EL2.APK and API
.Lno_pauth_el2\@:
    mrs     x2, id_aa64pfr1_el1
    ubfx    x2, x2, #8, #4         // MTE
    cmp     x2, #2
    b.lo    .Lno_mte_el2\@
    orr     x1, x1, #(1 << 56)     // HCR_EL2.ATA: EL1 tag access
.Lno_mte_el2\@:
    msr     hcr_el2, x1
    mrs     x3, mdcr_el2
    bic     x3, x3, #(7 << 8)       // Allow EL1 to own debug exceptions and registers
    msr     mdcr_el2, x3
    mrs     x2, id_aa64dfr0_el1
    ubfx    x2, x2, #8, #4          // PMUVer
    cbz     x2, .Lno_pmu_el2\@
    cmp     x2, #15
    b.eq    .Lno_pmu_el2\@
    mrs     x2, pmcr_el0
    ubfx    x2, x2, #11, #5         // Implemented event counters
    mrs     x3, mdcr_el2
    bic     x3, x3, #0x7f           // Clear HPMN, TPMCR and TPM
    orr     x3, x3, x2              // Make all counters available to EL1
    msr     mdcr_el2, x3
.Lno_pmu_el2\@:
    msr     cntvoff_el2, xzr
    mov     x1, #3                   // allow EL1 physical counter and timer
    msr     cnthctl_el2, x1
    mov     x1, #0x33ff              // No EL2 trap for EL1/EL0 FP or SIMD use
    msr     cptr_el2, x1
    mrs     x1, id_aa64pfr0_el1
    ubfx    x2, x1, #32, #4        // SVE
    cbz     x2, .Lno_sve_el2\@
    mrs     x2, cptr_el2
    bic     x2, x2, #(1 << 8)      // TZ: allow EL1 SVE
    msr     cptr_el2, x2
    mov     x2, #15
    msr     S3_4_C1_C2_0, x2       // ZCR_EL2.LEN: leave the full range to EL1
.Lno_sve_el2\@:
#if defined(BOAROS_AARCH64_SCHEDULER)
    mrs     x2, id_aa64pfr1_el1
    ubfx    x2, x2, #24, #4         // SME
    cbz     x2, .Lno_sme_el2\@
    mrs     x2, cptr_el2
    bic     x2, x2, #(1 << 12)      // TSM
    msr     cptr_el2, x2
    mrs     x2, sctlr_el2
    orr     x2, x2, #(1 << 60)      // ENTP2
    msr     sctlr_el2, x2
    mrs     x2, id_aa64mmfr0_el1
    ubfx    x2, x2, #56, #4        // FGT
    cbz     x2, .Lsme_fgt_done\@
    mrs     x2, S3_4_C1_C1_4        // HFGRTR_EL2
    orr     x2, x2, #(1 << 55)      // nTPIDR2_EL0 permits reads
    msr     S3_4_C1_C1_4, x2
    mrs     x2, S3_4_C1_C1_5        // HFGWTR_EL2
    orr     x2, x2, #(1 << 55)      // nTPIDR2_EL0 permits writes
    msr     S3_4_C1_C1_5, x2
.Lsme_fgt_done\@:
    isb
    mrs     x3, S3_0_C0_C4_5        // ID_AA64SMFR0_EL1
    mov     x2, #15                // SMCR_EL2.LEN
    tbz     x3, #63, 1f
    orr     x2, x2, #(1 << 31)      // FA64
1:
    ubfx    x3, x3, #56, #4
    cbz     x3, 2f
    orr     x2, x2, #(1 << 30)      // EZT0
2:
    msr     S3_4_C1_C2_6, x2
.Lno_sme_el2\@:
#endif
    mrs     x2, id_aa64mmfr1_el1
    ubfx    x2, x2, #40, #4        // HCX
    cbz     x2, .Lno_hcrx_el2\@
    mrs     x3, S3_4_C1_C2_2        // HCRX_EL2
#if defined(BOAROS_AARCH64_SCHEDULER)
    mrs     x2, S3_0_C0_C4_2        // ID_AA64PFR2_EL1
    ubfx    x2, x2, #32, #4        // FPMR
    cbz     x2, .Lno_fpmr_el2\@
    orr     x3, x3, #(1 << 23)      // EnFPM: allow EL1 access
.Lno_fpmr_el2\@:
    mrs     x2, S3_0_C0_C6_2        // ID_AA64ISAR2_EL1
    ubfx    x2, x2, #16, #4        // MOPS
    cbz     x2, .Lno_mops_el2\@
    orr     x3, x3, #(1 << 11)      // MSCEn: allow instructions below EL2
    bic     x3, x3, #(1 << 10)      // MCE2: let EL1 handle restart exceptions
.Lno_mops_el2\@:
#endif
    mrs     x2, S3_0_C0_C7_3        // ID_AA64MMFR3_EL1
    tst     x2, #15                 // TCRX
    orr     x5, x3, #(1 << 14)      // TCR2En: make TCR2_EL1 accessible
    csel    x3, x5, x3, ne
    mrs     x2, id_aa64pfr1_el1
    tst     x2, #(15 << 44)         // GCS
    orr     x5, x3, #(1 << 22)      // GCSEn: allow control stacks below EL2
    csel    x3, x5, x3, ne
    msr     S3_4_C1_C2_2, x3
    isb
.Lno_hcrx_el2\@:
    mrs     x2, S3_0_C0_C7_3        // ID_AA64MMFR3_EL1
    tst     x2, #(15 << 8)          // S1PIE
    b.eq    .Lpie_fgt_done\@
    mrs     x2, id_aa64mmfr0_el1
    ubfx    x2, x2, #56, #4         // FGT
    cbz     x2, .Lpie_fgt_done\@
    mov     x5, #(3 << 57)          // Permit access to PIR_EL1 and PIRE0_EL1
    mrs     x2, id_aa64pfr1_el1
    tst     x2, #(15 << 44)         // GCS
    b.eq    .Lwrite_pie_fgt\@
    orr     x5, x5, #(3 << 52)      // Permit access to GCS registers
    mrs     x2, S3_4_C1_C1_6        // HFGITR_EL2
    orr     x2, x2, #(3 << 57)      // Allow GCSPUSHM and GCS stores below EL2
    msr     S3_4_C1_C1_6, x2
.Lwrite_pie_fgt\@:
    mrs     x2, S3_4_C1_C1_4        // HFGRTR_EL2
    orr     x2, x2, x5
    msr     S3_4_C1_C1_4, x2
    mrs     x2, S3_4_C1_C1_5        // HFGWTR_EL2
    orr     x2, x2, x5
    msr     S3_4_C1_C1_5, x2
.Lpie_fgt_done\@:
    ubfx    x1, x1, #24, #4         // GIC CPU interface system registers
    cbz     x1, .Lno_gic_sysregs\@
    mrs     x1, icc_sre_el2
    orr     x1, x1, #1              // SRE
    orr     x1, x1, #8              // Enable: allow EL1 access
    msr     icc_sre_el2, x1
    isb
    mrs     x1, icc_sre_el2
    tbz     x1, #0, .Lno_gic_sysregs\@
    msr     ich_hcr_el2, xzr        // Disable the virtual CPU interface
.Lno_gic_sysregs\@:
    ldr     x1, =0x30d00800          // SCTLR_EL1 RES1 bits, MMU and caches off
    msr     sctlr_el1, x1
    adr     x1, \continuation
    msr     elr_el2, x1
    mov     x1, #0x3c5              // EL1h with all exception masks set
    msr     spsr_el2, x1
    eret
    .endm

    .section .text.boot, "ax", %progbits
    .global _start
    .type _start, %function
_start:
    /* Linux arm64 Image header. Firmware passes the physical DTB in x0. */
    b       .Lboot
    nop
    .quad   AARCH64_TEXT_OFFSET
    .quad   __image_size
    .quad   2                       // little endian, 4 KiB granule
    .quad   0, 0, 0
    .word   0x644d5241
    .word   0

.Lboot:
    msr     daifset, #15
    mrs     x1, CurrentEL
    lsr     x4, x1, #2
    cmp     x1, #(2 << 2)
    b.eq    .Lfrom_el2
    cmp     x1, #(1 << 2)
    b.eq    .Lel1
    b       .Lhalt

.Lfrom_el2:
    lower_to_el1 .Lel1

.Lel1:
    msr     spsel, #1
    /* Temporary identity and high aliases let execution move to the linked
     * kernel before the permanent, permission-checked tables are built. */
    adrp    x1, .Lboot_root
    mov     x2, x1
    add     x3, x1, #4096
.Lclear_root:
    stp     xzr, xzr, [x2], #16
    cmp     x2, x3
    b.lo    .Lclear_root

    ldr     x2, =0x0060000000000401 // EL1 Device, no execute
    str     x2, [x1]
    ldr     x2, =0x0040000040000705 // First RAM block, EL1 executable
    str     x2, [x1, #8]
    ldr     x2, =0x0060000080000705 // Remaining bootstrap RAM aliases, NX
    add     x3, x1, #16
    add     x5, x1, #4096
    mov     x6, #(1 << 30)
.Lmap_boot_ram:
    str     x2, [x3], #8
    add     x2, x2, x6
    cmp     x3, x5
    b.lo    .Lmap_boot_ram

    bl      .Lenable_boot_mmu
    ldr     x1, =.Lkernel_high
    br      x1
    .size _start, . - _start

.Lenable_boot_mmu:
    mrs     x2, id_aa64mmfr0_el1
    ubfx    x5, x2, #4, #4         // ASIDBits
    and     x2, x2, #15
    cmp     x2, #5                  // Descriptors use at most 48-bit PA
    mov     x3, #5
    csel    x2, x2, x3, ls
    ldr     x3, =0xb5193519          // 39-bit, 4 KiB, WBWA, inner shareable
    orr     x2, x3, x2, lsl #32
    cmp     x5, #2                  // A1=0: ASID comes from TTBR0_EL1
    cset    x5, eq
    orr     x2, x2, x5, lsl #36     // TCR_EL1.AS: 16 bits if implemented
    orr     x2, x2, #(1 << 37)     // TCR_EL1.TBI0: ignore top byte in user translations
    ldr     x3, =0xf0ff04           // Device-nGnRE, Normal WBWA, Normal-Tagged
    dsb     sy
    mrs     x5, S3_0_C0_C7_3        // ID_AA64MMFR3_EL1
    tst     x5, #15                 // TCRX
    b.eq    .Lboot_tcr_ready
    msr     S3_0_C2_C0_3, xzr      // TCR2_EL1: direct permissions for bootstrap tables
.Lboot_tcr_ready:
    msr     mair_el1, x3
    msr     tcr_el1, x2
    msr     ttbr0_el1, x1
    msr     ttbr1_el1, x1
    isb
    tlbi    vmalle1
    dsb     ish
    isb
    mrs     x2, sctlr_el1
    bic     x2, x2, #(1 << 19)      // The temporary RAM block is writable
    bic     x2, x2, #(1 << 1)       // Allow unaligned accesses to Normal memory
    orr     x2, x2, #1              // M
    orr     x2, x2, #(1 << 2)       // C
    orr     x2, x2, #(1 << 11)      // EOS: ERET synchronizes context changes
    orr     x2, x2, #(1 << 12)      // I
    msr     sctlr_el1, x2
    isb
    ret
.Lhalt:
    wfi
    b       .Lhalt

#if BOAROS_MAX_CPUS > 1
    .balign 16
    .global aarch64_secondary_entry
    .type aarch64_secondary_entry, %function
aarch64_secondary_entry:
    // PSCI supplies the physical boot descriptor in x0.
    msr     daifset, #15
    mrs     x1, CurrentEL
    cmp     x1, #(2 << 2)
    b.eq    .Lsecondary_el2
    cmp     x1, #(1 << 2)
    b.ne    .Lhalt
    b       .Lsecondary_el1
.Lsecondary_el2:
    lower_to_el1 .Lsecondary_el1
.Lsecondary_el1:
    msr     spsel, #1
    adrp    x1, .Lboot_root
    bl      .Lenable_boot_mmu
    ldr     x1, =.Lsecondary_high
    br      x1
    .size aarch64_secondary_entry, . - aarch64_secondary_entry
#endif
    .ltorg

    .section .boot.tables, "aw", %nobits
    .balign 4096
.Lboot_root:
    .space 4096

    .section .text.entry, "ax", %progbits
.Lkernel_high:
    adrp    x1, __boot_stack_top
    add     sp, x1, :lo12:__boot_stack_top
    adrp    x1, __bss_start
    add     x1, x1, :lo12:__bss_start
    adrp    x2, __bss_end
    add     x2, x2, :lo12:__bss_end
.Lzero:
    cmp     x1, x2
    b.hs    .Lready
    stp     xzr, xzr, [x1], #16
    b       .Lzero
.Lready:
    adr     x1, .Lvectors
    msr     vbar_el1, x1
    isb
    mov     x1, x4
    bl      aarch64_kernel_main
    brk     #0

#if BOAROS_MAX_CPUS > 1
.Lsecondary_high:
    orr     x0, x0, #0xffffff8000000000
    ldr     x1, [x0, #AARCH64_SMP_STACK_HIGH]
    mov     sp, x1
    ldr     x1, [x0, #AARCH64_SMP_CPU]
    msr     tpidr_el1, x1
    ldp     x1, x2, [x0, #AARCH64_SMP_KERNEL_ROOT]
    dsb     ishst
    msr     ttbr1_el1, x1
    msr     ttbr0_el1, x2
    isb
    tlbi    vmalle1
    dsb     ish
    isb
    adr     x1, .Lvectors
    msr     vbar_el1, x1
    isb
    bl      aarch64_secondary_main
    brk     #0
#endif

    .balign 2048
.Lvectors:
.macro  exception_vector target
    b       \target
    .balign 128
.endm
    exception_vector .Lboot_exception
    exception_vector .Lirq
    exception_vector .Lboot_exception
    exception_vector .Lboot_exception
    exception_vector aarch64_kernel_sync
    exception_vector .Lirq
    exception_vector .Lboot_exception
    exception_vector .Lboot_exception
    exception_vector aarch64_user_sync
    exception_vector aarch64_user_irq
    exception_vector aarch64_user_fatal
    exception_vector aarch64_user_fatal
    .rept 4
        exception_vector aarch64_user_fatal
    .endr
.Lirq:
    sub     sp, sp, #176
    stp     x0, x1, [sp, #0]
    stp     x2, x3, [sp, #16]
    stp     x4, x5, [sp, #32]
    stp     x6, x7, [sp, #48]
    stp     x8, x9, [sp, #64]
    stp     x10, x11, [sp, #80]
    stp     x12, x13, [sp, #96]
    stp     x14, x15, [sp, #112]
    stp     x16, x17, [sp, #128]
    stp     x18, x30, [sp, #144]
    /* A scheduler switch can run another exception before this stack returns. */
    mrs     x0, elr_el1
    mrs     x1, spsr_el1
    stp     x0, x1, [sp, #160]
    mov     x1, x0
    mov     w0, wzr
    bl      aarch64_virt_handle_irq
    ldp     x0, x1, [sp, #160]
    msr     elr_el1, x0
    msr     spsr_el1, x1
    ldp     x0, x1, [sp, #0]
    ldp     x2, x3, [sp, #16]
    ldp     x4, x5, [sp, #32]
    ldp     x6, x7, [sp, #48]
    ldp     x8, x9, [sp, #64]
    ldp     x10, x11, [sp, #80]
    ldp     x12, x13, [sp, #96]
    ldp     x14, x15, [sp, #112]
    ldp     x16, x17, [sp, #128]
    ldp     x18, x30, [sp, #144]
    add     sp, sp, #176
    eret
.Lboot_exception:
    mrs     x0, esr_el1
    mrs     x1, elr_el1
    mrs     x2, far_el1
    b       aarch64_boot_exception
