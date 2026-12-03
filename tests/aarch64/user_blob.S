    .section .rodata.aarch64_test_elf, "a", %progbits
    .global aarch64_test_elf_start, aarch64_test_elf_end
aarch64_test_elf_start:
    .incbin AARCH64_TEST_ELF
aarch64_test_elf_end:
