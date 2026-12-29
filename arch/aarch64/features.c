#include <arch/aarch64/features.h>
#include <arch/aarch64/hwdebug.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/pauth.h>
#include <arch/aarch64/pmu.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/sme.h>
#include <arch/aarch64/user.h>
#include <kernel/cpu.h>

static uint64_t user_hwcap;
static uint64_t user_hwcap2;
static uint64_t user_pstate_mask;
static uint32_t cpu_midr[BOAROS_MAX_CPUS];

/* The levels in each ID_AA64ZFR0_EL1 field are ordered from least to most
 * capable so the same table can decode hardware and synthesize the EL0 view. */
static const struct sve_feature {
    uint64_t bit;
    unsigned shift, level;
} sve_features[] = {
    {AARCH64_HWCAP2_SVE2, 0, 1}, {AARCH64_HWCAP2_SVE2P1, 0, 2},
    {AARCH64_HWCAP2_SVEAES, 4, 1}, {AARCH64_HWCAP2_SVEPMULL, 4, 2},
    {AARCH64_HWCAP2_SVEBITPERM, 16, 1},
    {AARCH64_HWCAP2_SVEBF16, 20, 1}, {AARCH64_HWCAP2_SVE_EBF16, 20, 2},
    {AARCH64_HWCAP2_SVE_B16B16, 24, 1},
    {AARCH64_HWCAP2_SVESHA3, 32, 1}, {AARCH64_HWCAP2_SVESM4, 40, 1},
    {AARCH64_HWCAP2_SVEI8MM, 44, 1},
    {AARCH64_HWCAP2_SVEF32MM, 52, 1}, {AARCH64_HWCAP2_SVEF64MM, 56, 1},
};

#if defined(BOAROS_AARCH64_SCHEDULER)
static const struct fp8_feature {
    uint64_t bit;
    unsigned shift, word;
} fp8_features[] = {
    {AARCH64_HWCAP2_F8E5M2, 0, 1}, {AARCH64_HWCAP2_F8E4M3, 1, 1},
    {AARCH64_HWCAP_F8MM4, 26, 0}, {AARCH64_HWCAP_F8MM8, 27, 0},
    {AARCH64_HWCAP2_F8DP2, 28, 1}, {AARCH64_HWCAP2_F8DP4, 29, 1},
    {AARCH64_HWCAP2_F8FMA, 30, 1}, {AARCH64_HWCAP2_F8CVT, 31, 1},
};

static int discover_fp8(uint64_t *caps, uint64_t *caps2)
{
    uint64_t pfr2;
    __asm__ volatile("mrs %0, S3_0_C0_C4_2" : "=r"(pfr2)); /* ID_AA64PFR2_EL1 */
    if (!((pfr2 >> 32) & 15U)) return 0;
    uint64_t id, control;
    __asm__ volatile("mrs %0, S3_0_C0_C4_7\n\tmrs %1, sctlr_el1"
                     : "=r"(id), "=r"(control)); /* ID_AA64FPFR0_EL1 */
    /* Defer EL0 access until all online processors have contributed. */
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(control & ~AARCH64_SCTLR_ENFPM) : "memory");
    uint64_t *words[] = {caps, caps2};
    *caps2 |= AARCH64_HWCAP2_FPMR;
    for (unsigned i = 0; i < sizeof(fp8_features) / sizeof(fp8_features[0]); ++i) {
        const struct fp8_feature *feature = &fp8_features[i];
        if (id & (UINT64_C(1) << feature->shift)) *words[feature->word] |= feature->bit;
    }
    return 1;
}

static uint64_t user_fpfr0(void)
{
    const uint64_t words[] = {aarch64_user_hwcap(), aarch64_user_hwcap2()};
    uint64_t id = 0;
    for (unsigned i = 0; i < sizeof(fp8_features) / sizeof(fp8_features[0]); ++i) {
        const struct fp8_feature *feature = &fp8_features[i];
        if (words[feature->word] & feature->bit) id |= UINT64_C(1) << feature->shift;
    }
    return id;
}

static uint64_t sve_hwcap2(void)
{
    uint64_t id;
    __asm__ volatile("mrs %0, S3_0_C0_C4_4" : "=r"(id)); /* ID_AA64ZFR0_EL1 */
    uint64_t caps = 0;
    for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i) {
        const struct sve_feature *feature = &sve_features[i];
        if (((id >> feature->shift) & 15U) >= feature->level) caps |= feature->bit;
    }
    return caps;
}
#endif

static unsigned user_mte_level;
static unsigned supports_aarch32_el0;

int aarch64_supports_aarch32_el0(void)
{
    return __atomic_load_n(&supports_aarch32_el0, __ATOMIC_RELAXED);
}

unsigned aarch64_user_mte_level(void)
{
    return __atomic_load_n(&user_mte_level, __ATOMIC_RELAXED);
}

void aarch64_enable_user_features(void)
{
    uint64_t isar0, pfr0, pfr1, midr;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    unsigned aarch32_el0 = (pfr0 & 15U) == 2U;
    __asm__ volatile("mrs %0, id_aa64isar0_el1\n\tmrs %1, id_aa64pfr1_el1\n\tmrs %2, midr_el1"
                     : "=r"(isar0), "=r"(pfr1), "=r"(midr));
    uint64_t user_control = (UINT64_C(1) << 14) | /* SCTLR_EL1.DZE */
                            (UINT64_C(1) << 15) | /* SCTLR_EL1.UCT */
                            (UINT64_C(1) << 26);  /* SCTLR_EL1.UCI */
    uint64_t deferred_control = 0;
#if defined(BOAROS_AARCH64_SCHEDULER)
    if (pfr1 & 15U) user_control |= UINT64_C(1) << 35; /* SCTLR_EL1.BT0 */
    uint64_t isar2;
    __asm__ volatile("mrs %0, S3_0_C0_C6_2" : "=r"(isar2)); /* ID_AA64ISAR2_EL1 */
    if ((isar2 >> 16) & 15U) deferred_control |= AARCH64_SCTLR_MSCEN;
#endif
    const uint64_t kernel_timer_access = (UINT64_C(1) << 0) | /* CNTKCTL_EL1.EL0PCTEN */
                                         (UINT64_C(1) << 8) | /* CNTKCTL_EL1.EL0VTEN */
                                         (UINT64_C(1) << 9);  /* CNTKCTL_EL1.EL0PTEN */
    uint64_t access;
    __asm__ volatile("mrs %0, cpacr_el1" : "=r"(access));
    access |= UINT64_C(3) << 20;
    __asm__ volatile("msr cpacr_el1, %0" :: "r"(access) : "memory");
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(access));
    __asm__ volatile("msr sctlr_el1, %0" :: "r"((access | user_control) & ~deferred_control) : "memory");
    __asm__ volatile("mrs %0, cntkctl_el1" : "=r"(access));
    /* Permit EL0 reads of the virtual counter, reserving timer programming to EL1. */
    access = (access & ~kernel_timer_access) | (UINT64_C(1) << 1); /* EL0VCTEN */
    __asm__ volatile("msr cntkctl_el1, %0\n\tisb" :: "r"(access) : "memory");

    uint64_t pstate = AARCH64_PSTATE_NZCV;
    /* FEAT_BTI supplies PSTATE.BTYPE even when no user page is guarded. */
    if (pfr1 & 15U) pstate |= AARCH64_PSTATE_BTYPE;
    unsigned logical = 0;
#if BOAROS_MAX_CPUS > 1
    logical = kernel_cpu_current()->logical_id;
#endif
    cpu_midr[logical] = midr;
    unsigned aes = (isar0 >> 4) & 15;
    unsigned mte_level = 0;
    uint64_t caps = AARCH64_HWCAP_FP | AARCH64_HWCAP_ASIMD;
    uint64_t caps2 = 0;
#if defined(BOAROS_AARCH64_SCHEDULER)
    aarch64_hwdebug_init_cpu(logical);
    caps |= AARCH64_HWCAP_CPUID | aarch64_pauth_discover_cpu(logical);
    if (aarch64_mmu_gcs_available()) caps |= AARCH64_HWCAP_GCS;
    aarch64_pmu_discover_cpu(logical);
    if (deferred_control & AARCH64_SCTLR_MSCEN) caps2 |= AARCH64_HWCAP2_MOPS;
    if (pfr1 & 15U) caps2 |= AARCH64_HWCAP2_BTI;
    if (aarch64_mte_storage_active()) {
        aarch64_mte_initialize_user_cpu();
        mte_level = ((pfr1 >> 8) & 15U) >= 3 ? 3 : 2;
        caps2 |= AARCH64_HWCAP2_MTE;
        pstate |= AARCH64_PSTATE_TCO;
    }
    aarch64_sve_discover_cpu(logical);
    int has_fpmr = discover_fp8(&caps, &caps2);
    caps2 |= aarch64_sme_discover_cpu(logical, has_fpmr);
    if (aarch64_sve_max_vl()) {
        caps |= AARCH64_HWCAP_SVE;
        caps2 |= sve_hwcap2();
    }
#endif
    if (aes >= 1) caps |= AARCH64_HWCAP_AES;
    if (aes >= 2) caps |= AARCH64_HWCAP_PMULL;
    if ((isar0 >> 8) & 15) caps |= AARCH64_HWCAP_SHA1;
    if ((isar0 >> 12) & 15) caps |= AARCH64_HWCAP_SHA2;
    if ((isar0 >> 16) & 15) caps |= AARCH64_HWCAP_CRC32;
    if (((isar0 >> 20) & 15) >= 2) caps |= AARCH64_HWCAP_ATOMICS;
    /* Every secondary contributes before any user image is built. */
#if BOAROS_MAX_CPUS > 1
    if (logical) {
        __atomic_fetch_and(&supports_aarch32_el0, aarch32_el0, __ATOMIC_RELAXED);
        __atomic_fetch_and(&user_hwcap, caps, __ATOMIC_RELAXED);
        __atomic_fetch_and(&user_hwcap2, caps2, __ATOMIC_RELAXED);
        __atomic_fetch_and(&user_pstate_mask, pstate, __ATOMIC_RELAXED);
        unsigned previous = aarch64_user_mte_level();
        while (mte_level < previous &&
               !__atomic_compare_exchange_n(&user_mte_level, &previous, mte_level, 1,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
        return;
    }
#endif
    __atomic_store_n(&supports_aarch32_el0, aarch32_el0, __ATOMIC_RELAXED);
    __atomic_store_n(&user_hwcap, caps, __ATOMIC_RELAXED);
    __atomic_store_n(&user_hwcap2, caps2, __ATOMIC_RELAXED);
    __atomic_store_n(&user_pstate_mask, pstate, __ATOMIC_RELAXED);
    __atomic_store_n(&user_mte_level, mte_level, __ATOMIC_RELAXED);
}

uint64_t aarch64_user_hwcap(void)
{
    return __atomic_load_n(&user_hwcap, __ATOMIC_RELAXED);
}

uint64_t aarch64_user_hwcap2(void)
{
    return __atomic_load_n(&user_hwcap2, __ATOMIC_RELAXED);
}

uint64_t aarch64_user_pstate_mask(void)
{
    return __atomic_load_n(&user_pstate_mask, __ATOMIC_RELAXED);
}

uint32_t aarch64_cpu_midr(unsigned logical)
{
    return cpu_midr[logical];
}

static uint64_t user_isar0(void)
{
    uint64_t caps = aarch64_user_hwcap();
    return ((caps & AARCH64_HWCAP_PMULL) ? 2U << 4 : (caps & AARCH64_HWCAP_AES) ? 1U << 4 : 0U) |
        ((caps & AARCH64_HWCAP_SHA1) ? 1U << 8 : 0U) |
        ((caps & AARCH64_HWCAP_SHA2) ? 1U << 12 : 0U) |
        ((caps & AARCH64_HWCAP_CRC32) ? 1U << 16 : 0U) |
        ((caps & AARCH64_HWCAP_ATOMICS) ? 2U << 20 : 0U);
}

static uint64_t user_zfr0(void)
{
    uint64_t caps = aarch64_user_hwcap2();
    uint64_t id = 0;
    for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i) {
        const struct sve_feature *feature = &sve_features[i];
        if (caps & feature->bit)
            id = (id & ~(UINT64_C(15) << feature->shift)) |
                ((uint64_t)feature->level << feature->shift);
    }
    return id;
}

int aarch64_user_id_register(unsigned crm, unsigned op2, uint64_t *value)
{
    /* Linux's native ID-register window is S3_0_C0_Cm_op2. CRm 0
     * whitelists identification registers independently from feature IDs. */
    if (crm == 0) {
        switch (op2) {
        case 0: /* MIDR_EL1 is local to the CPU executing the instruction. */
            __asm__ volatile("mrs %0, midr_el1" : "=r"(*value));
            return 1;
        case 5: /* MPIDR_EL1 exposes the architecturally required bit only. */
            *value = UINT64_C(1) << 31;
            return 1;
        case 6: /* REVIDR_EL1 is implementation-defined and reads as zero. */
            *value = 0;
            return 1;
        default:
            return 0;
        }
    }
    if (crm < 2 || crm > 7) return 0;

    switch (crm * 8 + op2) {
    case 4 * 8: /* ID_AA64PFR0_EL1: AArch64 EL0/EL1, baseline FP/AdvSIMD. */
        *value = 0x11;
        if (aarch64_user_hwcap() & AARCH64_HWCAP_SVE) *value |= UINT64_C(1) << 32;
        break;
    case 4 * 8 + 1: /* ID_AA64PFR1_EL1.BT, MTE, SME and GCS */
        *value = (aarch64_user_hwcap2() & AARCH64_HWCAP2_BTI) != 0;
        *value |= (uint64_t)aarch64_user_mte_level() << 8;
        if (aarch64_user_hwcap2() & AARCH64_HWCAP2_SME)
            *value |= (aarch64_user_hwcap2() & AARCH64_HWCAP2_SME2 ? UINT64_C(2) : UINT64_C(1)) << 24;
        if (aarch64_user_hwcap() & AARCH64_HWCAP_GCS) *value |= UINT64_C(1) << 44;
        break;
    case 4 * 8 + 4: /* ID_AA64ZFR0_EL1 */
        *value = user_zfr0();
        break;
    case 5 * 8: /* ID_AA64DFR0_EL1: architectural base DebugVer, other fields hidden. */
        *value = 6;
        break;
    case 6 * 8: /* ID_AA64ISAR0_EL1: common, supported instruction levels. */
        *value = user_isar0();
        break;
#if defined(BOAROS_AARCH64_SCHEDULER)
    case 4 * 8 + 2: /* ID_AA64PFR2_EL1 */
        *value = aarch64_user_hwcap2() & AARCH64_HWCAP2_FPMR ? UINT64_C(1) << 32 : 0;
        break;
    case 4 * 8 + 5: /* ID_AA64SMFR0_EL1 */
        *value = aarch64_sme_user_id(aarch64_user_hwcap2());
        break;
    case 4 * 8 + 7: /* ID_AA64FPFR0_EL1 */
        *value = user_fpfr0();
        break;
    case 6 * 8 + 1: /* ID_AA64ISAR1_EL1 */
        *value = aarch64_pauth_user_id(op2);
        break;
    case 6 * 8 + 2: /* ID_AA64ISAR2_EL1 */
        *value = aarch64_pauth_user_id(op2);
        if (aarch64_user_hwcap2() & AARCH64_HWCAP2_MOPS) *value |= UINT64_C(1) << 16;
        break;
#endif
    case 7 * 8: /* ID_AA64MMFR0_EL1: hidden granule fields use not-implemented encodings. */
        *value = UINT64_C(0x111ff000000);
        break;
    default:
        /* Reserved and unimplemented features, including AArch32, are RAZ. */
        *value = 0;
        break;
    }
    return 1;
}
