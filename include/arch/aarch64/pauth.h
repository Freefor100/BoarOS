#ifndef BOAROS_AARCH64_PAUTH_H
#define BOAROS_AARCH64_PAUTH_H

#define AARCH64_ISAR1_PAUTH_ADDRESS 0xff0
#define AARCH64_ISAR1_PAUTH_GENERIC 0xff000000
#define AARCH64_ISAR2_PAUTH_ADDRESS 0xf000
#define AARCH64_ISAR2_PAUTH_GENERIC 0x0f00

#ifndef __ASSEMBLER__
#include <stddef.h>
#include <stdint.h>

enum {
    AARCH64_PR_PAC_RESET_KEYS = 54,
    AARCH64_PR_PAC_SET_ENABLED_KEYS = 60,
    AARCH64_PR_PAC_GET_ENABLED_KEYS = 61,
    AARCH64_PAC_ADDRESS_KEYS = 0x0f,
    AARCH64_PAC_GENERIC_KEY = 0x10,
    AARCH64_PAC_ADDRESS_KEY_COUNT = 4,
    AARCH64_PAC_KEY_COUNT = 5,
    AARCH64_NT_ARM_PAC_MASK = 0x406,
    AARCH64_NT_ARM_PACA_KEYS = 0x407,
    AARCH64_NT_ARM_PACG_KEYS = 0x408,
    AARCH64_NT_ARM_PAC_ENABLED_KEYS = 0x40a,
};

struct kernel_task;
struct aarch64_pauth_key { uint64_t low, high; };
struct aarch64_pauth_state {
    struct aarch64_pauth_key keys[AARCH64_PAC_KEY_COUNT];
    uint64_t generation;
    unsigned enabled;
};

uint64_t aarch64_pauth_discover_cpu(unsigned logical);
extern struct aarch64_pauth_key aarch64_kernel_apia;
extern unsigned aarch64_kernel_pauth_ready;
void aarch64_kernel_pauth_init(const uint8_t *seed, size_t size);
void aarch64_kernel_pauth_activate(void);
void aarch64_kernel_pauth_init_key(struct aarch64_pauth_key *);
uint64_t aarch64_pauth_user_id(unsigned register_index);
uint64_t aarch64_pauth_user_mask(void);
void aarch64_pauth_init(struct aarch64_pauth_state *);
/* The caller holds stopped-register ownership. The next dispatch installs the new keys. */
void aarch64_pauth_replace_keys(struct aarch64_pauth_state *, unsigned first,
                               const struct aarch64_pauth_key *, size_t count);
/* The caller holds local interrupt exclusion through the register update. */
void aarch64_pauth_install(const struct aarch64_pauth_state *);
static inline void aarch64_pauth_switch(const struct aarch64_pauth_state *state)
{
    if (state->generation) aarch64_pauth_install(state);
}
int64_t aarch64_pauth_prctl(struct aarch64_pauth_state *, unsigned, const uint64_t *);
int aarch64_pauth_ptrace(struct kernel_task *, struct kernel_task *, unsigned note, uint64_t address, int write);

#endif /* !__ASSEMBLER__ */
#endif
