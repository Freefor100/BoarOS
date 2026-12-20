#include <arch/riscv/vector.h>
#include <arch/riscv/uaccess.h>
#include <arch/riscv/hwprobe.h>
#include <kernel/accounting.h>
#include <kernel/cost.h>
#include <arch/context.h>
#include <arch/riscv/smp.h>
#include <arch/riscv/plic.h>
#include <arch/riscv/process.h>
#include <arch/riscv/sbi.h>
#include <arch/riscv/timer.h>
#include <arch/riscv/trap.h>
#include <arch/riscv/virt_uart.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <arch/riscv/signal.h>
#include <kernel/syscall_fast.h>
#include <kernel/bpf.h>
#include <kernel/time.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/vfs.h>
#include <kernel/ptrace.h>
#include <kernel/tick.h>

#include <stdint.h>

static void riscv_trap_fatal(const struct riscv_trap_frame *frame)
    __attribute__((noreturn));

static void riscv_trap_fatal(const struct riscv_trap_frame *frame)
{
#if BOAROS_MAX_CPUS > 1
    riscv_smp_trap_fatal(frame, "trap", 0);
#endif
    virt_uart_emergency_begin();
    virt_uart_puts("BoarOS: fatal trap scause=");
    virt_uart_put_hex(frame->scause);
    virt_uart_puts(" sepc=");
    virt_uart_put_hex(frame->sepc);
    virt_uart_puts(" stval=");
    virt_uart_put_hex(frame->stval);
    virt_uart_puts(" sstatus=");
    virt_uart_put_hex(frame->sstatus);
    virt_uart_putc('\n');

    sbi_shutdown();
}

static void riscv_timer_fatal(const struct riscv_trap_frame *frame,
                              enum riscv_timer_status status)
    __attribute__((noreturn));

static void riscv_timer_fatal(const struct riscv_trap_frame *frame,
                              enum riscv_timer_status status)
{
#if BOAROS_MAX_CPUS > 1
    riscv_smp_trap_fatal(frame, "timer", status);
#endif
    virt_uart_emergency_begin();
    virt_uart_puts("BoarOS: timer error status=");
    virt_uart_put_hex((unsigned long)status);
    virt_uart_puts(" scause=");
    virt_uart_put_hex(frame->scause);
    virt_uart_puts(" sepc=");
    virt_uart_put_hex(frame->sepc);
    virt_uart_putc('\n');
    sbi_shutdown();
}

static void riscv_scheduler_fatal(
    const struct riscv_trap_frame *frame,
    enum kernel_scheduler_status status) __attribute__((noreturn));

static void riscv_scheduler_fatal(
    const struct riscv_trap_frame *frame,
    enum kernel_scheduler_status status)
{
#if BOAROS_MAX_CPUS > 1
    riscv_smp_trap_fatal(frame, "scheduler", status);
#endif
    virt_uart_emergency_begin();
    struct kernel_task *curr = kernel_task_current();
    kernel_pid_t tid = 0;
    virt_uart_puts("BoarOS: scheduler error status=");
    virt_uart_put_hex((unsigned long)status);
    virt_uart_puts(" scause=");
    virt_uart_put_hex(frame->scause);
    virt_uart_puts(" sepc=");
    virt_uart_put_hex(frame->sepc);
    if (curr != 0 && kernel_task_tid(curr, &tid) == KERNEL_TASK_STATUS_OK) {
        virt_uart_puts(" tid=");
        virt_uart_put_hex((unsigned long)tid);
    }
    virt_uart_putc('\n');
    sbi_shutdown();
}

static void riscv_user_fault_resolver_fatal(
    const struct riscv_trap_frame *frame,
    enum kernel_mm_status status) __attribute__((noreturn));

static void riscv_user_fault_resolver_fatal(
    const struct riscv_trap_frame *frame,
    enum kernel_mm_status status)
{
    virt_uart_emergency_begin();
    virt_uart_puts("BoarOS: user fault resolver error status=");
    virt_uart_put_hex((unsigned long)status);
    virt_uart_puts(" scause=");
    virt_uart_put_hex(frame->scause);
    virt_uart_puts(" sepc=");
    virt_uart_put_hex(frame->sepc);
    virt_uart_puts(" stval=");
    virt_uart_put_hex(frame->stval);
    virt_uart_putc('\n');
    sbi_shutdown();
}

static int user_page_fault_access(uint64_t scause, uint32_t *access)
{
    switch (scause) {
    case RISCV_SCAUSE_INSTRUCTION_PAGE_FAULT:
        *access = KERNEL_MM_EXECUTE;
        return 1;
    case RISCV_SCAUSE_LOAD_PAGE_FAULT:
        *access = KERNEL_MM_READ;
        return 1;
    case RISCV_SCAUSE_STORE_PAGE_FAULT:
        *access = KERNEL_MM_WRITE;
        return 1;
    default:
        return 0;
    }
}

#if !BOAROS_COST_DIAGNOSTICS
static __attribute__((noinline)) void riscv_trace_getpid_enter(struct kernel_task *,
    const struct riscv_trap_frame *);

static inline void riscv_return_scalar_syscall(struct kernel_task *caller,
    struct riscv_trap_frame *frame,uint64_t number,int64_t value)
{
    if (__builtin_expect(kernel_bpf_events_active(
            (1U<<KERNEL_TRACE_SYS_EXIT)|KERNEL_BPF_DEFERRED_MASK),0))
        kernel_bpf_trace_exit_slow(caller,number,value,frame->a0,4);
    frame->a0=(uint64_t)value;
    frame->sepc+=4;
    if (caller->ptrace) kernel_ptrace_syscall_exit(caller,frame,number);
}
#endif

void riscv_trap_dispatch(struct riscv_trap_frame *frame)
{
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_irq_disabled(kernel_cost_cpu_current()->trap_timestamp);
#endif
    int from_user = (frame->sstatus & RISCV_SSTATUS_SPP) == 0U;
    if (__builtin_expect(((from_user != 0) & (frame->scause == RISCV_SCAUSE_USER_ECALL)) != 0, 1)) {
        kernel_cpu_account_user_trap_begin();
#if BOAROS_USER_SMP
        kernel_cpu_current()->user_traps++;
#endif
        /* 用户陷入已切到所属内核栈且关闭中断；在此核对一次真实执行者。 */
        struct kernel_task *caller = arch_current_thread_get();
        if (__builtin_expect((((caller == NULL) | (frame->kernel_tp != (uintptr_t)caller) |
                               (kernel_cpu_current()->current != caller)) != 0), 0))
            riscv_trap_fatal(frame);
        struct kernel_ptrace_state *tracer = __atomic_load_n(&caller->ptrace, __ATOMIC_ACQUIRE);
        if (__builtin_expect(tracer != NULL, 0) && !kernel_ptrace_syscall_enter(caller, frame))
            return;
#if BOAROS_USER_SMP
        kernel_cpu_current()->syscall_dispatches++;
#endif
#if !BOAROS_COST_DIAGNOSTICS
        uint64_t number = frame->a7;
        if (kernel_syscall_can_direct_clock(caller, tracer != NULL, number) &&
            frame->sepc <= UINT64_MAX - 4) {
            struct kernel_syscall_result clock;
            if (kernel_syscall_read_clock(caller, number, (int32_t)frame->a0, frame->a1, &clock))
                riscv_trap_fatal(frame);
            riscv_return_scalar_syscall(caller, frame, number, clock.value);
            return;
        }
        uint32_t option = (uint32_t)frame->a0;
        int fast_meta = (number - LINUX_SYSCALL_GETPID <= LINUX_SYSCALL_GETPPID - LINUX_SYSCALL_GETPID) |
            ((number == LINUX_SYSCALL_PRCTL) &
             (option - LINUX_PR_SET_TIMERSLACK <= LINUX_PR_GET_TIMERSLACK - LINUX_PR_SET_TIMERSLACK));
        if (__builtin_expect(fast_meta != 0, 0) && !tracer &&
                             frame->sepc <= UINT64_MAX - 4 &&
                             !__atomic_load_n(&caller->seccomp_mode, __ATOMIC_RELAXED)) {
            if (number == LINUX_SYSCALL_GETPID) {
                if (__builtin_expect(kernel_bpf_event_active(KERNEL_TRACE_SYS_ENTER),0))
                    riscv_trace_getpid_enter(caller,frame);
                kernel_pid_t pid;
                if (kernel_task_user_tgid(caller, &pid) != KERNEL_TASK_STATUS_OK) riscv_trap_fatal(frame);
                riscv_return_scalar_syscall(caller,frame,LINUX_SYSCALL_GETPID,pid);
                return;
            }
            if (__builtin_expect(kernel_bpf_trace_active(),0)) goto dispatch_syscall;
            if (number == LINUX_SYSCALL_GETPPID) {
                riscv_return_scalar_syscall(caller,frame,number,kernel_syscall_current_ppid(caller));
                return;
            }
            int64_t value=0;
            if (option == LINUX_PR_SET_TIMERSLACK)
                kernel_task_timerslack_set(caller,frame->a1);
            else value=(int64_t)kernel_task_timerslack_get(caller);
            riscv_return_scalar_syscall(caller,frame,LINUX_SYSCALL_PRCTL,value);
            return;
        }
dispatch_syscall: ;
#endif
        struct kernel_syscall_request request;
        struct kernel_syscall_result result;
#if !BOAROS_COST_DIAGNOSTICS
        if (kernel_syscall_can_direct_file(caller,tracer!=NULL,number)) {
            const uint64_t args[4]={frame->a0,frame->a1,frame->a2,frame->a3};
            /* Scalar completion and restart use just the original number and arg0. */
            request.number=number;
            request.arguments[0]=args[0];
            result.value=kernel_syscall_direct_file(caller,number,args);
            result.action=KERNEL_SYSCALL_ACTION_RETURN;
        } else
#endif
        {
            request = (struct kernel_syscall_request){
                .number = frame->a7,
                .user_sp = frame->sp,
                .instruction_pointer = frame->sepc + 4,
                .arguments = {
                    frame->a0, frame->a1, frame->a2,
                    frame->a3, frame->a4, frame->a5,
                },
            };
            if (__builtin_expect(kernel_syscall_dispatch(caller, &request, &result) !=
                                 KERNEL_SYSCALL_STATUS_OK, 0)) {
                riscv_trap_fatal(frame);
            }
        }
        if (__builtin_expect((((result.action != KERNEL_SYSCALL_ACTION_RETURN) |
                               (result.value == -KERNEL_ERESTARTSYS) |
                               (frame->sepc > UINT64_MAX - 4U)) == 0), 1)) {
            kernel_bpf_trace_exit(caller,(int32_t)request.number,result.value,request.arguments[0]);
            frame->a0 = (unsigned long)result.value;
            frame->sepc += 4U;
            if (__builtin_expect(caller->ptrace != NULL, 0))
                kernel_ptrace_syscall_exit(caller, frame, request.number);
            return;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_EXIT_GROUP) {
            kernel_user_group_exit(KERNEL_THREAD_EXIT_SYSCALL, (uint64_t)result.value, 0U);
        }
        if (result.action == KERNEL_SYSCALL_ACTION_EXIT) {
            kernel_user_thread_exit(KERNEL_THREAD_EXIT_SYSCALL, (uint64_t)result.value, 0U);
        }
        if (result.action == KERNEL_SYSCALL_ACTION_EXEC) {
            enum kernel_scheduler_status scheduler_status = kernel_scheduler_exec_commit();
            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
            kernel_bpf_trace_exit_pc(kernel_task_current(),(int32_t)request.number,0,request.arguments[0],0);
            if (kernel_task_current()->ptrace) kernel_ptrace_syscall_exit(kernel_task_current(), frame, request.number);
            return;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_CLONE3) {
            enum kernel_scheduler_status status = kernel_clone3_current(frame, caller, &request, &result.value);
            if (status != KERNEL_SCHEDULER_STATUS_OK) riscv_scheduler_fatal(frame, status);
            result.action = KERNEL_SYSCALL_ACTION_RETURN;
        } else if (result.action == KERNEL_SYSCALL_ACTION_CLONE) {
            enum kernel_scheduler_status scheduler_status = riscv_process_clone_current(
                frame, request.arguments[0], request.arguments[1], request.arguments[2],
                request.arguments[3], request.arguments[4], request.arguments[2], NULL, 0,
                -1, &result.value);
            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
            result.action = KERNEL_SYSCALL_ACTION_RETURN;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_WAIT4) {
            enum kernel_scheduler_status scheduler_status = kernel_scheduler_wait4_current(
                (int64_t)(int32_t)(uint32_t)request.arguments[0], request.arguments[1],
                (uint32_t)request.arguments[2], request.arguments[3], &result.value);
            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
            result.action = KERNEL_SYSCALL_ACTION_RETURN;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_WAITID) {
            enum kernel_scheduler_status scheduler_status = kernel_scheduler_waitid_current(
                (int32_t)request.arguments[0], (int64_t)(int32_t)(uint32_t)request.arguments[1],
                request.arguments[2], (uint32_t)request.arguments[3], request.arguments[4],
                &result.value);
            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
            result.action = KERNEL_SYSCALL_ACTION_RETURN;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_YIELD) {
            enum kernel_scheduler_status scheduler_status = kernel_scheduler_yield_current();
            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
            result.value = 0;
            result.action = KERNEL_SYSCALL_ACTION_RETURN;
        }
        if (result.action == KERNEL_SYSCALL_ACTION_SIGNAL_RETURN) {
            riscv_signal_restore_current(frame);
            kernel_bpf_trace_exit_pc(kernel_task_current(),(int32_t)frame->a7,(int64_t)frame->a0,request.arguments[0],0);
            if (kernel_task_current()->ptrace) kernel_ptrace_syscall_exit(kernel_task_current(), frame, request.number);
            return;
        }
        if (result.action != KERNEL_SYSCALL_ACTION_RETURN &&
            result.action != KERNEL_SYSCALL_ACTION_RETURN_FINAL) {
            riscv_trap_fatal(frame);
        }
        kernel_bpf_trace_exit(caller,(int32_t)request.number,result.value,request.arguments[0]);
        if (result.action != KERNEL_SYSCALL_ACTION_RETURN_FINAL && result.value == -KERNEL_ERESTARTSYS) {
            if (caller->ptrace) {
                uint64_t argument = frame->a0;
                frame->a0 = (uint64_t)result.value; frame->sepc += 4;
                kernel_ptrace_syscall_exit(caller, frame, request.number);
                if ((int64_t)frame->a0 != -KERNEL_ERESTARTSYS) return;
                frame->a0 = argument; frame->sepc -= 4;
            }
            kernel_signal_note_syscall_restart(caller);
            return;
        }
        if (frame->sepc > UINT64_MAX - 4U) {
            kernel_user_thread_exit(KERNEL_THREAD_EXIT_USER_FAULT, frame->scause, frame->stval);
        }
        frame->a0 = (unsigned long)result.value;
        frame->sepc += 4U;
        if (caller->ptrace) kernel_ptrace_syscall_exit(caller, frame, request.number);
        return;
    }
    struct kernel_cpu_account_scope accounting __attribute__((cleanup(kernel_cpu_account_trap_end)));
    kernel_cpu_account_trap_begin(&accounting, from_user, !!(frame->scause & RISCV_SCAUSE_INTERRUPT));
#if BOAROS_USER_SMP
    if (from_user) {
        kernel_cpu_current()->user_traps++;
        if (frame->scause & RISCV_SCAUSE_INTERRUPT)
            kernel_cpu_current()->user_local_interrupts++;
    }
#endif
#if BOAROS_MAX_CPUS > 1
    if (frame->scause == (RISCV_SCAUSE_INTERRUPT | 1U)) {
        kernel_cpu_interrupt_handled();
        riscv_smp_handle_ipi();
        return;
    }
#endif

    if (frame->scause == (RISCV_SCAUSE_INTERRUPT | 9U)) {
        riscv_plic_dispatch();
        return;
    }

    if (frame->scause ==
        (RISCV_SCAUSE_INTERRUPT | RISCV_SCAUSE_SUPERVISOR_TIMER)) {
#if BOAROS_COST_DIAGNOSTICS
        struct kernel_cost_tag cost_timer_tag = kernel_cost_capture();
        uint64_t cost_timer_start = kernel_cost_clock();
#endif
        kernel_cpu_interrupt_handled();
        uint64_t elapsed_ticks;
        enum riscv_timer_status status =
            riscv_timer_handle_interrupt(&elapsed_ticks);

        if (status != RISCV_TIMER_STATUS_OK) {
            riscv_timer_fatal(frame, status);
        }
        uint32_t bpf_work=kernel_bpf_events_active(KERNEL_BPF_PERF_SAMPLE|KERNEL_BPF_DEFERRED_MASK);
        if (__builtin_expect(bpf_work!=0,0)) {
            struct kernel_cpu *cpu=kernel_cpu_current();
            if(cpu->bpf_trace_pending)kernel_bpf_trace_drain(cpu);
            if(bpf_work&KERNEL_BPF_PERF_SAMPLE)kernel_bpf_perf_sample(frame,(int)from_user);
        }
        if (elapsed_ticks) {
#if BOAROS_MAX_CPUS > 1
            riscv_smp_timer_seen();
            if (kernel_cpu_current()->logical_id == 0) {
#endif
            kernel_tick_advance(elapsed_ticks);
            kernel_time_update_coarse();
#if BOAROS_MAX_CPUS > 1
            }
#endif
            kernel_scheduler_charge_ticks(elapsed_ticks, (int)from_user);
        }
#if BOAROS_MAX_CPUS > 1
        if (kernel_cpu_current()->logical_id == 0)
#endif
        {
            enum kernel_scheduler_status scheduler_status =
                kernel_scheduler_expire_deadlines(riscv_time_read());

            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
        }
#if BOAROS_MAX_CPUS > 1
        if (kernel_cpu_current()->logical_id == 0)
#endif
            kernel_console_poll_input();
#if BOAROS_COST_DIAGNOSTICS
        kernel_cost_sample_tag(cost_timer_tag, COST_TIMER_TICKS, kernel_cost_clock() - cost_timer_start);
#endif
        {
            enum kernel_scheduler_status scheduler_status =
                kernel_scheduler_on_tick(elapsed_ticks);

            if (scheduler_status != KERNEL_SCHEDULER_STATUS_OK) {
                riscv_scheduler_fatal(frame, scheduler_status);
            }
        }
        return;
    }

    if (!from_user && (riscv_uaccess_fault(frame) || riscv_hwprobe_fault(frame) ||
        riscv_timer_probe_fault(frame))) return;

    if (from_user &&
        (frame->scause & RISCV_SCAUSE_INTERRUPT) == 0U) {
        uint32_t access;

        if (user_page_fault_access(frame->scause, &access)) {
            enum kernel_mm_status status =
                kernel_scheduler_resolve_current_user_fault(
                    frame->stval,
                    access);

            if (status == KERNEL_MM_STATUS_OK) {
                return;
            }
            if (status == KERNEL_MM_STATUS_NOT_MAPPED || status == KERNEL_MM_STATUS_ACCESS) {
                kernel_signal_force_fault(kernel_task_current(), 11U,
                    status == KERNEL_MM_STATUS_ACCESS ? 2 : 1, frame->stval);
                return;
            }
            if (status == KERNEL_MM_STATUS_BUS_FAULT) {
                kernel_signal_force_fault(kernel_task_current(), 7U, 2, frame->stval);
                return;
            }
            if (status == KERNEL_MM_STATUS_NO_MEMORY) {
                kernel_user_thread_exit(
                    KERNEL_THREAD_EXIT_RESOURCE,
                    KERNEL_THREAD_RESOURCE_NO_MEMORY,
                    frame->stval);
            }
            riscv_user_fault_resolver_fatal(frame, status);
        }
    }

    if (from_user &&
        (frame->scause & RISCV_SCAUSE_INTERRUPT) == 0U) {
        uint32_t signal = 4U;
        int32_t code = 4; /* 固定 Linux do_trap_unknown: ILL_ILLTRP。 */
        switch (frame->scause) {
        case 0: case 4: case 6: signal = 7U; code = 1; break;
        case 1: case 5: case 7: signal = 11U; code = 2; break;
        case 2:
            if (riscv_vector_first_use(frame)) return;
            signal = 4U; code = 1; break;
        case 3: signal = 5U; code = 1; break;
        case 18:
            if (frame->stval == 2 || frame->stval == 3) { signal = 11U; code = 10; }
            break;
        case 19: signal = 7U; code = 4; break;
        }
        kernel_signal_force_fault(kernel_task_current(), signal, code, frame->sepc);
        return;
    }

    riscv_trap_fatal(frame);
}

static __attribute__((noinline)) void riscv_user_return_slow(struct riscv_trap_frame *frame)
{
    /* This return frame belongs to the same task even if trace or
     * CPU0 service temporarily moves the executing kernel stack. */
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct kernel_task *task = cpu->current;
    if (__builtin_expect(task && task->rseq.pending &&
                         !kernel_task_user_return_has_other_work(cpu), 1)) {
        if (!kernel_rseq_resume(task, &frame->sepc) &&
            !kernel_task_user_return_has_work(kernel_cpu_current()))
            return;
    }
    if (__atomic_load_n(&task->ptrace, __ATOMIC_ACQUIRE))
        kernel_ptrace_user_return(task, frame);
    for (;;) {
        if (kernel_task_prepare_user_return()) {
            riscv_signal_prepare_user_return(frame);
#if BOAROS_USER_SMP
            if (kernel_scheduler_user_service_active())
                kernel_scheduler_leave_user_service();
#endif
        }
        if (task->ptrace) kernel_ptrace_user_return(task, frame);
        if (__builtin_expect(task->rseq.pending, 0) &&
            kernel_rseq_resume(task, &frame->sepc))
            continue;
#if BOAROS_USER_SMP
        if (kernel_scheduler_user_return_pending()) continue;
#endif
        break;
    }
}

void riscv_trap_return_prepare(struct riscv_trap_frame *frame)
{
    uint64_t live_status;
    if ((frame->sstatus & RISCV_SSTATUS_SPP) == 0U) {
        if (__builtin_expect(kernel_task_user_return_has_work(kernel_cpu_current()), 0))
            riscv_user_return_slow(frame);
#if BOAROS_USER_SMP
        kernel_cpu_current()->user_returns++;
#endif
    } else if (frame->scause != 2U ||
               frame->sepc != (uintptr_t)riscv_timer_compare_continue) {
        /* The timer probe must return to startup before an idle handoff
         * can run a task that depends on that timer. */
        kernel_scheduler_prepare_idle_return();
    }
#if BOAROS_COST_DIAGNOSTICS
    if ((frame->sstatus & RISCV_SSTATUS_SPP) == 0U) kernel_cost_user_return();
#endif
    /* 切换、信号恢复和exec可改变实际FS；旧trap快照不能把Dirty写回已保存状态。 */
    __asm__ volatile("csrr %0, sstatus" : "=r"(live_status));
    frame->sstatus = (frame->sstatus & ~(RISCV_SSTATUS_FS_MASK | RISCV_SSTATUS_VS_MASK)) |
                     (live_status & (RISCV_SSTATUS_FS_MASK | RISCV_SSTATUS_VS_MASK));
    if (!(frame->sstatus & RISCV_SSTATUS_SPP)) kernel_cpu_account_user_return();
}

void riscv_trap_bad_return(struct riscv_trap_frame *frame)
{
    virt_uart_puts("BoarOS: invalid trap return sstatus=");
    virt_uart_put_hex(frame->sstatus);
    virt_uart_puts(" sepc=");
    virt_uart_put_hex(frame->sepc);
    virt_uart_putc('\n');

    sbi_shutdown();
}

/* Only the first user trampoline calls this. Clone preserves its syscall
 * number in the child frame; the initial process frame has a zero number. */
void riscv_bpf_first_return(struct riscv_trap_frame *frame)
{
    if(frame->a7==220 || frame->a7==435)
        kernel_bpf_trace_exit_pc(kernel_task_current(),frame->a7,0,kernel_task_current()->clone_arg0,0);
}

#if !BOAROS_COST_DIAGNOSTICS
static void riscv_trace_getpid_enter(struct kernel_task *caller,
    const struct riscv_trap_frame *frame)
{
    const uint64_t arguments[6]={frame->a0,frame->a1,frame->a2,frame->a3,frame->a4,frame->a5};
    kernel_bpf_trace_enter_slow(caller,LINUX_SYSCALL_GETPID,arguments);
}
#endif
