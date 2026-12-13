#ifndef BOAROS_KERNEL_SYSCALL_H
#define BOAROS_KERNEL_SYSCALL_H

#include <stdint.h>

#define KERNEL_SYSCALL_ARGUMENT_COUNT 6U
#define LINUX_SYSCALL_PRCTL 167U
#define LINUX_SYSCALL_GETPID 172U
#define LINUX_SYSCALL_GETPPID 173U
#define LINUX_SYSCALL_GETTID 178U
#define LINUX_PR_SET_TIMERSLACK 29U
#define LINUX_PR_GET_TIMERSLACK 30U

struct kernel_task;

enum kernel_syscall_status {
    KERNEL_SYSCALL_STATUS_OK = 0,
    KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT,
};

enum kernel_syscall_action {
    KERNEL_SYSCALL_ACTION_RETURN = 0,
    KERNEL_SYSCALL_ACTION_EXIT,
    KERNEL_SYSCALL_ACTION_EXEC,
    KERNEL_SYSCALL_ACTION_CLONE,
    KERNEL_SYSCALL_ACTION_CLONE3,
    KERNEL_SYSCALL_ACTION_WAIT4,
    KERNEL_SYSCALL_ACTION_WAITID,
    KERNEL_SYSCALL_ACTION_YIELD,
    KERNEL_SYSCALL_ACTION_SIGNAL_RETURN,
    KERNEL_SYSCALL_ACTION_EXIT_GROUP,
    /* Filter results are user-visible even if they equal an internal restart code. */
    KERNEL_SYSCALL_ACTION_RETURN_FINAL,
};

struct kernel_syscall_request {
    uint64_t number;
    uint64_t arguments[KERNEL_SYSCALL_ARGUMENT_COUNT];
    uint64_t user_sp;
    uint64_t instruction_pointer;
};

struct kernel_syscall_result {
    enum kernel_syscall_action action;
    int64_t value;
};

enum kernel_syscall_status kernel_syscall_dispatch(
    struct kernel_task *caller,
    struct kernel_syscall_request *request,
    struct kernel_syscall_result *result);

#endif
