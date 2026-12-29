#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/tagged.h>
#include <arch/aarch64/signal.h>
#include <arch/aarch64/sve.h>
#include <arch/task.h>
#include <kernel/accounting.h>
#include <kernel/bpf.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/ptrace.h>
#include <kernel/rseq.h>
#include <kernel/signal.h>
#include <kernel/syscall_fast.h>
#include <kernel/task_state.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <platform/aarch64_virt.h>

void aarch64_dispatch_device_irq(void)
{
    kernel_scheduler_prepare_idle_return();
}

void aarch64_dispatch_timer(uint64_t now, uint64_t elapsed, int from_user)
{
    aarch64_pmu_tick();
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (__builtin_expect(cpu->bpf_trace_pending,0)) kernel_bpf_trace_drain(cpu);
    struct kernel_cpu_account_scope accounting __attribute__((cleanup(kernel_cpu_account_trap_end)));
    kernel_cpu_account_trap_begin(&accounting, 0, 1);
#if BOAROS_MAX_CPUS > 1
    const int boot_cpu = kernel_cpu_current()->logical_id == 0;
#else
    const int boot_cpu = 1;
#endif
    if (elapsed) {
        if (boot_cpu) {
            kernel_tick_advance(elapsed);
            kernel_time_update_coarse();
            kernel_console_poll_input();
        }
        kernel_scheduler_charge_ticks(elapsed, from_user);
    }
    if ((boot_cpu && kernel_scheduler_expire_deadlines(now)) || kernel_scheduler_on_tick(elapsed))
        __builtin_trap();
}

static inline void finish_user_syscall(struct kernel_task *task, struct arch_trap_frame *frame,
    uint64_t number, uint64_t arg0, int64_t value, bool allow_restart)
{
    /* A tracer can attach while a file operation sleeps. */
    kernel_bpf_trace_exit(task, number, value, arg0);
    uint64_t original_x0 = frame->user.x[0];
    frame->user.x[0] = value;
    if (__builtin_expect(task->ptrace != NULL, 0))
        kernel_ptrace_syscall_exit(task, frame, number);
    if (allow_restart && value == -KERNEL_ERESTARTSYS &&
        (int64_t)frame->user.x[0] == -KERNEL_ERESTARTSYS) {
        /* ELR already points beyond SVC. Preserve arguments and retry at SVC. */
        frame->user.pc -= 4;
        frame->user.x[0] = original_x0;
        frame->user.pstate = aarch64_debug_step_pstate(&task->arch, frame->user.pstate);
        kernel_signal_note_syscall_restart(task);
    }
}

static void dispatch_user_syscall(struct kernel_task *task, struct arch_trap_frame *frame)
{
#if BOAROS_USER_SMP
    kernel_cpu_current()->syscall_dispatches++;
#endif
    struct kernel_ptrace_state *tracer = __atomic_load_n(&task->ptrace, __ATOMIC_ACQUIRE);
    if (__builtin_expect(tracer != NULL, 0) && !kernel_ptrace_syscall_enter(task, frame))
        return;
#if !BOAROS_COST_DIAGNOSTICS
    if (aarch64_user_syscall_frame_valid(&frame->user)) {
        uint64_t number = (uint32_t)frame->user.x[8];
        if (kernel_syscall_can_query_flags(task,tracer!=NULL,number,frame->user.x[1])) {
            uint64_t arg0=frame->user.x[0];
            int64_t value=kernel_files_current_flags(&task->files,arg0,frame->user.x[1]);
            finish_user_syscall(task,frame,number,arg0,value,false);
            return;
        }
        if (kernel_syscall_can_direct_io(task, tracer != NULL, number)) {
            uint64_t arg0 = frame->user.x[0];
            int64_t value = kernel_syscall_direct_io(task, number, frame->user.x);
            finish_user_syscall(task, frame, number, arg0, value, true);
            return;
        }
        if (kernel_syscall_can_direct_clock(task, tracer != NULL, number)) {
            struct kernel_syscall_result clock;
            if (kernel_syscall_read_clock(task, number, (int32_t)frame->user.x[0],
                                          frame->user.x[1], &clock)) __builtin_trap();
            finish_user_syscall(task, frame, number, frame->user.x[0], clock.value, false);
            return;
        }
        kernel_pid_t pid;
        if (kernel_syscall_try_unobserved_identity(task, tracer != NULL, number, &pid)) {
            finish_user_syscall(task, frame, number, frame->user.x[0], pid, false);
            return;
        }
    }
#endif
    struct kernel_syscall_request request;
    struct kernel_syscall_result result;
    if (!aarch64_user_syscall_request(&frame->user, &request) ||
        kernel_syscall_dispatch(task, &request, &result) != KERNEL_SYSCALL_STATUS_OK)
        __builtin_trap();
    uint64_t *a = request.arguments;
    switch (result.action) {
    case KERNEL_SYSCALL_ACTION_RETURN:
    case KERNEL_SYSCALL_ACTION_RETURN_FINAL:
        break;
    case KERNEL_SYSCALL_ACTION_EXIT:
        kernel_user_thread_exit(KERNEL_THREAD_EXIT_SYSCALL, result.value, 0);
    case KERNEL_SYSCALL_ACTION_EXIT_GROUP:
        kernel_user_group_exit(KERNEL_THREAD_EXIT_SYSCALL, result.value, 0);
        __builtin_unreachable();
    case KERNEL_SYSCALL_ACTION_YIELD:
        if (kernel_scheduler_yield_current()) __builtin_trap();
        result.value = 0;
        break;
    case KERNEL_SYSCALL_ACTION_CLONE:
        if (arch_process_clone_current(frame, a[0], a[1], 0, a[2], a[3], a[4],
                a[2], NULL, 0, -1, &result.value)) __builtin_trap();
        break;
    case KERNEL_SYSCALL_ACTION_CLONE3:
        if (kernel_clone3_current(frame, task, &request, &result.value)) __builtin_trap();
        break;
    case KERNEL_SYSCALL_ACTION_WAIT4:
        if (kernel_scheduler_wait4_current((int32_t)a[0], a[1], a[2], a[3], &result.value))
            __builtin_trap();
        break;
    case KERNEL_SYSCALL_ACTION_WAITID:
        if (kernel_scheduler_waitid_current((int32_t)a[0], (int32_t)a[1], a[2],
                (uint32_t)a[3], a[4], &result.value)) __builtin_trap();
        break;
    case KERNEL_SYSCALL_ACTION_EXEC:
        if (kernel_scheduler_exec_commit()) __builtin_trap();
        kernel_bpf_trace_exit(task, request.number, 0, a[0]);
        if (task->ptrace) kernel_ptrace_syscall_exit(task, frame, request.number);
        return;
    case KERNEL_SYSCALL_ACTION_SIGNAL_RETURN:
        aarch64_signal_restore(task, frame);
        kernel_bpf_trace_exit(task, request.number, (int64_t)frame->user.x[0], a[0]);
        if (task->ptrace) kernel_ptrace_syscall_exit(task, frame, request.number);
        return;
    default:
        __builtin_trap();
    }
    finish_user_syscall(task, frame, request.number, a[0], result.value,
        result.action != KERNEL_SYSCALL_ACTION_RETURN_FINAL);
}

static int emulate_user_mrs(struct kernel_task *task, struct aarch64_user_frame *frame, unsigned exception)
{
    unsigned crm, op2, rt;
    if (exception == 0x18) {
        /* FEAT_IDST reports Op0, Op1, CRn and direction in the syndrome.
         * Only accept MRS S3_0_C0_Cm_op2, never writes or other sysregs. */
        const unsigned mask = (3U << 20) | (7U << 14) | (15U << 10) | 1U;
        if ((frame->esr & mask) != ((3U << 20) | 1U)) return 0;
        crm = (frame->esr >> 1) & 15U;
        op2 = (frame->esr >> 17) & 7U;
        rt = (frame->esr >> 5) & 31U;
    } else {
        uint32_t instruction;
        enum kernel_mm_status status = kernel_mm_try_read_user_instruction(&task->mm, frame->pc, &instruction);
        /* An editor temporarily closed pin admission. Leave PC unchanged
         * so the instruction can retry after the edit. */
        if (status == KERNEL_MM_STATUS_CONFLICT) return 1;
        if (status || (instruction & 0xfffff000U) != 0xd5380000U) return 0;
        crm = (instruction >> 8) & 15U;
        op2 = (instruction >> 5) & 7U;
        rt = instruction & 31U;
    }

    uint64_t value;
    if (!aarch64_user_id_register(crm, op2, &value)) return 0;
    if (rt != 31) frame->x[rt] = value; /* Rt == 31 is XZR, not SP. */
    frame->pc += sizeof(uint32_t);
    /* The emulated instruction retired. Leave a pending step at the new PC. */
    frame->pstate &= ~(uint64_t)(AARCH64_PSTATE_BTYPE | AARCH64_PSTATE_SS);
    return 1;
}

static int restart_user_mops(struct aarch64_user_frame *user)
{
    enum { SET = 1U << 24, EPILOGUE = 1U << 18, WRONG_OPTION = 1U << 17, OPTION_A = 1U << 16 };
    uint64_t esr = user->esr;
    unsigned dst = (esr >> 10) & 31U, src = (esr >> 5) & 31U, count = esr & 31U;
    int is_set = (esr & SET) != 0;
    unsigned rewind = (esr & EPILOGUE) ? 8U : 4U;
    if (!(aarch64_user_hwcap2() & AARCH64_HWCAP2_MOPS) || user->pc < rewind ||
        dst == 31 || count == 31 || (!is_set && src == 31)) return 0;

    /* The syndrome describes this CPU's option. A mismatch means the
     * incoming registers use the other option's format. */
    int option_a = ((esr & OPTION_A) != 0) ^ ((esr & WRONG_OPTION) != 0);
    uint64_t remaining = user->x[count];
    if (option_a && (is_set || (remaining >> 63))) {
        /* Forward option A holds end pointers and a negated length. */
        user->x[dst] += remaining;
        if (!is_set) user->x[src] += remaining;
        user->x[count] = -remaining;
    } else if (!option_a && !is_set && (user->pstate & (UINT64_C(1) << 31))) {
        /* Backward option B holds end pointers and a positive length. */
        user->x[dst] -= remaining;
        user->x[src] -= remaining;
    }
    user->pc -= rewind;
    return 1;
}

static void dispatch_user_exception(struct kernel_task *task, struct arch_trap_frame *frame)
{
    unsigned exception = (frame->user.esr >> 26) & 0x3f;
    if (exception == 0x15) {
        if (aarch64_debug_flags(&task->arch) & AARCH64_DEBUG_REPLAY) aarch64_hwdebug_step_done(task);
        if (task->fpu.sme.buffer) aarch64_sme_syscall(&task->fpu);
        if (task->fpu.sve_live) aarch64_sve_syscall(&task->fpu);
        dispatch_user_syscall(task, frame);
        return;
    }
    if (exception == 0x19 && aarch64_sve_first_use(task)) return;
    if (exception == 0x1d && aarch64_sme_first_use(task, frame->user.esr)) return;
    if (exception == 0x27 && restart_user_mops(&frame->user)) return;
    if ((exception == 0 || exception == 0x18) && emulate_user_mrs(task, &frame->user, exception)) return;
    if (exception == 0x30 || exception == 0x34) { /* EL0 address breakpoint or watchpoint */
        aarch64_hwdebug_hit(task, frame, exception == 0x34);
        return;
    }
    if (exception == 0x32) { /* Software-step exception taken from EL0. */
        if (aarch64_debug_flags(&task->arch) & AARCH64_DEBUG_REPLAY) aarch64_hwdebug_step_done(task);
        if (aarch64_debug_single_step(&task->arch)) {
            frame->user.pstate |= AARCH64_PSTATE_SS;
            kernel_signal_force_fault(task, 5, 2, frame->user.pc); /* SIGTRAP/TRAP_TRACE */
        }
        return;
    }
    if (exception == 0x24 && (frame->user.esr & 63U) == 0x11) {
        /* For MTE2 the top nibble of FAR is unspecified. Preserve its
         * logical tag for SA_EXPOSE_TAGBITS, and canonicalize the rest. */
        uint64_t far = frame->user.far;
        const uint64_t tag_mask = UINT64_C(15) << 56;
        kernel_signal_force_fault(task, 11, 9, (aarch64_untag_address(far) & ~tag_mask) | (far & tag_mask));
        return;
    }

    uint64_t address;
    uint32_t access;
    if (aarch64_user_fault_request(&frame->user, &address, &access)) {
        enum kernel_mm_status status = kernel_scheduler_resolve_current_user_fault(address, access);
        if (status == KERNEL_MM_STATUS_OK) return;
        if (status == KERNEL_MM_STATUS_NO_MEMORY)
            kernel_user_thread_exit(KERNEL_THREAD_EXIT_RESOURCE, KERNEL_THREAD_RESOURCE_NO_MEMORY, address);
        if (status == KERNEL_MM_STATUS_BUS_FAULT)
            kernel_signal_force_fault(task, 7, 2, frame->user.far);
        else if (status == KERNEL_MM_STATUS_NOT_MAPPED || status == KERNEL_MM_STATUS_ACCESS ||
                 status == KERNEL_MM_STATUS_ADDRESS_SPACE)
            kernel_signal_force_fault(task, 11, status == KERNEL_MM_STATUS_NOT_MAPPED ? 1 : 2, frame->user.far);
        else
            __builtin_trap();
        return;
    }
    if (exception == 0x20 || exception == 0x24)
        kernel_signal_force_fault(task, 11, 1, frame->user.far);
    else if (exception == 0x22 || exception == 0x26)
        kernel_signal_force_fault(task, 7, 1, frame->user.far);
    else if (exception == 0x3c)
        kernel_signal_force_fault(task, 5, 1, frame->user.pc);
    else if (exception == 0x1c) /* FEAT_FPAC */
        kernel_signal_force_fault(task, 4, 2, frame->user.pc);
    else if (exception == 0x2d) /* Guarded control-stack check */
        kernel_signal_force_fault(task, 11, 10, frame->user.pc);
    else
        kernel_signal_force_fault(task, 4, 1, frame->user.pc);
}

static __attribute__((noinline)) void aarch64_user_return_slow(struct kernel_task *task,
    struct arch_trap_frame *frame)
{
    if (__builtin_expect(task->rseq.pending &&
                         !kernel_task_user_return_has_other_work(kernel_cpu_current()), 1)) {
        if (!kernel_rseq_resume(task, &frame->user.pc) &&
            !kernel_task_user_return_has_work(kernel_cpu_current()))
            return;
    }
    if (task->ptrace) kernel_ptrace_user_return(task, frame);
    for (;;) {
        if (kernel_task_prepare_user_return()) {
            aarch64_signal_prepare_return(task, frame);
#if BOAROS_USER_SMP
            if (kernel_scheduler_user_service_active()) kernel_scheduler_leave_user_service();
#endif
        }
        if (task->ptrace) kernel_ptrace_user_return(task, frame);
        if (task->rseq.pending && kernel_rseq_resume(task, &frame->user.pc)) continue;
#if BOAROS_USER_SMP
        if (kernel_scheduler_user_return_pending()) continue;
#endif
        break;
    }
}

_Noreturn void aarch64_scheduler_user_start(void)
{
    kernel_scheduler_switch_finish();
    struct kernel_task *task = kernel_task_current();
    if (!task || !task->arch.user_mode || arch_interrupt_is_enabled()) __builtin_trap();
    struct arch_trap_frame *frame = (void *)(task->stack_high - ARCH_TRAP_FRAME_SIZE);
    if (frame->task != (uintptr_t)task) __builtin_trap();
    for (;;) {
        if (__builtin_expect(task->arch.mte_async_fault, 0) && !task->signal_fault.signal) {
            task->arch.mte_async_fault = 0;
            kernel_signal_force_fault(task, 11, 8, 0);
        }
        if (__builtin_expect(kernel_task_user_return_has_work(kernel_cpu_current()), 0))
            aarch64_user_return_slow(task, frame);
#if BOAROS_USER_SMP
        kernel_cpu_current()->user_returns++;
#endif
        kernel_cpu_account_user_return();
        if (kernel_cpu_current()->fpsimd_owner != task->fpu.image)
            arch_fpu_switch(NULL, &task->fpu);
        unsigned debug_flags = aarch64_debug_flags(&task->arch);
        if (__builtin_expect(debug_flags & (AARCH64_DEBUG_MONITOR | AARCH64_DEBUG_PERF | AARCH64_DEBUG_REPLAY), 0))
            debug_flags = aarch64_hwdebug_prepare(task, debug_flags);
        /* Scheduling and exec install the task's root before it can return. */
#if BOAROS_LOCK_DEBUG
        if (arch_mmu_current_context() != arch_thread_mm(&task->arch)) __builtin_trap();
#endif
        aarch64_user_enter_current(&frame->user, debug_flags);
        kernel_cpu_account_user_trap_begin();
        if (__builtin_expect(kernel_cpu_current()->mte_user_control & AARCH64_PR_MTE_TCF_ASYNC, 0))
            aarch64_mte_capture_user_fault(task);
#if BOAROS_USER_SMP
        kernel_cpu_current()->user_traps++;
#endif
        if (frame->user.esr == (uint64_t)AARCH64_USER_IRQ_SYNDROME) {
#if BOAROS_USER_SMP
            kernel_cpu_current()->user_local_interrupts++;
#endif
            aarch64_virt_handle_irq(frame, frame->user.pc);
        } else
            dispatch_user_exception(task, frame);
    }
}
