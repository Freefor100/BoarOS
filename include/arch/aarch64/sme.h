#ifndef BOAROS_ARCH_AARCH64_SME_H
#define BOAROS_ARCH_AARCH64_SME_H

#include <stdint.h>

struct aarch64_sme_buffer;
struct arch_fpu_state;
struct kernel_task;

enum {
    AARCH64_PR_SME_SET_VL = 63,
    AARCH64_PR_SME_GET_VL = 64,
    AARCH64_SVCR_SM = 1,
    AARCH64_SVCR_ZA = 2,
    AARCH64_ZT0_BYTES = 64,
    AARCH64_NT_ARM_SSVE = 0x40b,
    AARCH64_NT_ARM_ZA = 0x40c,
    AARCH64_NT_ARM_ZT = 0x40d,
};

struct aarch64_sme_state {
    struct aarch64_sme_buffer *buffer;
    uint64_t tpidr2;
    uint16_t vl, onexec;
    uint8_t svcr, inherit;
};

uint64_t aarch64_sme_discover_cpu(unsigned logical, int has_fpmr);
uint64_t aarch64_sme_user_id(uint64_t capabilities);
unsigned aarch64_sme_max_vl(void);
unsigned aarch64_sme_default_vl(void);
int aarch64_sme_set_default_vl(int vl);
int aarch64_sme_has_zt0(void);
int aarch64_sme_reserve(struct kernel_task *);
int aarch64_sme_prepare_config(struct aarch64_sme_state *, uint64_t arg);
int aarch64_sme_configure_stopped(struct kernel_task *, uint64_t arg);
void *aarch64_sme_za_data(const struct aarch64_sme_state *);
void *aarch64_sme_zt_data(const struct aarch64_sme_state *);
void *aarch64_sme_streaming_data(const struct aarch64_sme_state *);
void aarch64_sme_init(struct arch_fpu_state *);
void aarch64_sme_exec(struct arch_fpu_state *);
void aarch64_sme_release(struct arch_fpu_state *);
int aarch64_sme_first_use(struct kernel_task *, uint64_t esr);
int aarch64_sme_save(struct arch_fpu_state *);
int aarch64_sme_restore(struct arch_fpu_state *);
void aarch64_sme_syscall(struct arch_fpu_state *);
int aarch64_sme_clone(struct kernel_task *child, const struct kernel_task *parent, int share_mm);
int64_t aarch64_sme_prctl(struct kernel_task *, unsigned option, uint64_t arg);

#endif
