#if defined(__riscv)
#include <arch/riscv/vector.h>
#elif defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/features.h>
#include <arch/aarch64/pauth.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/tagged.h>
#endif
#include <kernel/credentials.h>
#include <kernel/seccomp.h>
#include <kernel/scheduler.h>
#include "private.h"
#include <kernel/namespace.h>
#include <kernel/reboot.h>
#include <kernel/personality.h>
#include <kernel/proc_task.h>

#include <kernel/errno.h>
#include <kernel/exec.h>
#include <kernel/futex.h>
#include <kernel/mm.h>
#include <kernel/page.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/uaccess.h>
#include <kernel/wait_internal.h>
#include <kernel/task_state.h>

#include <stddef.h>
#include <stdint.h>

static void lookup_end(struct kernel_task **task)
{ if (*task) kernel_task_lookup_put(*task); }

#define LINUX_CLONE_SIGNAL_MASK UINT64_C(0xff)
#define LINUX_SIGCHLD UINT64_C(17)
#define LINUX_CLONE_VM UINT64_C(0x100)
#define LINUX_CLONE_FS UINT64_C(0x200)
#define LINUX_CLONE_FILES UINT64_C(0x400)
#define LINUX_CLONE_SIGHAND UINT64_C(0x800)
#define LINUX_CLONE_THREAD UINT64_C(0x10000)
#define LINUX_CLONE_CLEAR_SIGHAND UINT64_C(0x100000000)
#define LINUX_CLONE_PTRACE UINT64_C(0x2000)
#define LINUX_CLONE_VFORK UINT64_C(0x4000)
#define LINUX_CLONE_PARENT UINT64_C(0x8000)
#define LINUX_CLONE_UNTRACED UINT64_C(0x800000)
#define LINUX_CLONE_NEWNS UINT64_C(0x20000)
#define LINUX_CLONE_CHILD_CLEARTID UINT64_C(0x200000)
#define LINUX_CLONE_CHILD_SETTID UINT64_C(0x1000000)
#define LINUX_CLONE_KNOWN_FLAGS UINT64_C(0x3ffffffff)

enum kernel_syscall_status syscall_handle_prctl(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    uint32_t option = (uint32_t)request->arguments[0];
#if defined(__riscv)
    if(option==69 || option==70) {
        decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value=riscv_vector_control(caller,option,request->arguments[1]);
        return KERNEL_SYSCALL_STATUS_OK;
    }
#elif defined(BOAROS_ARCH_AARCH64)
    if (option >= AARCH64_PR_GET_SHADOW_STACK_STATUS && option <= AARCH64_PR_LOCK_SHADOW_STACK_STATUS) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = aarch64_gcs_prctl(caller, option, request->arguments);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == AARCH64_PR_SET_TAGGED_ADDR_CTRL || option == AARCH64_PR_GET_TAGGED_ADDR_CTRL) {
        const uint64_t *args = request->arguments;
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        if (args[2] || args[3] || args[4]) decoded->value = -KERNEL_EINVAL;
        else if (option == AARCH64_PR_SET_TAGGED_ADDR_CTRL)
            decoded->value = aarch64_set_tagged_addr_ctrl(caller, args[1]);
        else decoded->value = args[1] ? -KERNEL_EINVAL : (int64_t)caller->arch.tagged_addr_ctrl;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == AARCH64_PR_SVE_SET_VL || option == AARCH64_PR_SVE_GET_VL) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = aarch64_sve_prctl(caller, option, request->arguments[1]);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == AARCH64_PR_SME_SET_VL || option == AARCH64_PR_SME_GET_VL) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = aarch64_sme_prctl(caller, option, request->arguments[1]);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == AARCH64_PR_PAC_RESET_KEYS || option == AARCH64_PR_PAC_SET_ENABLED_KEYS ||
        option == AARCH64_PR_PAC_GET_ENABLED_KEYS) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = aarch64_pauth_prctl(&caller->arch.pauth, option, request->arguments);
        return KERNEL_SYSCALL_STATUS_OK;
    }
#endif
    if (option==21U || option==22U) {
        decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value=option==21U ? __atomic_load_n(&caller->seccomp_mode,__ATOMIC_ACQUIRE) :
            kernel_seccomp_set(caller,(uint32_t)request->arguments[1],0,
                (uint32_t)request->arguments[1]==1 ? 0 : request->arguments[2]);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == LINUX_PR_SET_TIMERSLACK || option == LINUX_PR_GET_TIMERSLACK) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        if (option == LINUX_PR_SET_TIMERSLACK) {
            kernel_task_timerslack_set(caller, request->arguments[1]);
            decoded->value = 0;
        } else decoded->value = (int64_t)kernel_task_timerslack_get(caller);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option==41U || option==42U) { /* PR_SET_THP_DISABLE / PR_GET_THP_DISABLE */
        decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
        uint64_t disable=request->arguments[1],flags=request->arguments[2];
        if (request->arguments[3] || request->arguments[4] ||
            (option==42U ? disable || flags : (flags&~UINT64_C(2)) || (!disable && flags))) {
            decoded->value=-KERNEL_EINVAL;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        struct kernel_mm *mm;
        if (kernel_task_mm_borrow_mutable(caller,&mm)!=KERNEL_TASK_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        if (option==41U) kernel_mm_thp_disable_set(mm,disable ? 1U|(unsigned)flags : 0U);
        decoded->value=option==42U ? kernel_mm_thp_disable_get(mm) : 0;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option != 1U && option != 2U && option != 15U && option != 16U &&
        option != 36U && option != 37U)
        return syscall_handle_prctl_credentials(caller, request, decoded);
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = 0;
    if (option == 1U) {
        decoded->value = kernel_task_set_parent_death_signal(caller, request->arguments[1]);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (option == 36U) {
        kernel_task_set_subreaper(caller, request->arguments[1] != 0);
        return KERNEL_SYSCALL_STATUS_OK;
    }
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    uint64_t address = request->arguments[1];
    size_t copied = 0;
    if (option == 2U || option == 37U) {
        uint32_t value = option == 2U ? kernel_task_get_parent_death_signal(caller) :
                                      kernel_task_get_subreaper(caller);
        if (kernel_copy_to_user(mm, address, &value, sizeof(value), &copied) !=
            KERNEL_UACCESS_STATUS_OK || copied != sizeof(value)) decoded->value = -KERNEL_EFAULT;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    char name[16] = {0};
    if (option == 15U) {
        enum kernel_uaccess_status status = kernel_copy_string_from_user(
            mm, name, address, sizeof(name) - 1U, &copied);
        if (status != KERNEL_UACCESS_STATUS_OK && status != KERNEL_UACCESS_STATUS_TOO_LONG) {
            if (status != KERNEL_UACCESS_STATUS_FAULT) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded->value = -KERNEL_EFAULT;
        } else kernel_task_comm_set(caller, name);
    } else {
        kernel_task_comm_get(caller, name);
        if (kernel_copy_to_user(mm, address, name, sizeof(name), &copied) !=
            KERNEL_UACCESS_STATUS_OK || copied != sizeof(name)) decoded->value = -KERNEL_EFAULT;
    }
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_personality(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    uint32_t value = (uint32_t)request->arguments[0];
    uint32_t previous = caller->personality;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (value != UINT32_MAX) {
#if defined(BOAROS_ARCH_AARCH64)
        /* Linux gates this domain on hardware, independently of whether
         * a 32-bit executable loader was compiled into the kernel. */
        if ((value & KERNEL_PERSONALITY_MASK) == KERNEL_PERSONALITY_LINUX32 &&
            !aarch64_supports_aarch32_el0()) {
            decoded->value = -KERNEL_EINVAL;
            return KERNEL_SYSCALL_STATUS_OK;
        }
#endif
        /* Linux stores all 32 bits, including legacy domains and flags
         * without consumers on this architecture. */
        caller->personality = value;
    }
    decoded->value = previous;
    return KERNEL_SYSCALL_STATUS_OK;
}

/* Both native rlimit ABIs use the same values and state transition. The syscall
 * front ends retain their distinct user-copy and target-lookup ordering. */
static enum kernel_syscall_status resource_limit_change(
    struct kernel_task *target, uint32_t resource,
    const struct kernel_rlimit64 *replacement, struct kernel_rlimit64 *before,
    int64_t *result)
{
    /* The task domain serializes the update. CPU-limit changes notify the
     * timer owner after releasing it, including updates from other CPUs. */
    *result = kernel_task_prlimit(target, resource, replacement, before,
        replacement && kernel_credentials_capable(kernel_credentials_current(), KERNEL_CAP_SYS_RESOURCE));
    return KERNEL_SYSCALL_STATUS_OK;
}

static enum kernel_syscall_status resource_limit_copy(
    struct kernel_mm *mm, uint64_t address, struct kernel_rlimit64 *value,
    int output, int64_t *result)
{
    size_t copied = 0;
    enum kernel_uaccess_status access = output
        ? kernel_copy_to_user(mm, address, value, sizeof(*value), &copied)
        : kernel_copy_from_user(mm, value, address, sizeof(*value), &copied);
    if (access == KERNEL_UACCESS_STATUS_FAULT ||
        (access == KERNEL_UACCESS_STATUS_OK && copied != sizeof(*value))) {
        *result = -KERNEL_EFAULT;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (access != KERNEL_UACCESS_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    *result = 0;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_legacy_rlimit(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    struct kernel_rlimit64 before, replacement;
    uint32_t resource = (uint32_t)request->arguments[0];
    int setting = request->number == 164U;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_syscall_status status;
    if (setting) {
        status = resource_limit_copy(mm, request->arguments[1], &replacement, 0, &decoded->value);
        if (status || decoded->value) return status;
    }
    status = resource_limit_change(caller, resource, setting ? &replacement : NULL,
                                    setting ? NULL : &before, &decoded->value);
    if (status || decoded->value || setting) return status;
    return resource_limit_copy(mm, request->arguments[1], &before, 1, &decoded->value);
}

enum kernel_syscall_status syscall_handle_prlimit64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_rlimit64 before;
    struct kernel_rlimit64 replacement;
    struct kernel_mm *mm;
    struct kernel_task *target;
    int64_t pid = (int64_t)(int32_t)(uint32_t)request->arguments[0];
    uint32_t resource = (uint32_t)request->arguments[1];
    uint64_t new_address = request->arguments[2];
    uint64_t old_address = request->arguments[3];

    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    if (new_address != 0U) {
        enum kernel_syscall_status status = resource_limit_copy(mm, new_address,
            &replacement, 0, &decoded->value);
        if (status || decoded->value) return status;
    }
    target = pid == 0 ? caller :
             pid > 0 && pid <= INT32_MAX
                 ? kernel_task_find_user_tid(caller,(kernel_pid_t)pid) : 0;
    struct kernel_task *lookup __attribute__((cleanup(lookup_end))) = pid > 0 ? target : 0;
    if (target == 0) {
        decoded->value = -KERNEL_ESRCH;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    enum kernel_syscall_status limit_status = resource_limit_change(target, resource,
        new_address ? &replacement : NULL, old_address ? &before : NULL, &decoded->value);
    if (limit_status || decoded->value) return limit_status;
    if (old_address != 0U)
        return resource_limit_copy(mm, old_address, &before, 1, &decoded->value);
    decoded->value = 0;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_set_tid_address(
    struct kernel_task *caller,
    uint64_t address,
    struct kernel_syscall_result *decoded)
{
    kernel_pid_t tid;

    if (kernel_task_set_tid_address(caller, address, &tid) !=
        KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = tid;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_set_robust_list(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (request->arguments[1] != 3U * sizeof(uint64_t)) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    kernel_futex_set_robust_list(caller, request->arguments[0]);
    decoded->value = 0;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_get_robust_list(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    int32_t pid = (int32_t)(uint32_t)request->arguments[0];
    struct kernel_task *target = pid == 0 ? caller :
                                 pid > 0 ? kernel_signal_find_user_tid(pid) : 0;
    struct kernel_mm *mm;
    uint64_t length = 3U * sizeof(uint64_t);
    uint64_t head;
    size_t copied = 0U;
    enum kernel_uaccess_status access;

    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    struct kernel_task *lookup __attribute__((cleanup(lookup_end))) = pid > 0 ? target : 0;
    if (target == 0) {
        decoded->value = -KERNEL_ESRCH;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    if (target == caller) {
        head = kernel_futex_get_robust_list(caller);
    } else {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(!kernel_credentials_may_access_locked(caller,target,0)) {
            decoded->value=-KERNEL_EPERM;return KERNEL_SYSCALL_STATUS_OK;
        }
        head = kernel_futex_get_robust_list(target);
    }
    access = kernel_copy_to_user(mm, request->arguments[2], &length,
                                 sizeof(length), &copied);
    if (access == KERNEL_UACCESS_STATUS_FAULT ||
        (access == KERNEL_UACCESS_STATUS_OK && copied != sizeof(length))) {
        decoded->value = -KERNEL_EFAULT;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (access != KERNEL_UACCESS_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    copied = 0U;
    access = kernel_copy_to_user(mm, request->arguments[1], &head,
                                 sizeof(head), &copied);
    if (access == KERNEL_UACCESS_STATUS_FAULT ||
        (access == KERNEL_UACCESS_STATUS_OK && copied != sizeof(head))) {
        decoded->value = -KERNEL_EFAULT;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (access != KERNEL_UACCESS_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->value = 0;
    return KERNEL_SYSCALL_STATUS_OK;
}


enum kernel_syscall_status syscall_handle_execve(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    int64_t linux_result;

    enum kernel_exec_status status = request->number == 281
        ? kernel_execveat_prepare(caller, (int32_t)request->arguments[0],
            request->arguments[1], request->arguments[2], request->arguments[3],
            (uint32_t)request->arguments[4], &linux_result)
        : kernel_execve_prepare(caller, request->arguments[0],
            request->arguments[1], request->arguments[2], &linux_result);
    if (status != KERNEL_EXEC_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = linux_result == 0
                          ? KERNEL_SYSCALL_ACTION_EXEC
                          : KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}


/*
 * clone(220) accepts the process forms: fork with an optional custom
 * child stack, and vfork (CLONE_VM|CLONE_VFORK) which shares the parent
 * address space and suspends the parent until the child execs or exits.
 * Both process forms may share the fs context with CLONE_FS and the
 * independent semaphore undo group with CLONE_SYSVSEM.
 * Threads share MM and dispositions; their files and fs contexts follow
 * CLONE_FILES and CLONE_FS. Processes may also share files or MM.
 */
void syscall_decode_clone(const struct kernel_syscall_request *request,
                         struct kernel_syscall_result *decoded)
{
    uint64_t flags = request->arguments[0];
    const uint64_t thread_required = UINT64_C(0x100) | UINT64_C(0x800) | UINT64_C(0x10000);
    const uint64_t thread_optional = LINUX_CLONE_PTRACE | LINUX_CLONE_UNTRACED |
        LINUX_CLONE_PARENT | LINUX_CLONE_SIGNAL_MASK |
        LINUX_CLONE_FS | LINUX_CLONE_FILES | UINT64_C(0x80001000) |
        UINT64_C(0x40000) | UINT64_C(0x80000) |
        UINT64_C(0x100000) | UINT64_C(0x200000) | UINT64_C(0x400000) |
        UINT64_C(0x1000000) | KERNEL_NS_UTS | KERNEL_NS_IPC | KERNEL_NS_NET | KERNEL_NS_CGROUP;

    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if ((flags & ~LINUX_CLONE_KNOWN_FLAGS) != 0U ||
        (flags & LINUX_CLONE_SIGNAL_MASK) > 64U ||
        ((flags & KERNEL_NS_USER) && (flags & (LINUX_CLONE_FS | LINUX_CLONE_THREAD))) ||
        ((flags & KERNEL_NS_PID) && (flags & LINUX_CLONE_THREAD)) ||
        ((flags & LINUX_CLONE_NEWNS) && (flags & (LINUX_CLONE_FS | UINT64_C(0x10000)))) ||
        ((flags & UINT64_C(0x401000)) == UINT64_C(0x401000)) ||
        ((flags & UINT64_C(0x10000)) && !(flags & UINT64_C(0x800))) ||
        ((flags & UINT64_C(0x800)) && !(flags & LINUX_CLONE_VM)) ||
        ((flags & UINT64_C(0x08000000)) && (flags & UINT64_C(0x40000)))) {
        decoded->value = -KERNEL_EINVAL;
        return;
    }
    if ((flags & thread_required) == thread_required &&
        (flags & ~(thread_required | thread_optional)) == 0U) {
        decoded->action = KERNEL_SYSCALL_ACTION_CLONE;
        decoded->value = 0;
        return;
    }
    /* A fork child owns its private child-TID store and exit clear. */
    uint64_t process_flags = flags & ~(LINUX_CLONE_PTRACE | LINUX_CLONE_UNTRACED |
        LINUX_CLONE_PARENT | LINUX_CLONE_SIGNAL_MASK | LINUX_CLONE_FS | LINUX_CLONE_FILES |
        LINUX_CLONE_CLEAR_SIGHAND | KERNEL_NS_ALL | UINT64_C(0x80001000) |
        UINT64_C(0x40000) | UINT64_C(0x80000) | UINT64_C(0x100000) |
        LINUX_CLONE_CHILD_SETTID | LINUX_CLONE_CHILD_CLEARTID);
    if (process_flags != 0 && process_flags != LINUX_CLONE_VM &&
        process_flags != (LINUX_CLONE_VM | LINUX_CLONE_SIGHAND) &&
        process_flags != (LINUX_CLONE_VM | LINUX_CLONE_VFORK | LINUX_CLONE_SIGHAND) &&
        process_flags != (LINUX_CLONE_VM | LINUX_CLONE_VFORK)) {
        decoded->value = -KERNEL_ENOTSUP;
        return;
    }
    /* Without the CLONE_*SETTID/SETTLS flag bits Linux
     * ignores the remaining arguments; musl's fork passes only two. */
    decoded->action = KERNEL_SYSCALL_ACTION_CLONE;
    decoded->value = 0;
}

enum kernel_syscall_status syscall_handle_reboot(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value=-KERNEL_EPERM;
    if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_BOOT))
        return KERNEL_SYSCALL_STATUS_OK;
    enum kernel_reboot_action action;
    int error=kernel_reboot_decode((uint32_t)request->arguments[0],(uint32_t)request->arguments[1],
        (uint32_t)request->arguments[2],&action);
    if(error){decoded->value=error;return KERNEL_SYSCALL_STATUS_OK;}
    /* Linux handles a nested PID namespace before importing RESTART2's
     * machine command. Its successful caller exits only this thread. */
    { KERNEL_SERVICE_SCOPE(service);
      int nested=kernel_task_reboot_namespace(caller,action);
      if(nested) {
          decoded->value=nested<0?nested:0;
          if(nested>0)decoded->action=KERNEL_SYSCALL_ACTION_EXIT;
          return KERNEL_SYSCALL_STATUS_OK;
      } }
    if (action==KERNEL_REBOOT_CAD_ON || action==KERNEL_REBOOT_CAD_OFF) {
        kernel_reboot_cad_set(action==KERNEL_REBOOT_CAD_ON);
        decoded->value=0;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    char command[KERNEL_REBOOT_COMMAND_SIZE]={0};
    if((uint32_t)request->arguments[2]==KERNEL_REBOOT_CMD_RESTART2) {
        struct kernel_mm *mm;size_t length=0;
        if(kernel_task_mm_borrow_mutable(caller,&mm))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        enum kernel_uaccess_status copied=kernel_copy_string_from_user(mm,command,request->arguments[3],
            sizeof(command)-1,&length);
        if(copied==KERNEL_UACCESS_STATUS_FAULT){decoded->value=-KERNEL_EFAULT;return KERNEL_SYSCALL_STATUS_OK;}
        if(copied!=KERNEL_UACCESS_STATUS_OK && copied!=KERNEL_UACCESS_STATUS_TOO_LONG)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        command[sizeof(command)-1]=0;
    }
    KERNEL_SERVICE_SCOPE(service);
    decoded->value=kernel_reboot_request(action,command);
    if(!decoded->value)decoded->action=KERNEL_SYSCALL_ACTION_EXIT_GROUP;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_unshare(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    KERNEL_SERVICE_SCOPE(service);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value=kernel_task_unshare_namespaces(caller,request->arguments[0]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_setns(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    KERNEL_SERVICE_SCOPE(service);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value=kernel_task_setns(caller,(int32_t)request->arguments[0],
        (uint32_t)request->arguments[1]);
    return KERNEL_SYSCALL_STATUS_OK;
}

struct clone3_args {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal;
    uint64_t stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};

static enum kernel_syscall_status import_clone3(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded,
    struct clone3_args *args, int32_t *requested)
{
    const uint64_t address = request->arguments[0], size = request->arguments[1];
    size_t copied;
    struct kernel_mm *mm;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (size > BOAROS_PAGE_SIZE) { decoded->value = -KERNEL_E2BIG; return KERNEL_SYSCALL_STATUS_OK; }
    if (size < 64U) { decoded->value = -KERNEL_EINVAL; return KERNEL_SYSCALL_STATUS_OK; }
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    size_t length = size < sizeof(*args) ? (size_t)size : sizeof(*args);
    int tail_error=kernel_user_check_zero_tail(mm,address,sizeof(*args),size);
    if (tail_error) { decoded->value=tail_error;return KERNEL_SYSCALL_STATUS_OK; }
    if (kernel_copy_from_user(mm, args, address, length, &copied) != KERNEL_UACCESS_STATUS_OK || copied != length) {
        decoded->value = -KERNEL_EFAULT; return KERNEL_SYSCALL_STATUS_OK;
    }
    if (args->set_tid_size > KERNEL_PID_NAMESPACE_MAX_DEPTH || (!!args->set_tid != !!args->set_tid_size) ||
        (args->exit_signal & ~UINT64_C(0xff)) ||
        ((args->flags & UINT64_C(0x200000000)) && (size < sizeof(*args) || args->cgroup > INT32_MAX))) {
        decoded->value=-KERNEL_EINVAL; return KERNEL_SYSCALL_STATUS_OK;
    }
    if (args->set_tid) {
        size_t count=(size_t)args->set_tid_size*sizeof(requested[0]);
        if (kernel_copy_from_user(mm,requested,args->set_tid,count,&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=count) {
            decoded->value=-KERNEL_EFAULT; return KERNEL_SYSCALL_STATUS_OK;
        }
    }
    if ((args->flags & UINT64_C(0xff)) || (args->flags & UINT64_C(0x400000)) ||
        ((args->flags & (LINUX_CLONE_PARENT | LINUX_CLONE_THREAD)) && args->exit_signal) ||
        ((args->flags & UINT64_C(0x100000800)) == UINT64_C(0x100000800)) ||
        ((args->stack == 0) != (args->stack_size == 0)) ||
        (args->stack && kernel_user_range_check(args->stack,args->stack_size) != KERNEL_UACCESS_STATUS_OK)) {
        decoded->value=-KERNEL_EINVAL; return KERNEL_SYSCALL_STATUS_OK;
    }
    if ((args->flags & UINT64_C(0x1000)) && (args->flags & UINT64_C(0x100000)) && args->pidfd==args->parent_tid) {
        decoded->value=-KERNEL_EINVAL; return KERNEL_SYSCALL_STATUS_OK;
    }
    struct kernel_syscall_request legacy={.arguments={(args->flags & ~UINT64_C(0x200000000))|args->exit_signal}};
    syscall_decode_clone(&legacy,decoded);
    return KERNEL_SYSCALL_STATUS_OK;
}

/* The array lives until clone finishes, including preparation retries. Neither
 * legacy clone nor unrelated syscalls carry the array in their stack frame. */
enum kernel_scheduler_status kernel_clone3_current(const struct arch_trap_frame *frame,
    struct kernel_task *caller, const struct kernel_syscall_request *request, int64_t *result)
{
    struct kernel_syscall_result decoded;
    struct clone3_args args = {0};
    int32_t requested[KERNEL_PID_NAMESPACE_MAX_DEPTH];
    if (import_clone3(caller, request, &decoded, &args, requested))
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (decoded.action != KERNEL_SYSCALL_ACTION_CLONE) {
        *result = decoded.value;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    int32_t cgroup_fd = args.flags & UINT64_C(0x200000000) ? (int32_t)args.cgroup : -1;
    return arch_process_clone_current(frame, args.flags | args.exit_signal, args.stack + args.stack_size,
        args.stack_size, args.parent_tid, args.tls, args.child_tid, args.pidfd, requested, args.set_tid_size,
        cgroup_fd, result);
}

enum kernel_syscall_status syscall_handle_setpgid(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    KERNEL_SERVICE_SCOPE(service);
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_task_setpgid(caller, (int32_t)request->arguments[0],
                                        (int32_t)request->arguments[1]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_getpgid(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_task_getpgid(caller, (int32_t)request->arguments[0]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_getsid(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_task_getsid(caller, (int32_t)request->arguments[0]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_setsid(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    KERNEL_SERVICE_SCOPE(service);
    (void)request;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_task_setsid(caller);
    return KERNEL_SYSCALL_STATUS_OK;
}
