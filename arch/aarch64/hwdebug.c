#include <arch/aarch64/hwdebug.h>
#include <arch/aarch64/mmu.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <stddef.h>
#include <string.h>

enum {
    EXECUTE, WATCH, BANKS, SLOTS = AARCH64_HWDEBUG_SLOTS,
    ENABLE = 1, EL0 = 2U << 1, ACCESS_SHIFT = 3, ACCESS_MASK = 3U << ACCESS_SHIFT,
    BAS_SHIFT = 5, BAS_MASK = 0xffU << BAS_SHIFT, BAS_WORD = 0xfU << BAS_SHIFT,
};

_Static_assert(sizeof(struct aarch64_hwdebug_regset) == 264, "Linux AArch64 hardware debug regset");

struct aarch64_hwdebug {
    uint64_t generation;
    uint16_t assigned[BANKS], enabled[BANKS];
    struct aarch64_hwdebug_slot slots[BANKS][SLOTS];
};

static unsigned resource[BANKS];
static uint64_t generation;

#define DEBUG_SLOT(n, value, control) case n: \
    __asm__ volatile("msr " #value #n "_el1, %0\n\tmsr " #control #n "_el1, %1" \
                     :: "r"(address), "r"((uint64_t)settings) : "memory"); break

#define DEBUG_BANK(v, c) \
    DEBUG_SLOT(0, v, c); DEBUG_SLOT(1, v, c); DEBUG_SLOT(2, v, c); DEBUG_SLOT(3, v, c); \
    DEBUG_SLOT(4, v, c); DEBUG_SLOT(5, v, c); DEBUG_SLOT(6, v, c); DEBUG_SLOT(7, v, c); \
    DEBUG_SLOT(8, v, c); DEBUG_SLOT(9, v, c); DEBUG_SLOT(10, v, c); DEBUG_SLOT(11, v, c); \
    DEBUG_SLOT(12, v, c); DEBUG_SLOT(13, v, c); DEBUG_SLOT(14, v, c); DEBUG_SLOT(15, v, c); \
    default: __builtin_trap()

static void write_slot(unsigned bank, unsigned slot, uint64_t address, uint32_t settings)
{
    if (bank == EXECUTE) {
        switch (slot) { DEBUG_BANK(dbgbvr, dbgbcr); }
    } else {
        switch (slot) { DEBUG_BANK(dbgwvr, dbgwcr); }
    }
}

void aarch64_hwdebug_init_cpu(unsigned logical)
{
    uint64_t features;
    __asm__ volatile("mrs %0, id_aa64dfr0_el1" : "=r"(features));
    __asm__ volatile("msr osdlr_el1, xzr\n\tmsr oslar_el1, xzr\n\tmsr mdscr_el1, xzr\n\tisb" ::: "memory");
    unsigned version = (unsigned)features & 15U;
    unsigned counts[] = {((features >> 12) & 15U) + 1, ((features >> 20) & 15U) + 1};
    for (unsigned bank = 0; bank < BANKS; ++bank) {
        unsigned info = version << 8 | counts[bank];
        if (logical == 0) __atomic_store_n(&resource[bank], info, __ATOMIC_RELAXED);
        else {
            unsigned previous = __atomic_load_n(&resource[bank], __ATOMIC_RELAXED), common;
            do {
                unsigned old_version = previous >> 8, old_count = previous & 255U;
                common = (old_version < version ? old_version : version) << 8;
                common |= old_count < counts[bank] ? old_count : counts[bank];
            } while (common != previous &&
                     !__atomic_compare_exchange_n(&resource[bank], &previous, common, 1,
                                                  __ATOMIC_RELAXED, __ATOMIC_RELAXED));
        }
        for (unsigned i = 0; i < counts[bank]; ++i) write_slot(bank, i, 0, 0);
    }
    __asm__ volatile("isb" ::: "memory");
}

static struct aarch64_hwdebug_slot aligned_slot(unsigned bank, struct aarch64_hwdebug_slot slot)
{
    unsigned mask = bank == EXECUTE ? 3 : 7;
    unsigned offset = slot.address & mask;
    slot.address &= ~(uint64_t)mask;
    slot.control = (slot.control & ~BAS_MASK) | ((slot.control & BAS_MASK) << offset);
    return slot;
}

void aarch64_hwdebug_prepare(const struct aarch64_hwdebug *state)
{
    if (arch_interrupt_is_enabled()) __builtin_trap();
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->hwdebug_generation == state->generation) return;
    /* With MDSCR.MDE clear, rewrite only enabled comparators whose owner
     * changed. Pack active logical slots into the implemented registers. */
    for (unsigned bank = 0; bank < BANKS; ++bank) {
        unsigned occupied = 0;
        for (unsigned slots = state->enabled[bank]; slots; slots &= slots - 1) {
            unsigned index = kernel_cpu_first_in_mask(slots);
            struct aarch64_hwdebug_slot slot = aligned_slot(bank, state->slots[bank][index]);
            write_slot(bank, occupied++, slot.address, slot.control);
        }
        for (unsigned index = occupied; index < cpu->hwdebug_slots[bank]; ++index)
            write_slot(bank, index, 0, 0);
        cpu->hwdebug_slots[bank] = occupied;
    }
    cpu->hwdebug_generation = state->generation;
}

void aarch64_hwdebug_exec(struct kernel_task *task)
{
    if (!task->arch.hwdebug) return;
    __atomic_fetch_and(&task->arch.debug_flags, ~AARCH64_DEBUG_MONITOR, __ATOMIC_RELAXED);
    memset(task->arch.hwdebug, 0, sizeof(*task->arch.hwdebug));
}

void aarch64_hwdebug_dispose(struct kernel_task *task, struct kernel_heap *heap)
{
    if (task->arch.hwdebug) kernel_heap_release(heap, task->arch.hwdebug);
}

static int uaccess(struct kernel_mm *mm, uint64_t user, void *data, size_t size, int read)
{
    size_t copied;
    int status = read ? kernel_copy_from_user(mm, data, user, size, &copied) :
                        kernel_copy_to_user(mm, user, data, size, &copied);
    return status || copied != size ? -KERNEL_EFAULT : 0;
}

static int valid_slot(unsigned bank, const struct aarch64_hwdebug_slot *slot)
{
    if (slot->address >= ARCH_MMU_USER_LIMIT) return 0;
    return aligned_slot(bank, *slot).control < (1U << (BAS_SHIFT + 8));
}

static int change_control(unsigned bank, struct aarch64_hwdebug_slot *slot, uint32_t control)
{
    if (!(control & ENABLE)) {
        slot->control &= ~ENABLE;
        return 0;
    }
    unsigned bytes = (control & BAS_MASK) >> BAS_SHIFT;
    unsigned access = control & ACCESS_MASK;
    if (!bytes || (bank == EXECUTE ? access != 0 : access == 0)) return -KERNEL_EINVAL;
    unsigned offset = kernel_cpu_first_in_mask(bytes);
    bytes >>= offset;
    if (bytes & (bytes + 1)) return -KERNEL_EINVAL;
    struct aarch64_hwdebug_slot updated = {slot->address + offset,
        (bank == EXECUTE ? BAS_WORD : bytes << BAS_SHIFT) | access | EL0 | ENABLE, 0};
    if (!valid_slot(bank, &updated)) return -KERNEL_EINVAL;
    *slot = updated;
    return 0;
}

static int write_regset(struct kernel_task *target, struct kernel_heap *heap, unsigned bank,
                        struct kernel_mm *mm, uint64_t address, size_t length, unsigned capacity)
{
    const size_t header = offsetof(struct aarch64_hwdebug_regset, slots);
    if (length <= header) return 0;
    if (length - header < sizeof(uint64_t)) return -KERNEL_EINVAL;
    if (address > UINT64_MAX - (length - 1)) return -KERNEL_EFAULT;
    struct aarch64_hwdebug *state = target->arch.hwdebug;
    if (!state) {
        if (kernel_heap_allocate_zeroed(heap, 1, sizeof(*state), (void **)&state)) return -KERNEL_ENOMEM;
        target->arch.hwdebug = state;
    }
    int error = 0;
    for (unsigned i = 0; i < SLOTS; ++i) {
        size_t offset = header + i * sizeof(struct aarch64_hwdebug_slot);
        if (length <= offset) break;
        if (length - offset < sizeof(uint64_t)) { error = -KERNEL_EINVAL; break; }
        uint64_t requested;
        error = uaccess(mm, address + offset, &requested, sizeof(requested), 1);
        if (error) break;
        if (i == state->assigned[bank]) {
            if (i == capacity) { error = -KERNEL_ENOSPC; break; }
            state->assigned[bank]++;
            state->slots[bank][i].control = EL0 | BAS_WORD | (bank == WATCH ? ACCESS_MASK : 0);
        }
        struct aarch64_hwdebug_slot *slot = &state->slots[bank][i];
        struct aarch64_hwdebug_slot updated = {requested, slot->control, 0};
        if (!valid_slot(bank, &updated)) { error = -KERNEL_EINVAL; break; }
        *slot = updated;
        offset += sizeof(uint64_t);
        if (length <= offset) break;
        uint32_t control;
        error = uaccess(mm, address + offset, &control, sizeof(control), 1);
        if (!error) error = change_control(bank, slot, control);
        if (error) break;
        if (slot->control & ENABLE) state->enabled[bank] |= 1U << i;
        else state->enabled[bank] &= ~(1U << i);
    }
    /* Earlier addresses and slots are visible even when a later input fails. */
    state->generation = __atomic_add_fetch(&generation, 1, __ATOMIC_RELAXED);
    if (!state->generation) __builtin_trap();
    if (state->enabled[EXECUTE] || state->enabled[WATCH])
        __atomic_fetch_or(&target->arch.debug_flags, AARCH64_DEBUG_MONITOR, __ATOMIC_RELAXED);
    else __atomic_fetch_and(&target->arch.debug_flags, ~AARCH64_DEBUG_MONITOR, __ATOMIC_RELAXED);
    return error;
}

void aarch64_hwdebug_read(const struct kernel_task *task, unsigned note, struct aarch64_hwdebug_regset *regs)
{
    unsigned bank = note == AARCH64_NT_ARM_HW_BREAK ? EXECUTE : WATCH;
    *regs = (struct aarch64_hwdebug_regset){.info = __atomic_load_n(&resource[bank], __ATOMIC_RELAXED)};
    const struct aarch64_hwdebug *state = task->arch.hwdebug;
    if (state)
        for (unsigned i = 0; i < state->assigned[bank]; ++i)
            regs->slots[i] = aligned_slot(bank, state->slots[bank][i]);
}

int aarch64_hwdebug_ptrace(struct kernel_task *caller, struct kernel_task *target,
                          struct kernel_heap *heap, unsigned note, uint64_t address, int writing)
{
    struct { uint64_t base, length; } iov;
    struct kernel_mm *mm = &caller->mm;
    int error = uaccess(mm, address, &iov, sizeof(iov), 1);
    if (error) return error;
    if (iov.length % sizeof(uint32_t)) return -KERNEL_EINVAL;
    if (iov.length > sizeof(struct aarch64_hwdebug_regset)) iov.length = sizeof(struct aarch64_hwdebug_regset);
    if (writing) {
        unsigned bank = note == AARCH64_NT_ARM_HW_BREAK ? EXECUTE : WATCH;
        unsigned info = __atomic_load_n(&resource[bank], __ATOMIC_RELAXED);
        error = write_regset(target, heap, bank, mm, iov.base, iov.length, info & 255U);
    } else if (iov.length) {
        struct aarch64_hwdebug_regset regs;
        aarch64_hwdebug_read(target, note, &regs);
        error = uaccess(mm, iov.base, &regs, iov.length, 0);
    }
    return error ? error : uaccess(mm, address + sizeof(iov.base), &iov.length, sizeof(iov.length), 0);
}
