#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/signal.h>
#include <arch/aarch64/sme.h>
#include <arch/aarch64/sve.h>
#include <arch/task.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/ptrace.h>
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
    SVE_SIG_FLAG_SM = 1,
    TPIDR2_MAGIC = 0x54504902, ZA_MAGIC = 0x54366345, ZT_MAGIC = 0x5a544e01,
    FPMR_MAGIC = 0x46504d52,
    GCS_MAGIC = 0x47435300,
    SIGNAL_FRAME_MAX = 256 * 1024,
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
struct scalar_record { struct signal_record header; uint64_t value; };
struct gcs_record { struct signal_record header; uint64_t pointer, mode, reserved; };
struct za_record { struct signal_record header; uint16_t vl, reserved[3]; };
struct zt_record { struct signal_record header; uint16_t nregs, reserved[3]; };
_Static_assert(sizeof(struct scalar_record) == RECORD_ALIGN, "arm64 scalar signal record");
_Static_assert(sizeof(struct gcs_record) == 32, "arm64 control-stack signal record");
_Static_assert(sizeof(struct za_record) == RECORD_ALIGN, "arm64 ZA record header");
_Static_assert(sizeof(struct zt_record) == RECORD_ALIGN, "arm64 ZT record header");
struct extra_record {
    struct signal_record header;
    uint64_t datap;
    uint32_t size, reserved[3];
};
struct signal_payload {
    const struct signal_record *header;
    const void *data;
    size_t bytes;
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
    size_t matrix_size = 0;
    unsigned svl = aarch64_sme_max_vl();
    if (svl) {
        if (svl > vl) vl = svl;
        matrix_size = sizeof(struct scalar_record) + sizeof(struct za_record) + (size_t)svl * svl;
        if (aarch64_sme_has_zt0()) matrix_size += sizeof(struct zt_record) + AARCH64_ZT0_BYTES;
    }
    size_t fpmr_size = aarch64_user_hwcap2() & AARCH64_HWCAP2_FPMR ? sizeof(struct scalar_record) : 0;
    size_t gcs_size = aarch64_mmu_gcs_available() ? sizeof(struct gcs_record) : 0;
    uint64_t extended = sizeof(struct signal_frame_data) + sizeof(struct extra_record) +
        sizeof(struct sve_record) + aarch64_sve_aligned_size(vl) + matrix_size + fpmr_size + 3 * RECORD_ALIGN +
        sizeof(struct signal_backtrace) + gcs_size;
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

static void push_gcs_signal(struct kernel_task *task, uint64_t pointer, uint64_t restorer)
{
    /* The saved pointer addresses the cap. The handler RET consumes the
     * trampoline record immediately below it. */
    if (pointer < BOAROS_PAGE_SIZE + sizeof(uint64_t) ||
        aarch64_gcs_write(task, pointer - sizeof(uint64_t), restorer) ||
        aarch64_gcs_write(task, pointer, pointer & ~BOAROS_PAGE_MASK))
        bad_signal_frame();
    aarch64_gcs_set_thread_pointer(task, pointer - sizeof(uint64_t));
}

static void restore_gcs_signal(struct kernel_task *task, struct kernel_mm *mm, uint64_t record_address)
{
    struct aarch64_gcs_state *state = &task->arch.gcs;
    if (record_address) {
        struct gcs_record record;
        read_frame(mm, record_address, &record, sizeof(record));
        uint64_t mode = record.mode & AARCH64_GCS_ENABLE ? record.mode : 0;
        if (record.header.magic != GCS_MAGIC || record.header.size != sizeof(record) ||
            (record.mode & ~(uint64_t)AARCH64_GCS_MODE_MASK) ||
            (((record.mode ^ state->mode) | (mode ^ state->mode)) & state->locked) ||
            ((record.mode & AARCH64_GCS_ENABLE) && !(state->mode & AARCH64_GCS_ENABLE)))
            bad_signal_frame();
        aarch64_gcs_set_thread_pointer(task, record.pointer);
        aarch64_gcs_set_thread_mode(task, mode);
    }
    if (state->mode & AARCH64_GCS_ENABLE) {
        uint64_t pointer = aarch64_gcs_user_pointer(), cap;
        aarch64_gcs_sync_memory();
        read_frame(mm, pointer, &cap, sizeof(cap));
        if (cap != (pointer & ~BOAROS_PAGE_MASK) || aarch64_gcs_write(task, pointer, 0))
            bad_signal_frame();
        aarch64_gcs_set_thread_pointer(task, pointer + sizeof(uint64_t));
    }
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
    struct arch_fpu_state *fpu = &task->fpu;
    aarch64_task_fp_save(fpu);
    unsigned vl = fpu->sve_vl, sve_flags = 0;
    void *vector = fpu->sve_live ? aarch64_sve_data(fpu) : NULL;
    if (vector) aarch64_sve_sync_low_lanes(fpu, 0);
    struct aarch64_sme_state *sme = &fpu->sme;
    if (sme->svcr & AARCH64_SVCR_SM) {
        vl = sme->vl;
        sve_flags = SVE_SIG_FLAG_SM;
        vector = aarch64_sme_streaming_data(sme);
        aarch64_sve_transfer_low_lanes(fpu->image, vector, vl, 0);
    }
    struct sve_record sve = {
        .header = {SVE_MAGIC, sizeof(sve) + (vector ? aarch64_sve_aligned_size(vl) : 0)},
        .vl = vl, .flags = sve_flags,
    };
    struct signal_payload payload[6];
    unsigned count = 0;
    if (vl || sme->vl)
        payload[count++] = (struct signal_payload){&sve.header, vector, vector ? aarch64_sve_payload_size(vl) : 0};
    struct scalar_record tpidr2 = { .header = {TPIDR2_MAGIC, sizeof(tpidr2)}, .value = sme->tpidr2 };
    size_t za_bytes = (sme->svcr & AARCH64_SVCR_ZA) ? (size_t)sme->vl * sme->vl : 0;
    struct za_record za = { .header = {ZA_MAGIC, sizeof(za) + za_bytes}, .vl = sme->vl };
    struct zt_record zt = { .header = {ZT_MAGIC, sizeof(zt) + AARCH64_ZT0_BYTES}, .nregs = 1 };
    if (sme->vl) {
        payload[count++] = (struct signal_payload){&tpidr2.header, NULL, 0};
        payload[count++] = (struct signal_payload){&za.header, za_bytes ? aarch64_sme_za_data(sme) : NULL, za_bytes};
        if (za_bytes && aarch64_sme_has_zt0())
            payload[count++] = (struct signal_payload){&zt.header, aarch64_sme_zt_data(sme), AARCH64_ZT0_BYTES};
    }
    struct scalar_record fpmr = { .header = {FPMR_MAGIC, sizeof(fpmr)}, .value = fpu->fpmr };
    if (fpu->has_fpmr) payload[count++] = (struct signal_payload){&fpmr.header, NULL, 0};
    uint64_t gcs_mode = task->arch.gcs.mode;
    int gcs_active = (gcs_mode & AARCH64_GCS_ENABLE) != 0;
    uint64_t gcs_pointer = gcs_active ? aarch64_gcs_user_pointer() : task->arch.gcs.pointer;
    if (gcs_active && gcs_pointer < 2 * sizeof(uint64_t)) bad_signal_frame();
    struct gcs_record gcs = { .header = {GCS_MAGIC, sizeof(gcs)}, .mode = gcs_mode,
        .pointer = gcs_pointer - (gcs_active ? sizeof(uint64_t) : 0) };
    if (gcs_pointer)
        payload[count++] = (struct signal_payload){&gcs.header, &gcs.mode, 2 * sizeof(uint64_t)};
    size_t frame_size = sizeof(struct signal_prefix) + SIGNAL_RECORD_BYTES;
    size_t inline_limit = frame_size - sizeof(struct extra_record) - RECORD_ALIGN;
    size_t end = fixed, extra_at = 0;
    for (unsigned i = 0; i < count; ++i) {
        size_t record_size = payload[i].header->size;
        if (!extra_at && record_size > inline_limit - end) {
            extra_at = end;
            end += sizeof(struct extra_record) + RECORD_ALIGN;
        }
        end += record_size;
    }
    end += RECORD_ALIGN;
    if (end > frame_size) frame_size = end;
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
    data.prefix.pstate = frame->user.pstate & (aarch64_user_pstate_mask() | AARCH64_PSTATE_SS);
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
    for (unsigned i = 0; i < count; ++i) {
        if (extra_at && cursor == sp + extra_at) {
            struct extra_record extra = {
                .header = {EXTRA_MAGIC, sizeof(extra)},
                .datap = cursor + sizeof(extra) + RECORD_ALIGN,
                .size = end - extra_at - sizeof(extra) - RECORD_ALIGN,
            };
            write_frame(mm, cursor, &extra, sizeof(extra));
            write_frame(mm, cursor + sizeof(extra), zeros, RECORD_ALIGN);
            cursor = extra.datap;
        }
        const struct signal_payload *item = &payload[i];
        write_frame(mm, cursor, item->header, RECORD_ALIGN);
        size_t pad = item->header->size - RECORD_ALIGN - item->bytes;
        if (item->bytes) write_frame(mm, cursor + RECORD_ALIGN, item->data, item->bytes);
        if (pad) write_frame(mm, cursor + RECORD_ALIGN + item->bytes, zeros, pad);
        cursor += item->header->size;
    }
    write_frame(mm, cursor, zeros, RECORD_ALIGN);
    write_frame(mm, backtrace, &record, sizeof(record));
    if (gcs_active) push_gcs_signal(task, gcs.pointer, restorer);
    if (sme->svcr || sme->tpidr2) {
        if (sme->svcr & AARCH64_SVCR_SM) {
            memset(fpu->image->vector, 0, sizeof(fpu->image->vector));
            fpu->image->fpsr = 0x0800009f; /* Linux handler entry from streaming mode */
            fpu->fpmr = 0;
        }
        sme->svcr = 0;
        sme->tpidr2 = 0;
        aarch64_user_forget_fpsimd(fpu->image);
    }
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
        if (aarch64_debug_single_step(&task->arch)) kernel_ptrace_step_signal_handler(task);
    }
}

struct signal_location { uint64_t address; size_t size; };

static uint64_t read_scalar_record(struct kernel_mm *mm, const struct signal_location *at, unsigned magic)
{
    struct scalar_record record;
    if (at->size != sizeof(record)) bad_signal_frame();
    read_frame(mm, at->address, &record, sizeof(record));
    if (record.header.magic != magic || record.header.size != at->size) bad_signal_frame();
    return record.value;
}

static void restore_sme_context(struct kernel_task *task, struct kernel_mm *mm,
                                const struct signal_location *tp, const struct signal_location *za_at,
                                const struct signal_location *zt_at)
{
    struct aarch64_sme_state *sme = &task->fpu.sme;
    if (tp->address) sme->tpidr2 = read_scalar_record(mm, tp, TPIDR2_MAGIC);
    if (za_at->address) {
        struct za_record za;
        read_frame(mm, za_at->address, &za, sizeof(za));
        if (za.header.magic != ZA_MAGIC || za.header.size != za_at->size || za.vl != sme->vl)
            bad_signal_frame();
        sme->svcr &= ~AARCH64_SVCR_ZA;
        if (za_at->size != sizeof(za)) {
            size_t bytes = (size_t)za.vl * za.vl;
            if (za_at->size < sizeof(za) + bytes || aarch64_sme_reserve(task)) bad_signal_frame();
            read_frame(mm, za_at->address + sizeof(za), aarch64_sme_za_data(sme), bytes);
            if (aarch64_sme_has_zt0() && !zt_at->address)
                memset(aarch64_sme_zt_data(sme), 0, AARCH64_ZT0_BYTES);
            sme->svcr |= AARCH64_SVCR_ZA;
        }
    }
    if (zt_at->address) {
        struct zt_record zt;
        if (!(sme->svcr & AARCH64_SVCR_ZA) || zt_at->size != sizeof(zt) + AARCH64_ZT0_BYTES)
            bad_signal_frame();
        read_frame(mm, zt_at->address, &zt, sizeof(zt));
        if (zt.header.magic != ZT_MAGIC || zt.header.size != zt_at->size || zt.nregs != 1)
            bad_signal_frame();
        read_frame(mm, zt_at->address + sizeof(zt), aarch64_sme_zt_data(sme), AARCH64_ZT0_BYTES);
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
    if (prefix.pstate & ~(aarch64_user_pstate_mask() | AARCH64_PSTATE_SS)) bad_signal_frame();

    struct fpsimd_record fp;
    int fp_found = 0, esr_found = 0, extended = 0;
    uint64_t sve_at = 0;
    size_t sve_size = 0;
    struct arch_fpu_state *fpu = &task->fpu;
    unsigned sme_vl = fpu->sme.vl;
    struct signal_location tp = {0}, za = {0}, zt = {0}, fpmr = {0};
    uint64_t gcs_at = 0;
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
        else if (record.magic == SVE_MAGIC && !sve_at && (fpu->sve_vl || sme_vl)) {
            sve_at = base + offset;
            sve_size = record.size;
        } else if (record.magic == TPIDR2_MAGIC && !tp.address && sme_vl)
            tp = (struct signal_location){base + offset, record.size};
        else if (record.magic == ZA_MAGIC && !za.address && sme_vl)
            za = (struct signal_location){base + offset, record.size};
        else if (record.magic == ZT_MAGIC && !zt.address && sme_vl && aarch64_sme_has_zt0())
            zt = (struct signal_location){base + offset, record.size};
        else if (record.magic == FPMR_MAGIC && !fpmr.address && fpu->has_fpmr)
            fpmr = (struct signal_location){base + offset, record.size};
        else if (record.magic == GCS_MAGIC && !gcs_at && record.size == sizeof(struct gcs_record) &&
                 aarch64_mmu_gcs_available())
            gcs_at = base + offset;
        else if (record.magic == EXTRA_MAGIC && !extended && (fpu->sve_vl || sme_vl || fpu->has_fpmr) &&
                   record.size == sizeof(struct extra_record) && limit - offset - record.size >= RECORD_ALIGN) {
            struct extra_record extra;
            struct signal_record end;
            read_frame(mm, base + offset, &extra, sizeof(extra));
            read_frame(mm, base + offset + record.size, &end, sizeof(end));
            uint64_t next = base + offset + record.size + RECORD_ALIGN;
            uint64_t next_address = kernel_user_access_address(next);
            size_t extra_limit = sme_vl ? SIGNAL_FRAME_MAX - (next - sp) :
                sizeof(struct sve_record) + aarch64_sve_aligned_size(fpu->sve_vl) + RECORD_ALIGN +
                (fpu->has_fpmr ? sizeof(struct scalar_record) : 0) +
                (aarch64_mmu_gcs_available() ? sizeof(struct gcs_record) : 0);
            if (extra.header.magic != EXTRA_MAGIC || extra.header.size != record.size || end.magic || end.size ||
                extra.datap != next || (extra.size & 15U) || extra.size < RECORD_ALIGN || extra.size > extra_limit ||
                next_address >= ARCH_MMU_USER_LIMIT || extra.size > ARCH_MMU_USER_LIMIT - next_address) bad_signal_frame();
            base = next;
            limit = extra.size;
            offset = 0;
            extended = 1;
            continue;
        } else bad_signal_frame();
        offset += record.size;
    }
    if (!fp_found) bad_signal_frame();
    /* Optional records that the handler omits retain their live values. */
    if ((sme_vl && (!tp.address || !za.address)) || (fpu->has_fpmr && !fpmr.address))
        aarch64_task_fp_save(fpu);
    fpu->signal_restore_pending = 1;
    aarch64_user_forget_fpsimd(fpu->image);
    void *vector = NULL;
    unsigned vl = fpu->sve_vl;
    int streaming = 0;
    if (sve_at) {
        struct sve_record sve;
        read_frame(mm, sve_at, &sve, sizeof(sve));
        streaming = (sve.flags & SVE_SIG_FLAG_SM) != 0;
        if (streaming) vl = sme_vl;
        if (sve.header.magic != SVE_MAGIC || sve.header.size != sve_size ||
            sve.vl != vl || (streaming && (!sme_vl || sve_size == sizeof(sve)))) bad_signal_frame();
        if (sve_size != sizeof(sve)) {
            if (!vl || sve_size < sizeof(sve) + aarch64_sve_payload_size(vl)) bad_signal_frame();
            if (streaming) {
                if (aarch64_sme_reserve(task)) bad_signal_frame();
                vector = aarch64_sme_streaming_data(&fpu->sme);
            } else {
                if (aarch64_sve_reserve(task)) bad_signal_frame();
                vector = aarch64_sve_data(fpu);
            }
            read_frame(mm, sve_at + sizeof(sve), vector, aarch64_sve_payload_size(vl));
        }
    }
    if (sme_vl) {
        restore_sme_context(task, mm, &tp, &za, &zt);
        fpu->sme.svcr = (fpu->sme.svcr & AARCH64_SVCR_ZA) | (streaming ? AARCH64_SVCR_SM : 0);
    }
    if (fpmr.address) fpu->fpmr = read_scalar_record(mm, &fpmr, FPMR_MAGIC);
    if (gcs_at || (task->arch.gcs.mode & AARCH64_GCS_ENABLE))
        restore_gcs_signal(task, mm, gcs_at);
    if (kernel_signal_update_blocked(task, LINUX_SIG_SETMASK, &prefix.mask[0], NULL))
        bad_signal_frame();
    /* The nested handler can return while the previous handler is still on-stack. */
    (void)kernel_signal_stack_update(task, &prefix.stack, NULL, prefix.sp);
    kernel_signal_clear_syscall_restart(task);
    memcpy(frame->user.x, prefix.registers, sizeof(frame->user.x));
    frame->user.sp = prefix.sp;
    frame->user.pc = prefix.pc;
    frame->user.pstate = aarch64_debug_step_pstate(&task->arch, prefix.pstate);
    memcpy(fpu->image->vector, fp.vector, sizeof(fp.vector));
    fpu->image->fpsr = fp.fpsr;
    fpu->image->fpcr = fp.fpcr;
    fpu->sve_live = vector && !streaming;
    if (vector) aarch64_sve_transfer_low_lanes(fpu->image, vector, vl, 1);
    fpu->signal_restore_pending = 0;
}
