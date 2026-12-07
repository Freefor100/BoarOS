#include <arch/aarch64/sve.h>
#include <arch/task.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/task_state.h>
#include <string.h>

enum { SVE_VQ_BYTES = 16, SVE_HW_MAX_VQ = AARCH64_SVE_MAX_VL / SVE_VQ_BYTES, SVE_ABI_MAX_VL = 8192 };
#define CPACR_ZEN_EL1 (UINT64_C(1) << 16)
#define CPACR_ZEN_EL0 (UINT64_C(1) << 17)

struct aarch64_sve_buffer {
    struct kernel_heap *heap;
    unsigned capacity;
    _Alignas(16) unsigned char data[];
};

static uint32_t supported_vqs;
static unsigned configured_default_vl;

unsigned aarch64_sve_hw_length(void);
void aarch64_sve_clear_upper(unsigned vl);

static void program_sve_vl(unsigned vl)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->sve_vl != vl) {
        uint64_t len = vl / SVE_VQ_BYTES - 1U;
        __asm__ volatile("msr S3_0_C1_C2_0, %0\n\tisb" :: "r"(len) : "memory"); /* ZCR_EL1 */
        cpu->sve_vl = vl;
    }
}

void aarch64_sve_discover_cpu(unsigned logical)
{
    uint64_t pfr0;
    uint32_t vqs = 0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    if ((pfr0 >> 32) & 15U) {
        uint64_t access;
        __asm__ volatile("mrs %0, cpacr_el1" : "=r"(access));
        access = (access | CPACR_ZEN_EL1) & ~CPACR_ZEN_EL0;
        __asm__ volatile("msr cpacr_el1, %0\n\tisb" :: "r"(access) : "memory");
        for (unsigned vq = SVE_HW_MAX_VQ; vq;) {
            program_sve_vl(vq * SVE_VQ_BYTES);
            unsigned actual = aarch64_sve_hw_length() / SVE_VQ_BYTES;
            if (!actual || actual > vq) __builtin_trap();
            vqs |= 1U << (actual - 1U);
            vq = actual - 1U;
        }
        kernel_cpu_current()->sve_vl = 0;
    }
    if (logical) __atomic_fetch_and(&supported_vqs, vqs, __ATOMIC_RELAXED);
    else __atomic_store_n(&supported_vqs, vqs, __ATOMIC_RELAXED);
}

static unsigned select_vl(unsigned requested)
{
    uint32_t supported = __atomic_load_n(&supported_vqs, __ATOMIC_RELAXED);
    if (!supported) return 0;
    unsigned limit = requested / SVE_VQ_BYTES;
    if (limit > SVE_HW_MAX_VQ) limit = SVE_HW_MAX_VQ;
    uint32_t allowed = supported & ((1U << limit) - 1U);
    return SVE_VQ_BYTES * (allowed ? 32U - __builtin_clz(allowed) : 1U + __builtin_ctz(supported));
}

unsigned aarch64_sve_max_vl(void)
{
    return select_vl(SVE_HW_MAX_VQ * SVE_VQ_BYTES);
}

unsigned aarch64_sve_default_vl(void)
{
    unsigned configured = __atomic_load_n(&configured_default_vl, __ATOMIC_RELAXED);
    return configured ? configured : select_vl(64);
}

static int valid_vl(unsigned vl)
{
    return vl >= SVE_VQ_BYTES && vl <= SVE_ABI_MAX_VL && !(vl % SVE_VQ_BYTES);
}

int aarch64_sve_set_default_vl(int vl)
{
    if (vl == -1) vl = aarch64_sve_max_vl();
    if (!valid_vl(vl)) return -KERNEL_EINVAL;
    unsigned selected = select_vl(vl);
    if (!selected) return -KERNEL_EINVAL;
    __atomic_store_n(&configured_default_vl, selected, __ATOMIC_RELAXED);
    return 0;
}

void aarch64_sve_init(struct arch_fpu_state *fpu)
{
    fpu->sve_vl = aarch64_sve_default_vl();
}

void aarch64_sve_release(struct arch_fpu_state *fpu)
{
    struct aarch64_sve_buffer *buffer = fpu->sve;
    fpu->sve = NULL;
    fpu->sve_live = 0;
    if (buffer) kernel_heap_release(buffer->heap, buffer);
}

void aarch64_sve_exec(struct arch_fpu_state *fpu)
{
    aarch64_sve_release(fpu);
    aarch64_sve_set_access(0);
    aarch64_sve_init(fpu);
    if (fpu->sve_onexec) fpu->sve_vl = fpu->sve_onexec;
    if (!fpu->sve_inherit) fpu->sve_onexec = 0;
}

void aarch64_sve_set_access(int enable)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->sve_user_access == enable) return;
    uint64_t access;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(access));
    access = enable ? access | CPACR_ZEN_EL0 : access & ~CPACR_ZEN_EL0;
    __asm__ volatile("msr cpacr_el1, %0\n\tisb" :: "r"(access) : "memory");
    cpu->sve_user_access = enable;
}

void *aarch64_sve_data(const struct arch_fpu_state *fpu)
{
    return fpu->sve->data;
}

int aarch64_sve_reserve(struct kernel_task *task)
{
    struct arch_fpu_state *fpu = &task->fpu;
    if (fpu->sve && fpu->sve->capacity >= fpu->sve_vl) return 0;
    struct kernel_heap *heap = task->files.heap;
    struct aarch64_sve_buffer *buffer;
    if (kernel_heap_allocate_nosleep(heap, sizeof(*buffer) + aarch64_sve_payload_size(fpu->sve_vl),
        (void **)&buffer)) return -KERNEL_ENOMEM;
    *buffer = (struct aarch64_sve_buffer){ .heap = heap, .capacity = fpu->sve_vl };
    aarch64_sve_release(fpu);
    fpu->sve = buffer;
    return 0;
}

void aarch64_sve_transfer_low_lanes(struct aarch64_fpsimd_state *fp, void *data, unsigned vl, int to_sve)
{
    unsigned char *z = data;
    for (unsigned i = 0; i < 32; ++i, z += vl) {
        if (to_sve) memcpy(z, fp->vector[i], 16);
        else memcpy(fp->vector[i], z, 16);
    }
}

void aarch64_sve_sync_low_lanes(struct arch_fpu_state *fpu, int to_sve)
{
    aarch64_sve_transfer_low_lanes(fpu->image, aarch64_sve_data(fpu), fpu->sve_vl, to_sve);
}

void aarch64_sve_save(struct arch_fpu_state *fpu)
{
    aarch64_sve_save_regs(aarch64_sve_data(fpu), 1);
    __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr"
                     : "=r"(fpu->image->fpcr), "=r"(fpu->image->fpsr));
}

void aarch64_sve_restore(struct arch_fpu_state *fpu)
{
    program_sve_vl(fpu->sve_vl);
    aarch64_sve_restore_regs(aarch64_sve_data(fpu), 1);
    __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1" ::
                     "r"(fpu->image->fpcr), "r"(fpu->image->fpsr) : "memory");
}

void aarch64_sve_syscall(struct arch_fpu_state *fpu)
{
    /* A Linux syscall keeps V0–V31. The rest is reconstructed as zero
     * if the thread next executes SVE rather than copied at every call. */
    fpu->sve_live = 0;
    aarch64_sve_set_access(0);
}

int aarch64_sve_first_use(struct kernel_task *task)
{
    struct arch_fpu_state *fpu = &task->fpu;
    if (!fpu->sve_vl || fpu->sve_live) return 0;
    if (aarch64_sve_reserve(task))
        kernel_user_group_exit(KERNEL_THREAD_EXIT_SIGNAL, 9, 0);
    if (kernel_cpu_current()->fpsimd_owner != fpu->image) arch_fpu_switch(NULL, fpu);
    program_sve_vl(fpu->sve_vl);
    /* The executing CPU already has the low lanes. Clear the rest in
     * hardware so repeated syscall/first-use pairs avoid a memory round trip. */
    aarch64_sve_clear_upper(fpu->sve_vl);
    fpu->sve_live = 1;
    aarch64_sve_set_access(1);
    return 1;
}

int aarch64_sve_configure(struct arch_fpu_state *fpu, uint64_t arg)
{
    unsigned vl = arg & AARCH64_SVE_VL_MASK;
    if (!fpu->sve_vl || !valid_vl(vl) ||
        (arg & ~(uint64_t)(AARCH64_SVE_VL_MASK | AARCH64_SVE_VL_INHERIT | AARCH64_SVE_VL_ONEXEC)))
        return -KERNEL_EINVAL;
    vl = select_vl(vl);
    int onexec = (arg & AARCH64_SVE_VL_ONEXEC) != 0;
    fpu->sve_inherit = (arg & AARCH64_SVE_VL_INHERIT) != 0;
    if (!onexec && fpu->sve_vl != vl) {
        if (fpu->sve_live) aarch64_sve_sync_low_lanes(fpu, 0);
        fpu->sve_live = 0;
        fpu->sve_vl = vl;
    }
    fpu->sve_onexec = (onexec || fpu->sve_inherit) ? vl : 0;
    return vl | (fpu->sve_inherit ? AARCH64_SVE_VL_INHERIT : 0);
}

int64_t aarch64_sve_prctl(struct kernel_task *task, unsigned option, uint64_t arg)
{
    struct arch_fpu_state *fpu = &task->fpu;
    if (option == AARCH64_PR_SVE_SET_VL) return aarch64_sve_configure(fpu, arg);
    if (!fpu->sve_vl) return -KERNEL_EINVAL;
    return fpu->sve_vl | (fpu->sve_inherit ? AARCH64_SVE_VL_INHERIT : 0);
}
