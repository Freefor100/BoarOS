    .section .rodata
    .macro asset name, file
    .balign 8
    .global \name, \name\()_end
\name:
    .incbin "\file"
\name\()_end:
    .endm
    asset guarded_executable, guarded
    asset guarded_main, guarded-main
    asset unguarded_interp, bti-ld-plain
    asset unguarded_main, plain-main
    asset guarded_interp, bti-ld-guarded
    .section .note.GNU-stack, "", %progbits
