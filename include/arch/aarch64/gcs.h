#ifndef BOAROS_ARCH_AARCH64_GCS_H
#define BOAROS_ARCH_AARCH64_GCS_H

#include <stdint.h>

#define AARCH64_GCSCRE0_NTR (UINT64_C(1) << 10)
#define AARCH64_GCSCRE0_STREN (UINT64_C(1) << 9)
#define AARCH64_GCSCRE0_RVCHKEN (UINT64_C(1) << 5)
#define AARCH64_GCSCRE0_PCRSEL UINT64_C(1)
#define AARCH64_ESR_GCS (UINT64_C(1) << (32 + 8)) /* ISS2.GCS in a data abort */

static inline void aarch64_gcs_set_user_mode(uint64_t control)
{
    __asm__ volatile("msr S3_0_C2_C5_2, %0\n\tisb" :: "r"(control) : "memory");
}

static inline void aarch64_gcs_set_user_pointer(uint64_t pointer)
{
    __asm__ volatile("msr S3_3_C2_C5_1, %0" :: "r"(pointer) : "memory");
}

static inline uint64_t aarch64_gcs_user_pointer(void)
{
    uint64_t pointer;
    __asm__ volatile("mrs %0, S3_3_C2_C5_1" : "=r"(pointer));
    return pointer;
}

#endif
