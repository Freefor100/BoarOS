#include <arch/aarch64/features.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/pauth.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/random.h>
#include <string.h>

_Static_assert(sizeof(struct aarch64_pauth_key) == 16, "Linux AArch64 PAC key layout");

/* Each secondary contributes before the boot CPU starts the next one. */
static uint64_t user_isar1, user_isar2;
static uint64_t next_generation;

static uint64_t common_fields(uint64_t local, uint64_t current, uint64_t mask, int first)
{
    uint64_t value = 0;
    while (mask) {
        unsigned shift = __builtin_ctzll(mask);
        unsigned level = (local >> shift) & 15U;
        unsigned common = (current >> shift) & 15U;
        /* PAuth_LR adds process state to exception and signal frames. */
        if (level > 5) level = 5;
        if (!first && common < level) level = common;
        value |= (uint64_t)level << shift;
        mask &= ~(UINT64_C(15) << shift);
    }
    return value;
}

uint64_t aarch64_pauth_discover_cpu(unsigned logical)
{
    uint64_t isar1, isar2;
    __asm__ volatile("mrs %0, id_aa64isar1_el1\n\tmrs %1, S3_0_C0_C6_2" : "=r"(isar1), "=r"(isar2));
    user_isar1 = common_fields(isar1, user_isar1,
        AARCH64_ISAR1_PAUTH_ADDRESS | AARCH64_ISAR1_PAUTH_GENERIC, !logical);
    user_isar2 = common_fields(isar2, user_isar2,
        AARCH64_ISAR2_PAUTH_ADDRESS | AARCH64_ISAR2_PAUTH_GENERIC, !logical);
    uint64_t caps = 0;
    if ((user_isar1 & AARCH64_ISAR1_PAUTH_ADDRESS) || (user_isar2 & AARCH64_ISAR2_PAUTH_ADDRESS))
        caps |= AARCH64_HWCAP_PACA;
    if ((user_isar1 & AARCH64_ISAR1_PAUTH_GENERIC) || (user_isar2 & AARCH64_ISAR2_PAUTH_GENERIC))
        caps |= AARCH64_HWCAP_PACG;
    return caps;
}

uint64_t aarch64_pauth_user_id(unsigned register_index)
{
    return register_index == 1 ? user_isar1 : user_isar2;
}

uint64_t aarch64_pauth_user_mask(void)
{
    /* TBI0 is off, so the high byte also carries authentication bits. */
    return (UINT64_MAX << AARCH64_VA_BITS) & ~(UINT64_C(1) << 55);
}

static unsigned supported_keys(uint64_t caps)
{
    return ((caps & AARCH64_HWCAP_PACA) ? AARCH64_PAC_ADDRESS_KEYS : 0) |
           ((caps & AARCH64_HWCAP_PACG) ? AARCH64_PAC_GENERIC_KEY : 0);
}

static uint64_t allocate_generation(void)
{
    uint64_t generation = __atomic_add_fetch(&next_generation, UINT64_C(1), __ATOMIC_RELAXED);
    if (!generation) __builtin_trap();
    return generation;
}

void aarch64_pauth_replace_keys(struct aarch64_pauth_state *state, unsigned first,
                               const struct aarch64_pauth_key *keys, size_t count)
{
    memcpy(&state->keys[first], keys, count * sizeof(*keys));
    state->generation = allocate_generation();
}

void aarch64_pauth_init(struct aarch64_pauth_state *state)
{
    unsigned supported = supported_keys(aarch64_user_hwcap());
    if (!supported) return;
    KERNEL_IRQ_SCOPE(irq);
    if (!kernel_random_available() || kernel_random_fill(state->keys, sizeof(state->keys)))
        __builtin_trap();
    state->enabled = supported & AARCH64_PAC_ADDRESS_KEYS;
    state->generation = allocate_generation();
}

static uint64_t control_bits(unsigned enabled)
{
    return ((uint64_t)(enabled & 1U) << 31) | /* EnIA */
           ((uint64_t)(enabled & 2U) << 29) | /* EnIB */
           ((uint64_t)(enabled & 4U) << 25) | /* EnDA */
           ((uint64_t)(enabled & 8U) << 10);  /* EnDB */
}

void aarch64_pauth_install(const struct aarch64_pauth_state *state)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->pauth_generation == state->generation && cpu->pauth_enabled == state->enabled)
        return;

    int update_control = cpu->pauth_enabled != state->enabled;
    if (cpu->pauth_generation != state->generation) {
        uint64_t caps = aarch64_user_hwcap();
#define INSTALL_KEY(index, lo, hi) \
        __asm__ volatile("msr " lo ", %0\n\tmsr " hi ", %1" \
            :: "r"(state->keys[index].low), "r"(state->keys[index].high) : "memory")
        if (caps & AARCH64_HWCAP_PACA) {
            if (!cpu->pauth_generation) update_control = 1;
            INSTALL_KEY(0, "S3_0_C2_C1_0", "S3_0_C2_C1_1"); /* APIAKey */
            INSTALL_KEY(1, "S3_0_C2_C1_2", "S3_0_C2_C1_3"); /* APIBKey */
            INSTALL_KEY(2, "S3_0_C2_C2_0", "S3_0_C2_C2_1"); /* APDAKey */
            INSTALL_KEY(3, "S3_0_C2_C2_2", "S3_0_C2_C2_3"); /* APDBKey */
        }
        if (caps & AARCH64_HWCAP_PACG)
            INSTALL_KEY(AARCH64_PAC_ADDRESS_KEY_COUNT, "S3_0_C2_C3_0", "S3_0_C2_C3_1"); /* APGAKey */
#undef INSTALL_KEY
        cpu->pauth_generation = state->generation;
    }
    if (update_control) {
        uint64_t control;
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(control));
        control = (control & ~control_bits(AARCH64_PAC_ADDRESS_KEYS)) | control_bits(state->enabled);
        __asm__ volatile("msr sctlr_el1, %0" :: "r"(control) : "memory");
        cpu->pauth_enabled = state->enabled;
    }
    __asm__ volatile("isb" ::: "memory");
}

int64_t aarch64_pauth_prctl(struct aarch64_pauth_state *state, unsigned option, const uint64_t *args)
{
    unsigned supported = supported_keys(aarch64_user_hwcap());
    uint64_t keys = args[1], enabled = args[2];
    if (!state->generation || args[3] || args[4]) return -KERNEL_EINVAL;

    if (option == AARCH64_PR_PAC_RESET_KEYS) {
        if (enabled || (keys & ~(uint64_t)supported)) return -KERNEL_EINVAL;
        if (!keys) keys = supported;
        KERNEL_IRQ_SCOPE(irq);
        if (keys == supported) {
            if (kernel_random_fill(state->keys, sizeof(state->keys))) __builtin_trap();
        } else {
            while (keys) {
                unsigned key = __builtin_ctzll(keys);
                if (kernel_random_fill(&state->keys[key], sizeof(state->keys[key]))) __builtin_trap();
                keys &= keys - 1;
            }
        }
        state->generation = allocate_generation();
        aarch64_pauth_install(state);
        return 0;
    }

    if (!(supported & AARCH64_PAC_ADDRESS_KEYS)) return -KERNEL_EINVAL;
    if (option == AARCH64_PR_PAC_GET_ENABLED_KEYS)
        return keys || enabled ? -KERNEL_EINVAL : (int64_t)state->enabled;
    if ((keys & ~(uint64_t)AARCH64_PAC_ADDRESS_KEYS) || (enabled & ~keys)) return -KERNEL_EINVAL;
    KERNEL_IRQ_SCOPE(irq);
    state->enabled = (state->enabled & ~(unsigned)keys) | (unsigned)enabled;
    aarch64_pauth_install(state);
    return 0;
}
