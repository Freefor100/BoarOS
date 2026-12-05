    .section .rodata.aarch64_test_elf, "a", %progbits
    .global aarch64_test_elf_start, aarch64_test_elf_end
aarch64_test_elf_start:
    .incbin AARCH64_TEST_ELF
aarch64_test_elf_end:

    .section .rodata.aarch64_test_mte, "a", %progbits
    .balign 4
    .global aarch64_test_mte_write, aarch64_test_mte_read, aarch64_test_mte_end
    .arch_extension memtag
aarch64_test_mte_write:
    stg     x0, [x0]
aarch64_test_mte_read:
    ldrb    w1, [x0]
    mov     x8, #0x61
    svc     #0
aarch64_test_mte_end:
