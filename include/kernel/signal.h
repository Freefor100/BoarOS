#ifndef BOAROS_KERNEL_SIGNAL_H
#define BOAROS_KERNEL_SIGNAL_H

#include <kernel/pid.h>

#include <stdint.h>

struct kernel_task;
struct kernel_exec_security;
/* Executor handles a traced sibling's already-decided group-stop request. */
void kernel_signal_ptrace_group_stop(struct kernel_task *,unsigned);
void kernel_signal_mqueue_notify(struct kernel_pid *,struct kernel_exec_security *,int,
    uint64_t value,int32_t sender,uint32_t uid);

/* These sends immediately change group stop/continue or exit state. Ordinary
 * pending publication uses the shared scheduler protection on any CPU. */
static inline int kernel_signal_controls_group(unsigned sig)
{ return sig == 9U || (sig >= 18U && sig <= 22U); }

#define LINUX_SS_ONSTACK 1U
#define LINUX_SS_DISABLE 2U
#define LINUX_SS_AUTODISARM UINT32_C(0x80000000)
/* RV64 and LA64 stack_t: padding is ABI storage, not a flag word. */
struct kernel_signal_stack {
    uint64_t pointer;
    uint32_t flags, padding;
    uint64_t size;
};
int kernel_signal_stack_update(struct kernel_task *,
    const struct kernel_signal_stack *, struct kernel_signal_stack *, uint64_t sp);
void kernel_signal_stack_reset(struct kernel_task *);
uint64_t kernel_signal_stack_prepare(struct kernel_task *, uint64_t sp,
    uint64_t action_flags, struct kernel_signal_stack *saved);
int kernel_signal_stack_frame_valid(const struct kernel_signal_stack *,
    uint64_t old_sp, uint64_t action_flags, uint64_t frame_sp, uint64_t top);
void kernel_signal_stack_delivered(struct kernel_task *);

void kernel_signal_timer_get(struct kernel_task *task, uint32_t which,
    uint64_t *remaining, uint64_t *interval);
void kernel_signal_timer_set(struct kernel_task *task, uint32_t which, uint64_t value, uint64_t interval,
    uint64_t *old_remaining, uint64_t *old_interval);
void kernel_signal_timer_expire(uint64_t now_ticks);
void kernel_signal_timer_cancel(struct kernel_task *leader);
void kernel_signal_timer_adopt(struct kernel_task *task, struct kernel_task *old_leader);

struct kernel_signal_wait_info {
    uint32_t signal;
    int32_t error;
    int32_t code;
    uint32_t padding;
    union {
        struct {
            uint32_t sender, uid;
            union {
                uint64_t value;
                struct { int32_t status; uint32_t status_padding; uint64_t user_time, system_time; };
            };
        };
        uint64_t address;
        struct { uint64_t call_address; int32_t syscall; uint32_t arch; };
        uint8_t payload[112];
    };
};

/* 标准 SIGCHLD 只需补充身份和事件状态，无需为每个信号保留用户 ABI。 */
struct kernel_signal_child_info { uint32_t uid; int32_t status; };
void kernel_signal_encode_info(void *output,
    const struct kernel_signal_wait_info *info);
struct kernel_wait_queue;
struct kernel_wait_queue *kernel_signal_fd_source(struct kernel_task *);
uint64_t kernel_signal_fd_pending_locked(struct kernel_task *,uint64_t);
int kernel_signal_fd_take(struct kernel_task *,const uint64_t *,struct kernel_signal_wait_info *,int);
struct kernel_signal_queue;
struct kernel_uid_account;
struct kernel_signal_pending_state {
    struct kernel_signal_queue *queue;
    uint64_t inline_charged;
    struct kernel_uid_account *inline_account;
};
void kernel_signal_pending_cleanup(struct kernel_task *);
void kernel_signal_pending_adopt_locked(struct kernel_task *, struct kernel_task *);
uint64_t kernel_signal_pending_count_locked(const struct kernel_task *);

#define KERNEL_SIGNAL_COUNT 64U
#define KERNEL_SIGNAL_DFL UINT64_C(0)
#define KERNEL_SIGNAL_IGN UINT64_C(1)
#define KERNEL_SIGNAL_UNBLOCKABLE_MASK \
    ((UINT64_C(1) << 8U) | (UINT64_C(1) << 18U))

#define LINUX_SIG_BLOCK 0U
#define LINUX_SIG_UNBLOCK 1U
#define LINUX_SIG_SETMASK 2U

#define LINUX_SA_NOCLDSTOP UINT64_C(0x00000001)
#define LINUX_SA_NOCLDWAIT UINT64_C(0x00000002)
#define LINUX_SA_SIGINFO UINT64_C(0x00000004)
#define LINUX_SA_EXPOSE_TAGBITS UINT64_C(0x00000800)
#define LINUX_SA_RESTORER UINT64_C(0x04000000)
#define LINUX_SA_ONSTACK UINT64_C(0x08000000)
#define LINUX_SA_RESTART UINT64_C(0x10000000)
#define LINUX_SA_NODEFER UINT64_C(0x40000000)
#define LINUX_SA_RESETHAND UINT64_C(0x80000000)

/* Linux rt_sigaction consumes one 64-bit mask. */
struct kernel_linux_sigaction {
    uint64_t handler;
    uint64_t flags;
#if defined(BOAROS_ARCH_AARCH64)
    uint64_t restorer;
#endif
    uint64_t mask;
};

enum kernel_signal_status {
    KERNEL_SIGNAL_STATUS_OK = 0,
    KERNEL_SIGNAL_STATUS_NOT_INITIALIZED,
    KERNEL_SIGNAL_STATUS_INVALID_ARGUMENT,
    KERNEL_SIGNAL_STATUS_INVALID_STATE,
    KERNEL_SIGNAL_STATUS_NO_MEMORY,
    KERNEL_SIGNAL_STATUS_QUEUE_FULL,
    KERNEL_SIGNAL_STATUS_PERMISSION,
};

enum kernel_signal_select_result {
    KERNEL_SIGNAL_SELECT_NONE = 0,
    KERNEL_SIGNAL_SELECT_HANDLER,
    KERNEL_SIGNAL_SELECT_EXIT,
};

struct kernel_signal_fault {
    uint32_t signal;
    int32_t code;
    uint64_t address;
    int32_t error, syscall;
    uint32_t arch;
};
/* Current-thread synchronous exception; no allocation, delivered on user return. */
void kernel_signal_force_fault(struct kernel_task *task, uint32_t signal,
    int32_t code, uint64_t address);
void kernel_signal_force_seccomp(struct kernel_task *, uint64_t, int32_t, uint32_t, uint16_t);

struct kernel_signal_delivery {
    struct kernel_signal_wait_info info;
    uint64_t handler;
    uint64_t flags;
#if defined(BOAROS_ARCH_AARCH64)
    uint64_t restorer;
#endif
    uint64_t restore_mask;
    uint32_t exit_reason;
    uint64_t exit_status;
    uint64_t exit_detail;
};

enum kernel_signal_restart {
    KERNEL_SIGNAL_RESTART_NONE = 0,
    KERNEL_SIGNAL_RESTART_RETRY,
    KERNEL_SIGNAL_RESTART_BLOCK,
    KERNEL_SIGNAL_RESTART_INTERRUPTED,
};

/* Applies default actions or selects and commits one handler's policy.
 * Architecture code encodes the returned delivery into its user frame. */
enum kernel_signal_select_result kernel_signal_select(
    struct kernel_task *task,
    struct kernel_signal_delivery *delivery);
enum kernel_signal_restart kernel_signal_restart_decide(
    struct kernel_task *task, int has_handler, uint64_t flags);
enum kernel_signal_select_result kernel_signal_prepare_user_return(
    struct kernel_task *task, struct kernel_signal_delivery *delivery,
    enum kernel_signal_restart *restart);
void kernel_signal_clear_syscall_restart(struct kernel_task *task);
/* Restart payload belongs to syscall 128. Tracer replacements use the full
 * dispatcher number, not seccomp_data's truncated signed nr. */
static inline void kernel_signal_retire_replaced_restart(struct kernel_task *task,
    uint64_t original_nr,uint64_t replacement_nr)
{
    if (original_nr==128 && replacement_nr!=128)
        kernel_signal_clear_syscall_restart(task);
}
int kernel_signal_nanosleep_restart(const struct kernel_task *task,
                                    int32_t *clock_id,
                                    uint64_t *deadline,
                                    uint64_t *remaining_address);
int kernel_signal_futex_timed_restart(const struct kernel_task *task,
                                      uint64_t *address,
                                      uint32_t *operation,
                                      uint32_t *expected,
                                      uint64_t *deadline_ns,
                                      uint32_t *bitset);
enum kernel_signal_status kernel_signal_suspend(struct kernel_task *task,
                                                uint64_t mask);
enum kernel_signal_status kernel_signal_set_temporary_mask(
    struct kernel_task *task,
    uint64_t new_mask,
    uint64_t *saved_mask);
void kernel_signal_restore_temporary_mask(
    struct kernel_task *task,
    uint64_t saved_mask,
    int interrupted);

/* Records that the current user syscall must be retried after signal
 * handling; the generic form keeps the original trap arguments. */
void kernel_signal_note_syscall_restart(struct kernel_task *task);
/* Keep original trap arguments unless signal delivery builds a user handler frame. */
void kernel_signal_note_nohandler_restart(struct kernel_task *task);

/* Records a nanosleep restart: absolute REALTIME uses wall nanoseconds,
 * other wall sleeps use architecture ticks, CPU sleeps use their selected
 * CPU clock in nanoseconds. */
void kernel_signal_note_nanosleep_restart(struct kernel_task *task,
                                          int32_t clock_id, int absolute,
                                          uint64_t deadline,
                                          uint64_t remaining_address);

/* Records the first futex deadline in its original clock domain. Operation
 * flags retain REALTIME so restart cannot grant a fresh relative timeout. */
void kernel_signal_note_futex_timed_restart(struct kernel_task *task,
                                            uint64_t address,
                                            uint32_t operation,
                                            uint32_t expected,
                                            uint64_t deadline_ns,
                                            uint32_t bitset);

/* Caller keeps target storage alive (execution or a lookup/cursor borrow).
 * Sends a process-directed signal to the target's thread group. */
enum kernel_signal_status kernel_signal_send(struct kernel_task *target,
                                             uint32_t sig,
                                             kernel_pid_t sender_tid);

/* Caller checks the departing parent's credentials while transferring the
 * child. Posting uses the held TGID and the saved SI_USER payload. */
int kernel_signal_permitted_locked(struct kernel_task *, struct kernel_task *, unsigned);
void kernel_signal_parent_death(struct kernel_task *member, struct kernel_pid *group,
    uint32_t sig, kernel_pid_t sender, uint32_t uid);

/* Identity is retained by the notification owner; type is F_OWNER_TID/PID/PGRP.
 * Captured setter UID/EUID authorizes against the receiver at publication. */
void kernel_signal_sigio(struct kernel_pid *,int type,uint32_t uid,uint32_t euid,
    unsigned signum,int fd,unsigned reason);

/* Same target-storage contract; sends a thread-directed signal to one task. */
int kernel_signal_queue_info(int32_t group,int32_t pid,int thread,
    const struct kernel_signal_wait_info *);
enum kernel_signal_status kernel_signal_send_task(
    struct kernel_task *target,
    uint32_t sig,
    kernel_pid_t sender_tid);
/* Linux send_sig(SIGXFSZ, current, 0): thread directed with SI_USER metadata. */
enum kernel_signal_status kernel_signal_send_ptrace_syscall(struct kernel_task *,uint32_t);
enum kernel_signal_status kernel_signal_send_file_limit(struct kernel_task *);

enum kernel_signal_status kernel_signal_get_action(
    struct kernel_task *task,
    uint32_t sig,
    struct kernel_linux_sigaction *action);

/* Installs one disposition; KILL/STOP bits are stripped from the mask
 * and SIGKILL/SIGSTOP cannot be given a handler. The optional old action
 * is captured in the same commit as replacement and handler selection. */
enum kernel_signal_status kernel_signal_set_action(
    struct kernel_task *task,
    uint32_t sig,
    const struct kernel_linux_sigaction *action,
    struct kernel_linux_sigaction *old_action);
/* Installs a disposition locally when the running task owns its existing
 * table and there are no POSIX timers to reconsider. */
int kernel_signal_try_set_private_action(struct kernel_task *, uint32_t,
    const struct kernel_linux_sigaction *, struct kernel_linux_sigaction *);

/* Fork copies the blocked mask and a private disposition page, with no pending
 * signals. clear_sighand resets caught dispositions and clears action flags. */
enum kernel_signal_status kernel_signal_fork(
    struct kernel_task *child,
    const struct kernel_task *parent,int clear_sighand);
enum kernel_signal_status kernel_signal_share(
    struct kernel_task *child, struct kernel_task *parent);

enum kernel_signal_status kernel_signal_get_blocked(
    const struct kernel_task *task,
    uint64_t *blocked);

/* how is LINUX_SIG_BLOCK/UNBLOCK/SETMASK; KILL/STOP bits never land in
 * the resulting mask. */
enum kernel_signal_status kernel_signal_update_blocked(
    struct kernel_task *task,
    uint32_t how,
    const uint64_t *new_mask,
    uint64_t *old_mask);

enum kernel_signal_status kernel_signal_get_pending(
    const struct kernel_task *task,
    uint64_t *pending);
int kernel_signal_has_pending(const struct kernel_task *task);
int kernel_signal_termination_requested(const struct kernel_task *task);

/* A synchronous standard-signal wait is owned by the current task until
 * end; take removes one matching pending signal before normal delivery. */
enum kernel_signal_status kernel_signal_wait_begin(struct kernel_task *task,
                                                   uint64_t mask);
enum kernel_signal_status kernel_signal_wait_take(
    struct kernel_task *task, struct kernel_signal_wait_info *info);
void kernel_signal_wait_end(struct kernel_task *task);

/* execve resets installed handlers to DFL, retaining IGN and pending. */
void kernel_signal_reset_on_exec(struct kernel_task *task);
enum kernel_signal_status kernel_signal_unshare_for_exec(struct kernel_task *task);

/* Exit notification and zombie retention are separate decisions. */
int kernel_signal_wants_sigchld(const struct kernel_task *parent);
int kernel_signal_child_autoreap(const struct kernel_task *parent, uint32_t exit_signal);

/* Child state transitions wake wait4 and optionally raise SIGCHLD. */
void kernel_signal_notify_child_exit(struct kernel_task *child);
void kernel_signal_notify_child_stop(struct kernel_task *child,
                                     int continued);

/* Resolves kill(2) targets: pid > 0 selects the process, 0 the caller's
 * process group, < -1 the group -pid, and -1 every live process except
 * the caller and the init task.  Returns the number of targets found. */
int64_t kernel_signal_resolve_targets(struct kernel_task *caller,
                                       int64_t pid);

/* Sends to every target of the same resolution; returns how many were
 * delivered or marked pending. */
int64_t kernel_signal_send_targets(struct kernel_task *caller,
                                    int64_t pid,
                                    uint32_t sig,
                                    kernel_pid_t sender_tid);

/* Sends to one thread id, optionally checking its thread-group id. */
int64_t kernel_signal_send_thread(struct kernel_task *caller,
                                   kernel_pid_t tgid,
                                   kernel_pid_t tid,
                                   uint32_t sig,
                                   kernel_pid_t sender_tid);

/* Current active PID view; returns a storage borrow released with
 * kernel_task_lookup_put(). Internal root lookups use scheduler helpers. */
struct kernel_task *kernel_signal_find_user_tid(kernel_pid_t tid);
void kernel_signal_interrupt_init(void);

#endif
