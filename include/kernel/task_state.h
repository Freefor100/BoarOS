#ifndef BOAROS_KERNEL_TASK_STATE_H
#define BOAROS_KERNEL_TASK_STATE_H

/* Internal canonical task storage. Public interfaces keep kernel_task opaque;
 * code using an executing task's embedded state shares this exact layout. */
#include <arch/task.h>
#include <kernel/accounting.h>
#include <kernel/cost.h>
#include <kernel/avl.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/futex.h>
#include <kernel/mm.h>
#include <kernel/pid.h>
#include <kernel/rseq.h>
#include <kernel/sched_policy.h>
#include <kernel/sched_runqueue.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/sync.h>
#include <kernel/task.h>
#include <kernel/vfs.h>
#include <kernel/wait_internal.h>
#include <stdint.h>

struct kernel_cpu_timer_index {
    struct kernel_avl_node node;
    struct kernel_avl_node *timers[3];
    struct kernel_task *task;
    uint32_t thread, indexed;
};

struct kernel_exec_transaction;
struct kernel_memory_object;
struct kernel_sem_undo;
struct kernel_sem_request;
struct kernel_msg_request;
struct kernel_mqueue_request;
struct kernel_io_priority_context;
struct kernel_futex_pi_state;
struct kernel_futex_pi_request;
struct kernel_futex_request;
struct kernel_ptrace_state;
struct riscv_vector_state;
struct kernel_remote_memory_request;

enum kernel_thread_state {
    KERNEL_THREAD_STATE_IDLE = 0,
    KERNEL_THREAD_STATE_READY,
    KERNEL_THREAD_STATE_RUNNING,
    KERNEL_THREAD_STATE_BLOCKED,
    KERNEL_THREAD_STATE_EXITED,
    KERNEL_THREAD_STATE_ZOMBIE,
    KERNEL_THREAD_STATE_STOPPED,
    KERNEL_THREAD_STATE_GROUP_DEAD,
    KERNEL_THREAD_STATE_NEW, /* Identity published; creator still owns first enqueue. */
};

enum kernel_syscall_restart_kind {
    KERNEL_SYSCALL_RESTART_NONE = 0,
    KERNEL_SYSCALL_RESTART_GENERIC,
    KERNEL_SYSCALL_RESTART_NANOSLEEP,
    KERNEL_SYSCALL_RESTART_FUTEX_TIMED,
    KERNEL_SYSCALL_RESTART_NOINTR,
    KERNEL_SYSCALL_RESTART_NOHAND,
};

struct kernel_syscall_restart_state {
    uint32_t kind;
    uint32_t reserved;
    union {
        struct {
            uint64_t deadline;
            uint64_t remaining_address;
            int32_t clock_id;
            uint32_t absolute;
        } nanosleep;
        struct {
            uint64_t address;
            uint64_t deadline_ns;
            uint32_t operation;
            uint32_t expected;
            uint32_t bitset;
        } futex_timed;
    } value;
};

/* Signal state per task.  `signal_pending`/`signal_blocked` are bitmaps
 * with bit (sig - 1); `signal_table_address` is a lazily allocated page
 * of dispositions (0 until the first rt_sigaction).  The sender array
 * keeps the first sender of each pending standard signal. */
#define KERNEL_SIGNAL_TABLE_MAGIC UINT64_C(0x5349475441424C45)

struct kernel_signal_action {
    uint64_t handler;
    uint64_t flags;
    uint64_t mask;
#if defined(BOAROS_ARCH_AARCH64)
    uint64_t restorer;
#endif
};

struct kernel_signal_table {
    uint64_t magic;
    uint32_t references;
    struct kernel_signal_action actions[KERNEL_SIGNAL_COUNT];
    struct kernel_wait_queue signalfd_waiters;
    uint64_t identity;
};

enum kernel_user_return_work {
    KERNEL_USER_RETURN_CPU0 = 1U,
    KERNEL_USER_RETURN_SIGNAL = 2U,
    KERNEL_USER_RETURN_MEMORY_HIGH = 4U,
};

struct kernel_cgroup;
struct kernel_task {
    struct arch_thread_state arch;
    struct kernel_cpu *cpu;
    struct kernel_cgroup *cgroup; /* NULL is root; membership owns one reference. */
    uint64_t magic;
    uint64_t physical_address;
    uint64_t stack_physical_address;
    uintptr_t stack_low;
    uintptr_t stack_high;
    uint64_t clone_arg0;
    struct kernel_task *next;
    struct kernel_task *all_next;
    struct kernel_task *all_previous;
    struct kernel_task *retired_next;
    struct kernel_task *exit_previous;
    uint32_t exit_queued, reaping;
    /* Domain-protected storage borrows; they do not pin MM/files/business state.
     * Retirement 1 stops discovery, 2 finishes resources, 3 owns disposal. */
    uint32_t storage_borrows, retirement;
    struct kernel_sched_policy scheduling;
    struct kernel_sched_deadline *sched_deadline;
    struct kernel_sched_node ready_node;
#if BOAROS_MAX_CPUS > 1
    /* controlled=1为私有准备，2持已发布存储owner，直到最终页归还。 */
    uint32_t cpu_mask, controlled;
    uint64_t bound_mm_context;
#endif
#if BOAROS_USER_SMP
    /* 调度域保护phase；返回通知区分CPU0业务和执行者本地信号，不复制业务载荷。 */
    uint32_t user_service, user_return_pending;
    struct kernel_sched_node reservation_node;
    struct kernel_cpu *reservation_cpu;
    uint32_t user_slice_expired;
#endif
    unsigned accounted;
#if BOAROS_MAX_CPUS > 1
    union {
        struct kernel_sched_rt_candidate rt_candidate;
        struct {
#if BOAROS_USER_SMP
            struct kernel_fair_link fair_candidate;
#endif
            struct kernel_task *ready_wait_next, *ready_wait_previous;
            uint64_t ready_wait_deadline;
        };
    };
#endif
#if BOAROS_USER_SMP && BOAROS_COST_DIAGNOSTICS
    uint64_t service_started_ticks, service_running_ns;
#endif
    struct kernel_thread_join *join;
    struct kernel_task *parent;
    uint64_t children_epoch, group_epoch;
    struct kernel_task *first_child;
    struct kernel_task *last_child;
    struct kernel_task *previous_sibling;
    struct kernel_task *next_sibling;
#if BOAROS_USER_SMP
    _Atomic uint32_t state;
#else
    uint32_t state;
#endif
    uint32_t idle;
    kernel_pid_t tid;
    uint32_t tid_owned;
    struct kernel_pid_member identities[KERNEL_PID_ROLES];
    uint32_t publish_completion;
    uint32_t wait_status;
    uint64_t set_tid_address;
    uint64_t clear_tid_address;
    uint64_t robust_list_head;
    struct kernel_wait_record wait;
    /* Intrusive ordered index over tasks with a deadline, keyed by
     * (wait.deadline, tid); maintained with interrupts disabled. */
    struct kernel_task *deadline_left;
    struct kernel_task *deadline_right;
    int8_t deadline_height;
    uint8_t deadline_indexed;
#if BOAROS_USER_SMP
    /* Last execution CPU before a temporary service migration. */
    uint8_t service_origin;
#endif
    struct kernel_syscall_restart_state syscall_restart;
    struct kernel_socket_read_request *socket_read_request;
    struct kernel_socket_write_request *socket_write_request;
    struct kernel_epoll_wait_request *epoll_wait_request;
    struct kernel_task_io_buffer *io_buffer;
    /* Task-owned scratch page retained across sequential I/O calls. */
    struct physical_page_allocator *io_scratch_allocator;
    uint64_t io_scratch_physical_address;
    void *io_scratch_data;
#if BOAROS_MAX_CPUS == 1
    uint8_t initial_read_confidence; /* Thread-local evidence for extending an initial read. */
#endif
    struct kernel_tty_request *tty_request;
    struct kernel_tty *controlling_tty;
    struct kernel_io_context io_context;
    uint32_t accounting_mode;
    uint32_t resource_flags;
    struct kernel_task_usage usage;
    uint64_t proc_start_ticks;
    uint64_t timer_slack_ns, default_timer_slack_ns;
    char comm[16];
    struct kernel_wait_queue child_exit_queue;
    struct kernel_wait_queue vfork_done_queue;
    uint32_t vfork_child;
    uint32_t vfork_waiting;
    struct kernel_task *vfork_parent;
    struct kernel_task *vfork_wait_child;
    struct kernel_task *group_leader;
    struct kernel_task *group_next;
    struct kernel_task *group_previous;
    /* 组身份拥有定时器；活动索引在最后成员清理前摘除。 */
    struct kernel_avl_node real_timer_node;
    uint64_t real_timer_order;
    uint64_t real_timer_interval;
    uint32_t group_members;
    /* Leader only. The parent's group number in our active PID namespace. */
    kernel_pid_t visible_ppid;
    struct kernel_pid *child_creator;
    uint32_t terminate_requested;
    uint32_t proc_exiting;
    struct process_core_session *core_session; /* leader-owned, fatal exit only */
    uint32_t group_exiting;
    uint32_t group_execing;
    uint32_t fork_no_exec;
    uint32_t session_leader;
    uint32_t group_stopped;
    uint8_t oom_reaping,oom_denied;
    struct kernel_resource_limits *limits;
    uint64_t rttime_ticks, rttime_stamp;
    struct kernel_wait_queue group_wait_queue;
    uint64_t group_pending;
    uint32_t group_sender[KERNEL_SIGNAL_COUNT];
    int16_t group_signal_code[KERNEL_SIGNAL_COUNT];
    struct kernel_signal_child_info group_child_info;
    struct kernel_wait_node default_wait_node;
    struct kernel_task *stopped_previous;
    /* 等待owner替换旧单地址futex字段，保留后续信号/文件热字段位置。 */
    struct kernel_futex_request *futex_request;
    struct kernel_futex_pi_state *pi_owned;
    struct kernel_futex_pi_request *pi_request;
    uint32_t pi_base_priority, futex_exit_state;
    struct kernel_sem_request *sem_request;
    struct kernel_signal_fault signal_fault;
    uint64_t signal_pending;
    uint64_t signal_blocked;
    uint64_t signal_wait_mask;
    uint64_t signal_saved_mask;
    uint32_t signal_restore_mask;
    uint32_t memory_high_pages; /* Owned by the executing task until lock-free return. */
    uint64_t signal_table_address;
    uint32_t signal_sender[KERNEL_SIGNAL_COUNT];
    int16_t signal_code[KERNEL_SIGNAL_COUNT];
    struct kernel_signal_child_info signal_child_info;
    uint32_t stop_notified;
    uint32_t continue_notified;
    struct kernel_thread_completion completion;
    struct kernel_files files;
    struct kernel_fs_context fs;
    /* NULL means active (owned by the TID identity); an override owns a ref. */
    struct kernel_pid_registry *pid_for_children;
    struct arch_fpu_state fpu;
    struct kernel_mm mm;
    struct kernel_exec_transaction *exec_transaction;
#if !defined(BOAROS_ARCH_LOONGARCH)
    /* This pointer fits the alignment gap before the switch context on RV64. */
    struct riscv_vector_state *vector;
#endif
    struct arch_switch_context context;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_task cost;
#endif
    /* 稀用的进程CPU定时器状态置尾，保持普通信号返回路径的原有字段布局。 */
    struct { uint64_t expires, interval; } cpu_timers[2];
    struct kernel_signal_stack signal_stack;
    struct kernel_signal_pending_state signal_queue, group_queue;
    uint64_t signal_child_times[2], group_child_times[2];
    struct kernel_posix_timer_registry *posix_timers;
    struct kernel_cpu_timer_index cpu_timer_index[2];
    const struct kernel_credentials *credentials;
    const struct kernel_credentials *credentials_override;
    uint32_t no_new_privs;
    uint32_t personality;
    uint32_t seccomp_mode;
    uint32_t seccomp_exec_waiting; /* protected by the scheduler domain */
    struct kernel_seccomp_filter *seccomp_filter;
    struct kernel_exec_security *exec_security;
    struct kernel_socket_call *socket_call;
    struct kernel_sem_undo *sem_undo;
    struct kernel_msg_request *msg_request;
    struct kernel_posix_cpu_sleep *cpu_sleep;
    /* 远端资源比较/FD读取的短访问；退出先发布离开，再等待原句柄读者。
     * FD槽由各表raw保护，FS发布由VFS状态保护，其余身份由调度域保护。 */
    struct kernel_raw_lock files_access;
    uint8_t exit_signal;
#if !defined(BOAROS_ARCH_LOONGARCH)
    uint8_t vector_control;
#endif
    uint8_t signal_unkillable; /* group-owned namespace-init disposition policy */
    struct kernel_mqueue_request *mqueue_request;
    struct kernel_io_priority_context *io_priority;
    struct kernel_files_change *files_change;
    struct kernel_open_file_description *flock_file;
#if BOAROS_MAX_CPUS > 1
    /* 调度域内的唯一执行队列owner；未入队时为空，cpu保留最后执行者。 */
    struct kernel_cpu *ready_cpu;
#endif
    struct kernel_sched_runqueue *fair_queue;
    uint64_t fair_runtime_seen;
    uint64_t fair_sleep_floor; /* Queue virtual time before blocking, plus one. */
    struct kernel_namespace *uts_namespace, *ipc_namespace, *cgroup_namespace;
    struct kernel_net_namespace *net_namespace;
    struct kernel_ptrace_state *ptrace;
    struct kernel_remote_memory_request *remote_memory_request;
    struct kernel_io_uring_call *io_uring_call;
    struct kernel_seccomp_call *seccomp_call;
    uint32_t parent_death_signal;
    uint32_t child_subreaper;
    struct kernel_task *parent_death_next;
    uint32_t parent_death_notice;
    int ready_wait_nice; /* Saved bucket while linked, including during priority updates. */
#if BOAROS_MAX_CPUS == 1
    struct kernel_task *ready_wait_next, *ready_wait_previous;
    uint64_t ready_wait_deadline;
#endif
    struct kernel_fanotify_read *fanotify_read;
    uint64_t scheduled_ticks;
    struct kernel_rseq rseq;
    struct uring_socket_request *uring_sockets; /* files_access protects submitter borrows. */
} __attribute__((aligned(16)));

static inline uint64_t kernel_signal_has_user_return_work(const struct kernel_task *task)
{
    const struct kernel_task *leader = task->group_leader;
    uint64_t observed = __atomic_load_n(&task->signal_pending, __ATOMIC_RELAXED) |
        (leader ? __atomic_load_n(&leader->group_pending, __ATOMIC_RELAXED) : 0U);
    return (uint64_t)(task->syscall_restart.kind != KERNEL_SYSCALL_RESTART_NONE) |
        (uint64_t)task->signal_fault.signal |
        (uint64_t)task->terminate_requested |
        (uint64_t)task->signal_restore_mask |
        (observed & ~__atomic_load_n(&task->signal_blocked, __ATOMIC_RELAXED));
}

/* The trap still owns this stack and the task's resource handles. A shared
 * table or address space publishes work on its own record. */
static inline int kernel_task_user_return_work(struct kernel_cpu *cpu, int include_rseq)
{
    const struct kernel_task *task = cpu->current;
    if (!task) return 1;
    /* The running task owns both records. Each independent flag only
     * selects the slow path. Acquire the observed publications together
     * before acting on any of them. AArch64 has single-instruction LDAR. */
#if defined(__riscv) || defined(__loongarch__)
    enum { order = __ATOMIC_RELAXED };
#else
    enum { order = __ATOMIC_ACQUIRE };
#endif
    uint64_t work = (uint64_t)__atomic_load_n(&cpu->need_resched, order) |
        (uint64_t)(task->arch.user_mode != 1U) |
        (uintptr_t)__atomic_load_n(&task->ptrace, order) |
        (uint64_t)(include_rseq ? task->rseq.pending : 0U) | task->set_tid_address |
        (uint64_t)__atomic_load_n(&kernel_vfs_reap_pending, order);
#if BOAROS_USER_SMP
    work |= task->user_service |
        __atomic_load_n(&task->user_return_pending, order);
#else
    work |= kernel_signal_has_user_return_work(task) | task->memory_high_pages;
#endif
#if BOAROS_MAX_CPUS == 1
    work |= (uint64_t)__atomic_load_n(&kernel_files_cleanup_pending, order) |
        (uint64_t)__atomic_load_n(&kernel_mm_retired_sources_pending, order);
#else
    if (!work)
        work = kernel_files_has_cleanup_ordered(&task->files, order) ||
               kernel_mm_has_retired_sources_ordered(&task->mm, order);
#endif
    if (order == __ATOMIC_RELAXED) __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return work != 0;
}

static inline int kernel_task_user_return_has_work(struct kernel_cpu *cpu)
{ return kernel_task_user_return_work(cpu, 1); }

static inline int kernel_task_user_return_has_other_work(struct kernel_cpu *cpu)
{ return kernel_task_user_return_work(cpu, 0); }

static inline void kernel_task_account_io_return_inline(
    struct kernel_task *task, int64_t completed, unsigned directions)
{
    if (completed < 0 && !(directions & KERNEL_IO_ACCOUNT_VECTOR)) return;
    if (directions & KERNEL_IO_ACCOUNT_READ) {
        if (completed > 0)
            __atomic_store_n(&task->usage.rchar,
                __atomic_load_n(&task->usage.rchar, __ATOMIC_RELAXED) + (uint64_t)completed,
                __ATOMIC_RELAXED);
        __atomic_store_n(&task->usage.syscr,
            __atomic_load_n(&task->usage.syscr, __ATOMIC_RELAXED) + 1U, __ATOMIC_RELAXED);
    }
    if (directions & KERNEL_IO_ACCOUNT_WRITE) {
        if (completed > 0)
            __atomic_store_n(&task->usage.wchar,
                __atomic_load_n(&task->usage.wchar, __ATOMIC_RELAXED) + (uint64_t)completed,
                __ATOMIC_RELAXED);
        __atomic_store_n(&task->usage.syscw,
            __atomic_load_n(&task->usage.syscw, __ATOMIC_RELAXED) + 1U, __ATOMIC_RELAXED);
    }
}

#endif
