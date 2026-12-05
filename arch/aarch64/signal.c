#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/signal.h>
#include <arch/aarch64/sve.h>
#include <arch/task.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/rseq.h>
#include <kernel/signal.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <kernel/vdso.h>
#include <string.h>

enum {
    FPSIMD_MAGIC = 0x46508001, ESR_MAGIC = 0x45535201,
    SVE_MAGIC = 0x53564501, EXTRA_MAGIC = 0x45585401,
    SIGNAL_RECORD_BYTES = 4096, RECORD_ALIGN = 16,
};
struct signal_record { uint32_t magic, size; };
struct fpsimd_record {
    struct signal_record header;
    uint32_t fpsr, fpcr;
    uint64_t vector[32][2];
};
struct esr_record { struct signal_record header; uint64_t syndrome; };
struct sve_record {
    struct signal_record header;
    uint16_t vl, flags, reserved[2];
};
struct extra_record {
    struct signal_record header;
    uint64_t datap;
    uint32_t size, reserved[3];
};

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
};
struct signal_backtrace { uint64_t fp, lr; };
_Static_assert(offsetof(struct signal_prefix, fault_address) == 304, "arm64 signal mcontext");
_Static_assert(sizeof(struct signal_prefix) == 592, "arm64 signal reserved area");
_Static_assert(sizeof(struct fpsimd_record) == 528, "arm64 signal FP record");
_Static_assert(sizeof(struct sve_record) == RECORD_ALIGN, "arm64 SVE record header");
_Static_assert(sizeof(struct extra_record) == 32, "arm64 extra record");

uint64_t aarch64_user_minsigstksz(void)
{
    unsigned vl = aarch64_sve_max_vl();
    uint64_t extended = sizeof(struct signal_frame_data) + sizeof(struct extra_record) +
        sizeof(struct sve_record) + aarch64_sve_aligned_size(vl) + 3 * RECORD_ALIGN +
        sizeof(struct signal_backtrace);
    return extended > 5120U ? extended : 5120U;
}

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
    unsigned exception = (frame->user.esr >> 26) & 63U;
    int with_esr = delivery->info.code > 0 && (delivery->info.signal == 7 || delivery->info.signal == 11) &&
        (exception == 0x20 || exception == 0x24);
    size_t fixed = offsetof(struct signal_frame_data, esr) + (with_esr ? sizeof(data.esr) : 0);
    unsigned vl = task->fpu.sve_vl;
    size_t sve_size = vl ? sizeof(struct sve_record) +
        (task->fpu.sve_live ? aarch64_sve_aligned_size(vl) : 0) : 0;
    size_t frame_size = sizeof(struct signal_prefix) + SIGNAL_RECORD_BYTES;
    int extended = fixed + sve_size + RECORD_ALIGN > frame_size;
    if (extended) frame_size = fixed + sizeof(struct extra_record) + sve_size + 2 * RECORD_ALIGN;
    if (top < frame_size + sizeof(struct signal_backtrace)) bad_signal_frame();
    uint64_t backtrace = top - sizeof(struct signal_backtrace);
    uint64_t sp = backtrace - frame_size;
    if (!kernel_signal_stack_frame_valid(&data.prefix.stack, old_sp, delivery->flags, sp, top))
        bad_signal_frame();

    kernel_signal_encode_info(data.prefix.info, &delivery->info);
    data.prefix.mask[0] = delivery->restore_mask;
    if (delivery->info.code > 0 && (delivery->info.signal == 7 || delivery->info.signal == 11))
        data.prefix.fault_address = aarch64_untag_address(delivery->info.address);
    memcpy(data.prefix.registers, frame->user.x, sizeof(frame->user.x));
    data.prefix.sp = old_sp;
    data.prefix.pc = frame->user.pc;
    data.prefix.pstate = frame->user.pstate & aarch64_user_pstate_mask();
    aarch64_task_fp_save(&task->fpu);
    if (task->fpu.sve_live) aarch64_sve_sync_low_lanes(&task->fpu, 0);
    data.fpsimd.header = (struct signal_record){FPSIMD_MAGIC, sizeof(data.fpsimd)};
    data.fpsimd.fpcr = task->fpu.image->fpcr;
    data.fpsimd.fpsr = task->fpu.image->fpsr;
    memcpy(data.fpsimd.vector, task->fpu.image->vector, sizeof(data.fpsimd.vector));
    if (with_esr) {
        data.esr.header = (struct signal_record){ESR_MAGIC, sizeof(data.esr)};
        /* Some emulators sign-extend the 32-bit syndrome on MTE aborts. */
        data.esr.syndrome = frame->user.esr >> 32 == UINT32_MAX ? (uint32_t)frame->user.esr : frame->user.esr;
    }
    struct signal_backtrace record = {frame->user.x[29], frame->user.x[30]};
    write_frame(mm, sp, &data, fixed);
    static const unsigned char zeros[2 * RECORD_ALIGN];
    uint64_t cursor = sp + fixed;
    if (extended) {
        struct extra_record extra = {
            .header = {EXTRA_MAGIC, sizeof(extra)},
            .datap = cursor + sizeof(extra) + RECORD_ALIGN,
            .size = sve_size + RECORD_ALIGN,
        };
        write_frame(mm, cursor, &extra, sizeof(extra));
        write_frame(mm, cursor + sizeof(extra), zeros, RECORD_ALIGN);
        cursor = extra.datap;
    }
    size_t pad = 0;
    if (sve_size) {
        struct sve_record sve = { .header = {SVE_MAGIC, sve_size}, .vl = vl };
        write_frame(mm, cursor, &sve, sizeof(sve));
        cursor += sizeof(sve);
        if (task->fpu.sve_live) {
            size_t payload = aarch64_sve_payload_size(vl);
            write_frame(mm, cursor, aarch64_sve_data(&task->fpu), payload);
            cursor += payload;
            pad = aarch64_sve_aligned_size(vl) - payload;
        }
    }
    write_frame(mm, cursor, zeros, pad + RECORD_ALIGN);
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
    frame->user.pstate = data.prefix.pstate & ~AARCH64_PSTATE_TCO;
    if (aarch64_user_hwcap2() & AARCH64_HWCAP2_BTI)
        frame->user.pstate = (frame->user.pstate & ~(uint64_t)AARCH64_PSTATE_BTYPE) | AARCH64_PSTATE_BTYPE_CALL;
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
        unsigned signal = delivery.info.signal;
        if (!(delivery.flags & LINUX_SA_EXPOSE_TAGBITS) && delivery.info.code > 0 &&
            (signal == 4 || signal == 7 || signal == 8 || signal == 11 ||
             (signal == 5 && delivery.info.code != 1)))
            delivery.info.address = aarch64_untag_address(delivery.info.address);
        build_signal_frame(task, frame, &delivery);
    }
}

void aarch64_signal_restore(struct kernel_task *task, struct arch_trap_frame *frame)
{
    struct kernel_mm *mm;
    const uint64_t sp = frame->user.sp;
    uint64_t frame_address = kernel_user_access_address(sp);
    if (frame_address & 15U || frame_address >= ARCH_MMU_USER_LIMIT ||
        ARCH_MMU_USER_LIMIT - frame_address < sizeof(struct signal_prefix) + SIGNAL_RECORD_BYTES ||
        kernel_task_mm_borrow_mutable(task, &mm)) bad_signal_frame();
    struct signal_prefix prefix;
    read_frame(mm, sp, &prefix, sizeof(prefix));
    if (prefix.pstate & ~aarch64_user_pstate_mask()) bad_signal_frame();

    struct fpsimd_record fp;
    int fp_found = 0, esr_found = 0, extended = 0;
    uint64_t sve_at = 0;
    size_t sve_size = 0;
    uint64_t base = sp + sizeof(prefix);
    size_t limit = SIGNAL_RECORD_BYTES;
    unsigned offset = 0;
    for (;;) {
        struct signal_record record;
        if (offset > limit - RECORD_ALIGN) bad_signal_frame();
        read_frame(mm, base + offset, &record, sizeof(record));
        if (!record.magic && !record.size) break;
        if (!record.size || (record.size & 15U) || record.size > limit - offset)
            bad_signal_frame();
        if (record.magic == FPSIMD_MAGIC && record.size == sizeof(fp) && !fp_found && !extended) {
            read_frame(mm, base + offset, &fp, sizeof(fp));
            if (fp.header.magic != FPSIMD_MAGIC || fp.header.size != sizeof(fp)) bad_signal_frame();
            fp_found = 1;
        } else if (record.magic == ESR_MAGIC && record.size == sizeof(struct esr_record) && !esr_found && !extended)
            esr_found = 1;
        else if (record.magic == SVE_MAGIC && !sve_at && task->fpu.sve_vl) {
            sve_at = base + offset;
            sve_size = record.size;
        } else if (record.magic == EXTRA_MAGIC && !extended && task->fpu.sve_vl &&
                   record.size == sizeof(struct extra_record) && limit - offset - record.size >= RECORD_ALIGN) {
            struct extra_record extra;
            struct signal_record end;
            read_frame(mm, base + offset, &extra, sizeof(extra));
            read_frame(mm, base + offset + record.size, &end, sizeof(end));
            uint64_t next = base + offset + record.size + RECORD_ALIGN;
            uint64_t next_address = kernel_user_access_address(next);
            if (end.magic || end.size || extra.datap != next || (extra.size & 15U) || extra.size < RECORD_ALIGN ||
                extra.size > sizeof(struct sve_record) + aarch64_sve_aligned_size(task->fpu.sve_vl) + RECORD_ALIGN ||
                next_address >= ARCH_MMU_USER_LIMIT || extra.size > ARCH_MMU_USER_LIMIT - next_address) bad_signal_frame();
            base = next;
            limit = extra.size;
            offset = 0;
            extended = 1;
            continue;
        } else bad_signal_frame();
        offset += record.size;
    }
    int sve_live = 0;
    if (sve_at) {
        struct sve_record sve;
        read_frame(mm, sve_at, &sve, sizeof(sve));
        if (sve.header.magic != SVE_MAGIC || sve.header.size != sve_size ||
            sve.vl != task->fpu.sve_vl || sve.flags) bad_signal_frame();
        sve_live = sve_size != sizeof(sve);
        if (sve_live) {
            if (sve_size < sizeof(sve) + aarch64_sve_aligned_size(sve.vl) || aarch64_sve_reserve(task))
                bad_signal_frame();
            read_frame(mm, sve_at + sizeof(sve), aarch64_sve_data(&task->fpu), aarch64_sve_payload_size(sve.vl));
        }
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
    task->fpu.sve_live = sve_live;
    if (sve_live) aarch64_sve_sync_low_lanes(&task->fpu, 1);
}
