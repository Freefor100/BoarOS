#ifndef BOAROS_ARCH_AARCH64_SVE_H
#define BOAROS_ARCH_AARCH64_SVE_H

#include <stddef.h>
#include <stdint.h>

struct arch_fpu_state;
struct aarch64_fpsimd_state;
struct kernel_heap;
struct kernel_task;

enum {
    AARCH64_PR_SVE_SET_VL = 50,
    AARCH64_PR_SVE_GET_VL = 51,
    AARCH64_SVE_VL_MASK = 0xffff,
    AARCH64_SVE_VL_INHERIT = 1U << 17,
    AARCH64_SVE_VL_ONEXEC = 1U << 18,
    AARCH64_NT_ARM_SVE = 0x405,
    AARCH64_SVE_MAX_VL = 256,
};

static inline size_t aarch64_sve_payload_size(unsigned vl)
{
    return 32U * vl + 17U * (vl / 8U);
}

static inline size_t aarch64_sve_aligned_size(unsigned vl)
{
    return (aarch64_sve_payload_size(vl) + 15U) & ~(size_t)15U;
}

void aarch64_sve_discover_cpu(unsigned logical);
unsigned aarch64_sve_max_vl(void);
unsigned aarch64_sve_default_vl(void);
int aarch64_sve_set_default_vl(int vl);
void aarch64_sve_init(struct arch_fpu_state *);
void aarch64_sve_exec(struct arch_fpu_state *);
void aarch64_sve_release(struct arch_fpu_state *);
void aarch64_sve_set_access(int enable);
void aarch64_sve_syscall(struct arch_fpu_state *);
int aarch64_sve_first_use(struct kernel_task *);
int64_t aarch64_sve_prctl(struct kernel_task *, unsigned option, uint64_t arg);
int aarch64_sve_configure(struct arch_fpu_state *, uint64_t arg);

void *aarch64_sve_data(const struct arch_fpu_state *);
int aarch64_sve_reserve(struct kernel_task *);
void aarch64_sve_sync_low_lanes(struct arch_fpu_state *, int to_sve);
void aarch64_sve_transfer_low_lanes(struct aarch64_fpsimd_state *, void *, unsigned vl, int to_sve);
void aarch64_sve_save(struct arch_fpu_state *);
void aarch64_sve_restore(struct arch_fpu_state *);
void aarch64_sve_save_regs(void *, int ffr);
void aarch64_sve_restore_regs(const void *, int ffr);
int aarch64_vector_ptrace(struct kernel_task *, struct kernel_task *, unsigned note, uint64_t, int);
size_t aarch64_vector_core_regset(struct kernel_task *, struct kernel_heap *, unsigned note, void **);

#endif
