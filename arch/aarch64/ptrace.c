#include "../../kernel/sched/ptrace_internal.h"
#include <arch/aarch64/features.h>
#include <kernel/errno.h>
#include <kernel/task_state.h>
#include <string.h>

enum { REGSET_GENERAL = 1, REGSET_FPSIMD = 2 };

struct fpsimd_regset {
    uint64_t vector[32][2];
    uint32_t fpsr, fpcr, reserved[2];
};

size_t arch_ptrace_regset_size(unsigned note)
{
    if (note == REGSET_GENERAL) return AARCH64_USER_FRAME_TLS;
    if (note == REGSET_FPSIMD) return sizeof(struct fpsimd_regset);
    return 0;
}

void arch_ptrace_regset(struct kernel_task *task, unsigned note, uint64_t *words, uint64_t *original, int write)
{
    (void)original;
    struct arch_trap_frame *frame = (void *)(task->stack_high - ARCH_TRAP_FRAME_SIZE);
    if (note == REGSET_GENERAL) {
        if (write) {
            memcpy(frame->user.x, words, sizeof(frame->user.x));
            frame->user.sp = words[31];
            frame->user.pc = words[32];
            /* Keep the exception return in EL0 with asynchronous exceptions enabled. */
            frame->user.pstate = words[33] & aarch64_user_pstate_mask();
        } else {
            memcpy(words, &frame->user, AARCH64_USER_FRAME_TLS);
        }
    } else if (note == REGSET_FPSIMD) {
        struct aarch64_fpsimd_state *state = &frame->fpsimd;
        if (write) {
            struct fpsimd_regset input;
            memcpy(&input, words, sizeof(input));
            memcpy(state->vector, input.vector, sizeof(state->vector));
            state->fpsr = input.fpsr;
            state->fpcr = input.fpcr;
        } else {
            struct fpsimd_regset output = {.fpsr = (uint32_t)state->fpsr, .fpcr = (uint32_t)state->fpcr};
            memcpy(output.vector, state->vector, sizeof(output.vector));
            memcpy(words, &output, sizeof(output));
        }
    }
}

int arch_ptrace_user(struct kernel_task *task, uint64_t index, uint64_t *word, uint64_t *original, int write)
{
    (void)task;
    (void)index;
    (void)word;
    (void)original;
    (void)write;
    /* Native arm64 exposes register sets rather than a legacy user area. */
    return -KERNEL_EIO;
}

void arch_ptrace_syscall(struct arch_trap_frame *frame, uint32_t *arch, uint64_t *sp,
                        uint64_t *number, uint64_t *arguments)
{
    *arch = UINT32_C(0xc00000b7);
    *sp = frame->user.sp;
    *number = (uint32_t)frame->user.x[8];
    memcpy(arguments, frame->user.x, KERNEL_SYSCALL_ARGUMENT_COUNT * sizeof(*arguments));
}
