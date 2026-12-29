#ifndef BOAROS_KERNEL_SYSCALL_FAST_H
#define BOAROS_KERNEL_SYSCALL_FAST_H

#include <kernel/bpf.h>
#include <kernel/syscall.h>
#include <kernel/task_state.h>

#define LINUX_SYSCALL_FCNTL 25U
#define LINUX_SYSCALL_OPENAT 56U
#define LINUX_SYSCALL_CLOSE 57U
#define LINUX_SYSCALL_READ 63U
#define LINUX_SYSCALL_WRITE 64U
#define LINUX_SYSCALL_PREAD64 67U
#define LINUX_SYSCALL_PWRITE64 68U
#define LINUX_SYSCALL_CLOCK_GETTIME 113U
#define LINUX_SYSCALL_CLOCK_GETRES 114U

/* Scalar queries read an installed slot. Other commands can sleep, copy
 * user memory or allocate descriptors and must retain the full request. */
static inline bool kernel_syscall_can_query_flags(const struct kernel_task *task,
    bool traced, uint64_t number, uint32_t command)
{
    return number == LINUX_SYSCALL_FCNTL &&
        (command == KERNEL_FILES_F_GETFD || command == KERNEL_FILES_F_GETFL ||
         command == KERNEL_FILES_F_CREATED_QUERY) &&
        !traced && !__atomic_load_n(&task->seccomp_mode,__ATOMIC_RELAXED) &&
        !kernel_bpf_trace_active();
}

/* Both queries return a scalar status and only consume two arguments.
 * Filtering and tracing must see the complete register snapshot. */
static inline bool kernel_syscall_can_direct_clock(const struct kernel_task *task,
    bool traced, uint64_t number)
{
    return number - LINUX_SYSCALL_CLOCK_GETTIME <= 1 && !traced &&
        !__atomic_load_n(&task->seccomp_mode, __ATOMIC_RELAXED) && !kernel_bpf_trace_active();
}

enum kernel_syscall_status kernel_syscall_read_clock(struct kernel_task *caller,
    uint64_t number, int32_t clock, uint64_t address, struct kernel_syscall_result *result);


/* These four calls only consume the first three or four argument registers.
 * A filter or trace hook may need the complete request or replace it. */
static inline bool kernel_syscall_can_direct_io(struct kernel_task *task,
    bool traced, uint64_t number)
{
    bool scalar = (number - LINUX_SYSCALL_READ <= LINUX_SYSCALL_WRITE - LINUX_SYSCALL_READ) |
        (number - LINUX_SYSCALL_PREAD64 <= LINUX_SYSCALL_PWRITE64 - LINUX_SYSCALL_PREAD64);
    return scalar && !traced && !__atomic_load_n(&task->seccomp_mode, __ATOMIC_RELAXED) &&
        !kernel_bpf_trace_active();
}

int64_t kernel_syscall_direct_io(struct kernel_task *, uint64_t number, const uint64_t args[4]);

/* The user trap has already identified its executing thread. The five
 * file calls below need only the first four arguments. Preserve the full
 * entry snapshot for filters, observers, and diagnostic builds. */
static inline bool kernel_syscall_can_direct_file(struct kernel_task *task,
    bool traced, uint64_t number)
{
    bool file = (number == LINUX_SYSCALL_FCNTL) |
                (number - LINUX_SYSCALL_OPENAT <= LINUX_SYSCALL_CLOSE - LINUX_SYSCALL_OPENAT) |
                (number - LINUX_SYSCALL_READ <= LINUX_SYSCALL_WRITE - LINUX_SYSCALL_READ);
    return file && !traced && !__atomic_load_n(&task->seccomp_mode,__ATOMIC_RELAXED) &&
        !kernel_bpf_trace_active();
}

int64_t kernel_syscall_direct_file(struct kernel_task *, uint64_t number, const uint64_t args[4]);

/* A running member pins its group leader even after the leader exits.
 * A concurrent reparent publishes only the new namespace-relative number. */
static inline kernel_pid_t kernel_syscall_current_ppid(const struct kernel_task *task)
{
    return __atomic_load_n(&task->group_leader->visible_ppid, __ATOMIC_ACQUIRE);
}

/* A user trap already holds the running member and its group identity.
 * The innermost PID belongs to the active namespace, even after setns
 * selected a different namespace for future children. */
static inline kernel_pid_t kernel_syscall_current_pid(const struct kernel_task *task)
{
    return task->group_leader->identities[KERNEL_PID_TGID].identity->number;
}

/* Called from a user trap after checking for ptrace. Keep observed calls
 * on the full request path, which permits rewriting and records arguments. */
static inline bool kernel_syscall_try_unobserved_identity(struct kernel_task *task,
    bool traced, uint64_t number, kernel_pid_t *identity)
{
    bool query = (number == LINUX_SYSCALL_GETPID) | (number == LINUX_SYSCALL_GETPPID) |
        (number == LINUX_SYSCALL_GETTID);
    if (!__builtin_expect(query, 0) || traced ||
        __atomic_load_n(&task->seccomp_mode, __ATOMIC_RELAXED) ||
        kernel_bpf_trace_active())
        return false;

    if (number == LINUX_SYSCALL_GETPPID) {
        *identity = kernel_syscall_current_ppid(task);
        return true;
    }
    *identity = number == LINUX_SYSCALL_GETPID ? kernel_syscall_current_pid(task) :
        task->identities[KERNEL_PID_TID].identity->number;
    return true;
}

#endif
