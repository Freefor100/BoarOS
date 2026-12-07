#ifndef BOAROS_KERNEL_SYSCALL_FAST_H
#define BOAROS_KERNEL_SYSCALL_FAST_H

#include <kernel/bpf.h>
#include <kernel/syscall.h>
#include <kernel/task_state.h>

/* Called from a user trap after checking for ptrace. Keep observed calls
 * on the full request path, which permits rewriting and records arguments. */
static inline bool kernel_syscall_try_unobserved_identity(struct kernel_task *task,
    bool traced, uint64_t number, kernel_pid_t *identity)
{
    bool query = (number == LINUX_SYSCALL_GETPID) | (number == LINUX_SYSCALL_GETTID);
    if (!__builtin_expect(query, 0) || traced ||
        __atomic_load_n(&task->seccomp_mode, __ATOMIC_RELAXED) ||
        kernel_bpf_trace_active())
        return false;

    enum kernel_task_status status = number == LINUX_SYSCALL_GETPID
        ? kernel_task_user_tgid(task, identity) : kernel_task_user_tid(task, identity);
    return status == KERNEL_TASK_STATUS_OK;
}

#endif
