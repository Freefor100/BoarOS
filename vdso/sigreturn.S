    .section .text.sigreturn,"ax",@progbits
    .globl __vdso_rt_sigreturn
    .type __vdso_rt_sigreturn,@function
#if defined(__aarch64__)
    .globl __kernel_rt_sigreturn
    .type __kernel_rt_sigreturn,%function
__kernel_rt_sigreturn:
#endif
__vdso_rt_sigreturn:
#ifdef __riscv
    li a7, 139
    ecall
#elif defined(__aarch64__)
    mov x8, #139
    svc #0
#else
    li.w $a7, 139
    syscall 0
#endif
    .size __vdso_rt_sigreturn, . - __vdso_rt_sigreturn
#if defined(__aarch64__)
    .size __kernel_rt_sigreturn, . - __kernel_rt_sigreturn
#endif
