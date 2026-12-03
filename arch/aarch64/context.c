#include <arch/mmu.h>
#include <arch/aarch64/switch.h>
#include <arch/aarch64/user.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>

void aarch64_kernel_context_start(void);
void aarch64_user_enter(struct aarch64_user_frame *);
void aarch64_fpsimd_save(struct aarch64_fpsimd_state *);
void aarch64_fpsimd_restore(const struct aarch64_fpsimd_state *);

void aarch64_kernel_context_prepare(struct arch_switch_context *context, uintptr_t top,
                                    void (*entry)(void *), void *arg)
{
    if (!entry || !top || (top & 15)) __builtin_trap();
    *context = (struct arch_switch_context){
        .sp = top,
        .lr = (uintptr_t)aarch64_kernel_context_start,
        .x19_x29 = {(uintptr_t)entry, (uintptr_t)arg},
    };
}

void aarch64_user_resume(struct aarch64_user_frame *frame, uint64_t root,
                         struct aarch64_fpsimd_state *state)
{
    KERNEL_IRQ_SCOPE(irq);
    if (!state) __builtin_trap();
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->fpsimd_owner != state) {
        /* Kernel code uses integer registers. The live FP/SIMD registers can
         * stay with the same task across synchronous exceptions and IRQs. */
        if (cpu->fpsimd_owner) aarch64_fpsimd_save(cpu->fpsimd_owner);
        aarch64_fpsimd_restore(state);
        cpu->fpsimd_owner = state;
    }
    uint64_t previous = arch_mmu_current_context();
    if (arch_mmu_switch_context(root)) __builtin_trap();
    aarch64_user_enter(frame);
    if (arch_mmu_switch_context(previous)) __builtin_trap();
}

void aarch64_user_forget_fpsimd(struct aarch64_fpsimd_state *state)
{
    KERNEL_IRQ_SCOPE(irq);
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->fpsimd_owner == state) cpu->fpsimd_owner = 0;
}

int aarch64_user_syscall_request(const struct aarch64_user_frame *frame,
                                 struct kernel_syscall_request *request)
{
    if (frame->esr >> 26 != 0x15 || (frame->pstate & 15)) return 0;
    *request = (struct kernel_syscall_request){
        .number = (uint32_t)frame->x[8],
        .arguments = {frame->x[0], frame->x[1], frame->x[2], frame->x[3], frame->x[4], frame->x[5]},
        .user_sp = frame->sp,
        .instruction_pointer = frame->pc,
    };
    return 1;
}
