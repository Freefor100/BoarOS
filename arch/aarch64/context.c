#include <arch/mmu.h>
#include <arch/aarch64/gcs.h>
#include <arch/aarch64/switch.h>
#include <arch/aarch64/user.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>

void aarch64_kernel_context_start(void);
void aarch64_user_enter(struct aarch64_user_frame *, const struct aarch64_pauth_key *,
                        const struct aarch64_pauth_key *, unsigned debug_flags);
void aarch64_fpsimd_save(struct aarch64_fpsimd_state *);
void aarch64_fpsimd_restore(const struct aarch64_fpsimd_state *);

void *arch_current_thread_get(void)
{
    return kernel_cpu_current()->executing_task;
}

void arch_current_thread_set(void *thread)
{
    kernel_cpu_current()->executing_task = thread;
}

void arch_context_switch(struct arch_switch_context *previous, const struct arch_switch_context *next)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    previous->tp = (uintptr_t)cpu->executing_task;
    cpu->executing_task = (void *)(uintptr_t)next->tp;
    const struct aarch64_pauth_key *key = NULL;
#if defined(BOAROS_AARCH64_SCHEDULER)
    if (aarch64_kernel_pauth_ready)
        key = (next->kernel_apia.low || next->kernel_apia.high) ? &next->kernel_apia : &aarch64_kernel_apia;
    cpu->kernel_apia = key;
#endif
    aarch64_kernel_context_switch(previous, next, key);
}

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

void aarch64_user_enter_context(struct aarch64_user_frame *frame, uint64_t root, unsigned debug_flags)
{
    uint64_t previous = arch_mmu_current_context();
    /* The scheduler normally installed this address space before user entry. */
    bool changed = previous != root;
    if (changed && arch_mmu_switch_context(root)) __builtin_trap();
    const struct aarch64_pauth_key *user_key = NULL, *kernel_key = NULL;
#if defined(BOAROS_AARCH64_SCHEDULER)
    if (aarch64_kernel_pauth_ready) {
        struct kernel_cpu *cpu = kernel_cpu_current();
        kernel_key = cpu->kernel_apia ? cpu->kernel_apia : &aarch64_kernel_apia;
        if (cpu->pauth_enabled & 1U) user_key = &cpu->user_apia;
    }
#endif
    aarch64_user_enter(frame, user_key, kernel_key, debug_flags);
    if (changed && arch_mmu_switch_context(previous)) __builtin_trap();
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
    aarch64_user_enter_context(frame, root, 0);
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

int aarch64_user_fault_request(const struct aarch64_user_frame *frame, uint64_t *address, uint32_t *access)
{
    if (!frame || !address || !access || (frame->pstate & 15))
        return 0;

    enum {
        LOWER_INSTRUCTION_ABORT = 0x20, LOWER_DATA_ABORT = 0x24,
        TRANSLATION_FAULT = 0x04, PERMISSION_FAULT = 0x0c,
        WRITE = 1U << 6, STAGE1_WALK = 1U << 7, FAR_INVALID = 1U << 10,
    };
    unsigned exception_class = (frame->esr >> 26) & 0x3f;
    unsigned fault_type = frame->esr & 0x3c;
    if ((exception_class != LOWER_INSTRUCTION_ABORT && exception_class != LOWER_DATA_ABORT) ||
        (fault_type != TRANSLATION_FAULT && fault_type != PERMISSION_FAULT) ||
        (frame->esr & (STAGE1_WALK | FAR_INVALID)))
        return 0;

    uint64_t fault_address = aarch64_untag_address(frame->far);
    if (fault_address >= ARCH_MMU_USER_LIMIT) return 0;
    *address = fault_address;
    if (exception_class == LOWER_INSTRUCTION_ABORT) *access = ARCH_MMU_EXECUTE;
    else if (frame->esr & AARCH64_ESR_GCS) *access = ARCH_MMU_GCS_ACCESS;
    else *access = (frame->esr & WRITE) ? ARCH_MMU_WRITE : ARCH_MMU_READ;
    return 1;
}
