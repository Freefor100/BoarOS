    .text
    .global step_begin, step_branch, step_syscall, step_idreg, step_breakpoint
step_begin:
    add x19, x19, #2
step_branch:
    b step_syscall
    brk #1
step_syscall:
    svc #0
step_idreg:
    mrs x20, midr_el1
step_breakpoint:
    brk #0

    .global step_load, step_load_done, step_exit
step_load:
    ldr x21, [x20]
step_load_done:
    b step_exit
step_exit:
    mov x0, #0
    mov x8, #94
    svc #0
    brk #1

    .global step_signal_handler, step_signal_return, step_rt_sigreturn
    .type step_signal_handler, %function
step_signal_handler:
    mov x15, #0x80
step_signal_return:
    ret
step_rt_sigreturn:
    svc #0
    brk #1

    .section .note.GNU-stack,"",%progbits
