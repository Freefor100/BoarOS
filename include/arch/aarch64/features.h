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
};

void aarch64_enable_user_features(void);
uint64_t aarch64_user_hwcap(void);
uint64_t aarch64_user_pstate_mask(void);
uint64_t aarch64_user_minsigstksz(void);
uint32_t aarch64_cpu_midr(unsigned logical);
int aarch64_user_id_register(unsigned crm, unsigned op2, uint64_t *value);

#endif
