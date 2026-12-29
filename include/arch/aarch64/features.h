#ifndef BOAROS_ARCH_AARCH64_FEATURES_H
#define BOAROS_ARCH_AARCH64_FEATURES_H

#include <stdint.h>

/* Linux AArch64 AT_HWCAP bit positions. */
enum {
    AARCH64_HWCAP_FP = 1U << 0,
    AARCH64_HWCAP_ASIMD = 1U << 1,
    AARCH64_HWCAP_AES = 1U << 3,
    AARCH64_HWCAP_PMULL = 1U << 4,
    AARCH64_HWCAP_SHA1 = 1U << 5,
    AARCH64_HWCAP_SHA2 = 1U << 6,
    AARCH64_HWCAP_CRC32 = 1U << 7,
    AARCH64_HWCAP_ATOMICS = 1U << 8,
    AARCH64_HWCAP_CPUID = 1U << 11,
    AARCH64_HWCAP_SVE = 1U << 22,
    AARCH64_HWCAP_PACA = 1U << 30,
    AARCH64_HWCAP_PACG = 1U << 31,
};

#define AARCH64_HWCAP_GCS         (UINT64_C(1) << 32)
#define AARCH64_HWCAP_F8MM8       (UINT64_C(1) << 35)
#define AARCH64_HWCAP_F8MM4       (UINT64_C(1) << 36)

/* Linux AArch64 AT_HWCAP2 feature bits. */
#define AARCH64_HWCAP2_SVE2       (UINT64_C(1) << 1)
#define AARCH64_HWCAP2_SVEAES     (UINT64_C(1) << 2)
#define AARCH64_HWCAP2_SVEPMULL   (UINT64_C(1) << 3)
#define AARCH64_HWCAP2_SVEBITPERM (UINT64_C(1) << 4)
#define AARCH64_HWCAP2_SVESHA3    (UINT64_C(1) << 5)
#define AARCH64_HWCAP2_SVESM4     (UINT64_C(1) << 6)
#define AARCH64_HWCAP2_SVEI8MM    (UINT64_C(1) << 9)
#define AARCH64_HWCAP2_SVEF32MM   (UINT64_C(1) << 10)
#define AARCH64_HWCAP2_SVEF64MM   (UINT64_C(1) << 11)
#define AARCH64_HWCAP2_SVEBF16    (UINT64_C(1) << 12)
#define AARCH64_HWCAP2_BTI        (UINT64_C(1) << 17)
#define AARCH64_HWCAP2_MTE        (UINT64_C(1) << 18)
#define AARCH64_HWCAP2_SME        (UINT64_C(1) << 23)
#define AARCH64_HWCAP2_SME_I16I64 (UINT64_C(1) << 24)
#define AARCH64_HWCAP2_SME_F64F64 (UINT64_C(1) << 25)
#define AARCH64_HWCAP2_SME_I8I32  (UINT64_C(1) << 26)
#define AARCH64_HWCAP2_SME_F16F32 (UINT64_C(1) << 27)
#define AARCH64_HWCAP2_SME_B16F32 (UINT64_C(1) << 28)
#define AARCH64_HWCAP2_SME_F32F32 (UINT64_C(1) << 29)
#define AARCH64_HWCAP2_SME_FA64   (UINT64_C(1) << 30)
#define AARCH64_HWCAP2_SVE_EBF16  (UINT64_C(1) << 33)
#define AARCH64_HWCAP2_SVE2P1     (UINT64_C(1) << 36)
#define AARCH64_HWCAP2_SME2       (UINT64_C(1) << 37)
#define AARCH64_HWCAP2_SME2P1     (UINT64_C(1) << 38)
#define AARCH64_HWCAP2_SME_I16I32 (UINT64_C(1) << 39)
#define AARCH64_HWCAP2_SME_BI32I32 (UINT64_C(1) << 40)
#define AARCH64_HWCAP2_SME_B16B16 (UINT64_C(1) << 41)
#define AARCH64_HWCAP2_SME_F16F16 (UINT64_C(1) << 42)
#define AARCH64_HWCAP2_MOPS       (UINT64_C(1) << 43)
#define AARCH64_HWCAP2_SVE_B16B16 (UINT64_C(1) << 45)
#define AARCH64_HWCAP2_FPMR       (UINT64_C(1) << 48)
#define AARCH64_HWCAP2_F8CVT      (UINT64_C(1) << 51)
#define AARCH64_HWCAP2_F8FMA      (UINT64_C(1) << 52)
#define AARCH64_HWCAP2_F8DP4     (UINT64_C(1) << 53)
#define AARCH64_HWCAP2_F8DP2     (UINT64_C(1) << 54)
#define AARCH64_HWCAP2_F8E4M3    (UINT64_C(1) << 55)
#define AARCH64_HWCAP2_F8E5M2    (UINT64_C(1) << 56)
#define AARCH64_HWCAP2_SME_LUTV2  (UINT64_C(1) << 57)
#define AARCH64_HWCAP2_SME_F8F16  (UINT64_C(1) << 58)
#define AARCH64_HWCAP2_SME_F8F32  (UINT64_C(1) << 59)
#define AARCH64_HWCAP2_SME_SF8FMA (UINT64_C(1) << 60)
#define AARCH64_HWCAP2_SME_SF8DP4 (UINT64_C(1) << 61)
#define AARCH64_HWCAP2_SME_SF8DP2 (UINT64_C(1) << 62)

#define AARCH64_SCTLR_MSCEN       (UINT64_C(1) << 33)
#define AARCH64_SCTLR_ENFPM       (UINT64_C(1) << 34)

void aarch64_enable_user_features(void);
int aarch64_supports_aarch32_el0(void);
uint64_t aarch64_user_hwcap(void);
uint64_t aarch64_user_hwcap2(void);
uint64_t aarch64_user_pstate_mask(void);
uint64_t aarch64_user_minsigstksz(void);
uint32_t aarch64_cpu_midr(unsigned logical);
int aarch64_user_id_register(unsigned crm, unsigned op2, uint64_t *value);

#endif
