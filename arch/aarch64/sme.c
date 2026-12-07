#include <arch/aarch64/features.h>
#include <arch/aarch64/sme.h>
#include <arch/aarch64/sve.h>
#include <arch/task.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/task_state.h>
#include <string.h>

enum {
    VQ_BYTES = 16, MAX_VQS = AARCH64_SVE_MAX_VL / VQ_BYTES,
    SME_FA64 = 1, SME_ZT0 = 2,
};
#define CPACR_SMEN (UINT64_C(3) << 24)
#define CPACR_SMEN_EL1 (UINT64_C(1) << 24)
#define SCTLR_ENTP2 (UINT64_C(1) << 60)
#define SMCR_FA64 (UINT64_C(1) << 31)
#define SMCR_EZT0 (UINT64_C(1) << 30)

struct aarch64_sme_buffer {
    struct kernel_heap *heap;
    _Alignas(16) unsigned char data[];
};

static uint32_t supported_vqs;
static unsigned common_features;
static unsigned configured_default_vl;

static const struct sme_instruction_feature {
    uint64_t bit;
    unsigned shift, width, level;
} instruction_features[] = {
    {AARCH64_HWCAP2_SME_SF8DP2, 28, 1, 1}, {AARCH64_HWCAP2_SME_SF8DP4, 29, 1, 1},
    {AARCH64_HWCAP2_SME_SF8FMA, 30, 1, 1},
    {AARCH64_HWCAP2_SME_F32F32, 32, 1, 1}, {AARCH64_HWCAP2_SME_BI32I32, 33, 1, 1},
    {AARCH64_HWCAP2_SME_B16F32, 34, 1, 1}, {AARCH64_HWCAP2_SME_F16F32, 35, 1, 1},
    {AARCH64_HWCAP2_SME_I8I32, 36, 4, 15}, {AARCH64_HWCAP2_SME_F8F32, 40, 1, 1},
    {AARCH64_HWCAP2_SME_F8F16, 41, 1, 1}, {AARCH64_HWCAP2_SME_F16F16, 42, 1, 1},
    {AARCH64_HWCAP2_SME_B16B16, 43, 1, 1}, {AARCH64_HWCAP2_SME_I16I32, 44, 4, 5},
    {AARCH64_HWCAP2_SME_F64F64, 48, 1, 1}, {AARCH64_HWCAP2_SME_I16I64, 52, 4, 15},
    {AARCH64_HWCAP2_SME_LUTV2, 60, 1, 1}, {AARCH64_HWCAP2_SME_FA64, 63, 1, 1},
};

uint64_t aarch64_sme_user_id(uint64_t capabilities)
{
    if (!(capabilities & AARCH64_HWCAP2_SME)) return 0;
    uint64_t version = capabilities & AARCH64_HWCAP2_SME2P1 ? 2U :
                       capabilities & AARCH64_HWCAP2_SME2 ? 1U : 0U;
    uint64_t id = version << 56;
    for (unsigned i = 0; i < sizeof(instruction_features) / sizeof(instruction_features[0]); ++i) {
        const struct sme_instruction_feature *feature = &instruction_features[i];
        if (capabilities & feature->bit) id |= (uint64_t)feature->level << feature->shift;
    }
    return id;
}

unsigned aarch64_sme_hw_length(void);
void aarch64_sme_save_za(void *data, size_t vl, int zt0);
void aarch64_sme_restore_za(const void *data, size_t vl, int zt0);

static void set_svcr(unsigned mode)
{
    __asm__ volatile("msr S3_3_C4_C2_2, %0\n\tisb" :: "r"((uint64_t)mode) : "memory");
}

static void set_access(int enabled)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->sme_user_access == enabled) return;
    uint64_t control;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(control));
    control = (control & ~CPACR_SMEN) | (enabled ? CPACR_SMEN : CPACR_SMEN_EL1);
    __asm__ volatile("msr cpacr_el1, %0\n\tisb" :: "r"(control) : "memory");
    cpu->sme_user_access = enabled;
}

static void program_vl(unsigned vl)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->sme_vl == vl) return;
    uint64_t control = vl / VQ_BYTES - 1U;
    if (common_features & SME_FA64) control |= SMCR_FA64;
    if (common_features & SME_ZT0) control |= SMCR_EZT0;
    __asm__ volatile("msr S3_0_C1_C2_6, %0\n\tisb" :: "r"(control) : "memory");
    cpu->sme_vl = vl;
}

uint64_t aarch64_sme_discover_cpu(unsigned logical, int has_fpmr)
{
    uint64_t pfr1;
    uint64_t caps = 0;
    uint32_t vqs = 0;
    unsigned features = 0;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    if ((pfr1 >> 24) & 15U) {
        uint64_t cpacr, sctlr, smfr0;
        __asm__ volatile("mrs %0, cpacr_el1\n\tmrs %1, sctlr_el1\n\tmrs %2, S3_0_C0_C4_5"
                         : "=r"(cpacr), "=r"(sctlr), "=r"(smfr0));
        cpacr = (cpacr & ~CPACR_SMEN) | CPACR_SMEN_EL1;
        __asm__ volatile("msr cpacr_el1, %0\n\tmsr sctlr_el1, %1\n\tisb"
                         :: "r"(cpacr), "r"(sctlr & ~SCTLR_ENTP2) : "memory");
        unsigned version = (smfr0 >> 56) & 15U;
        caps = AARCH64_HWCAP2_SME;
        if (((pfr1 >> 24) & 15U) >= 2 && version) {
            features |= SME_ZT0;
            caps |= AARCH64_HWCAP2_SME2;
            if (version >= 2) caps |= AARCH64_HWCAP2_SME2P1;
        }
        for (unsigned i = 0; i < sizeof(instruction_features) / sizeof(instruction_features[0]); ++i) {
            const struct sme_instruction_feature *feature = &instruction_features[i];
            if (((smfr0 >> feature->shift) & ((1U << feature->width) - 1U)) >= feature->level)
                caps |= feature->bit;
        }
        if (!has_fpmr)
            caps &= ~(AARCH64_HWCAP2_SME_F8F16 | AARCH64_HWCAP2_SME_F8F32 | AARCH64_HWCAP2_SME_SF8FMA |
                      AARCH64_HWCAP2_SME_SF8DP4 | AARCH64_HWCAP2_SME_SF8DP2);
        if (caps & AARCH64_HWCAP2_SME_FA64) features |= SME_FA64;
        set_svcr(0);
        for (unsigned vq = MAX_VQS; vq;) {
            __asm__ volatile("msr S3_0_C1_C2_6, %0\n\tisb" :: "r"((uint64_t)(vq - 1U)) : "memory");
            unsigned actual = aarch64_sme_hw_length() / VQ_BYTES;
            if (!actual || actual > vq) __builtin_trap();
            vqs |= 1U << (actual - 1U);
            vq = actual - 1U;
        }
    }
    if (logical) {
        vqs &= __atomic_fetch_and(&supported_vqs, vqs, __ATOMIC_RELAXED);
        __atomic_fetch_and(&common_features, features, __ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&supported_vqs, vqs, __ATOMIC_RELAXED);
        __atomic_store_n(&common_features, features, __ATOMIC_RELAXED);
    }
    return vqs ? caps : 0;
}

static unsigned select_vl(unsigned requested)
{
    uint32_t supported = __atomic_load_n(&supported_vqs, __ATOMIC_RELAXED);
    if (!supported) return 0;
    unsigned limit = requested / VQ_BYTES;
    if (limit > MAX_VQS) limit = MAX_VQS;
    uint32_t allowed = supported & ((1U << limit) - 1U);
    return VQ_BYTES * (allowed ? 32U - __builtin_clz(allowed) : 1U + __builtin_ctz(supported));
}

unsigned aarch64_sme_max_vl(void)
{
    return select_vl(AARCH64_SVE_MAX_VL);
}

unsigned aarch64_sme_default_vl(void)
{
    unsigned configured = __atomic_load_n(&configured_default_vl, __ATOMIC_RELAXED);
    return configured ? configured : select_vl(32);
}

int aarch64_sme_set_default_vl(int vl)
{
    if (vl == -1) vl = aarch64_sme_max_vl();
    if (vl < VQ_BYTES || vl > 8192 || vl % VQ_BYTES) return -KERNEL_EINVAL;
    unsigned selected = select_vl((unsigned)vl);
    if (!selected) return -KERNEL_EINVAL;
    __atomic_store_n(&configured_default_vl, selected, __ATOMIC_RELAXED);
    return 0;
}

int aarch64_sme_has_zt0(void)
{
    return __atomic_load_n(&supported_vqs, __ATOMIC_RELAXED) && (common_features & SME_ZT0);
}

static size_t za_size(unsigned vl)
{
    return (size_t)vl * vl + (aarch64_sme_has_zt0() ? AARCH64_ZT0_BYTES : 0);
}

void *aarch64_sme_za_data(const struct aarch64_sme_state *sme)
{
    return sme->buffer->data;
}

void *aarch64_sme_zt_data(const struct aarch64_sme_state *sme)
{
    return sme->buffer->data + (size_t)sme->vl * sme->vl;
}

void *aarch64_sme_streaming_data(const struct aarch64_sme_state *sme)
{
    return sme->buffer->data + za_size(sme->vl);
}

static int reserve_state(struct kernel_heap *heap, struct aarch64_sme_state *sme)
{
    if (sme->buffer) return 0;
    struct aarch64_sme_buffer *buffer;
    size_t size = za_size(sme->vl) + aarch64_sve_payload_size(sme->vl);
    if (kernel_heap_allocate_nosleep(heap, sizeof(*buffer) + size, (void **)&buffer))
        return -KERNEL_ENOMEM;
    buffer->heap = heap;
    sme->buffer = buffer;
    return 0;
}

int aarch64_sme_reserve(struct kernel_task *task)
{
    return reserve_state(task->files.heap, &task->fpu.sme);
}

void aarch64_sme_init(struct arch_fpu_state *fpu)
{
    if (!fpu->sme.vl) fpu->sme.vl = aarch64_sme_default_vl();
}

void aarch64_sme_release(struct arch_fpu_state *fpu)
{
    struct aarch64_sme_buffer *buffer = fpu->sme.buffer;
    fpu->sme.buffer = NULL;
    fpu->sme.svcr = 0;
    if (buffer) kernel_heap_release(buffer->heap, buffer);
}

void aarch64_sme_exec(struct arch_fpu_state *fpu)
{
    if (!fpu->sme.vl) return;
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_cpu_current()->sme_user_access) set_svcr(0);
    set_access(0);
    __asm__ volatile("msr S3_3_C13_C0_5, xzr" ::: "memory");
    fpu->sme.tpidr2 = 0;
    aarch64_sme_release(fpu);
    fpu->sme.vl = fpu->sme.onexec ? fpu->sme.onexec : aarch64_sme_default_vl();
    if (!fpu->sme.inherit) fpu->sme.onexec = 0;
}

int aarch64_sme_save(struct arch_fpu_state *fpu)
{
    struct aarch64_sme_state *sme = &fpu->sme;
    __asm__ volatile("mrs %0, S3_3_C13_C0_5" : "=r"(sme->tpidr2));
    if (!sme->buffer) return 0;
    uint64_t mode;
    __asm__ volatile("mrs %0, S3_3_C4_C2_2" : "=r"(mode));
    sme->svcr = mode & (AARCH64_SVCR_SM | AARCH64_SVCR_ZA);
    if (sme->svcr & AARCH64_SVCR_ZA)
        aarch64_sme_save_za(sme->buffer->data, sme->vl, common_features & SME_ZT0);
    if (!(sme->svcr & AARCH64_SVCR_SM)) return 0;
    aarch64_sve_save_regs(aarch64_sme_streaming_data(sme), common_features & SME_FA64);
    __asm__ volatile("mrs %0, fpcr\n\tmrs %1, fpsr"
                     : "=r"(fpu->image->fpcr), "=r"(fpu->image->fpsr));
    fpu->sve_live = 0;
    return 1;
}

int aarch64_sme_restore(struct arch_fpu_state *fpu)
{
    const struct aarch64_sme_state *sme = &fpu->sme;
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->sme_user_access) set_svcr(0);
    set_access(sme->buffer != NULL);
    if (!sme->vl) return 0;
    if (!cpu->sme_tpidr2_access) {
        /* Only expose TPIDR2 after the common lengths are known. */
        uint64_t sctlr;
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(sctlr | SCTLR_ENTP2) : "memory");
        cpu->sme_tpidr2_access = 1;
    }
    __asm__ volatile("msr S3_3_C13_C0_5, %0" :: "r"(sme->tpidr2) : "memory");
    if (!sme->buffer) return 0;
    program_vl(sme->vl);
    set_svcr(sme->svcr);
    if (sme->svcr & AARCH64_SVCR_ZA)
        aarch64_sme_restore_za(sme->buffer->data, sme->vl, common_features & SME_ZT0);
    if (!(sme->svcr & AARCH64_SVCR_SM)) return 0;
    aarch64_sve_restore_regs(aarch64_sme_streaming_data(sme), common_features & SME_FA64);
    __asm__ volatile("msr fpcr, %0\n\tmsr fpsr, %1" ::
                     "r"(fpu->image->fpcr), "r"(fpu->image->fpsr) : "memory");
    return 1;
}

void aarch64_sme_syscall(struct arch_fpu_state *fpu)
{
    uint64_t mode;
    __asm__ volatile("mrs %0, S3_3_C4_C2_2" : "=r"(mode));
    if (mode & AARCH64_SVCR_SM) set_svcr(mode & AARCH64_SVCR_ZA);
    fpu->sme.svcr = mode & AARCH64_SVCR_ZA;
}

int aarch64_sme_first_use(struct kernel_task *task, uint64_t esr)
{
    struct arch_fpu_state *fpu = &task->fpu;
    if (!fpu->sme.vl || (esr & 7U) || fpu->sme.buffer) return 0;
    if (aarch64_sme_reserve(task)) kernel_user_group_exit(KERNEL_THREAD_EXIT_SIGNAL, 9, 0);
    program_vl(fpu->sme.vl);
    set_access(1);
    return 1;
}

int aarch64_sme_clone(struct kernel_task *child, const struct kernel_task *parent, int share_mm)
{
    const struct aarch64_sme_state *source = &parent->fpu.sme;
    struct aarch64_sme_state *destination = &child->fpu.sme;
    destination->vl = source->vl;
    destination->onexec = source->onexec;
    destination->inherit = source->inherit;
    if (share_mm) return 0;
    destination->tpidr2 = source->tpidr2;
    if (!(source->svcr & AARCH64_SVCR_ZA)) return 0;
    if (aarch64_sme_reserve(child)) return -KERNEL_ENOMEM;
    memcpy(destination->buffer->data, source->buffer->data, za_size(source->vl));
    destination->svcr = AARCH64_SVCR_ZA;
    return 0;
}

int aarch64_sme_prepare_config(struct aarch64_sme_state *sme, uint64_t arg)
{
    if (!sme->vl) return -KERNEL_EINVAL;
    unsigned vl = arg & AARCH64_SVE_VL_MASK;
    if (vl < VQ_BYTES || vl > 8192 || vl % VQ_BYTES ||
        (arg & ~(uint64_t)(AARCH64_SVE_VL_MASK | AARCH64_SVE_VL_INHERIT | AARCH64_SVE_VL_ONEXEC)))
        return -KERNEL_EINVAL;
    vl = select_vl(vl);
    int onexec = (arg & AARCH64_SVE_VL_ONEXEC) != 0;
    if (!onexec) sme->vl = vl;
    sme->inherit = (arg & AARCH64_SVE_VL_INHERIT) != 0;
    sme->onexec = (onexec || sme->inherit) ? vl : 0;
    return vl | (sme->inherit ? AARCH64_SVE_VL_INHERIT : 0);
}

int aarch64_sme_configure_stopped(struct kernel_task *target, uint64_t arg)
{
    struct arch_fpu_state *fpu = &target->fpu;
    struct aarch64_sme_state next = fpu->sme;
    int result = aarch64_sme_prepare_config(&next, arg);
    if (result < 0) return result;
    if (next.vl != fpu->sme.vl) {
        next.buffer = NULL;
        next.svcr &= AARCH64_SVCR_SM;
        if (next.svcr) {
            int error = reserve_state(target->files.heap, &next);
            if (error) return error;
            void *streaming = aarch64_sme_streaming_data(&next);
            memset(streaming, 0, aarch64_sve_payload_size(next.vl));
            aarch64_sve_transfer_low_lanes(fpu->image, aarch64_sme_streaming_data(&fpu->sme), fpu->sme.vl, 0);
            aarch64_sve_transfer_low_lanes(fpu->image, streaming, next.vl, 1);
        }
        aarch64_sme_release(fpu);
    }
    fpu->sme = next;
    return 0;
}

int64_t aarch64_sme_prctl(struct kernel_task *task, unsigned option, uint64_t arg)
{
    struct aarch64_sme_state *sme = &task->fpu.sme;
    if (!sme->vl) return -KERNEL_EINVAL;
    if (option == AARCH64_PR_SME_GET_VL)
        return sme->vl | (sme->inherit ? AARCH64_SVE_VL_INHERIT : 0);
    struct aarch64_sme_state next = *sme;
    int result = aarch64_sme_prepare_config(&next, arg);
    if (result < 0) return result;
    if (next.vl != sme->vl) {
        KERNEL_IRQ_SCOPE(irq);
        if (sme->buffer) set_svcr(0);
        set_access(0);
        aarch64_sme_release(&task->fpu);
        sme->vl = next.vl;
    }
    sme->inherit = next.inherit;
    sme->onexec = next.onexec;
    return result;
}
