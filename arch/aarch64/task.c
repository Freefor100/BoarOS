#include <arch/task.h>
#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/tagged.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>

void aarch64_scheduler_kernel_start(void);
void aarch64_scheduler_user_start(void);
void aarch64_fpsimd_save(struct aarch64_fpsimd_state *);
void aarch64_fpsimd_restore(const struct aarch64_fpsimd_state *);

static unsigned tagged_addr_disabled;

unsigned aarch64_tagged_addr_disabled(void)
{
    return __atomic_load_n(&tagged_addr_disabled, __ATOMIC_RELAXED);
}

void aarch64_set_tagged_addr_disabled(unsigned disabled)
{
    __atomic_store_n(&tagged_addr_disabled, disabled, __ATOMIC_RELAXED);
}

int aarch64_set_tagged_addr_ctrl(struct kernel_task *task, uint64_t control)
{
    uint64_t allowed = AARCH64_PR_TAGGED_ADDR_ENABLE;
    if (aarch64_mte_storage_active()) allowed |= AARCH64_PR_MTE_TCF_MASK | AARCH64_PR_MTE_TAG_MASK;
    if ((control & ~allowed) ||
        ((control & AARCH64_PR_TAGGED_ADDR_ENABLE) && aarch64_tagged_addr_disabled())) return -KERNEL_EINVAL;
    task->arch.tagged_addr_ctrl = (unsigned)control;
    if (aarch64_mte_storage_active() && task == kernel_task_current()) {
        KERNEL_IRQ_SCOPE(irq);
        aarch64_mte_install_user_control((unsigned)control);
    }
    return 0;
}

uint64_t aarch64_user_access_tagged_address(uint64_t address)
{
    struct kernel_task *task = kernel_task_current();
    /* Kernel workers operate on user buffers acquired on behalf of another
     * thread. They do not have a userspace opt-in flag of their own. */
    if (task && ((task->arch.tagged_addr_ctrl & AARCH64_PR_TAGGED_ADDR_ENABLE) || !task->arch.user_mode))
        return aarch64_untag_address(address);
    return address;
}

uint64_t aarch64_user_buffer_tagged_address(uint64_t address)
{
    struct kernel_task *task = kernel_task_current();
    if (!task || (task->arch.user_mode && !(task->arch.tagged_addr_ctrl & AARCH64_PR_TAGGED_ADDR_ENABLE)))
        return address;
    /* The operation may migrate before accessing the buffer. A combined
     * request may then select synchronous loads on the destination CPU. */
    if (task->arch.user_mode && (task->arch.tagged_addr_ctrl & AARCH64_PR_MTE_TCF_SYNC))
        return address;
    return aarch64_untag_address(address);
}

enum arch_context_status arch_context_init(struct arch_switch_context *context, uintptr_t stack,
    void (*entry)(void *), void *argument, void *task)
{
    if (!context || !stack || (stack & 15) || !entry || !task)
        return ARCH_CONTEXT_STATUS_INVALID_ARGUMENT;
    *context = (struct arch_switch_context){
        .sp = stack, .lr = (uintptr_t)aarch64_scheduler_kernel_start, .tp = (uintptr_t)task,
        .x19_x29 = {(uintptr_t)entry, (uintptr_t)argument},
    };
    aarch64_kernel_pauth_init_key(&context->kernel_apia);
    return ARCH_CONTEXT_STATUS_OK;
}

enum arch_context_status arch_context_init_user(struct arch_switch_context *context,
                                                uintptr_t frame, void *task)
{
    if (!context || !frame || (frame & 15) || !task) return ARCH_CONTEXT_STATUS_INVALID_ARGUMENT;
    *context = (struct arch_switch_context){
        .sp = frame, .lr = (uintptr_t)aarch64_scheduler_user_start, .tp = (uintptr_t)task,
    };
    aarch64_kernel_pauth_init_key(&context->kernel_apia);
    return ARCH_CONTEXT_STATUS_OK;
}

void aarch64_task_fp_save(struct arch_fpu_state *fpu)
{
    if (!fpu || !fpu->image || kernel_cpu_current()->fpsimd_owner != fpu->image) return;
    if (fpu->has_fpmr)
        __asm__ volatile("mrs %0, S3_3_C4_C4_2" : "=r"(fpu->fpmr));
    if (fpu->sme.vl && aarch64_sme_save(fpu)) return;
    if (fpu->sve_live) aarch64_sve_save(fpu);
    else aarch64_fpsimd_save(fpu->image);
}

void arch_fpu_switch(struct arch_fpu_state *previous, struct arch_fpu_state *next)
{
    aarch64_task_fp_save(previous);
    struct kernel_cpu *cpu = kernel_cpu_current();
    /* A signal frame copy can sleep on a user fault. Keep its partial
     * register image in software until sigreturn has finished editing it. */
    if (next->signal_restore_pending) {
        cpu->fpsimd_owner = NULL;
        return;
    }
    if (next->image && !cpu->mops_user_configured) {
        /* The first user context runs after online CPU discovery is complete. */
        if (aarch64_user_hwcap2() & AARCH64_HWCAP2_MOPS) {
            uint64_t control;
            __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
            __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(control | AARCH64_SCTLR_MSCEN) : "memory");
        }
        cpu->mops_user_configured = 1;
    }
    int streaming = (next->sme.vl || cpu->sme_user_access) && aarch64_sme_restore(next);
    if (!streaming) {
        if (next->sve_live) aarch64_sve_restore(next);
        else if (next->image) aarch64_fpsimd_restore(next->image);
    }
    /* A change of streaming mode resets FPMR in hardware. */
    if (next->has_fpmr) {
        if (!cpu->fpmr_user_access) {
            uint64_t sctlr;
            __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
            __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(sctlr | AARCH64_SCTLR_ENFPM) : "memory");
            cpu->fpmr_user_access = 1;
        }
        __asm__ volatile("msr S3_3_C4_C4_2, %0" :: "r"(next->fpmr) : "memory");
    }
    if (cpu->sve_user_access != next->sve_live) aarch64_sve_set_access(next->sve_live);
    cpu->fpsimd_owner = next->image;
}

static struct arch_trap_frame *task_frame(struct kernel_task *task)
{
    return (void *)(task->stack_high - ARCH_TRAP_FRAME_SIZE);
}

void arch_process_prepare_initial(struct kernel_task *task, uintptr_t entry, uintptr_t stack, uintptr_t tls)
{
    struct arch_trap_frame *frame = task_frame(task);
    *frame = (struct arch_trap_frame){
        .user = {.pc = entry, .sp = stack, .tls = tls},
        .task = (uintptr_t)task,
    };
    task->fpu.image = &frame->fpsimd;
    task->fpu.fpmr = 0;
    task->fpu.has_fpmr = (aarch64_user_hwcap2() & AARCH64_HWCAP2_FPMR) != 0;
    task->arch.tagged_addr_ctrl = 0;
    task->arch.mte_async_fault = 0;
    aarch64_sve_init(&task->fpu);
    aarch64_sme_init(&task->fpu);
    aarch64_pauth_init(&task->arch.pauth);
}

void arch_process_prepare_exec(struct kernel_task *task, uintptr_t entry, uintptr_t stack, uintptr_t tls)
{
    aarch64_hwdebug_exec(task);
    aarch64_gcs_exec(task);
    aarch64_sme_exec(&task->fpu);
    aarch64_user_forget_fpsimd(task->fpu.image);
    arch_process_prepare_initial(task, entry, stack, tls);
    aarch64_sve_exec(&task->fpu);
    if (aarch64_mte_storage_active()) {
        KERNEL_IRQ_SCOPE(irq);
        aarch64_mte_install_user_control(0);
    }
    if (task->arch.pauth.generation) {
        KERNEL_IRQ_SCOPE(irq);
        aarch64_pauth_install(&task->arch.pauth);
    }
}

enum kernel_scheduler_status arch_process_prepare_clone(struct kernel_task *child,
    struct kernel_task *parent, const struct arch_trap_frame *original,
    uint64_t stack, int set_tls, uint64_t tls)
{
    struct arch_trap_frame *frame = task_frame(child);
    if ((uintptr_t)frame < child->stack_low) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    {
        KERNEL_IRQ_SCOPE(irq);
        aarch64_task_fp_save(&parent->fpu);
        *frame = *original;
        child->fpu.fpmr = parent->fpu.fpmr;
    }
    child->fpu.image = &frame->fpsimd;
    child->fpu.has_fpmr = parent->fpu.has_fpmr;
    child->fpu.sve_vl = parent->fpu.sve_vl;
    child->fpu.sve_onexec = parent->fpu.sve_onexec;
    child->fpu.sve_inherit = parent->fpu.sve_inherit;
    child->arch.pauth = parent->arch.pauth;
    child->arch.tagged_addr_ctrl = parent->arch.tagged_addr_ctrl;
    frame->task = (uintptr_t)child;
    frame->user.x[0] = 0;
    frame->user.pstate &= ~(uint64_t)AARCH64_PSTATE_SS;
    frame->user.esr = frame->user.far = 0;
    child->clone_arg0 = original->user.x[0];
    if (stack) frame->user.sp = stack;
    if (set_tls) frame->user.tls = tls;
    return arch_context_init_user(&child->context, (uintptr_t)frame, child) == ARCH_CONTEXT_STATUS_OK ?
        KERNEL_SCHEDULER_STATUS_OK : KERNEL_SCHEDULER_STATUS_INVALID_STATE;
}

int arch_direct_map_va_to_pa(uint64_t address, uint64_t size, uint64_t *physical)
{
    if (!physical || !size || address < AARCH64_DIRECT_BASE || address >= AARCH64_KERNEL_STACK_WINDOW_BASE ||
        size > AARCH64_KERNEL_STACK_WINDOW_BASE - address) return 1;
    *physical = address - AARCH64_DIRECT_BASE;
    return ARCH_DIRECT_MAP_STATUS_OK;
}
