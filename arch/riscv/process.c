#include <arch/riscv/vector.h>
#include <arch/riscv/process.h>
#include <arch/riscv/fpu.h>
#include <arch/riscv/thread.h>
#include <string.h>

#include "../../kernel/sched/private.h"

enum kernel_scheduler_status riscv_process_prepare_clone(
    struct kernel_task *child, struct kernel_task *parent,
    const struct riscv_trap_frame *parent_frame,
    uint64_t child_stack, int set_tls, uint64_t tls)
{
    struct riscv_trap_frame *frame = (struct riscv_trap_frame *)(
        child->stack_high - sizeof(*frame));

    if ((uintptr_t)frame < child->stack_low)
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (riscv_vector_clone(child,parent))
        return KERNEL_SCHEDULER_STATUS_NO_MEMORY;
    riscv_fpu_state_save(&parent->fpu);
    child->fpu = parent->fpu;
    *frame = *parent_frame;
    child->clone_arg0 = parent_frame->a0;
    frame->a0 = 0U;
    frame->sepc += 4U;
    frame->scause = 0U;
    frame->stval = 0U;
    frame->kernel_tp = (uintptr_t)child;
    if (child_stack != 0U) frame->sp = child_stack;
    if (set_tls) frame->tp = tls;
    return riscv_context_init_user(&child->context, (uintptr_t)frame, child) ==
                   RISCV_CONTEXT_STATUS_OK
               ? KERNEL_SCHEDULER_STATUS_OK
               : KERNEL_SCHEDULER_STATUS_INVALID_STATE;
}

void riscv_process_prepare_initial(struct kernel_task *task, uintptr_t entry,
                                uintptr_t stack, uintptr_t tls)
{
    struct riscv_trap_frame *frame = (struct riscv_trap_frame *)(
        task->stack_high - sizeof(*frame));

    if(!task->vector_control)task->vector_control=2;
    memset(frame, 0, sizeof(*frame));
    frame->sp = stack;
    frame->tp = tls;
    frame->sstatus = RISCV_SSTATUS_SPIE | RISCV_SSTATUS_UXL_64 |
                     RISCV_SSTATUS_FS_INITIAL;
    frame->sepc = entry;
    frame->kernel_tp = (uintptr_t)task;
    task->fpu.saved = 1U;
}

void riscv_process_prepare_exec(struct kernel_task *task, uintptr_t entry,
                                uintptr_t stack, uintptr_t tls)
{
    riscv_vector_exec(task);
    riscv_process_prepare_initial(task, entry, stack, tls);
    riscv_fpu_reset_current(&task->fpu);
}

struct riscv_fpu_state *riscv_process_fpu_borrow_current(void)
{ return arch_process_fpu_borrow_current(); }
enum kernel_scheduler_status riscv_process_clone_current(
    const struct riscv_trap_frame *frame, uint64_t flags, uint64_t stack,
    uint64_t parent_tid, uint64_t tls, uint64_t child_tid, uint64_t pidfd, const int32_t *requested_tids, size_t requested_count, int32_t cgroup_fd, int64_t *result)
{ return arch_process_clone_current(frame, flags, stack, 0, parent_tid, tls, child_tid, pidfd, requested_tids, requested_count, cgroup_fd, result); }
