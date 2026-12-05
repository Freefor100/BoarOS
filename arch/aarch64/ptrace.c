#include "../../kernel/sched/ptrace_internal.h"
#include <arch/aarch64/features.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/tagged.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/random.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <string.h>

enum { REGSET_GENERAL = 1, REGSET_FPSIMD = 2 };

struct fpsimd_regset {
    uint64_t vector[32][2];
    uint32_t fpsr, fpcr, reserved[2];
};

static void read_fpsimd(struct arch_fpu_state *fpu, struct fpsimd_regset *output)
{
    if (fpu->sve_live) aarch64_sve_sync_low_lanes(fpu, 0);
    *output = (struct fpsimd_regset){ .fpsr = fpu->image->fpsr, .fpcr = fpu->image->fpcr };
    memcpy(output->vector, fpu->image->vector, sizeof(output->vector));
}

static void write_fpsimd(struct arch_fpu_state *fpu, const struct fpsimd_regset *input)
{
    memcpy(fpu->image->vector, input->vector, sizeof(input->vector));
    fpu->image->fpsr = input->fpsr;
    fpu->image->fpcr = input->fpcr;
    if (fpu->sve_live) {
        memset(aarch64_sve_data(fpu), 0, aarch64_sve_payload_size(fpu->sve_vl));
        aarch64_sve_sync_low_lanes(fpu, 1);
    }
}

size_t arch_ptrace_regset_size(unsigned note)
{
    if (note == REGSET_GENERAL) return AARCH64_USER_FRAME_TLS;
    if (note == REGSET_FPSIMD) return sizeof(struct fpsimd_regset);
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
            frame->user.pstate = words[33] & aarch64_user_pstate_mask();
        } else {
            memcpy(words, &frame->user, AARCH64_USER_FRAME_TLS);
        }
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

static struct sve_regset_header get_sve_header(const struct arch_fpu_state *fpu)
{
    unsigned max_vl = aarch64_sve_max_vl();
    return (struct sve_regset_header){
        .size = sve_regset_size(fpu->sve_vl, fpu->sve_live), .max_size = sve_regset_size(max_vl, 1),
        .vl = fpu->sve_vl, .max_vl = max_vl, .flags = (fpu->sve_live ? SVE_REGSET_LIVE : 0) |
            (fpu->sve_inherit ? AARCH64_SVE_VL_INHERIT >> 16 : 0),
    };
}

static int read_sve_regset(struct kernel_mm *mm, struct arch_fpu_state *fpu,
                           uint64_t address, uint64_t length)
{
    struct sve_regset_header header = get_sve_header(fpu);
    int error = write_ptrace_piece(mm, &address, &length, &header, sizeof(header));
    if (error || !length) return error;
    if (!fpu->sve_live) {
        struct fpsimd_regset fp;
        read_fpsimd(fpu, &fp);
        return write_ptrace_piece(mm, &address, &length, &fp, sizeof(fp));
    }
    size_t payload = aarch64_sve_payload_size(fpu->sve_vl);
    static const unsigned char pad[16];
    uint32_t status[] = {fpu->image->fpsr, fpu->image->fpcr, 0, 0};
    error = write_ptrace_piece(mm, &address, &length, aarch64_sve_data(fpu), payload);
    if (!error) error = write_ptrace_piece(mm, &address, &length, pad, aarch64_sve_aligned_size(fpu->sve_vl) - payload);
    if (!error) error = write_ptrace_piece(mm, &address, &length, status, sizeof(status));
    return error;
}

size_t aarch64_sve_core_regset(struct kernel_task *task, struct kernel_heap *heap, void **data)
{
    struct arch_fpu_state *fpu = &task->fpu;
    if (!fpu->sve_vl) return 0;
    struct sve_regset_header header = get_sve_header(fpu);
    unsigned char *buffer;
    if (kernel_heap_allocate_zeroed_nosleep(heap, 1, header.size, (void **)&buffer)) return 0;
    {
        KERNEL_IRQ_SCOPE(irq);
        aarch64_task_fp_save(fpu);
    }
    memcpy(buffer, &header, sizeof(header));
    unsigned char *payload = buffer + sizeof(header);
    if (fpu->sve_live) {
        const uint32_t status[] = {fpu->image->fpsr, fpu->image->fpcr};
        memcpy(payload, aarch64_sve_data(fpu), aarch64_sve_payload_size(fpu->sve_vl));
        memcpy(payload + aarch64_sve_aligned_size(fpu->sve_vl), status, sizeof(status));
    } else {
        struct fpsimd_regset fp;
        read_fpsimd(fpu, &fp);
        memcpy(payload, &fp, sizeof(fp));
    }
    *data = buffer;
    return header.size;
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
    error = aarch64_sve_configure(&staged, config);
    if (error < 0) return error;
    int live = (header.flags & SVE_REGSET_LIVE) != 0;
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
        (void)aarch64_sve_configure(fpu, config);
        fpu->sve_live = 0;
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
            memcpy(aarch64_sve_data(fpu), staged_data, aarch64_sve_payload_size(fpu->sve_vl));
            uint32_t status[2];
            memcpy(status, staged_data + aarch64_sve_aligned_size(fpu->sve_vl), sizeof(status));
            fpu->image->fpsr = status[0];
            fpu->image->fpcr = status[1];
        }
    }
    kernel_heap_release(caller->files.heap, staged_data);
    return error;
}

int aarch64_sve_ptrace(struct kernel_task *caller, struct kernel_task *target, uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    int error = read_ptrace_bytes(&caller->mm, address, &iov, sizeof(iov));
    if (error) return error;
    struct arch_fpu_state *fpu = &target->fpu;
    if (!fpu->sve_vl || (iov.length & 15U)) return -KERNEL_EINVAL;
    /* Linux clamps iov_len to the architectural regset capacity, while
     * the header's size describes how many bytes were actually written. */
    size_t maximum = sve_regset_size(AARCH64_SVE_MAX_VL, 1);
    if (iov.length > maximum) iov.length = maximum;
    if (iov.length > UINT64_MAX - iov.base) return -KERNEL_EFAULT;
    error = writing ? write_sve_regset(caller, target, iov.base, iov.length) :
        read_sve_regset(&caller->mm, fpu, iov.base, iov.length);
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
