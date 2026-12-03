OUTPUT_ARCH(aarch64)
ENTRY(_start)
PHDRS
{
    text PT_LOAD FLAGS(5);
    data PT_LOAD FLAGS(6);
}
SECTIONS
{
    . = 0x10000;
    .text : { *(.text) } :text
    .data ALIGN(4096) : { *(.data) } :data
    .bss : { *(.bss) } :data
}
