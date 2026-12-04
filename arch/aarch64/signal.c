#include <arch/aarch64/features.h>
#include <arch/aarch64/signal.h>
#include <arch/task.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/rseq.h>
#include <kernel/signal.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <kernel/vdso.h>
#include <string.h>

enum { FPSIMD_MAGIC = 0x46508001, ESR_MAGIC = 0x45535201, SIGNAL_RECORD_BYTES = 4096 };
struct signal_record { uint32_t magic, size; };
struct fpsimd_record {
    struct signal_record header;
    uint32_t fpsr, fpcr;
    uint64_t vector[32][2];
};
struct esr_record { struct signal_record header; uint64_t syndrome; };

/* Linux AArch64 ucontext up to the reserved extension area. */
struct signal_prefix {
    unsigned char info[128];
    uint64_t flags, link;
    struct kernel_signal_stack stack;
    uint64_t mask[16];
    _Alignas(16) uint64_t fault_address;
    uint64_t registers[31], sp, pc, pstate;
};
struct signal_frame_data {
    struct signal_prefix prefix;
    struct fpsimd_record fpsimd;
    struct esr_record esr;
    uint64_t end[2];
};
struct signal_backtrace { uint64_t fp, lr; };
_Static_assert(offsetof(struct signal_prefix, fault_address) == 304, "arm64 signal mcontext");
_Static_assert(sizeof(struct signal_prefix) == 592, "arm64 signal reserved area");
_Static_assert(sizeof(struct fpsimd_record) == 528, "arm64 signal FP record");

void aarch64_fpsimd_save(struct aarch64_fpsimd_state *);

static _Noreturn void bad_signal_frame(void)
{
    kernel_user_group_exit(KERNEL_THREAD_EXIT_SIGNAL, 11, 1);
    __builtin_unreachable();
}

static void write_frame(struct kernel_mm *mm, uint64_t address, const void *data, size_t size)
{
    size_t copied;
    if (kernel_copy_to_user(mm, address, data, size, &copied) || copied != size) bad_signal_frame();
}

static void read_frame(struct kernel_mm *mm, uint64_t address, void *data, size_t size)
{
    size_t copied;
    if (kernel_copy_from_user(mm, data, address, size, &copied) || copied != size) bad_signal_frame();
}

static void build_signal_frame(struct kernel_task *task, struct arch_trap_frame *frame,
                               const struct kernel_signal_delivery *delivery)
{
    struct signal_frame_data data = {0};
    struct kernel_mm *mm;
    uint64_t restorer = delivery->restorer;
    if (kernel_task_mm_borrow_mutable(task, &mm))
        bad_signal_frame();
    if (!(delivery->flags & LINUX_SA_RESTORER)) {
        uint64_t vdso;
        if (kernel_mm_vdso_address(mm, &vdso)) bad_signal_frame();
        restorer = vdso + KERNEL_VDSO_RESTORER_OFFSET;
    }
    uint64_t old_sp = frame->user.sp;
    uint64_t top = kernel_signal_stack_prepare(task, old_sp, delivery->flags, &data.prefix.stack) & ~15UL;
    const uint64_t reserved = sizeof(struct signal_prefix) + SIGNAL_RECORD_BYTES;
    if (top < reserved + sizeof(struct signal_backtrace)) bad_signal_frame();
    uint64_t backtrace = top - sizeof(struct signal_backtrace);
    uint64_t sp = backtrace - reserved;
    if (!kernel_signal_stack_frame_valid(&data.prefix.stack, old_sp, delivery->flags, sp, top))
        bad_signal_frame();

    kernel_signal_encode_info(data.prefix.info, &delivery->info);
    data.prefix.mask[0] = delivery->restore_mask;
    if (delivery->info.code > 0 && (delivery->info.signal == 7 || delivery->info.signal == 11))
        data.prefix.fault_address = delivery->info.address;
    memcpy(data.prefix.registers, frame->user.x, sizeof(frame->user.x));
    data.prefix.sp = old_sp;
    data.prefix.pc = frame->user.pc;
    data.prefix.pstate = frame->user.pstate & aarch64_user_pstate_mask();
    if (kernel_cpu_current()->fpsimd_owner == task->fpu.image)
        aarch64_fpsimd_save(task->fpu.image);
    data.fpsimd.header = (struct signal_record){FPSIMD_MAGIC, sizeof(data.fpsimd)};
    data.fpsimd.fpcr = task->fpu.image->fpcr;
    data.fpsimd.fpsr = task->fpu.image->fpsr;
    memcpy(data.fpsimd.vector, task->fpu.image->vector, sizeof(data.fpsimd.vector));
    unsigned exception = frame->user.esr >> 26;
    if (delivery->info.code > 0 && (delivery->info.signal == 7 || delivery->info.signal == 11) &&
        (exception == 0x20 || exception == 0x24)) {
        data.esr.header = (struct signal_record){ESR_MAGIC, sizeof(data.esr)};
        data.esr.syndrome = frame->user.esr;
    }
    struct signal_backtrace record = {frame->user.x[29], frame->user.x[30]};
    write_frame(mm, sp, &data, sizeof(data));
    write_frame(mm, backtrace, &record, sizeof(record));
    frame->user.x[0] = delivery->info.signal;
    if (delivery->flags & LINUX_SA_SIGINFO) {
        frame->user.x[1] = sp;
        frame->user.x[2] = sp + sizeof(data.prefix.info);
    }
    frame->user.x[29] = backtrace;
    frame->user.x[30] = restorer;
    frame->user.sp = sp;
    frame->user.pc = delivery->handler;
    frame->user.pstate = data.prefix.pstate;
    kernel_signal_stack_delivered(task);
}

void aarch64_signal_prepare_return(struct kernel_task *task, struct arch_trap_frame *frame)
{
    struct kernel_signal_delivery delivery;
    enum kernel_signal_restart restart;
    enum kernel_signal_select_result selected = kernel_signal_prepare_user_return(task, &delivery, &restart);
    if (selected == KERNEL_SIGNAL_SELECT_EXIT)
        kernel_user_thread_exit(delivery.exit_reason, delivery.exit_status, delivery.exit_detail);
    if (restart == KERNEL_SIGNAL_RESTART_BLOCK) frame->user.x[8] = 128;
    if (restart == KERNEL_SIGNAL_RESTART_INTERRUPTED) {
        frame->user.pc += 4;
        frame->user.x[0] = (uint64_t)(int64_t)-KERNEL_EINTR;
    }
    if (selected == KERNEL_SIGNAL_SELECT_HANDLER) {
        if (task->rseq.address) kernel_rseq_signal(task, &frame->user.pc, delivery.info.signal);
        build_signal_frame(task, frame, &delivery);
    }
}

void aarch64_signal_restore(struct kernel_task *task, struct arch_trap_frame *frame)
{
    struct kernel_mm *mm;
    const uint64_t sp = frame->user.sp;
    if (sp & 15U || sp >= ARCH_MMU_USER_LIMIT ||
        ARCH_MMU_USER_LIMIT - sp < sizeof(struct signal_prefix) + SIGNAL_RECORD_BYTES ||
        kernel_task_mm_borrow_mutable(task, &mm)) bad_signal_frame();
    struct signal_prefix prefix;
    read_frame(mm, sp, &prefix, sizeof(prefix));
    if (prefix.pstate & ~aarch64_user_pstate_mask()) bad_signal_frame();

    struct fpsimd_record fp;
    int fp_found = 0, esr_found = 0;
    const uint64_t base = sp + sizeof(prefix);
    unsigned offset = 0;
    for (;;) {
        struct signal_record record;
        if (offset > SIGNAL_RECORD_BYTES - 16) bad_signal_frame();
        read_frame(mm, base + offset, &record, sizeof(record));
        if (!record.magic && !record.size) break;
        if (!record.size || (record.size & 15U) || record.size > SIGNAL_RECORD_BYTES - offset)
            bad_signal_frame();
        if (record.magic == FPSIMD_MAGIC && record.size == sizeof(fp) && !fp_found) {
            read_frame(mm, base + offset, &fp, sizeof(fp));
            if (fp.header.magic != FPSIMD_MAGIC || fp.header.size != sizeof(fp)) bad_signal_frame();
            fp_found = 1;
        } else if (record.magic == ESR_MAGIC && record.size == sizeof(struct esr_record) && !esr_found)
            esr_found = 1;
        else bad_signal_frame();
        offset += record.size;
    }
    if (!fp_found || kernel_signal_update_blocked(task, LINUX_SIG_SETMASK, &prefix.mask[0], NULL))
        bad_signal_frame();
    if (kernel_signal_stack_update(task, &prefix.stack, NULL, prefix.sp)) bad_signal_frame();
    kernel_signal_clear_syscall_restart(task);
    memcpy(frame->user.x, prefix.registers, sizeof(frame->user.x));
    frame->user.sp = prefix.sp;
    frame->user.pc = prefix.pc;
    frame->user.pstate = prefix.pstate;
    aarch64_user_forget_fpsimd(task->fpu.image);
    memcpy(task->fpu.image->vector, fp.vector, sizeof(fp.vector));
    task->fpu.image->fpsr = fp.fpsr;
    task->fpu.image->fpcr = fp.fpcr;
}
