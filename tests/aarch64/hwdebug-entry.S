    .text
    .global hwdebug_getcpu, hwdebug_break, hwdebug_break_next, hwdebug_exit
hwdebug_getcpu:
    svc #0
hwdebug_break:
    add x19, x19, #1
hwdebug_break_next:
    add x19, x19, #2
hwdebug_exit:
    mov x0, #0
    mov x8, #94
    svc #0
    brk #1

    .global hwdebug_load, hwdebug_store, hwdebug_after_store
hwdebug_load:
    ldrb w22, [x20, #4]
hwdebug_store:
    strb w21, [x20, #4]
hwdebug_after_store:
    b hwdebug_exit

    .section .note.GNU-stack,"",%progbits
