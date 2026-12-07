#include "../../kernel/sched/ptrace_internal.h"
#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/tagged.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/random.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <string.h>

enum { REGSET_GENERAL = 1, REGSET_FPSIMD = 2 };

struct fpsimd_regset {
    uint64_t vector[32][2];
    uint32_t fpsr, fpcr, reserved[2];
};

static void *active_vector(const struct arch_fpu_state *fpu, unsigned *vl)
{
    if (fpu->sme.svcr & AARCH64_SVCR_SM) {
        *vl = fpu->sme.vl;
        return aarch64_sme_streaming_data(&fpu->sme);
    }
    *vl = fpu->sve_vl;
    return fpu->sve_live ? aarch64_sve_data(fpu) : NULL;
}

static void read_fpsimd(struct arch_fpu_state *fpu, struct fpsimd_regset *output)
{
    unsigned vl;
    void *data = active_vector(fpu, &vl);
    if (data) aarch64_sve_transfer_low_lanes(fpu->image, data, vl, 0);
    *output = (struct fpsimd_regset){ .fpsr = fpu->image->fpsr, .fpcr = fpu->image->fpcr };
    memcpy(output->vector, fpu->image->vector, sizeof(output->vector));
}

static void write_fpsimd(struct arch_fpu_state *fpu, const struct fpsimd_regset *input)
{
    memcpy(fpu->image->vector, input->vector, sizeof(input->vector));
    fpu->image->fpsr = input->fpsr;
    fpu->image->fpcr = input->fpcr;
    unsigned vl;
    void *data = active_vector(fpu, &vl);
    if (data) {
        memset(data, 0, aarch64_sve_payload_size(vl));
        aarch64_sve_transfer_low_lanes(fpu->image, data, vl, 1);
    }
}

size_t arch_ptrace_regset_size(unsigned note)
{
    if (note == REGSET_GENERAL) return AARCH64_USER_FRAME_TLS;
    if (note == REGSET_FPSIMD) return sizeof(struct fpsimd_regset);
    if (note == AARCH64_NT_ARM_TLS) return 2 * sizeof(uint64_t);
    if (note == AARCH64_NT_ARM_FPMR && (aarch64_user_hwcap2() & AARCH64_HWCAP2_FPMR)) return sizeof(uint64_t);
    return 0;
}

void arch_ptrace_regset(struct kernel_task *task, unsigned note, uint64_t *words, uint64_t *original, int write)
{
    (void)original;
    struct arch_trap_frame *frame = (void *)(task->stack_high - ARCH_TRAP_FRAME_SIZE);
    if (note == REGSET_GENERAL) {
        if (write) {
            memcpy(frame->user.x, words, sizeof(frame->user.x));
            frame->user.sp = words[31];
            frame->user.pc = words[32];
            /* Keep the exception return in EL0 with asynchronous exceptions enabled. */
            frame->user.pstate = aarch64_debug_step_pstate(&task->arch, words[33] & aarch64_user_pstate_mask());
        } else {
            memcpy(words, &frame->user, AARCH64_USER_FRAME_TLS);
        }
    } else if (note == AARCH64_NT_ARM_TLS) {
        if (write) frame->user.tls = words[0];
        else {
            words[0] = frame->user.tls;
            words[1] = 0;
        }
        if (task->fpu.sme.vl) {
            if (write) task->fpu.sme.tpidr2 = words[1];
            else words[1] = task->fpu.sme.tpidr2;
        }
    } else if (note == AARCH64_NT_ARM_FPMR) {
        if (write) task->fpu.fpmr = words[0];
        else words[0] = task->fpu.fpmr;
    } else if (note == REGSET_FPSIMD) {
        struct fpsimd_regset fp;
        if (write) {
            memcpy(&fp, words, sizeof(fp));
            write_fpsimd(&task->fpu, &fp);
        } else {
            read_fpsimd(&task->fpu, &fp);
            memcpy(words, &fp, sizeof(fp));
        }
    }
}

struct sve_regset_header {
    uint32_t size, max_size;
    uint16_t vl, max_vl, flags, reserved;
};
enum { SVE_REGSET_LIVE = 1, SVE_REGSET_FP_STATUS_SIZE = 16 };
_Static_assert(sizeof(struct sve_regset_header) == 16, "arm64 SVE regset header");

static size_t sve_regset_size(unsigned vl, int live)
{
    return sizeof(struct sve_regset_header) + (live ?
        aarch64_sve_aligned_size(vl) + SVE_REGSET_FP_STATUS_SIZE : sizeof(struct fpsimd_regset));
}

static int read_ptrace_bytes(struct kernel_mm *mm, uint64_t address, void *dest, size_t length)
{
    size_t copied;
    return kernel_copy_from_user(mm, dest, address, length, &copied) || copied != length ? -KERNEL_EFAULT : 0;
}

static int write_ptrace_piece(struct kernel_mm *mm, uint64_t *address, uint64_t *remaining,
                             const void *data, size_t length)
{
    size_t copied;
    if (length > *remaining) length = *remaining;
    if (!length) return 0;
    if (kernel_copy_to_user(mm, *address, data, length, &copied) || copied != length) return -KERNEL_EFAULT;
    *address += length;
    *remaining -= length;
    return 0;
}

int aarch64_tagged_addr_ptrace(struct kernel_task *caller, struct kernel_task *target,
                              uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    int error = read_ptrace_bytes(&caller->mm, address, &iov, sizeof(iov));
    if (error) return error;
    if (iov.length % sizeof(uint64_t)) return -KERNEL_EINVAL;
    if (iov.length > sizeof(uint64_t)) iov.length = sizeof(uint64_t);
    uint64_t control = target->arch.tagged_addr_ctrl;
    if (writing) {
        if (iov.length) error = read_ptrace_bytes(&caller->mm, iov.base, &control, iov.length);
        if (!error) error = aarch64_set_tagged_addr_ctrl(target, control);
    } else {
        uint64_t remaining = iov.length;
        error = write_ptrace_piece(&caller->mm, &iov.base, &remaining, &control, sizeof(control));
    }
    if (error) return error;
    address += sizeof(iov.base);
    uint64_t remaining = sizeof(iov.length);
    return write_ptrace_piece(&caller->mm, &address, &remaining, &iov.length, sizeof(iov.length));
}

int aarch64_mte_ptrace(struct kernel_task *caller, struct kernel_task *target,
                      uint64_t address, uint64_t iovec, int writing)
{
    if (!(aarch64_user_hwcap2() & AARCH64_HWCAP2_MTE)) return -KERNEL_EIO;
    struct { uint64_t base, length; } iov;
    if (read_ptrace_bytes(&caller->mm, iovec, &iov, sizeof(iov))) return -KERNEL_EFAULT;
    if (!kernel_ptrace_memory_allowed(target)) return -KERNEL_EPERM;
    if (!iov.length || kernel_user_range_check(iov.base, iov.length)) return -KERNEL_EFAULT;

    address &= ~(uint64_t)(AARCH64_MTE_GRANULE - 1);
    size_t transferred = 0;
    unsigned char tags[AARCH64_MTE_TAGS_PER_PAGE];
    while (transferred < iov.length) {
        size_t chunk = (BOAROS_PAGE_SIZE - (address & BOAROS_PAGE_MASK)) / AARCH64_MTE_GRANULE;
        if (chunk > iov.length - transferred) chunk = iov.length - transferred;
        size_t copied = 0;
        if (writing) {
            uint64_t source = iov.base + transferred;
            copied = kernel_copy_from_user_nofault(&caller->mm, tags, source, chunk);
            if (copied != chunk) {
                /* Match target-first errors before resolving a tracer fault,
                 * then return its pin so the two MM operations cannot nest. */
                int error = kernel_mm_remote_mte_tags(&target->mm, address, NULL, 0, 1);
                if (error) {
                    if (!transferred) return error;
                    break;
                }
                size_t extra = 0;
                (void)kernel_copy_from_user(&caller->mm, tags + copied, source + copied,
                                            chunk - copied, &extra);
                copied += extra;
                if (!copied) break;
            }
        }
        int error = kernel_mm_remote_mte_tags(&target->mm, address, tags,
                                             writing ? copied : chunk, writing);
        if (error) {
            if (!transferred) return error;
            break;
        }
        if (!writing)
            (void)kernel_copy_to_user(&caller->mm, iov.base + transferred, tags, chunk, &copied);
        transferred += copied;
        if (copied != chunk) break;
        address += chunk * AARCH64_MTE_GRANULE;
    }
    if (!transferred) return -KERNEL_EFAULT;
    iovec += sizeof(iov.base);
    uint64_t remaining = sizeof(transferred);
    return write_ptrace_piece(&caller->mm, &iovec, &remaining, &transferred, sizeof(transferred));
}

static int transfer_pauth_keys(struct kernel_mm *mm, struct aarch64_pauth_state *state,
                              unsigned note, uint64_t base, uint64_t *length, int writing)
{
    int generic = note == AARCH64_NT_ARM_PACG_KEYS;
    uint64_t capability = generic ? AARCH64_HWCAP_PACG : AARCH64_HWCAP_PACA;
    size_t key_size = sizeof(struct aarch64_pauth_key);
    if (*length % key_size || !(aarch64_user_hwcap() & capability)) return -KERNEL_EINVAL;
    unsigned first = generic ? AARCH64_PAC_ADDRESS_KEY_COUNT : 0;
    size_t size = (generic ? 1U : AARCH64_PAC_ADDRESS_KEY_COUNT) * key_size;
    if (*length > size) *length = size;
    if (!*length) return 0;
    if (!writing) {
        uint64_t remaining = *length;
        return write_ptrace_piece(mm, &base, &remaining, &state->keys[first], size);
    }

    /* A tracer fault must leave the complete stopped register set intact. */
    struct aarch64_pauth_key pending[AARCH64_PAC_ADDRESS_KEY_COUNT];
    int error = read_ptrace_bytes(mm, base, pending, *length);
    if (!error) aarch64_pauth_replace_keys(state, first, pending, *length / key_size);
    kernel_random_erase(pending, sizeof(pending));
    return error;
}

int aarch64_pauth_ptrace(struct kernel_task *caller, struct kernel_task *target, unsigned note,
                        uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    int error = read_ptrace_bytes(&caller->mm, address, &iov, sizeof(iov));
    if (error) return error;
    if (note == AARCH64_NT_ARM_PACA_KEYS || note == AARCH64_NT_ARM_PACG_KEYS) {
        error = transfer_pauth_keys(&caller->mm, &target->arch.pauth, note, iov.base, &iov.length, writing);
        if (error) return error;
        goto write_length;
    }
    if (iov.length & 7U) return -KERNEL_EINVAL;
    int masks = note == AARCH64_NT_ARM_PAC_MASK;
    if (writing && masks) return -KERNEL_EOPNOTSUPP;
    if (!(aarch64_user_hwcap() & AARCH64_HWCAP_PACA)) return -KERNEL_EINVAL;
    size_t size = masks ? 16U : 8U;
    if (iov.length > size) iov.length = size;

    uint64_t mask = aarch64_pauth_user_mask();
    uint64_t data[2] = {masks ? mask : target->arch.pauth.enabled, mask};
    if (writing && iov.length) {
        error = read_ptrace_bytes(&caller->mm, iov.base, data, iov.length);
        if (error) return error;
        if (data[0] & ~(uint64_t)AARCH64_PAC_ADDRESS_KEYS) return -KERNEL_EINVAL;
        target->arch.pauth.enabled = (unsigned)data[0];
    } else if (!writing) {
        uint64_t remaining = iov.length;
        error = write_ptrace_piece(&caller->mm, &iov.base, &remaining, data, size);
        if (error) return error;
    }
write_length:;
    uint64_t remaining = sizeof(iov.length);
    address += sizeof(iov.base);
    return write_ptrace_piece(&caller->mm, &address, &remaining, &iov.length, sizeof(iov.length));
}

int aarch64_gcs_ptrace(struct kernel_task *tracer, struct kernel_task *target,
                      uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    int error = read_ptrace_bytes(&tracer->mm, address, &iov, sizeof(iov));
    if (error) return error;
    if (!aarch64_mmu_gcs_available() || (iov.length & 7U)) return -KERNEL_EINVAL;
    struct aarch64_gcs_regset registers;
    if (iov.length > sizeof(registers)) iov.length = sizeof(registers);
    aarch64_gcs_read_regset(target, &registers, 0);
    if (writing && iov.length) {
        error = read_ptrace_bytes(&tracer->mm, iov.base, &registers, iov.length);
        if (error) return error;
        if (registers.features_enabled & ~(uint64_t)AARCH64_GCS_MODE_MASK)
            return -KERNEL_EINVAL;
        /* The ptrace owner holds the target stopped throughout the copy. */
        target->arch.gcs.mode = registers.features_enabled;
        target->arch.gcs.locked = (uint32_t)registers.features_locked;
        target->arch.gcs.pointer = registers.gcspr_el0;
    } else if (!writing) {
        uint64_t remaining = iov.length;
        error = write_ptrace_piece(&tracer->mm, &iov.base, &remaining, &registers, sizeof(registers));
        if (error) return error;
    }
    uint64_t remaining = sizeof(iov.length);
    address += sizeof(iov.base);
    return write_ptrace_piece(&tracer->mm, &address, &remaining, &iov.length, sizeof(iov.length));
}

struct regset_piece { const void *data; size_t size; };
struct vector_regset {
    struct sve_regset_header header;
    struct fpsimd_regset fp;
    uint32_t status[4];
    struct regset_piece pieces[4];
};

static void vector_regset(struct arch_fpu_state *fpu, unsigned note, struct vector_regset *out)
{
    static const unsigned char zeros[64];
    if (note == AARCH64_NT_ARM_FPMR) {
        if (fpu->has_fpmr) out->pieces[0] = (struct regset_piece){&fpu->fpmr, sizeof(fpu->fpmr)};
        return;
    }
    unsigned vl = fpu->sve_vl, max_vl = aarch64_sve_max_vl(), inherit = fpu->sve_inherit;
    int active = 1, live = fpu->sve_live;
    const void *data = live ? aarch64_sve_data(fpu) : NULL;
    const struct aarch64_sme_state *sme = &fpu->sme;
    int za = (sme->svcr & AARCH64_SVCR_ZA) != 0;
    if (note == AARCH64_NT_ARM_ZT) {
        out->pieces[0] = (struct regset_piece){za ? aarch64_sme_zt_data(sme) : zeros, AARCH64_ZT0_BYTES};
        return;
    }
    if (note == AARCH64_NT_ARM_ZA || note == AARCH64_NT_ARM_SSVE) {
        if (!sme->vl) return;
        vl = sme->vl;
        max_vl = aarch64_sme_max_vl();
        inherit = sme->inherit;
        if (note == AARCH64_NT_ARM_ZA) {
            size_t size = (size_t)vl * vl;
            out->header = (struct sve_regset_header){
                .size = sizeof(out->header) + (za ? size : 0), .max_size = sizeof(out->header) + size,
                .vl = vl, .max_vl = max_vl, .flags = inherit ? AARCH64_SVE_VL_INHERIT >> 16 : 0,
            };
            out->pieces[0] = (struct regset_piece){&out->header, sizeof(out->header)};
            if (za) out->pieces[1] = (struct regset_piece){aarch64_sme_za_data(sme), size};
            return;
        }
        active = live = (sme->svcr & AARCH64_SVCR_SM) != 0;
        if (active) data = aarch64_sme_streaming_data(sme);
    } else if (sme->svcr & AARCH64_SVCR_SM) {
        active = live = 0;
    }
    if (!vl) return;
    out->header = (struct sve_regset_header){
        .size = active ? sve_regset_size(vl, live) : sizeof(out->header),
        .max_size = sve_regset_size(max_vl, 1), .vl = vl, .max_vl = max_vl,
        .flags = (live ? SVE_REGSET_LIVE : 0) | (inherit ? AARCH64_SVE_VL_INHERIT >> 16 : 0),
    };
    out->pieces[0] = (struct regset_piece){&out->header, sizeof(out->header)};
    if (!active) return;
    if (!live) {
        read_fpsimd(fpu, &out->fp);
        out->pieces[1] = (struct regset_piece){&out->fp, sizeof(out->fp)};
        return;
    }
    size_t payload = aarch64_sve_payload_size(vl);
    out->status[0] = fpu->image->fpsr;
    out->status[1] = fpu->image->fpcr;
    out->pieces[1] = (struct regset_piece){data, payload};
    out->pieces[2] = (struct regset_piece){zeros, aarch64_sve_aligned_size(vl) - payload};
    out->pieces[3] = (struct regset_piece){out->status, sizeof(out->status)};
}

static int read_vector_regset(struct kernel_mm *mm, struct arch_fpu_state *fpu,
                              unsigned note, uint64_t address, uint64_t length)
{
    struct vector_regset regset = {0};
    vector_regset(fpu, note, &regset);
    for (unsigned i = 0; i < 4; ++i) {
        int error = write_ptrace_piece(mm, &address, &length, regset.pieces[i].data, regset.pieces[i].size);
        if (error || !length) return error;
    }
    return 0;
}

size_t aarch64_vector_core_regset(struct kernel_task *task, struct kernel_heap *heap, unsigned note, void **data)
{
    if (note == AARCH64_NT_ARM_ZT && !aarch64_sme_has_zt0()) return 0;
    struct vector_regset regset = {0};
    vector_regset(&task->fpu, note, &regset);
    size_t size = 0;
    for (unsigned i = 0; i < 4; ++i) size += regset.pieces[i].size;
    unsigned char *buffer;
    if (!size || kernel_heap_allocate_nosleep(heap, size, (void **)&buffer)) return 0;
    *data = buffer;
    for (unsigned i = 0; i < 4; ++i) {
        if (!regset.pieces[i].size) continue;
        memcpy(buffer, regset.pieces[i].data, regset.pieces[i].size);
        buffer += regset.pieces[i].size;
    }
    return size;
}

static void install_sve_payload(struct arch_fpu_state *fpu, void *data, const unsigned char *source, unsigned vl)
{
    memcpy(data, source, aarch64_sve_payload_size(vl));
    uint32_t status[2];
    memcpy(status, source + aarch64_sve_aligned_size(vl), sizeof(status));
    fpu->image->fpsr = status[0];
    fpu->image->fpcr = status[1];
}

static int write_sve_regset(struct kernel_task *caller, struct kernel_task *target,
                            uint64_t address, uint64_t length)
{
    struct sve_regset_header header;
    if (length < sizeof(header)) return -KERNEL_EINVAL;
    int error = read_ptrace_bytes(&caller->mm, address, &header, sizeof(header));
    if (error) return error;
    uint64_t config = header.vl | (uint64_t)(header.flags & ~SVE_REGSET_LIVE) << 16;
    struct arch_fpu_state *fpu = &target->fpu;
    struct arch_fpu_state staged = *fpu;
    staged.sve_live = 0;
    int live = (header.flags & SVE_REGSET_LIVE) != 0;
    if (fpu->sve_vl) {
        error = aarch64_sve_configure(&staged, config);
        if (error < 0) return error;
    } else if (header.vl || header.flags) return -KERNEL_EINVAL;
    length -= sizeof(header);
    if (live && length && staged.sve_vl != header.vl) {
        /* Like Linux, change the configuration but do not interpret the
         * register payload using a different vector length. */
        (void)aarch64_sve_configure(fpu, config);
        return -KERNEL_EIO;
    }
    if (!live) {
        struct fpsimd_regset fp = {0};
        size_t bytes = length < sizeof(fp) ? length : sizeof(fp);
        if (bytes && (error = read_ptrace_bytes(&caller->mm, address + sizeof(header), &fp, bytes))) return error;
        if (fpu->sve_vl) (void)aarch64_sve_configure(fpu, config);
        fpu->sve_live = 0;
        fpu->sme.svcr &= ~AARCH64_SVCR_SM;
        write_fpsimd(fpu, &fp);
        return 0;
    }

    size_t total = aarch64_sve_aligned_size(staged.sve_vl) + SVE_REGSET_FP_STATUS_SIZE;
    unsigned char *staged_data;
    if (kernel_heap_allocate_zeroed_nosleep(caller->files.heap, 1, total, (void **)&staged_data))
        return -KERNEL_ENOMEM;
    if (length > total) length = total;
    error = length ? read_ptrace_bytes(&caller->mm, address + sizeof(header), staged_data, length) : 0;
    if (!error) {
        unsigned old_vl = fpu->sve_vl;
        fpu->sve_vl = staged.sve_vl;
        error = aarch64_sve_reserve(target);
        fpu->sve_vl = old_vl;
        if (!error) {
            fpu->sve_vl = staged.sve_vl;
            fpu->sve_inherit = staged.sve_inherit;
            fpu->sve_onexec = staged.sve_onexec;
            fpu->sve_live = 1;
            fpu->sme.svcr &= ~AARCH64_SVCR_SM;
            install_sve_payload(fpu, aarch64_sve_data(fpu), staged_data, fpu->sve_vl);
        }
    }
    kernel_heap_release(caller->files.heap, staged_data);
    return error;
}

static int enable_za(struct kernel_task *target)
{
    struct aarch64_sme_state *sme = &target->fpu.sme;
    int error = aarch64_sme_reserve(target);
    if (error) return error;
    if (!(sme->svcr & AARCH64_SVCR_ZA)) {
        memset(aarch64_sme_za_data(sme), 0, (size_t)sme->vl * sme->vl);
        if (aarch64_sme_has_zt0()) memset(aarch64_sme_zt_data(sme), 0, AARCH64_ZT0_BYTES);
    }
    sme->svcr |= AARCH64_SVCR_ZA;
    return 0;
}

static int write_zt_regset(struct kernel_mm *mm, struct kernel_task *target, uint64_t address, size_t size)
{
    unsigned char data[AARCH64_ZT0_BYTES];
    int error = size ? read_ptrace_bytes(mm, address, data, size) : 0;
    if (!error) error = enable_za(target);
    if (!error && size) memcpy(aarch64_sme_zt_data(&target->fpu.sme), data, size);
    return error;
}

static int write_sme_regset(struct kernel_task *caller, struct kernel_task *target, unsigned note,
                            uint64_t address, uint64_t length)
{
    struct sve_regset_header header;
    if (length < sizeof(header)) return -KERNEL_EINVAL;
    int error = read_ptrace_bytes(&caller->mm, address, &header, sizeof(header));
    if (error) return error;
    int streaming = note == AARCH64_NT_ARM_SSVE;
    if (streaming && !(header.flags & SVE_REGSET_LIVE)) return -KERNEL_EINVAL;
    unsigned flags = streaming ? header.flags & ~SVE_REGSET_LIVE : header.flags;
    uint64_t config = header.vl | (uint64_t)flags << 16;
    struct arch_fpu_state *fpu = &target->fpu;
    struct aarch64_sme_state next = fpu->sme;
    error = aarch64_sme_prepare_config(&next, config);
    if (error < 0) return error;

    length -= sizeof(header);
    int mismatch = length && next.vl != header.vl;
    size_t total = streaming ? sve_regset_size(next.vl, 1) - sizeof(header) : (size_t)next.vl * next.vl;
    if (length > total) length = total;
    unsigned char *staged = NULL;
    if (streaming || (!mismatch && length)) {
        size_t bytes = streaming ? total : length;
        if (kernel_heap_allocate_zeroed_nosleep(caller->files.heap, 1, bytes, (void **)&staged))
            return -KERNEL_ENOMEM;
        if (!mismatch && length)
            error = read_ptrace_bytes(&caller->mm, address + sizeof(header), staged, length);
        else error = 0;
    } else error = 0;

    if (!error) error = aarch64_sme_configure_stopped(target, config);
    if (!error && streaming) {
        error = aarch64_sme_reserve(target);
        if (!error) {
            fpu->sme.svcr |= AARCH64_SVCR_SM;
            fpu->sve_live = 0;
            install_sve_payload(fpu, aarch64_sme_streaming_data(&fpu->sme), staged, fpu->sme.vl);
        }
    } else if (!error && !length) {
        fpu->sme.svcr &= ~AARCH64_SVCR_ZA;
    } else if (!error && !mismatch) {
        error = enable_za(target);
        if (!error) memcpy(aarch64_sme_za_data(&fpu->sme), staged, length);
    }
    if (staged) kernel_heap_release(caller->files.heap, staged);
    return !error && mismatch ? -KERNEL_EIO : error;
}

int aarch64_vector_ptrace(struct kernel_task *caller, struct kernel_task *target, unsigned note,
                          uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    int error = read_ptrace_bytes(&caller->mm, address, &iov, sizeof(iov));
    if (error) return error;
    struct arch_fpu_state *fpu = &target->fpu;
    /* Linux clamps iov_len to the architectural regset capacity, while
     * the header's size describes how many bytes were actually written. */
    size_t maximum = sve_regset_size(AARCH64_SVE_MAX_VL, 1);
    size_t unit = 16;
    if (note != AARCH64_NT_ARM_SVE) {
        if (!fpu->sme.vl) return -KERNEL_EINVAL;
        if (note == AARCH64_NT_ARM_ZA)
            maximum = sizeof(struct sve_regset_header) + AARCH64_SVE_MAX_VL * AARCH64_SVE_MAX_VL;
        else if (note == AARCH64_NT_ARM_ZT) {
            if (!aarch64_sme_has_zt0()) return -KERNEL_EINVAL;
            maximum = unit = AARCH64_ZT0_BYTES;
        }
    } else if (!fpu->sve_vl && (!writing || !fpu->sme.vl)) return -KERNEL_EINVAL;
    if (iov.length % unit) return -KERNEL_EINVAL;
    if (iov.length > maximum) iov.length = maximum;
    if (iov.length > UINT64_MAX - iov.base) return -KERNEL_EFAULT;
    if (!writing)
        error = read_vector_regset(&caller->mm, fpu, note, iov.base, iov.length);
    else if (note == AARCH64_NT_ARM_ZT)
        error = write_zt_regset(&caller->mm, target, iov.base, iov.length);
    else if (note != AARCH64_NT_ARM_SVE)
        error = write_sme_regset(caller, target, note, iov.base, iov.length);
    else error = write_sve_regset(caller, target, iov.base, iov.length);
    if (!error) {
        size_t copied;
        if (kernel_copy_to_user(&caller->mm, address + 8, &iov.length, 8, &copied) || copied != 8)
            error = -KERNEL_EFAULT;
    }
    return error;
}

int arch_ptrace_user(struct kernel_task *task, uint64_t index, uint64_t *word, uint64_t *original, int write)
{
    (void)task;
    (void)index;
    (void)word;
    (void)original;
    (void)write;
    /* Native arm64 exposes register sets rather than a legacy user area. */
    return -KERNEL_EIO;
}

void arch_ptrace_syscall(struct arch_trap_frame *frame, uint32_t *arch, uint64_t *sp,
                        uint64_t *number, uint64_t *arguments)
{
    *arch = UINT32_C(0xc00000b7);
    *sp = frame->user.sp;
    *number = (uint32_t)frame->user.x[8];
    memcpy(arguments, frame->user.x, KERNEL_SYSCALL_ARGUMENT_COUNT * sizeof(*arguments));
}
