#include <kernel/bpf.h>
#if defined(__riscv)
#include <arch/riscv/vector.h>
#endif
#include <arch/task.h>
#include <arch/context.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mte.h>
#endif
#include <kernel/files.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/exec.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/mm.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/pid.h>
#include <kernel/scheduler.h>
#include <kernel/task.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>
#include <kernel/vma.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "../exec_internal.h"
#include "private.h"
#include <kernel/ptrace.h>
#include <kernel/credentials.h>

/* 链接器将CPU控制、调度锁和调度器前缀集中在一页，减少普通入口触达的静态页。 */
struct kernel_scheduler scheduler __attribute__((section(".bss.scheduler.state")));
static struct kernel_cpu boot_cpu __attribute__((section(".bss.scheduler.cpu")));
static struct kernel_task bootstrap_task;
static uintptr_t current_sp(void);
#if BOAROS_MAX_CPUS > 1
static struct kernel_task secondary_idles[BOAROS_MAX_CPUS - 1];
void kernel_assert_service_context(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->logical_id || (cpu->current && cpu->current->controlled)) __builtin_trap();
}

struct kernel_task *kernel_cpu_secondary_prepare(struct kernel_cpu *cpu,
    uint64_t hart, unsigned logical)
{
    if (kernel_cpu_current()->logical_id || !logical ||
        logical >= kernel_cpu_get_boot_count() || !cpu || cpu->initialized)
        __builtin_trap();
    struct kernel_task *idle = &secondary_idles[logical - 1];
    if (idle->cpu) __builtin_trap();
    kernel_cpu_initialize(cpu, hart, &idle->io_context);
    cpu->logical_id = logical;
    idle->cpu = cpu;
    return idle;
}

void kernel_cpu_secondary_attach(struct kernel_cpu *cpu, uintptr_t low, uintptr_t high)
{
    if (arch_interrupt_is_enabled() || !cpu || !cpu->logical_id ||
        cpu->logical_id >= kernel_cpu_get_boot_count() || cpu->current ||
        current_sp() < low || current_sp() >= high) __builtin_trap();
    struct kernel_task *idle = &secondary_idles[cpu->logical_id - 1];
    idle->arch.kernel_sp = high;
    arch_thread_set_mm(&idle->arch, scheduler.kernel_context);
    idle->magic = KERNEL_THREAD_MAGIC;
    idle->physical_address = idle->stack_physical_address = KERNEL_THREAD_NO_PAGE;
    idle->stack_low = low;
    idle->stack_high = high;
    idle->state = KERNEL_THREAD_STATE_IDLE;
    idle->idle = 1;
    idle->completion.kind = KERNEL_THREAD_KIND_KERNEL;
    kernel_wait_record_init(&idle->wait);
    idle->wait.on_cpu = 1;
    cpu->current = idle;
    arch_current_thread_set(idle);
    scheduler_cpu_initialize(cpu, idle, kernel_time_raw_ns());
}
#endif

#ifdef ARCH_TASK_CPU_OFFSET
_Static_assert(offsetof(struct kernel_task, cpu) == ARCH_TASK_CPU_OFFSET,
               "current CPU lookup must preserve the architecture prefix");
#endif
void kernel_cpu_boot_initialize(uint64_t hardware_id)
{
    kernel_cpu_initialize(&boot_cpu, hardware_id, &bootstrap_task.io_context);
    bootstrap_task.cpu = &boot_cpu;
#if defined(BOAROS_ARCH_AARCH64)
    arch_current_cpu_set(&boot_cpu);
#endif
    arch_current_thread_set(&bootstrap_task);
    kernel_wait_domain_init();
    kernel_futex_init();
}
void kernel_cpu_boot_rebind(void)
{
    /* RV重定位后重新取高地址；任何短锁都不能跨地址切换持有。 */
    if (boot_cpu.raw_locks || boot_cpu.preempt_depth || boot_cpu.current) __builtin_trap();
    boot_cpu.bootstrap_io = &bootstrap_task.io_context;
    bootstrap_task.cpu = &boot_cpu;
    arch_current_thread_set(&bootstrap_task);
}
static int identity_heap_address(const void *pointer, uint64_t *address)
{
    return arch_direct_map_va_to_pa((uint64_t)(uintptr_t)pointer, 1U, address)
        == ARCH_DIRECT_MAP_STATUS_OK;
}



_Static_assert(sizeof(struct kernel_task) <= BOAROS_PAGE_SIZE,
               "kernel thread metadata exceeds its owned page");
_Static_assert(KERNEL_STACK_ORDER <= PHYSICAL_PAGE_MAX_ORDER &&
                   BOAROS_PAGE_SHIFT + KERNEL_STACK_ORDER < 64U,
               "kernel stack order must fit the physical allocator");
_Static_assert(KERNEL_STACK_BYTES == (BOAROS_PAGE_SIZE << KERNEL_STACK_ORDER),
               "kernel stack size must match its contiguous-page owner");
_Static_assert(KERNEL_STACK_BYTES >= KERNEL_STACK_GUARD_BYTES +
                   ARCH_TRAP_FRAME_SIZE + KERNEL_STACK_MINIMUM_RESERVE,
               "kernel stack needs room for a trap frame and reserve");
_Static_assert(offsetof(struct kernel_task, arch) == 0U,
               "architecture state must prefix the scheduler task");

static uintptr_t current_sp(void)
{
    return arch_current_stack();
}

static enum kernel_scheduler_status validate_queue_shape(
    const struct kernel_task *head,
    const struct kernel_task *tail)
{
    COST_ADD(QUEUE_SHAPE_CHECKS, 1);
    if ((head == 0) != (tail == 0)) {
        return KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT;
    }
    if (tail != 0 && tail->next != 0) {
        return KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

static enum kernel_scheduler_status validate_thread(
    const struct kernel_task *thread,
    enum kernel_thread_state expected_state)
{
    COST_ADD(QUEUE_THREAD_CHECKS, 1);
    uintptr_t base;
    uintptr_t expected_low;
    const uint64_t *canary;
    int resources_absent;

    if (thread == 0 || thread->magic != KERNEL_THREAD_MAGIC ||
        thread->state != (uint32_t)expected_state) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
    if (thread->idle != 0U) {
        if (thread != kernel_cpu_current()->idle ||
            expected_state != KERNEL_THREAD_STATE_IDLE ||
            thread->physical_address != KERNEL_THREAD_NO_PAGE ||
            thread->stack_low >= thread->stack_high ||
            thread->arch.kernel_sp != thread->stack_high ||
            thread->arch.user_sp != 0U ||
            thread->arch.user_mode != 0U ||
            arch_thread_mm(&thread->arch) != scheduler.kernel_context ||
            thread->completion.kind != KERNEL_THREAD_KIND_KERNEL ||
            thread->completion.tid != 0 ||
            thread->completion.tgid != 0 ||
            thread->tid != 0 || thread->tid_owned != 0U ||
            thread->group_leader != 0 || thread->group_members != 0U ||
            thread->files.state != KERNEL_FILES_EMPTY ||
            thread->fs.state != KERNEL_FS_CONTEXT_EMPTY ||
            thread->mm.state != KERNEL_MM_EMPTY ||
            thread->exec_transaction != 0) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        return KERNEL_SCHEDULER_STATUS_OK;
    }

    base = (uintptr_t)thread;
    if ((base & BOAROS_PAGE_MASK) != 0U ||
        base > UINTPTR_MAX - BOAROS_PAGE_SIZE ||
        (thread->physical_address & BOAROS_PAGE_MASK) != 0U) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
    expected_low = thread->stack_high - KERNEL_STACK_BYTES +
                   KERNEL_STACK_GUARD_BYTES;
    if (thread->stack_low != expected_low ||
        thread->stack_physical_address == KERNEL_THREAD_NO_PAGE ||
        (thread->stack_physical_address & (KERNEL_STACK_BYTES - 1U)) != 0U ||
        thread->stack_physical_address == thread->physical_address ||
        thread->stack_high < KERNEL_STACK_BYTES ||
        (thread->stack_high & BOAROS_PAGE_MASK) != 0U ||
        thread->context.tp != base ||
        thread->arch.kernel_sp != thread->stack_high ||
        thread->context.sp < thread->stack_low ||
        thread->context.sp > thread->stack_high ||
        (thread->context.sp & (uintptr_t)15U) != 0U) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }

    if (thread->arch.user_mode == 0U) {
        int bound_mm = 0;
#if BOAROS_MAX_CPUS > 1
        bound_mm = thread->bound_mm_context != 0;
        if (bound_mm && (!thread->controlled || thread->mm.state != KERNEL_MM_LIVE ||
            arch_thread_mm(&thread->arch) != thread->bound_mm_context))
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
#endif
        if (thread->arch.user_sp != 0U ||
            (!bound_mm && arch_thread_mm(&thread->arch) != scheduler.kernel_context) ||
            thread->completion.kind != KERNEL_THREAD_KIND_KERNEL ||
            thread->completion.tid != 0 ||
            thread->completion.tgid != 0 ||
            thread->tid != 0 || thread->tid_owned != 0U ||
            thread->group_leader != 0 || thread->group_members != 0U ||
            (thread->files.state != KERNEL_FILES_EMPTY &&
             !(bound_mm && thread->files.state == KERNEL_FILES_LIVE)) ||
            thread->fs.state != KERNEL_FS_CONTEXT_EMPTY ||
            (!bound_mm && thread->mm.state != KERNEL_MM_EMPTY) ||
            thread->exec_transaction != 0) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
    } else {
#if BOAROS_USER_SMP
        /* 远端只核对已发布的存储及稳定根；业务资源/组状态由CPU0校验。
         * execution owner阻止exec/退出在此任务仍运行时替换其MM/栈。 */
        if (kernel_cpu_current()->logical_id) {
            if (thread->arch.user_mode != 1 || thread->mm.state != KERNEL_MM_LIVE ||
                thread->completion.kind != KERNEL_THREAD_KIND_USER ||
                thread->mm.allocator != scheduler.allocator) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
            canary = (const uint64_t *)(thread->stack_low - sizeof(*canary));
            return *canary == KERNEL_STACK_CANARY ? KERNEL_SCHEDULER_STATUS_OK :
                KERNEL_SCHEDULER_STATUS_STACK_CORRUPT;
        }
#endif
        resources_absent =
            thread->files.state == KERNEL_FILES_EMPTY &&
            thread->fs.state == KERNEL_FS_CONTEXT_EMPTY;
        if (thread->arch.user_mode != 1U ||
            thread->completion.kind != KERNEL_THREAD_KIND_USER ||
            thread->tid_owned > 1U ||
            (thread->mm.state != KERNEL_MM_LIVE &&
             (expected_state != KERNEL_THREAD_STATE_EXITED ||
              (thread->mm.state !=
                   KERNEL_MM_CLEANUP &&
               thread->mm.state !=
                   KERNEL_MM_RELEASED)))) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        if ((thread->files.state == KERNEL_FILES_EMPTY) !=
            (thread->fs.state == KERNEL_FS_CONTEXT_EMPTY)) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        if (!resources_absent) {
            if (expected_state != KERNEL_THREAD_STATE_EXITED) {
                if (thread->files.state != KERNEL_FILES_LIVE ||
                    thread->files.heap == 0 ||
                    thread->files.record == 0 ||
                    thread->fs.state != KERNEL_FS_CONTEXT_LIVE ||
                    thread->fs.heap == 0 || thread->fs.record == 0 ||
                    thread->files.heap != thread->fs.heap) {
                    return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
                }
            } else {
                if ((thread->files.state != KERNEL_FILES_LIVE &&
                     thread->files.state != KERNEL_FILES_CLEANUP &&
                     thread->files.state != KERNEL_FILES_RELEASED) ||
                    (thread->fs.state != KERNEL_FS_CONTEXT_LIVE &&
                     thread->fs.state != KERNEL_FS_CONTEXT_CLEANUP &&
                     thread->fs.state != KERNEL_FS_CONTEXT_RELEASED)) {
                    return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
                }
                if ((thread->files.state != KERNEL_FILES_RELEASED &&
                     (thread->fs.state != KERNEL_FS_CONTEXT_LIVE ||
                      thread->mm.state != KERNEL_MM_LIVE)) ||
                    (thread->fs.state != KERNEL_FS_CONTEXT_RELEASED &&
                     thread->mm.state != KERNEL_MM_LIVE)) {
                    return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
                }
            }
        }
        if (!kernel_exec_transaction_valid(thread->exec_transaction,
                                           resources_absent
                                               ? 0
                                               : thread->files.heap)) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        if (resources_absent && thread->exec_transaction != 0) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        if (thread->tid_owned != 0U) {
            if (thread->tid <= 0 ||
                thread->tid != process_identity_number(thread, KERNEL_PID_TID) ||
                thread->group_leader == 0 ||
                thread->group_leader->group_leader != thread->group_leader ||
                thread->group_leader->group_members == 0U) {
                return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
            }
        } else if (expected_state != KERNEL_THREAD_STATE_EXITED ||
                   thread->tid != 0 || thread->group_leader != 0 ||
                   thread->group_members != 0U) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        if (thread->mm.state == KERNEL_MM_LIVE) {
            if (!thread->mm.record || thread->mm.allocator != scheduler.allocator) {
                return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
            }
        } else if (thread->mm.state ==
                   KERNEL_MM_CLEANUP) {
            if (!thread->mm.record || thread->mm.allocator != scheduler.allocator ||
                (thread->mm.record_page_address &
                 BOAROS_PAGE_MASK) != 0U) {
                return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
            }
        } else if (thread->mm.allocator != 0 ||
                   thread->mm.record_page_address != 0U || thread->mm.record != 0) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
    }

    canary = (const uint64_t *)(thread->stack_low - sizeof(*canary));
    if (*canary != KERNEL_STACK_CANARY) {
        return KERNEL_SCHEDULER_STATUS_STACK_CORRUPT;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status validate_current_on_cpu(struct kernel_cpu *cpu)
{
    /* IRQ关闭期间固定CPU/current借用；不跨可睡眠服务或架构切换。 */
    struct kernel_task *current = cpu->current;
    enum kernel_thread_state expected_state;
    enum kernel_scheduler_status status;
    uintptr_t stack_pointer;

    if (current == 0 ||
        arch_current_thread_get() != current) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
    expected_state = current->idle != 0U
                         ? KERNEL_THREAD_STATE_IDLE
                         : KERNEL_THREAD_STATE_RUNNING;
    status = validate_thread(current, expected_state);
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        return status;
    }

    stack_pointer = current_sp();
    if (stack_pointer < current->stack_low ||
        stack_pointer >= current->stack_high) {
        return KERNEL_SCHEDULER_STATUS_STACK_CORRUPT;
    }
    uint64_t actual=arch_mmu_current_context();
    if (actual != arch_thread_mm(&current->arch) &&
        !(current->mm.state!=KERNEL_MM_LIVE && !cpu->active_mm_record &&
          cpu->borrowed_mm_allocator && actual==cpu->borrowed_mm_context)) {
        return KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status validate_current(void)
{
    return validate_current_on_cpu(kernel_cpu_current());
}

enum kernel_scheduler_status activate_thread_address_space(
    const struct kernel_task *thread)
{
    if (thread == 0) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
    if (kernel_mm_activate_for_task(thread->mm.state == KERNEL_MM_LIVE ? &thread->mm : 0,
        scheduler.kernel_context) != KERNEL_MM_STATUS_OK) {
        return KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

static enum kernel_scheduler_status validate_ready_queue(
    struct kernel_sched_runqueue *queue
#if BOAROS_MAX_CPUS > 1
    ,struct kernel_cpu *owner
#endif
    )
{
    if (!!queue->rt_first!=!!queue->rt_last ||
        (queue->rt_first && queue->rt_first->previous) || (queue->rt_last && queue->rt_last->next))
        return KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT;
    struct kernel_sched_node *ends[2]={kernel_sched_pick(queue,1),kernel_sched_last(queue)};
    if (!ends[0] && queue->dl_throttled) {
        ends[0]=(void *)kernel_avl_first(queue->dl_throttled);
        ends[1]=(void *)kernel_avl_last(queue->dl_throttled);
    }
    if(!!ends[0]!=!!queue->count || !!ends[1]!=!!queue->count)
        return KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT;
    for (unsigned i=0; i<2 && ends[i]; i++) {
        struct kernel_sched_node *node=ends[i];
        struct kernel_task *task=node->owner;
        if (!task || node!=&task->ready_node || !node->queued || task->wait.on_cpu ||
            (node->priority!=(unsigned)task->scheduling.priority &&
             !(task->sched_deadline && node->priority==KERNEL_SCHED_DL_THROTTLED))
#if BOAROS_MAX_CPUS > 1
            || task->ready_cpu!=owner
#endif
            ) return KERNEL_SCHEDULER_STATUS_QUEUE_CORRUPT;
        enum kernel_scheduler_status status=validate_thread(task,KERNEL_THREAD_STATE_READY);
        if (status!=KERNEL_SCHEDULER_STATUS_OK) return status;
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status validate_queues_locked(void)
    __attribute__((noinline, noclone));

enum kernel_scheduler_status validate_queues_locked(void)
{
#if BOAROS_USER_SMP
    if (!kernel_raw_lock_owned(&kernel_wait_domain)) __builtin_trap();
    KERNEL_RUN_SET(runs);
#else
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (!cpu->raw_locks || cpu->raw_locks->lock != &kernel_wait_domain) __builtin_trap();
#endif
    COST_ADD(QUEUE_VALIDATIONS, 1);
    enum kernel_scheduler_status status;


#if BOAROS_MAX_CPUS > 1
    for (struct kernel_cpu *owner=scheduler.cpus;owner;owner=owner->scheduler_next) {
        status=validate_ready_queue(&owner->runqueue,owner);
        if (status!=KERNEL_SCHEDULER_STATUS_OK) return status;
#if BOAROS_USER_SMP
        if (!owner->logical_id) {
            status=validate_ready_queue(&scheduler.rt_services,owner);
            if (status!=KERNEL_SCHEDULER_STATUS_OK) return status;
        }
#endif
    }
#else
    status=validate_ready_queue(&scheduler.runqueue);
    if (status!=KERNEL_SCHEDULER_STATUS_OK) return status;
#endif
    status=validate_queue_shape(scheduler.exited_head,scheduler.exited_tail);
    if (status!=KERNEL_SCHEDULER_STATUS_OK) return status;
    if (scheduler.exited_head != 0) {
        if (scheduler.exited_head->magic != KERNEL_THREAD_MAGIC ||
            scheduler.exited_tail->magic != KERNEL_THREAD_MAGIC ||
            scheduler.exited_head->state != KERNEL_THREAD_STATE_EXITED ||
            scheduler.exited_tail->state != KERNEL_THREAD_STATE_EXITED ||
            scheduler.exited_head->idle != 0U ||
            scheduler.exited_tail->idle != 0U ||
            (scheduler.exited_head->physical_address &
             BOAROS_PAGE_MASK) != 0U ||
            (scheduler.exited_tail->physical_address &
             BOAROS_PAGE_MASK) != 0U ||
            scheduler.exited_head->publish_completion > 1U ||
            scheduler.exited_tail->publish_completion > 1U) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
    }
    status = validate_queue_shape(scheduler.stopped_head,
                                  scheduler.stopped_tail);
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        return status;
    }
    if (scheduler.stopped_head != 0) {
        if (scheduler.stopped_head->magic != KERNEL_THREAD_MAGIC ||
            scheduler.stopped_tail->magic != KERNEL_THREAD_MAGIC ||
            scheduler.stopped_head->state !=
                KERNEL_THREAD_STATE_STOPPED ||
            scheduler.stopped_tail->state !=
                KERNEL_THREAD_STATE_STOPPED ||
            scheduler.stopped_head->idle != 0U ||
            scheduler.stopped_tail->idle != 0U) {
            return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status validate_queues(void)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    return validate_queues_locked();
}

#if BOAROS_USER_SMP
static uintptr_t prepare_stack_handoff(const struct kernel_cpu *cpu);
static void finish_stack_handoff_locked(struct kernel_task *task, uintptr_t dirty);
#endif
static __attribute__((noinline)) void finish_switch_shared(struct kernel_cpu *cpu)
{
    struct kernel_wait_cursor joined;
    struct kernel_ptrace_notice traced;
    int notify = 0,trace_notify=0;
#if BOAROS_MAX_CPUS > 1
    int remote_cleanup = 0;
#endif
#if BOAROS_USER_SMP
    /* Already executing on the successor's stack. The old on_cpu owner
     * excludes the reaper throughout the fill scan, outside both locks. */
    uintptr_t dirty = prepare_stack_handoff(cpu);
#endif
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        struct kernel_task *previous = cpu->switch_previous;
#if BOAROS_USER_SMP
        struct kernel_run_set runs __attribute__((cleanup(kernel_run_set_release)))={0};
        struct kernel_raw_guard local __attribute__((cleanup(kernel_raw_scope_release)))={0};
        /* A finished task cannot be placed on another runqueue. Keep the
         * lifetime lock through on_cpu publication and the reaper test. */
        if (previous->state==KERNEL_THREAD_STATE_EXITED && !previous->wait.ready_pending)
            kernel_raw_lock_acquire(kernel_run_lock(cpu),&local);
        else kernel_run_set_acquire(&runs);
#endif
        if (previous == cpu->current || !cpu->current->wait.on_cpu) __builtin_trap();
        scheduler_cpu_time_switch_finish(cpu);
        cpu->switch_previous = 0;
        kernel_wait_switch_finish_locked(previous);
#if BOAROS_MAX_CPUS > 1
        /* A remote reaper can run before the old CPU switches stacks.
         * Notify only after on_cpu has cleared, under the same protection
         * as the reaper's final readiness check. */
        if (previous->state == KERNEL_THREAD_STATE_EXITED && scheduler.cleanup_task &&
            scheduler.cleanup_task->cpu_mask != (1U << cpu->logical_id))
            remote_cleanup = kernel_wait_queue_registrations(&scheduler.cleanup_queue) != 0;
#endif
        trace_notify=kernel_ptrace_switch_finish_locked(previous,&traced);
        if (previous->state == KERNEL_THREAD_STATE_EXITED && previous->join)
            notify = kernel_wait_cursor_prepare(&previous->join->waiters, &joined);
#if BOAROS_USER_SMP
        if (dirty) finish_stack_handoff_locked(previous, dirty);
#endif
    }
    if (notify) kernel_wait_cursor_wake(&joined, 1);
    if (trace_notify) kernel_ptrace_switch_notify(&traced);
#if BOAROS_MAX_CPUS > 1
    if (remote_cleanup) kernel_scheduler_notify_cleanup();
#endif
}

void kernel_scheduler_switch_finish(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (!cpu->switch_previous) return;
#if BOAROS_USER_SMP
    if (__atomic_load_n(&cpu->switch_previous->state,__ATOMIC_RELAXED)!=KERNEL_THREAD_STATE_EXITED) {
        KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
        if (scheduler_finish_local_locked(cpu)) return;
    }
#endif
    finish_switch_shared(cpu);
}

enum kernel_scheduler_status scheduler_switch_current_away(struct kernel_task *previous)
{
    kernel_assert_can_block();
#if BOAROS_MAX_CPUS > 1
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    return scheduler_switch_current_away_locked(previous, &guard);
#else
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct kernel_task *next;
    uint64_t deadline;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        scheduler_account_runtime_locked();
        next = scheduler_select_next_locked(cpu, previous, 1);
        deadline = scheduler_deadline_locked(cpu);
    }
    if (!next) return KERNEL_SCHEDULER_STATUS_OK;
    scheduler_arm_timer(deadline);
    return scheduler_switch_claimed(previous, next);
#endif
}

#if BOAROS_MAX_CPUS > 1
enum kernel_scheduler_status scheduler_switch_current_away_locked(
    struct kernel_task *previous, struct kernel_raw_guard *guard)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (!guard || cpu->raw_locks != guard || guard->lock != &kernel_wait_domain)
        __builtin_trap();
#if BOAROS_USER_SMP
    if (!previous->scheduling.priority && !previous->user_service &&
        (previous->state==KERNEL_THREAD_STATE_BLOCKED || previous->state==KERNEL_THREAD_STATE_READY)) {
        struct kernel_task *next;
        uint64_t deadline;
        kernel_raw_lock_release(guard);
        if (scheduler_select_local(1,0,0,&next,&deadline)) {
            scheduler_arm_timer(deadline);
            return next?scheduler_switch_claimed(previous,next):KERNEL_SCHEDULER_STATUS_OK;
        }
        kernel_raw_lock_acquire(&kernel_wait_domain,guard);
    }
#endif
    KERNEL_RUN_SET(runs);
    scheduler_account_runtime_locked();
    struct kernel_task *next = scheduler_select_next_locked(cpu, previous, 1);
    uint64_t deadline = scheduler_deadline_locked(cpu);
    /* 先完成执行权选择，再放锁；实际timer操作和切栈均在保护外。 */
#if BOAROS_USER_SMP
    kernel_run_set_release(&runs);
#endif
    kernel_raw_lock_release(guard);
    if (!next) return KERNEL_SCHEDULER_STATUS_OK;
    scheduler_arm_timer(deadline);
    return scheduler_switch_claimed(previous, next);
}
#endif

enum kernel_scheduler_status scheduler_switch_claimed(
    struct kernel_task *previous, struct kernel_task *next)
{
    kernel_assert_can_block();
    struct kernel_cpu *cpu=kernel_cpu_current();
    if(__builtin_expect(cpu->bpf_trace_pending,0))kernel_bpf_trace_drain(cpu);
    if(__builtin_expect(kernel_bpf_event_active(KERNEL_TRACE_SCHED_SWITCH),0))
        kernel_bpf_sched_switch(previous,next);
    enum kernel_scheduler_status status = activate_thread_address_space(next);
    if (status != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_switch(&previous->cost, &next->cost);
#endif
    arch_fpu_switch(&previous->fpu, &next->fpu);
#if defined(__riscv)
    riscv_vector_switch(previous,next);
#elif defined(BOAROS_ARCH_AARCH64)
    aarch64_gcs_switch(previous, next);
    aarch64_pauth_switch(&next->arch.pauth);
    if (aarch64_mte_storage_active()) aarch64_mte_install_user_control(next->arch.tagged_addr_ctrl);
#endif
    /* 新栈完成handoff；raw已释放，IRQ仍关闭，旧任务尚不能再次运行/回收。 */
    scheduler_cpu_time_switch_begin(previous, next);
    arch_context_switch(&previous->context, &next->context);
    kernel_scheduler_switch_finish();
    return KERNEL_SCHEDULER_STATUS_OK;
}

void clear_page(void *pointer)
{
    arch_zero_owned_memory(pointer, BOAROS_PAGE_SIZE);
}

enum kernel_scheduler_status release_after_create_failure(
    uint64_t physical_address,
    enum kernel_scheduler_status original_status)
{
    (void)physical_page_release(scheduler.allocator, physical_address);
    return original_status;
}

/*
 * 内核栈窗口槽位：未映射 guard 页后接 KERNEL_STACK_BYTES。窗口骨架在
 * 页表构建期预留，只有生产内核激活它；无页表的 fixture 回退直接映射。
 */
_Static_assert(KERNEL_STACK_BYTES + BOAROS_PAGE_SIZE ==
                   ARCH_KERNEL_STACK_SLOT_SIZE,
               "kernel stack window slot is one guard page plus the stack");
#define KERNEL_STACK_SLOT_COUNT \
    ((uint32_t)(ARCH_KERNEL_STACK_WINDOW_SIZE / ARCH_KERNEL_STACK_SLOT_SIZE))
#define KERNEL_STACK_SLOT_WORDS ((KERNEL_STACK_SLOT_COUNT + 63U) / 64U)
#define KERNEL_STACK_ALIAS_PAGES (BOAROS_PAGE_SIZE / sizeof(uint64_t))
#define KERNEL_STACK_SLOT_PAGES (KERNEL_STACK_PAGES + 1U)
#define KERNEL_STACK_SLOT_INVERSE (KERNEL_STACK_PAGES == 4 ? \
    (2 * KERNEL_STACK_ALIAS_PAGES + 1) / 5 : (KERNEL_STACK_ALIAS_PAGES + 1) / 3)
_Static_assert(KERNEL_STACK_ALIAS_PAGES > 1 &&
                   KERNEL_STACK_SLOT_INVERSE * KERNEL_STACK_SLOT_PAGES % KERNEL_STACK_ALIAS_PAGES == 1 &&
                   (ARCH_KERNEL_STACK_WINDOW_BASE / BOAROS_PAGE_SIZE) % KERNEL_STACK_ALIAS_PAGES == 0,
               "stack aliases require an aligned window and invertible slot stride");
static uint64_t kernel_stack_slot_bitmap[KERNEL_STACK_SLOT_WORDS];
static struct kernel_raw_lock kernel_stack_slot_lock = {
    .rank = KERNEL_RAW_RANK_MM, .initialized = KERNEL_RAW_INITIALIZED,
};

/* A parked stack owns both its mapped slot and its physical allocation.
 * Keep the handoff record in the dead stack, outside every task descriptor. */
struct cached_kernel_stack {
    uint64_t physical;
    uintptr_t dirty_start;
};
static struct cached_kernel_stack *kernel_stack_cache[BOAROS_MAX_CPUS];

static inline unsigned stack_cache_cpu(const struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return cpu->logical_id;
#else
    (void)cpu;
    return 0;
#endif
}

static int kernel_stack_slot_acquire(uint64_t stack_address, uint64_t *window_address)
{
    KERNEL_RAW_SCOPE(guard, &kernel_stack_slot_lock);
    /* 线性槽号曾让热栈与ext4对象反复争用QEMU soft-TLB同一槽；
     * 按物理栈页号及槽距的模逆元分散别名，无同色空槽仍用全容量。 */
    uint32_t selected = (uint32_t)(((stack_address / BOAROS_PAGE_SIZE - 1) *
        KERNEL_STACK_SLOT_INVERSE) & (KERNEL_STACK_ALIAS_PAGES - 1));
    for (; selected < KERNEL_STACK_SLOT_COUNT; selected += KERNEL_STACK_ALIAS_PAGES) {
        if (!(kernel_stack_slot_bitmap[selected / 64U] & (UINT64_C(1) << (selected % 64U))))
            goto found;
    }
    for (uint32_t word = 0U; word < KERNEL_STACK_SLOT_WORDS; word++) {
        uint64_t free_bits = ~kernel_stack_slot_bitmap[word];
        uint32_t bit = 0U;

        if (free_bits == 0U) continue;
        while ((free_bits & (UINT64_C(1) << bit)) == 0U) bit++;
        selected = word * 64U + bit;
        if (selected >= KERNEL_STACK_SLOT_COUNT) return -1;
        goto found;
    }
    return -1;
found:
    kernel_stack_slot_bitmap[selected / 64U] |= UINT64_C(1) << (selected % 64U);
    *window_address = ARCH_KERNEL_STACK_WINDOW_BASE + (uint64_t)selected * ARCH_KERNEL_STACK_SLOT_SIZE;
    return 0;
}

static void kernel_stack_slot_release(uint64_t window_address)
{
    KERNEL_RAW_SCOPE(guard, &kernel_stack_slot_lock);
    uint32_t index = (uint32_t)((window_address -
                                 ARCH_KERNEL_STACK_WINDOW_BASE) /
                                ARCH_KERNEL_STACK_SLOT_SIZE);
    uint64_t mask = UINT64_C(1) << (index % 64U);
    if (!(kernel_stack_slot_bitmap[index / 64U] & mask)) __builtin_trap();
    kernel_stack_slot_bitmap[index / 64U] &= ~mask;
}

static void kernel_stack_slots_reset(void)
{
    for (uint32_t word = 0U; word < KERNEL_STACK_SLOT_WORDS; word++)
        kernel_stack_slot_bitmap[word] = 0U;
}

static struct cached_kernel_stack *take_cached_stack(unsigned cpu)
{
    if (!__atomic_load_n(&kernel_stack_cache[cpu], __ATOMIC_RELAXED)) return NULL;
    return __atomic_exchange_n(&kernel_stack_cache[cpu], NULL, __ATOMIC_ACQUIRE);
}

/* Stack mappings are shared by all CPUs. A new thread can exit on a
 * different CPU from its creator; the exchange transfers sole ownership
 * of the mapping, as it does when reclaim races a local allocation. */
static struct cached_kernel_stack *reuse_mapped_stack(unsigned cpu)
{
    struct cached_kernel_stack *stack = take_cached_stack(cpu);
#if BOAROS_USER_SMP
    for (unsigned i = 1; !stack && i < BOAROS_MAX_CPUS; ++i)
        stack = take_cached_stack((cpu + i) % BOAROS_MAX_CPUS);
#endif
    return stack;
}

static void release_mapped_stack(uintptr_t top, uint64_t physical)
{
    uint64_t base = top - KERNEL_STACK_BYTES;
#if !defined(BOAROS_ARCH_LOONGARCH)
    if (arch_mmu_kernel_window_unmap_pages(scheduler.allocator, base,
            KERNEL_STACK_PAGES) != ARCH_MMU_STATUS_OK) __builtin_trap();
#else
    if (arch_mmu_kernel_window_unmap(scheduler.allocator, base) != ARCH_MMU_STATUS_OK ||
        arch_mmu_kernel_window_unmap(scheduler.allocator, base + BOAROS_PAGE_SIZE) !=
            ARCH_MMU_STATUS_OK) __builtin_trap();
#endif
    kernel_stack_slot_release(base - BOAROS_PAGE_SIZE);
    (void)physical_page_release_order(scheduler.allocator, physical, KERNEL_STACK_ORDER);
}

unsigned kernel_stack_cache_reclaim(struct physical_page_allocator *allocator)
{
    if (allocator != scheduler.allocator) return 0;
    unsigned released = 0;
    for (unsigned cpu = 0; cpu < BOAROS_MAX_CPUS; cpu++) {
        struct cached_kernel_stack *stack = take_cached_stack(cpu);
        if (!stack) continue;
        release_mapped_stack((uintptr_t)(stack + 1), stack->physical);
        released += KERNEL_STACK_PAGES;
    }
    return released;
}

/* Allocate the metadata and execution stack before publishing any owner. */
enum kernel_scheduler_status allocate_task_pages(struct kernel_task **task)
{
    struct kernel_task *thread;
    uint64_t metadata_address;
    uint64_t stack_address;
    void *metadata;
    void *stack;
    enum physical_page_status status;

    status = physical_page_allocate(scheduler.allocator, &metadata_address);
    if (status != PHYSICAL_PAGE_STATUS_OK)
        return status == PHYSICAL_PAGE_STATUS_EMPTY
                   ? KERNEL_SCHEDULER_STATUS_NO_MEMORY
                   : KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    status = physical_page_map_owned(scheduler.allocator, metadata_address,
                                     &metadata);
    if (status != PHYSICAL_PAGE_STATUS_OK)
        return release_after_create_failure(metadata_address,
                                             KERNEL_SCHEDULER_STATUS_PAGE_ACCESS);
    arch_zero_owned_memory(metadata, sizeof(*thread));
    thread = metadata;
    thread->cpu = kernel_cpu_current();
    kernel_wait_record_init(&thread->wait);
    kernel_raw_lock_init(&thread->files_access, KERNEL_RAW_RANK_TASK_FILES);
    kernel_wait_node_init(&thread->default_wait_node, thread);
    thread->physical_address = metadata_address;
    thread->stack_physical_address = KERNEL_THREAD_NO_PAGE;
    struct cached_kernel_stack *cached = reuse_mapped_stack(stack_cache_cpu(thread->cpu));
    if (cached) {
        uintptr_t top = (uintptr_t)(cached + 1);
        uintptr_t dirty = cached->dirty_start;
        thread->stack_physical_address = cached->physical;
        thread->stack_low = top - KERNEL_STACK_BYTES + KERNEL_STACK_GUARD_BYTES;
        thread->stack_high = top;
        thread->arch.kernel_sp = top;
        if (dirty > (uintptr_t)cached)
            memset(cached, KERNEL_STACK_FILL, dirty - (uintptr_t)cached);
        arch_zero_owned_memory((void *)dirty, top - dirty);
        *task = thread;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    status = physical_page_allocate_order(scheduler.allocator,
                                          KERNEL_STACK_ORDER, &stack_address);
    if (status != PHYSICAL_PAGE_STATUS_OK)
        return release_after_create_failure(metadata_address,
            status == PHYSICAL_PAGE_STATUS_EMPTY
                ? KERNEL_SCHEDULER_STATUS_NO_MEMORY
                : KERNEL_SCHEDULER_STATUS_INVALID_STATE);
    status = physical_page_map_owned(scheduler.allocator, stack_address, &stack);
    if (status != PHYSICAL_PAGE_STATUS_OK) {
        (void)physical_page_release_order(scheduler.allocator, stack_address,
                                          KERNEL_STACK_ORDER);
        return release_after_create_failure(metadata_address,
                                             KERNEL_SCHEDULER_STATUS_PAGE_ACCESS);
    }
    memset(stack, KERNEL_STACK_FILL, KERNEL_STACK_BYTES);
    thread->stack_physical_address = stack_address;
    if (!arch_mmu_kernel_window_active()) {
        thread->stack_low = (uintptr_t)stack + KERNEL_STACK_GUARD_BYTES;
        thread->stack_high = (uintptr_t)stack + KERNEL_STACK_BYTES;
    }
    *task = thread;
    return KERNEL_SCHEDULER_STATUS_OK;
}

/* The task is private until its mapped stack and saved context both exist. */
enum kernel_scheduler_status map_task_stack(struct kernel_task *thread)
{
    if (thread->arch.kernel_sp) return KERNEL_SCHEDULER_STATUS_OK;
    uint64_t stack_address = thread->stack_physical_address;
    if (arch_mmu_kernel_window_active()) {
        uint64_t window;
        uint64_t stack_va;
        enum arch_mmu_status map_status;

        if (kernel_stack_slot_acquire(stack_address, &window) != 0)
            return KERNEL_SCHEDULER_STATUS_NO_MEMORY;
        stack_va = window + BOAROS_PAGE_SIZE;
#if !defined(BOAROS_ARCH_LOONGARCH)
        map_status = arch_mmu_kernel_window_map_pages(scheduler.allocator, stack_va,
                                                      stack_address, KERNEL_STACK_PAGES);
#else
        map_status = arch_mmu_kernel_window_map(scheduler.allocator,
                                                  stack_va, stack_address);
        if (map_status == ARCH_MMU_STATUS_OK) {
            map_status = arch_mmu_kernel_window_map(
                scheduler.allocator, stack_va + BOAROS_PAGE_SIZE,
                stack_address + BOAROS_PAGE_SIZE);
        }
#endif
        if (map_status != ARCH_MMU_STATUS_OK) {
#if defined(BOAROS_ARCH_LOONGARCH)
            (void)arch_mmu_kernel_window_unmap(scheduler.allocator,
                                                 stack_va);
            (void)arch_mmu_kernel_window_unmap(
                scheduler.allocator, stack_va + BOAROS_PAGE_SIZE);
#endif
            kernel_stack_slot_release(window);
            return map_status == ARCH_MMU_STATUS_NO_MEMORY
                ? KERNEL_SCHEDULER_STATUS_NO_MEMORY : KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        }
        thread->stack_low = (uintptr_t)(stack_va + KERNEL_STACK_GUARD_BYTES);
        thread->stack_high = (uintptr_t)(stack_va + KERNEL_STACK_BYTES);
    }
    thread->arch.kernel_sp = thread->stack_high;
    *(uint64_t *)(thread->stack_low - sizeof(uint64_t)) = KERNEL_STACK_CANARY;
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status allocate_task_storage(struct kernel_task **task)
{
    struct kernel_task *thread;
    enum kernel_scheduler_status status = allocate_task_pages(&thread);
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    status = map_task_stack(thread);
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        (void)physical_page_release_order(scheduler.allocator,
                                          thread->stack_physical_address, KERNEL_STACK_ORDER);
        return release_after_create_failure(thread->physical_address, status);
    }
    thread->credentials = kernel_credentials_get(kernel_credentials_initial());
    *task = thread;
    return KERNEL_SCHEDULER_STATUS_OK;
}

static void clear_task_stack(struct kernel_task *thread)
{
    thread->stack_physical_address = KERNEL_THREAD_NO_PAGE;
    thread->stack_low = thread->stack_high = 0;
    thread->arch.kernel_sp = thread->context.sp = 0;
}

static uintptr_t stack_dirty_start(const struct kernel_task *thread)
{
    if ((thread->stack_physical_address & (KERNEL_STACK_BYTES - 1U)) != 0U ||
        thread->stack_physical_address == thread->physical_address ||
        thread->stack_high < KERNEL_STACK_BYTES ||
        (thread->stack_high & BOAROS_PAGE_MASK) != 0U ||
        thread->stack_low != thread->stack_high - KERNEL_STACK_BYTES +
                                 KERNEL_STACK_GUARD_BYTES ||
        *(const uint64_t *)(thread->stack_low - sizeof(uint64_t)) !=
            KERNEL_STACK_CANARY)
        return 0;
    const unsigned char *cursor = (const unsigned char *)thread->stack_low;
    /* Only a change below the recorded minimum can lower it. The rest of the
     * stack is conservatively repainted if this mapping is reused. */
    uintptr_t scan_end = thread->stack_low +
        __atomic_load_n(&scheduler.stack_statistics.minimum_free_bytes, __ATOMIC_RELAXED);
    if (scan_end > thread->stack_high) scan_end = thread->stack_high;
    _Static_assert(KERNEL_STACK_GUARD_BYTES % sizeof(uint64_t) == 0,
                   "stack fill scan must remain naturally aligned");
    const uint64_t fill = UINT64_C(0x0101010101010101) * KERNEL_STACK_FILL;
    typedef uint64_t stack_word __attribute__((may_alias));
    while (scan_end - (uintptr_t)cursor >= 8 * sizeof(stack_word)) {
        const stack_word *words = (const stack_word *)cursor;
        if (((words[0] ^ fill) | (words[1] ^ fill) | (words[2] ^ fill) |
             (words[3] ^ fill) | (words[4] ^ fill) | (words[5] ^ fill) |
             (words[6] ^ fill) | (words[7] ^ fill)) != 0)
            break;
        cursor += 8 * sizeof(stack_word);
    }
    while (scan_end - (uintptr_t)cursor >= sizeof(uint64_t)) {
        uint64_t word;
        __builtin_memcpy(&word, __builtin_assume_aligned(cursor, sizeof(word)), sizeof(word));
        if (word != fill) break;
        cursor += sizeof(word);
    }
    while ((uintptr_t)cursor < scan_end &&
           *cursor == KERNEL_STACK_FILL)
        cursor++;
    return (uintptr_t)cursor;
}

/* Publish only a completed transfer. An occupied cache leaves the physical
 * allocation and its mapping with the ordinary reaper. */
static int retire_stack_locked(struct kernel_task *thread, uintptr_t dirty, int mapped, int cache_only)
{
    struct cached_kernel_stack **slot = NULL;
    if (mapped && thread->arch.user_mode && scheduler.cleanup_task && !scheduler.shutdown_waiting) {
        unsigned cpu = stack_cache_cpu(thread->cpu);
#if BOAROS_USER_SMP
        const unsigned slots = kernel_cpu_get_boot_count();
#else
        const unsigned slots = 1;
#endif
        /* All producers hold the wait domain. Other CPUs can only remove
         * the owner of an occupied slot until we publish the new one. */
        for (unsigned i = 0; i < slots; ++i) {
            if (!__atomic_load_n(&kernel_stack_cache[cpu], __ATOMIC_RELAXED)) {
                slot = &kernel_stack_cache[cpu];
                break;
            }
            if (++cpu == slots) cpu = 0;
        }
    }
    if (cache_only && !slot) return 0;
    uint64_t free_bytes = dirty - thread->stack_low;
    uint64_t used_bytes = thread->stack_high - dirty;
    scheduler.stack_statistics.stacks_released++;
    if (free_bytes < scheduler.stack_statistics.minimum_free_bytes)
        __atomic_store_n(&scheduler.stack_statistics.minimum_free_bytes, free_bytes, __ATOMIC_RELAXED);
    if (used_bytes > scheduler.stack_statistics.maximum_used_bytes)
        scheduler.stack_statistics.maximum_used_bytes = used_bytes;
    if (!slot) return 0;
    struct cached_kernel_stack *stack = (struct cached_kernel_stack *)thread->stack_high - 1;
    *stack = (struct cached_kernel_stack){thread->stack_physical_address, dirty};
    clear_task_stack(thread);
    __atomic_store_n(slot, stack, __ATOMIC_RELEASE);
    return 1;
}

#if BOAROS_USER_SMP
static uintptr_t prepare_stack_handoff(const struct kernel_cpu *cpu)
{
    const struct kernel_task *task = cpu->switch_previous;
    if (!cpu->logical_id || task == cpu->current || !task->wait.on_cpu ||
        task->state != KERNEL_THREAD_STATE_EXITED || !task->arch.user_mode ||
        !task->group_leader || task == task->group_leader || !task->proc_exiting ||
        task->completion.reason != KERNEL_THREAD_EXIT_SYSCALL || task->exec_transaction ||
        task->bound_mm_context || task->io_scratch_data || task_has_stack_requests(task) ||
        task->io_context.locks || task->io_context.backend_depth || task->io_context.file_actor ||
        task->io_context.user_pins || task->io_context.cache_writes ||
        __atomic_load_n(&task->ptrace, __ATOMIC_ACQUIRE) ||
        kernel_wait_record_borrows(&task->wait) || task->wait.nodes ||
        kernel_wait_record_phase(&task->wait) != KERNEL_WAIT_FINISHED ||
        __atomic_load_n(&kernel_stack_cache[cpu->logical_id], __ATOMIC_RELAXED) ||
        !arch_mmu_kernel_window_active()) return 0;
    return stack_dirty_start(task);
}

static void finish_stack_handoff_locked(struct kernel_task *task, uintptr_t dirty)
{
    if (task->wait.on_cpu || !task->exit_queued || task->reaping || task->storage_borrows ||
        __atomic_load_n(&task->ptrace, __ATOMIC_ACQUIRE) ||
        kernel_wait_record_borrows(&task->wait) || task->wait.nodes ||
        kernel_wait_record_phase(&task->wait) != KERNEL_WAIT_FINISHED) return;
    (void)retire_stack_locked(task, dirty, 1, 1);
}
#endif

/* This runs only on another trusted stack, including construction rollback.
 * EXITED can be visited repeatedly while a real I/O owner is still retained,
 * and a GROUP_DEAD leader can later re-enter the exited queue. */
enum kernel_scheduler_status release_task_stack(struct kernel_task *thread)
{
    kernel_assert_service_context();
    if (thread && (thread->wait.on_cpu || kernel_wait_record_borrows(&thread->wait) || thread->wait.nodes ||
        kernel_wait_record_phase(&thread->wait) != KERNEL_WAIT_FINISHED)) __builtin_trap();
    if (thread && thread->io_context.user_pins) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
    /* join、自动reaper及构造回滚共用可信清理点；不能只在join归还MM。 */
    if (thread && thread->bound_mm_context && thread->mm.state == KERNEL_MM_LIVE) {
        if (thread->files.state==KERNEL_FILES_LIVE &&
            kernel_files_release_for_task(&thread->files,thread)!=KERNEL_FILES_STATUS_OK) __builtin_trap();
        if (kernel_mm_release(&thread->mm) != KERNEL_MM_STATUS_OK) __builtin_trap();
        thread->bound_mm_context = 0;
    }
#endif
    if (thread == kernel_cpu_current()->current || thread->idle != 0U)
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (thread->stack_physical_address == KERNEL_THREAD_NO_PAGE)
        return thread->stack_low == 0U && thread->stack_high == 0U &&
                       thread->arch.kernel_sp == 0U && thread->context.sp == 0U
                   ? KERNEL_SCHEDULER_STATUS_OK
                   : KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    uintptr_t dirty = stack_dirty_start(thread);
    if (!dirty) return KERNEL_SCHEDULER_STATUS_STACK_CORRUPT;
    uintptr_t top = thread->stack_high;
    uint64_t physical = thread->stack_physical_address;
    int mapped = arch_mmu_kernel_window_active();
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        if (retire_stack_locked(thread, dirty, mapped, 0))
            return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (mapped)
        release_mapped_stack(top, physical);
    else
        (void)physical_page_release_order(scheduler.allocator, physical, KERNEL_STACK_ORDER);
    clear_task_stack(thread);
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status release_task_storage(
    struct kernel_task *thread, enum kernel_scheduler_status original_status)
{
    if (thread->wait.on_cpu || kernel_wait_record_borrows(&thread->wait) || thread->wait.nodes ||
        kernel_wait_record_phase(&thread->wait) != KERNEL_WAIT_FINISHED) __builtin_trap();
    if (thread->io_context.user_pins || thread->sem_request || thread->sem_undo ||
        thread->msg_request || thread->mqueue_request || thread->remote_memory_request) __builtin_trap();
    kernel_task_namespaces_release(thread);
    enum kernel_scheduler_status status = release_task_stack(thread);
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    scheduler_forget_task(thread);
    kernel_task_release_io_scratch(thread);
    scheduler_task_retire(thread);
    scheduler_task_collect();
    return original_status;
}

void kernel_scheduler_stack_statistics(struct kernel_stack_statistics *statistics)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    if (statistics) *statistics = scheduler.stack_statistics;
}

enum kernel_scheduler_status kernel_scheduler_init(
    struct physical_page_allocator *allocator,
    uintptr_t idle_stack_low,
    uintptr_t idle_stack_high)
{
    uintptr_t stack_pointer = current_sp();
    uint64_t kernel_context = arch_mmu_current_context();
    enum kernel_pid_status pid_status;

    if (scheduler.initialized == KERNEL_SCHEDULER_INITIALIZED) {
        return KERNEL_SCHEDULER_STATUS_ALREADY_INITIALIZED;
    }
    if (allocator == 0 || !allocator->access || idle_stack_low == 0U ||
        idle_stack_low >= idle_stack_high ||
        (idle_stack_low & (uintptr_t)15U) != 0U ||
        (idle_stack_high & (uintptr_t)15U) != 0U ||
        stack_pointer < idle_stack_low || stack_pointer >= idle_stack_high ||
        !physical_page_allocator_is_finalized(allocator) ||
        physical_page_total(allocator) == 0U ||
        physical_page_available(allocator) > physical_page_total(allocator)) {
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    }
    if (arch_interrupt_is_enabled()) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
    if (arch_mmu_switch_context(kernel_context) != ARCH_MMU_STATUS_OK) {
        return KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
    }
    pid_status = kernel_pid_allocator_init(&scheduler.pid_allocator,
                                           scheduler.pid_bitmap,
                                           KERNEL_PID_LIMIT);
    if (pid_status != KERNEL_PID_STATUS_OK) {
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }

    kernel_kcmp_initialize();
    scheduler.all_tasks = 0;
    scheduler.load_ticks = 0;
    for (unsigned i = 0; i < 3; i++) scheduler.loads[i] = 0;
    scheduler.allocator = allocator;
    if (kernel_pid_registry_init(&scheduler.identities, &scheduler.pid_allocator, NULL)
            != KERNEL_PID_STATUS_OK) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (kernel_heap_init(&scheduler.identity_heap, allocator, identity_heap_address)
            != KERNEL_HEAP_STATUS_OK) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    scheduler.kernel_context = kernel_context;
    scheduler.boot_idle.arch.kernel_sp = idle_stack_high;
    scheduler.boot_idle.cpu = kernel_cpu_current();
    scheduler.boot_idle.arch.user_sp = 0U;
    scheduler.boot_idle.arch.user_mode = 0U;
    arch_thread_set_mm(&scheduler.boot_idle.arch, scheduler.kernel_context);
    scheduler.boot_idle.magic = KERNEL_THREAD_MAGIC;
    scheduler.boot_idle.physical_address = KERNEL_THREAD_NO_PAGE;
    scheduler.boot_idle.stack_physical_address = KERNEL_THREAD_NO_PAGE;
    scheduler.boot_idle.stack_low = idle_stack_low;
    scheduler.boot_idle.stack_high = idle_stack_high;
    scheduler.boot_idle.next = 0;
    scheduler.boot_idle.parent = 0;
    scheduler.boot_idle.first_child = 0;
    scheduler.boot_idle.last_child = 0;
    scheduler.boot_idle.previous_sibling = 0;
    scheduler.boot_idle.next_sibling = 0;
    kernel_wait_record_init(&scheduler.boot_idle.wait);
    scheduler.boot_idle.wait.on_cpu = 1;
    scheduler.boot_idle.state = KERNEL_THREAD_STATE_IDLE;
    scheduler.boot_idle.idle = 1U;
    scheduler.boot_idle.tid = 0;
    scheduler.boot_idle.tid_owned = 0U;
    scheduler.boot_idle.publish_completion = 0U;
    scheduler.boot_idle.wait_status = 0U;
    scheduler.boot_idle.group_leader = 0;
    scheduler.boot_idle.group_members = 0U;
    scheduler.boot_idle.completion.kind = KERNEL_THREAD_KIND_KERNEL;
    scheduler.boot_idle.completion.reason = KERNEL_THREAD_EXIT_RETURNED;
    scheduler.boot_idle.completion.tid = 0;
    scheduler.boot_idle.completion.tgid = 0;
    scheduler.boot_idle.completion.status = 0U;
    scheduler.boot_idle.completion.detail = 0U;
    kernel_cpu_current()->current = &scheduler.boot_idle;
    scheduler.cleanup_task = 0;
    kernel_wait_queue_init(&scheduler.cleanup_queue);
#if BOAROS_MAX_CPUS == 1
    memset(&scheduler.runqueue, 0, sizeof(scheduler.runqueue));
#endif
    uint64_t now = kernel_time_raw_ns();
    struct kernel_rt_bandwidth initial_budget;
    kernel_rt_bandwidth_init(&initial_budget, now);
    scheduler.rt_configuration = (struct kernel_rt_configuration){
        .period_ns = initial_budget.period_ns, .runtime_ns = initial_budget.runtime_ns };
    scheduler_cpu_initialize(kernel_cpu_current(), &scheduler.boot_idle, now);
    (void)kernel_cpu_consume_schedule(kernel_cpu_current());
    scheduler.exited_head = 0;
    scheduler.exited_tail = 0;
    memset(scheduler.deadlines, 0, sizeof(scheduler.deadlines));
    kernel_stack_slots_reset();
    scheduler.stopped_head = 0;
    scheduler.stopped_tail = 0;
    scheduler.init_task = 0;
    scheduler.fatal_status = KERNEL_SCHEDULER_STATUS_OK;
    scheduler.stack_statistics.stacks_released = 0U;
    scheduler.stack_statistics.minimum_free_bytes =
        KERNEL_STACK_BYTES - KERNEL_STACK_GUARD_BYTES;
    scheduler.stack_statistics.maximum_used_bytes = 0U;
    kernel_cpu_current()->idle_context_saved = 0U;
    scheduler.initialized = KERNEL_SCHEDULER_INITIALIZED;
    arch_current_thread_set(kernel_cpu_current()->idle);
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status kernel_thread_create(void (*entry)(void *), void *argument)
{ return kernel_thread_create_joinable(entry, argument, 0); }

#if BOAROS_MAX_CPUS > 1
static unsigned available_cpu_mask_locked(void)
{
    unsigned mask = 0;
    for (struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next)
        if (!cpu->logical_id || kernel_cpu_online(cpu)) mask |= 1U << cpu->logical_id;
    return mask;
}
#endif

static enum kernel_scheduler_status create_kernel_thread(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join,
    uint32_t cpu_mask, int controlled,
    struct kernel_mm *bound_mm, struct kernel_files *bound_files)
{
    struct kernel_task *thread;
    uintptr_t old_status;
    enum arch_context_status context_status;
    enum kernel_scheduler_status status;
    uint64_t bound_context = 0;
    if (bound_mm && (kernel_mm_check_task_domain(bound_mm) != KERNEL_MM_STATUS_OK ||
        kernel_mm_context(bound_mm, &bound_context) != KERNEL_MM_STATUS_OK))
        return KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;

    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED) {
        return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    }
    if (entry == 0 || (join && join->task)) {
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    }

    old_status = arch_interrupt_save();
    if (scheduler_failure() != KERNEL_SCHEDULER_STATUS_OK) {
        status = scheduler_failure();
        goto restore_interrupts;
    }
    status = validate_current();
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }
    status = validate_queues();
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }

    status = allocate_task_storage(&thread);
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }
    thread->arch.user_sp = 0U;
#if BOAROS_MAX_CPUS > 1
    thread->cpu_mask = cpu_mask ? cpu_mask : 1;
    thread->controlled = controlled;
#else
    (void)cpu_mask;
    (void)controlled;
#endif
    thread->arch.user_mode = 0U;
    arch_thread_set_mm(&thread->arch, bound_mm ? bound_context : scheduler.kernel_context);
    thread->magic = KERNEL_THREAD_MAGIC;
    thread->next = 0;
    thread->state = KERNEL_THREAD_STATE_READY;
    thread->idle = 0U;
    thread->tid = 0;
    thread->tid_owned = 0U;
    thread->publish_completion = join ? 0U : 1U;
    thread->wait_status = 0U;
    thread->group_leader = 0;
    thread->group_members = 0U;
    thread->completion.kind = KERNEL_THREAD_KIND_KERNEL;
    thread->completion.reason = KERNEL_THREAD_EXIT_RETURNED;
    thread->completion.tid = 0;
    thread->completion.tgid = 0;
    thread->completion.status = 0U;
    thread->completion.detail = 0U;
    thread->exec_transaction = 0;
    kernel_wait_queue_init(&thread->child_exit_queue);
    kernel_wait_queue_init(&thread->vfork_done_queue);
    context_status = arch_context_init(&thread->context,
                                        thread->stack_high,
                                        entry,
                                        argument,
                                        thread);
    if (context_status != ARCH_CONTEXT_STATUS_OK) {
        status = release_task_storage(
            thread,
            KERNEL_SCHEDULER_STATUS_INVALID_STATE);
        goto restore_interrupts;
    }

    if (join) kernel_wait_queue_init(&join->waiters);
    status = KERNEL_SCHEDULER_STATUS_OK;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
#if BOAROS_MAX_CPUS > 1
        /* Allocation can sleep; check the execution CPUs again before publication. */
        if (cpu_mask && (cpu_mask & ~available_cpu_mask_locked()))
            status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
#endif
        if (status == KERNEL_SCHEDULER_STATUS_OK) {
            /* 最终ONLINE复查后才转移MM owner；失败保留caller原句柄。 */
            if (bound_mm) {
                if (kernel_mm_move(&thread->mm, bound_mm) != KERNEL_MM_STATUS_OK) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
                thread->bound_mm_context = bound_context;
#else
                __builtin_trap();
#endif
            }
            if (bound_files && kernel_files_move(&thread->files,bound_files)!=KERNEL_FILES_STATUS_OK)
                __builtin_trap();
            if (join) {
                if (join->task) __builtin_trap();
                join->task = thread;
                thread->join = join;
            }
#if BOAROS_MAX_CPUS > 1
            if (thread->controlled) {
                if (scheduler.controlled_owners == UINT32_MAX) __builtin_trap();
                thread->controlled = 2;
                scheduler.controlled_owners++;
            }
#endif
            ready_enqueue_locked(thread, 0);
        }
    }
    if (status != KERNEL_SCHEDULER_STATUS_OK)
        status = release_task_storage(thread, status);

restore_interrupts:
    arch_interrupt_restore(old_status);
    return status;
}

enum kernel_scheduler_status kernel_thread_create_joinable(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join)
{ return create_kernel_thread(entry, argument, join, 0, 0, 0, 0); }

#if BOAROS_MAX_CPUS > 1
enum kernel_scheduler_status kernel_thread_create_joinable_worker(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join, unsigned cpu)
{
    kernel_assert_service_context();
    if (!join || cpu >= BOAROS_MAX_CPUS) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    return create_kernel_thread(entry, argument, join, 1U << cpu, 0, 0, 0);
}

int kernel_scheduler_core_quiescent(struct kernel_cpu *cpu)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    KERNEL_RUN_SET(runs);
    return !scheduler.controlled_owners && cpu && cpu->current == cpu->idle &&
        !cpu->switch_previous && !cpu->runqueue.count && !cpu->active_mm_record
#if BOAROS_USER_SMP
        && !cpu->user_reservations.count && !scheduler.rt_services.count
#endif
        ;
}
enum kernel_scheduler_status kernel_thread_create_joinable_mask(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join, uint32_t mask)
{
    if (!join || !mask || (mask & ~((1U << BOAROS_MAX_CPUS) - 1U))) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    unsigned available;
    { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
      available = available_cpu_mask_locked(); }
    if (mask & ~available) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    return create_kernel_thread(entry, argument, join, mask, 1, 0, 0);
}
enum kernel_scheduler_status kernel_thread_create_joinable_mm(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join,
    uint32_t mask, struct kernel_mm *mm)
{
    kernel_assert_service_context();
    if (!join || !mm || !mask || (mask & ~((1U << BOAROS_MAX_CPUS) - 1U))) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    unsigned available;
    { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); available = available_cpu_mask_locked(); }
    if (mask & ~available) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    return create_kernel_thread(entry, argument, join, mask, 1, mm, 0);
}

enum kernel_scheduler_status kernel_thread_create_joinable_files(
    void (*entry)(void *), void *argument, struct kernel_thread_join *join,
    uint32_t mask, const struct kernel_mm *mm, const struct kernel_files *files)
{
    kernel_assert_service_context();
    if (!join || !mm || !files || !mask || (mask & ~((1U << BOAROS_MAX_CPUS) - 1U)))
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (kernel_files_check_task_domain(files,mm))
        return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    struct kernel_mm mm_owner={0}; struct kernel_files files_owner={0};
    enum kernel_mm_status acquired=kernel_mm_acquire(&mm_owner,mm);
    if (acquired) return acquired==KERNEL_MM_STATUS_NO_MEMORY
        ? KERNEL_SCHEDULER_STATUS_NO_MEMORY : KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
    enum kernel_scheduler_status status;
    if (kernel_files_acquire(&files_owner,files)) status=KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    else status=create_kernel_thread(entry,argument,join,mask,1,&mm_owner,&files_owner);
    if (files_owner.state==KERNEL_FILES_LIVE && kernel_files_release(&files_owner)) __builtin_trap();
    if (mm_owner.state==KERNEL_MM_LIVE && kernel_mm_release(&mm_owner)) __builtin_trap();
    return status;
}

enum kernel_scheduler_status kernel_thread_set_cpu_mask(struct kernel_thread_join *join,
                                                       uint32_t mask)
{
    kernel_assert_service_context();
    if (!join || !mask || (mask & ~((1U << BOAROS_MAX_CPUS) - 1U))) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    KERNEL_RUN_SET(runs);
    struct kernel_task *task = join->task;
    if (!task || !task->controlled) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    unsigned available = available_cpu_mask_locked();
    if (mask & ~available) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (task->state != KERNEL_THREAD_STATE_BLOCKED || task->wait.on_cpu ||
        task->ready_node.queued || task->wait.ready_pending)
        return KERNEL_SCHEDULER_STATUS_BUSY;
    task->cpu_mask = mask;
    return KERNEL_SCHEDULER_STATUS_OK;
}
#endif

enum kernel_scheduler_status kernel_user_thread_create(
    struct kernel_mm *mm,
    struct kernel_files *files,
    struct kernel_fs_context *fs,
    uintptr_t entry,
    uintptr_t stack_pointer,
    uintptr_t thread_pointer)
{
    struct kernel_mm_mapping entry_mapping;
    struct kernel_mm_mapping stack_mapping;
    struct kernel_vma entry_vma;
    struct arch_trap_frame *frame;
    struct kernel_task *thread;
    uint64_t user_context;
    uintptr_t old_status;
    enum arch_context_status context_status;
    enum kernel_pid_status pid_status;
    kernel_pid_t tid;
    enum kernel_mm_status mm_status;
    enum kernel_scheduler_status status;
    int entry_present = 0;

    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED) {
        return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    }
    if (mm == 0 || (files == 0) != (fs == 0) || entry == 0U ||
        (entry & (uintptr_t)1U) != 0U || stack_pointer == 0U ||
        (stack_pointer & (uintptr_t)15U) != 0U) {
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    }

    old_status = arch_interrupt_save();
    if (scheduler_failure() != KERNEL_SCHEDULER_STATUS_OK) {
        status = scheduler_failure();
        goto restore_interrupts;
    }
    status = validate_current();
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }
    status = validate_queues();
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }
    if (mm->allocator != scheduler.allocator) {
        status = KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
        goto restore_interrupts;
    }
    if (files != 0 &&
        (!kernel_files_is_live(files) ||
         !kernel_fs_context_is_live(fs) || files->heap != fs->heap ||
         files->heap->page_allocator != scheduler.allocator)) {
        status = KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
        goto restore_interrupts;
    }
    mm_status = kernel_mm_context(mm, &user_context);
    if (mm_status != KERNEL_MM_STATUS_OK) {
        status = mm_status ==
                         KERNEL_MM_STATUS_INVALID_ARGUMENT
                     ? KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT
                     : KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
        goto restore_interrupts;
    }
    mm_status = kernel_mm_lookup(mm, entry, &entry_mapping);
    if (mm_status == KERNEL_MM_STATUS_OK) {
        entry_present = 1;
    }
    if (mm_status == KERNEL_MM_STATUS_NOT_MAPPED) {
        mm_status = kernel_mm_vma_lookup(mm, entry, &entry_vma);
        if (mm_status == KERNEL_MM_STATUS_OK &&
            (entry_vma.permissions & KERNEL_MM_EXECUTE) != 0U) {
            mm_status = KERNEL_MM_STATUS_OK;
        }
    }
    if (mm_status != KERNEL_MM_STATUS_OK) {
        status = mm_status == KERNEL_MM_STATUS_NOT_MAPPED ||
                         mm_status ==
                             KERNEL_MM_STATUS_INVALID_ARGUMENT
                     ? KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT
                     : KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
        goto restore_interrupts;
    }
    if (entry_present != 0 &&
        (entry_mapping.permissions &
         (KERNEL_MM_USER | KERNEL_MM_EXECUTE)) !=
            (KERNEL_MM_USER | KERNEL_MM_EXECUTE)) {
        status = KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
        goto restore_interrupts;
    }
    mm_status = kernel_mm_lookup(mm,
                                               stack_pointer - 1U,
                                               &stack_mapping);
    if (mm_status != KERNEL_MM_STATUS_OK) {
        status = mm_status == KERNEL_MM_STATUS_NOT_MAPPED ||
                         mm_status ==
                             KERNEL_MM_STATUS_INVALID_ARGUMENT
                     ? KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT
                     : KERNEL_SCHEDULER_STATUS_ADDRESS_SPACE;
        goto restore_interrupts;
    }
    if ((stack_mapping.permissions &
         (KERNEL_MM_USER | KERNEL_MM_READ | KERNEL_MM_WRITE)) !=
        (KERNEL_MM_USER | KERNEL_MM_READ | KERNEL_MM_WRITE)) {
        status = KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
        goto restore_interrupts;
    }

    status = allocate_task_storage(&thread);
    if (status != KERNEL_SCHEDULER_STATUS_OK) {
        goto restore_interrupts;
    }
    thread->arch.user_sp = 0U;
    thread->arch.user_mode = 1U;
    kernel_task_namespaces_initial(thread);
    kernel_signal_stack_reset(thread);
#if BOAROS_USER_SMP
    thread->user_service = 1;
    /* PID1在secondary ONLINE前构造；默认集合在首次服务入口固定。 */
    thread->cpu_mask = 0;
#endif
    arch_thread_set_mm(&thread->arch, user_context);
    thread->magic = KERNEL_THREAD_MAGIC;
    thread->next = 0;
    thread->state = KERNEL_THREAD_STATE_READY;
    thread->idle = 0U;
    thread->completion.kind = KERNEL_THREAD_KIND_USER;
    thread->completion.reason = KERNEL_THREAD_EXIT_SYSCALL;
    thread->completion.tid = 0;
    thread->completion.tgid = 0;
    thread->completion.status = 0U;
    thread->completion.detail = 0U;
    thread->exec_transaction = 0;
    kernel_wait_queue_init(&thread->child_exit_queue);
    kernel_wait_queue_init(&thread->vfork_done_queue);

    thread->limits=kernel_resource_limits_create(&scheduler.identity_heap,0);
    if(!thread->limits){
        status=release_task_storage(thread,KERNEL_SCHEDULER_STATUS_NO_MEMORY);
        goto restore_interrupts;
    }
    if(kernel_nproc_acquire(thread,0))__builtin_trap();
    thread->exec_security=kernel_exec_security_create(&scheduler.identity_heap,1U);
    if(!thread->exec_security){
        status=release_task_storage(thread,KERNEL_SCHEDULER_STATUS_NO_MEMORY);
        goto restore_interrupts;
    }

    frame = (struct arch_trap_frame *)(thread->stack_high -
                                        sizeof(*frame));
    if ((uintptr_t)frame < thread->stack_low) {
        status = release_task_storage(
            thread,
            KERNEL_SCHEDULER_STATUS_INVALID_STATE);
        goto restore_interrupts;
    }
    arch_process_prepare_initial(thread, entry, stack_pointer, thread_pointer);
    context_status = arch_context_init_user(&thread->context,
                                             (uintptr_t)frame,
                                             thread);
    if (context_status != ARCH_CONTEXT_STATUS_OK) {
        status = release_task_storage(
            thread,
            KERNEL_SCHEDULER_STATUS_INVALID_STATE);
        goto restore_interrupts;
    }
    pid_status = process_identity_create(thread, 0, 0);
    if (pid_status != KERNEL_PID_STATUS_OK) {
        status = release_task_storage(
            thread,
            pid_status == KERNEL_PID_STATUS_EXHAUSTED
                ? KERNEL_SCHEDULER_STATUS_NO_MEMORY
                : KERNEL_SCHEDULER_STATUS_INVALID_STATE);
        goto restore_interrupts;
    }
    tid = thread->tid;
    thread->proc_start_ticks = kernel_tick_count();
    thread->limits->acct_start_ns = kernel_time_raw_ns();
    thread->timer_slack_ns = thread->default_timer_slack_ns = KERNEL_DEFAULT_TIMER_SLACK_NS;
    thread->publish_completion = 1U;
    thread->wait_status = 0U;
    thread->group_leader = thread;
    thread->group_members = 1U;
    process_group_initialize(thread);
    thread->completion.tid = tid;
    thread->completion.tgid = tid;
    mm_status = kernel_mm_move(&thread->mm, mm);
    if (mm_status != KERNEL_MM_STATUS_OK) {
        status = release_task_storage(
            thread,
            KERNEL_SCHEDULER_STATUS_INVALID_STATE);
        goto restore_interrupts;
    }
    kernel_proc_task_update_comm(thread);
    if (files != 0) {
        if (kernel_files_move(&thread->files, files) !=
                KERNEL_FILES_STATUS_OK ||
            kernel_fs_context_move(&thread->fs, fs) !=
                KERNEL_FS_CONTEXT_STATUS_OK) {
            status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
            goto restore_interrupts;
        }
    }

    kernel_mm_add_user(&thread->mm);
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        ready_enqueue_locked(thread, 0);
        if (tid == 1) scheduler.init_task = thread;
    }
    status = KERNEL_SCHEDULER_STATUS_OK;

restore_interrupts:
    arch_interrupt_restore(old_status);
    return status;
}

void scheduler_task_disposal_notify(void)
{
    KERNEL_IRQ_SCOPE(disposal_irq);
    (void)kernel_wait_queue_wake_all(&scheduler.cleanup_queue);
}

void kernel_scheduler_system_statistics(uint64_t loads[3], uint16_t *tasks)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    uint64_t count = scheduler.task_count;
    *tasks = count > UINT16_MAX ? UINT16_MAX : (uint16_t)count;
    for (unsigned i = 0; i < 3; i++) loads[i] = scheduler.loads[i] << 5;
}

static enum kernel_scheduler_status scheduler_sample_load(uint64_t elapsed)
{
    const uint64_t period = 5 * KERNEL_TICKS_PER_SECOND + 1;
    /* 只有CPU0的IRQ关闭tick推进这个采样余量，普通tick不另取调度域。 */
    scheduler.load_ticks += elapsed;
    if (scheduler.load_ticks < period) return KERNEL_SCHEDULER_STATUS_OK;
    if (BOAROS_LOCK_DEBUG) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        enum kernel_scheduler_status status = validate_queues_locked();
        if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    }
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    uint64_t active = 0;
    for (struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next)
        active += __atomic_load_n(&cpu->load_delta, __ATOMIC_RELAXED);
    /* Concurrent transitions can momentarily straddle two CPU snapshots. */
    if (active > INT64_MAX) active = 0;
    active <<= 11;
    static const unsigned decay[3] = {1884, 2014, 2037};
    while (scheduler.load_ticks >= period) {
        scheduler.load_ticks -= period;
        for (unsigned i = 0; i < 3; i++) {
            uint64_t load = scheduler.loads[i];
            scheduler.loads[i] = (load * decay[i] + active * (2048 - decay[i]) +
                                  (active >= load ? 2047 : 0)) >> 11;
        }
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}

enum kernel_scheduler_status kernel_scheduler_on_tick(uint64_t elapsed_ticks)
{
    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (arch_interrupt_is_enabled()) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (scheduler_failure() != KERNEL_SCHEDULER_STATUS_OK) return scheduler_failure();
    enum kernel_scheduler_status status = check_running_on_cpu(kernel_cpu_current());
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
#if BOAROS_USER_SMP
    unsigned cpu = kernel_cpu_current()->logical_id;
    uint64_t io=__atomic_load_n(&scheduler.deadlines[io_deadline_index(cpu)].first,__ATOMIC_ACQUIRE);
    if (io) {
        uint64_t now=kernel_wait_backend_time();
        if ((int64_t)(now-io)>=0) scheduler_expire_io_waiters(kernel_cpu_current(),now);
    }
    if (cpu) {
        uint64_t next = __atomic_load_n(&scheduler.deadlines[cpu].first,__ATOMIC_ACQUIRE);
        if (next) {
            uint64_t now = kernel_wait_backend_time();
            if ((int64_t)(now-next) >= 0) scheduler_expire_waiters(cpu,now);
        }
    }
#endif
    if (elapsed_ticks
#if BOAROS_MAX_CPUS > 1
        && kernel_cpu_current()->logical_id == 0
#endif
    ) {
        status = scheduler_sample_load(elapsed_ticks);
        if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    }
    return scheduler_reschedule(elapsed_ticks != 0, 0, 1);
}

enum kernel_scheduler_status kernel_scheduler_yield_current(void)
{
    int interrupts_enabled = arch_interrupt_is_enabled();
    if (interrupts_enabled)
        kernel_assert_can_block();
    else
        kernel_assert_can_block_local();
    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (interrupts_enabled) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (scheduler_failure() != KERNEL_SCHEDULER_STATUS_OK) return scheduler_failure();
    enum kernel_scheduler_status status = check_running_on_cpu(kernel_cpu_current());
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    return scheduler_reschedule(0, 1, 1);
}

void kernel_scheduler_charge_ticks(uint64_t elapsed_ticks, int from_user)
{
    /* Timer IRQs pin the current CPU and task. Only the owner's timer
     * writes idle_ticks; procfs reads the published snapshot. */
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_task *current=cpu->current;
    if (current && current->idle) {
        uint64_t ticks=__atomic_load_n(&cpu->idle_ticks,__ATOMIC_RELAXED);
        __atomic_store_n(&cpu->idle_ticks,ticks+elapsed_ticks,__ATOMIC_RELAXED);
        return;
    }
    (void)from_user; /* 用户/内核CPU时间仍由执行边界结算。 */
    if (!current || current->magic!=KERNEL_THREAD_MAGIC || !current->arch.user_mode)
        return;
    /* Use the same priority publication as MQ. Positive snapshots take
     * the domain; the watchdog rechecks priority and limits under it. */
    if (!(uint32_t)__atomic_load_n(&current->scheduling.execution_priority,__ATOMIC_ACQUIRE))
        return;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    scheduler_rt_watchdog_locked(current,kernel_tick_count());
}

uint64_t kernel_scheduler_idle_ticks(void)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    uint64_t ticks = 0;
    for (struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next)
        ticks += __atomic_load_n(&cpu->idle_ticks,__ATOMIC_RELAXED);
    return ticks;
}
