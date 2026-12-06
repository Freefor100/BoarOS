#include <arch/aarch64/gcs.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/uaccess.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>

uint64_t aarch64_gcs_store_unprivileged(uint64_t address, uint64_t value);

static uint64_t user_control(uint64_t mode)
{
    uint64_t control = AARCH64_GCSCRE0_NTR;
    if (mode & AARCH64_GCS_ENABLE) control |= AARCH64_GCSCRE0_RVCHKEN | AARCH64_GCSCRE0_PCRSEL;
    if (mode & AARCH64_GCS_WRITE) control |= AARCH64_GCSCRE0_STREN;
    if (mode & AARCH64_GCS_PUSH) control |= AARCH64_GCSCRE0_PUSHMEN;
    return control;
}

void aarch64_gcs_set_thread_mode(struct kernel_task *task, uint64_t mode)
{
    KERNEL_IRQ_SCOPE(irq);
    struct aarch64_gcs_state *state = &task->arch.gcs;
    if (state->mode == mode) return;
    if ((state->mode & ~mode) & (AARCH64_GCS_ENABLE | AARCH64_GCS_WRITE))
        aarch64_gcs_sync_memory();
    if (state->mode & AARCH64_GCS_ENABLE) state->pointer = aarch64_gcs_user_pointer();
    state->mode = mode;
    aarch64_gcs_set_user_mode(user_control(mode));
}

void aarch64_gcs_set_thread_pointer(struct kernel_task *task, uint64_t pointer)
{
    KERNEL_IRQ_SCOPE(irq);
    task->arch.gcs.pointer = pointer & ~UINT64_C(7); /* GCSPR_EL0 has RES0 low bits. */
    aarch64_gcs_set_user_pointer(pointer);
}

void aarch64_gcs_read_regset(const struct kernel_task *task, struct aarch64_gcs_regset *out, int live)
{
    const struct aarch64_gcs_state *state = &task->arch.gcs;
    uint64_t pointer = state->pointer;
    if (live) {
        if (state->mode & (AARCH64_GCS_ENABLE | AARCH64_GCS_WRITE)) aarch64_gcs_sync_memory();
        pointer = aarch64_gcs_user_pointer();
    }
    *out = (struct aarch64_gcs_regset){state->mode, state->locked, pointer};
}

void aarch64_gcs_switch(struct kernel_task *previous, const struct kernel_task *next)
{
    struct aarch64_gcs_state *old = &previous->arch.gcs;
    const struct aarch64_gcs_state *new = &next->arch.gcs;
    if (!(old->mode | new->mode | old->pointer | new->pointer)) return;
    if (old->mode & AARCH64_GCS_ENABLE) old->pointer = aarch64_gcs_user_pointer();
    else old->pointer &= ~UINT64_C(7);
    if (old->pointer != new->pointer) aarch64_gcs_set_user_pointer(new->pointer);
    if (old->mode != new->mode) aarch64_gcs_set_user_mode(user_control(new->mode));
    /* Complete guarded stores before publishing the old task on another CPU.
     * The same barrier orders the new task's guarded accesses after handoff. */
    if ((old->mode | new->mode) & (AARCH64_GCS_ENABLE | AARCH64_GCS_WRITE))
        aarch64_gcs_sync_memory();
}

static int allocate_stack(struct kernel_task *task, uint64_t stack_size)
{
    uint64_t size = stack_size / 2;
    if (!size) {
        size = kernel_task_current_stack_limit() / 2;
        if (size > (UINT64_C(2) << 30)) size = UINT64_C(2) << 30;
    }
    if (size < BOAROS_PAGE_SIZE) size = BOAROS_PAGE_SIZE;
    size = (size + BOAROS_PAGE_MASK) & ~BOAROS_PAGE_MASK;
    uint64_t address;
    if (kernel_mm_map_shadow_stack(&task->mm, 0, size, UINT64_MAX, &address))
        return -KERNEL_ENOMEM;
    task->arch.gcs.base = address;
    task->arch.gcs.size = size;
    return 0;
}

int aarch64_gcs_clone(struct kernel_task *child, const struct kernel_task *parent, int shared,
                      uint64_t stack_size)
{
    const struct aarch64_gcs_state *source = &parent->arch.gcs;
    struct aarch64_gcs_state *state = &child->arch.gcs;
    state->mode = source->mode;
    state->locked = source->locked;
    if (!(state->mode & AARCH64_GCS_ENABLE)) {
        state->pointer = source->pointer;
        return 0;
    }
    if (!shared) {
        state->pointer = aarch64_gcs_user_pointer();
        return 0;
    }
    int error = allocate_stack(child, stack_size);
    if (error) return error;
    state->pointer = state->base + state->size - sizeof(uint64_t);
    return 0;
}

int aarch64_gcs_release(struct kernel_task *task)
{
    struct aarch64_gcs_state *state = &task->arch.gcs;
    /* Exit and exec can release the final mapping before a context switch. */
    if ((state->mode & (AARCH64_GCS_ENABLE | AARCH64_GCS_WRITE)) && task == kernel_task_current())
        aarch64_gcs_sync_memory();
    if (!state->base) return 0;
    if (kernel_mm_munmap(&task->mm, state->base, state->size)) return -KERNEL_ENOMEM;
    state->base = state->size = 0;
    return 0;
}

void aarch64_gcs_exec(struct kernel_task *task)
{
    KERNEL_IRQ_SCOPE(irq);
    struct aarch64_gcs_state *state = &task->arch.gcs;
    if (state->mode) aarch64_gcs_set_user_mode(AARCH64_GCSCRE0_NTR);
    if (state->pointer || state->mode) aarch64_gcs_set_user_pointer(0);
    *state = (struct aarch64_gcs_state){0};
}

int64_t aarch64_gcs_prctl(struct kernel_task *task, uint32_t option, const uint64_t arguments[6])
{
    if (!aarch64_mmu_gcs_available() || arguments[2] || arguments[3] || arguments[4])
        return -KERNEL_EINVAL;
    uint64_t arg = arguments[1];
    struct aarch64_gcs_state *state = &task->arch.gcs;
    if (option == AARCH64_PR_GET_SHADOW_STACK_STATUS) {
        uint64_t mode = state->mode;
        size_t written;
        return kernel_copy_to_user(&task->mm, arg, &mode, sizeof(mode), &written) ||
            written != sizeof(mode) ? -KERNEL_EFAULT : 0;
    }
    if (option == AARCH64_PR_LOCK_SHADOW_STACK_STATUS) {
        state->locked |= (uint32_t)arg;
        return 0;
    }
    if (arg & ~(uint64_t)AARCH64_GCS_MODE_MASK) return -KERNEL_EINVAL;
    if ((arg ^ state->mode) & state->locked) return -KERNEL_EBUSY;
    if ((arg & AARCH64_GCS_ENABLE) && !(state->mode & AARCH64_GCS_ENABLE)) {
        if (state->base || state->pointer) return -KERNEL_EINVAL;
        int error = allocate_stack(task, 0);
        if (error) return error;
        aarch64_gcs_set_thread_pointer(task, state->base + state->size - sizeof(uint64_t));
    }
    aarch64_gcs_set_thread_mode(task, arg);
    return 0;
}

int aarch64_gcs_write(struct kernel_task *task, uint64_t address, uint64_t value)
{
    uint64_t untagged = aarch64_untag_address(address);
    if ((address & 7) || untagged < BOAROS_PAGE_SIZE || untagged >= ARCH_MMU_USER_LIMIT)
        return -KERNEL_EFAULT;
    for (;;) {
        uint64_t syndrome = aarch64_gcs_store_unprivileged(address, value);
        if (!syndrome) return 0;
        if (!(syndrome & AARCH64_ESR_GCS) || !aarch64_uaccess_fault_retryable(syndrome) ||
            kernel_mm_resolve_owned_user_fault(&task->mm, task, untagged, KERNEL_MM_GCS_ACCESS))
            return -KERNEL_EFAULT;
    }
}
