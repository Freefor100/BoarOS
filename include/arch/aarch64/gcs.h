#ifndef BOAROS_ARCH_AARCH64_GCS_H
#define BOAROS_ARCH_AARCH64_GCS_H

#include <stdint.h>

#define AARCH64_GCSCRE0_NTR (UINT64_C(1) << 10)
#define AARCH64_GCSCRE0_STREN (UINT64_C(1) << 9)
#define AARCH64_GCSCRE0_PUSHMEN (UINT64_C(1) << 8)
#define AARCH64_GCSCRE0_RVCHKEN (UINT64_C(1) << 5)
#define AARCH64_GCSCRE0_PCRSEL UINT64_C(1)
#define AARCH64_ESR_GCS (UINT64_C(1) << (32 + 8)) /* ISS2.GCS in a data abort */
#define AARCH64_NT_ARM_GCS 0x410

enum {
    AARCH64_PR_GET_SHADOW_STACK_STATUS = 74,
    AARCH64_PR_SET_SHADOW_STACK_STATUS = 75,
    AARCH64_PR_LOCK_SHADOW_STACK_STATUS = 76,
    AARCH64_GCS_ENABLE = 1,
    AARCH64_GCS_WRITE = 2,
    AARCH64_GCS_PUSH = 4,
    AARCH64_GCS_MODE_MASK = AARCH64_GCS_ENABLE | AARCH64_GCS_WRITE | AARCH64_GCS_PUSH,
};

struct kernel_task;
struct aarch64_gcs_state {
    uint64_t pointer;
    uint64_t base, size; /* The initial mapping belongs to this thread. */
    uint32_t mode, locked; /* Linux widens the lock mask in the regset. */
};

struct aarch64_gcs_regset {
    uint64_t features_enabled, features_locked, gcspr_el0;
};

_Static_assert(sizeof(struct aarch64_gcs_regset) == 24, "Linux NT_ARM_GCS layout");

void aarch64_gcs_read_regset(const struct kernel_task *, struct aarch64_gcs_regset *, int live);
int aarch64_gcs_ptrace(struct kernel_task *tracer, struct kernel_task *target,
                      uint64_t iovec, int write);
void aarch64_gcs_switch(struct kernel_task *previous, const struct kernel_task *next);
void aarch64_gcs_exec(struct kernel_task *);
int aarch64_gcs_clone(struct kernel_task *child, const struct kernel_task *parent, int shared,
                      uint64_t stack_size);
int aarch64_gcs_release(struct kernel_task *);
int64_t aarch64_gcs_prctl(struct kernel_task *, uint32_t option, const uint64_t arguments[6]);
int aarch64_gcs_write(struct kernel_task *, uint64_t address, uint64_t value);
void aarch64_gcs_set_thread_mode(struct kernel_task *, uint64_t mode);
void aarch64_gcs_set_thread_pointer(struct kernel_task *, uint64_t pointer);

static inline void aarch64_gcs_sync_memory(void)
{
    /* GCSB DSYNC orders guarded and ordinary memory accesses. */
    __asm__ volatile(".inst 0xd503227f" ::: "memory");
}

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
