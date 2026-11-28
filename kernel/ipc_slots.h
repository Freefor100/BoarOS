#ifndef BOAROS_IPC_SLOTS_H
#define BOAROS_IPC_SLOTS_H

#include <kernel/bitops.h>

#define IPC_SLOT_LIMIT 32000U
#define IPC_SLOT_WORDS (IPC_SLOT_LIMIT / 64U)
#define IPC_SLOT_SUMMARY_WORDS ((IPC_SLOT_WORDS + 63U) / 64U)

/* The namespace table lock protects both levels and the allocation cursor. */
struct ipc_slot_bitmap {
    uint64_t occupied[IPC_SLOT_WORDS];
    uint64_t full[IPC_SLOT_SUMMARY_WORDS];
};

static inline uint32_t ipc_slot_find_from(const struct ipc_slot_bitmap *bitmap, uint32_t cursor)
{
    uint32_t word = cursor / 64U;
    uint64_t available = ~bitmap->occupied[word] & (UINT64_MAX << (cursor % 64U));
    if (available) return word * 64U + kernel_first_set_u64(available);
    if (++word == IPC_SLOT_WORDS) return IPC_SLOT_LIMIT;

    uint32_t summary = word / 64U;
    available = ~bitmap->full[summary] & (UINT64_MAX << (word % 64U));
    while (!available && ++summary < IPC_SLOT_SUMMARY_WORDS)
        available = ~bitmap->full[summary];
    if (!available) return IPC_SLOT_LIMIT;
    word = summary * 64U + kernel_first_set_u64(available);
    if (word >= IPC_SLOT_WORDS) return IPC_SLOT_LIMIT;
    return word * 64U + kernel_first_set_u64(~bitmap->occupied[word]);
}

static inline uint32_t ipc_slot_reserve(struct ipc_slot_bitmap *bitmap, uint32_t *cursor)
{
    uint32_t slot = ipc_slot_find_from(bitmap, *cursor);
    if (slot == IPC_SLOT_LIMIT) slot = ipc_slot_find_from(bitmap, 0);
    if (slot == IPC_SLOT_LIMIT) __builtin_trap();

    uint32_t word = slot / 64U;
    bitmap->occupied[word] |= UINT64_C(1) << (slot % 64U);
    if (bitmap->occupied[word] == UINT64_MAX)
        bitmap->full[word / 64U] |= UINT64_C(1) << (word % 64U);
    *cursor = (slot + 1U) % IPC_SLOT_LIMIT;
    return slot;
}

static inline void ipc_slot_release(struct ipc_slot_bitmap *bitmap, uint32_t slot)
{
    uint32_t word = slot / 64U;
    uint64_t bit = UINT64_C(1) << (slot % 64U);
    if (!(bitmap->occupied[word] & bit)) __builtin_trap();
    bitmap->occupied[word] &= ~bit;
    bitmap->full[word / 64U] &= ~(UINT64_C(1) << (word % 64U));
}

#endif
