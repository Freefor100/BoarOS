OUTPUT_ARCH(aarch64)
ENTRY(_start)

/* QEMU virt starts RAM at 0x40000000. Keep the Image position independent
 * during entry so that the device-tree pointer is whatever firmware supplied. */
AARCH64_TEXT_OFFSET = 0x80000;
AARCH64_KERNEL_BASE = 0xffffff8000000000;
PHDRS
{
    boot PT_LOAD FLAGS(5);
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 0x40000000 + AARCH64_TEXT_OFFSET;
    __image_phys_start = .;
    .boot : { KEEP(*(.text.boot)) } :boot
    PROVIDE(__secondary_entry_high = aarch64_secondary_entry + AARCH64_KERNEL_BASE);
    .boot_tables ALIGN(4096) (NOLOAD) : {
        KEEP(*(.boot.tables))
    } :NONE
    . = ALIGN(4096) + AARCH64_KERNEL_BASE;
    __kernel_image_start = __image_phys_start + AARCH64_KERNEL_BASE;
    __kernel_start = .;

    .text : AT(ADDR(.text) - AARCH64_KERNEL_BASE) {
        *(.text .text.*)
    } :text
    . = ALIGN(4096);
    __kernel_text_end = .;
    .rodata : AT(ADDR(.rodata) - AARCH64_KERNEL_BASE) { *(.rodata .rodata.*) } :text
    . = ALIGN(4096);
    __kernel_rodata_end = .;
    .data : AT(ADDR(.data) - AARCH64_KERNEL_BASE) { *(.data .data.*) } :data
    .bss ALIGN(4096) (NOLOAD) : AT(ADDR(.bss) - AARCH64_KERNEL_BASE) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
        __boot_stack_bottom = .;
        . += 16384;
        __boot_stack_top = .;
    } :data
    . = ALIGN(4096);
    __kernel_end = .;
    __image_size = __kernel_end - __kernel_image_start;

    /DISCARD/ : { *(.eh_frame .note.GNU-stack) }
}
