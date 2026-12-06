#include <arch/aarch64/hwdebug.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/smp.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/raw_lock.h>
#include <kernel/signal.h>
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
    uint16_t assigned[BANKS], enabled[BANKS];
    struct aarch64_hwdebug_slot slots[BANKS][SLOTS];
};

static unsigned resource[BANKS];
static uint64_t generation;
static struct kernel_raw_lock debug_lock = {.rank = KERNEL_RAW_RANK_OBJECT, .initialized = KERNEL_RAW_INITIALIZED};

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

static void change_generation(struct kernel_task *task)
{
    if (++generation == 0) __builtin_trap();
    __atomic_store_n(&task->arch.debug_generation, generation, __ATOMIC_RELEASE);
}

unsigned aarch64_hwdebug_prepare(struct kernel_task *task, unsigned flags)
{
    if (arch_interrupt_is_enabled()) __builtin_trap();
    struct kernel_cpu *cpu = kernel_cpu_current();
    unsigned replay = task->arch.debug_replay_banks;
    if (cpu->hwdebug_generation != __atomic_load_n(&task->arch.debug_generation, __ATOMIC_ACQUIRE) ||
        cpu->hwdebug_replay_banks != replay) {
        KERNEL_RAW_SCOPE(guard, &debug_lock);
        flags = aarch64_debug_flags(&task->arch);
        const struct aarch64_hwdebug *state = task->arch.hwdebug;
        unsigned changed = cpu->hwdebug_generation != task->arch.debug_generation ? (1U << BANKS) - 1 :
            cpu->hwdebug_replay_banks ^ replay;
        /* MDE is clear while updating the bank. Both interfaces draw
         * comparators from the same per-thread reservation. */
        for (unsigned bank = 0; bank < BANKS; ++bank) {
            if (!(changed & (1U << bank))) continue;
            unsigned occupied = 0;
            if (!(replay & (1U << bank))) {
                for (unsigned slots = state ? state->enabled[bank] : 0; slots; slots &= slots - 1) {
                    unsigned index = kernel_cpu_first_in_mask(slots);
                    struct aarch64_hwdebug_slot slot = aligned_slot(bank, state->slots[bank][index]);
                    write_slot(bank, occupied++, slot.address, slot.control);
                }
                for (struct aarch64_breakpoint_event *event = task->arch.breakpoint_events; event; event = event->next)
                    if (event->bank == bank && event->enabled)
                        write_slot(bank, occupied++, event->slot.address, event->slot.control);
            }
            for (unsigned index = occupied; index < cpu->hwdebug_slots[bank]; ++index)
                write_slot(bank, index, 0, 0);
            cpu->hwdebug_slots[bank] = occupied;
        }
        cpu->hwdebug_generation = task->arch.debug_generation;
        cpu->hwdebug_replay_banks = replay;
    }
    return ((flags & (AARCH64_DEBUG_STEP | AARCH64_DEBUG_REPLAY)) ? AARCH64_DEBUG_STEP : 0) |
        ((cpu->hwdebug_slots[EXECUTE] || cpu->hwdebug_slots[WATCH]) ? AARCH64_DEBUG_MONITOR : 0);
}

void aarch64_hwdebug_exec(struct kernel_task *task)
{
    if (!task->arch.hwdebug && !task->arch.debug_replay_banks) return;
    KERNEL_RAW_SCOPE(guard, &debug_lock);
    if (task->arch.hwdebug) {
        for (unsigned bank = 0; bank < BANKS; ++bank)
            task->arch.debug_reserved[bank] -= task->arch.hwdebug->assigned[bank];
        memset(task->arch.hwdebug, 0, sizeof(*task->arch.hwdebug));
    }
    task->arch.debug_replay_banks = 0;
    __atomic_fetch_and(&task->arch.debug_flags, ~(AARCH64_DEBUG_MONITOR | AARCH64_DEBUG_REPLAY), __ATOMIC_RELAXED);
    change_generation(task);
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

static int reserve_slot(struct kernel_task *task, unsigned bank, unsigned capacity)
{
    if (task->arch.debug_reserved[bank] >= capacity) return -KERNEL_ENOSPC;
    task->arch.debug_reserved[bank]++;
    return 0;
}

int aarch64_breakpoint_reserve(struct kernel_task *task, struct aarch64_breakpoint_event *event,
                               uint64_t address, uint64_t length, unsigned type)
{
    unsigned bank = type == 4 ? EXECUTE : WATCH; /* HW_BREAKPOINT_X */
    if ((!type || type > 4) || !length || length > 8) return -KERNEL_EINVAL;
    struct aarch64_hwdebug_slot slot = {address, EL0 | ENABLE |
        (bank == EXECUTE ? BAS_WORD : ((1U << length) - 1) << BAS_SHIFT | type << ACCESS_SHIFT), 0};
    if (!valid_slot(bank, &slot)) return -KERNEL_EINVAL;
    KERNEL_RAW_SCOPE(guard, &debug_lock);
    int error = reserve_slot(task, bank, __atomic_load_n(&resource[bank], __ATOMIC_RELAXED) & 255U);
    if (error) return error;
    event->bank = bank;
    event->slot = aligned_slot(bank, slot);
    event->address = address;
    event->remaining = event->period;
    event->next = task->arch.breakpoint_events;
    task->arch.breakpoint_events = event;
    event->reserved = 1;
    return 0;
}

static void publish_perf(struct kernel_task *task)
{
    const struct aarch64_breakpoint_event *event = task->arch.breakpoint_events;
    while (event && !event->enabled) event = event->next;
    if (event) __atomic_fetch_or(&task->arch.debug_flags, AARCH64_DEBUG_PERF, __ATOMIC_RELEASE);
    else __atomic_fetch_and(&task->arch.debug_flags, ~AARCH64_DEBUG_PERF, __ATOMIC_RELEASE);
    change_generation(task);
}

static void kick_executor(struct kernel_task *task)
{
#if BOAROS_MAX_CPUS > 1
    struct kernel_cpu *cpu = __atomic_load_n(&task->cpu, __ATOMIC_ACQUIRE);
    if (cpu && kernel_cpu_online(cpu)) aarch64_smp_sync_instruction_contexts(1U << cpu->logical_id);
#else
    (void)task;
#endif
}

void aarch64_breakpoint_release(struct kernel_task *task, struct aarch64_breakpoint_event *event)
{
    if (!event->reserved) return;
    int enabled;
    {
        KERNEL_RAW_SCOPE(guard, &debug_lock);
        struct aarch64_breakpoint_event **link = &task->arch.breakpoint_events;
        while (*link != event) link = &(*link)->next;
        *link = event->next;
        task->arch.debug_reserved[event->bank]--;
        enabled = event->enabled;
        event->reserved = event->enabled = 0;
        if (enabled) publish_perf(task);
    }
    if (enabled) kick_executor(task);
}

void aarch64_breakpoint_enable(struct kernel_task *task, struct aarch64_breakpoint_event *event, int enable)
{
    {
        KERNEL_RAW_SCOPE(guard, &debug_lock);
        if (event->enabled == (unsigned)enable) return;
        event->enabled = enable;
        publish_perf(task);
    }
    kick_executor(task);
}

static uint64_t distance(const struct aarch64_hwdebug_slot *slot, unsigned bank, uint64_t address, unsigned access)
{
    if (bank == EXECUTE) return address == slot->address ? 0 : UINT64_MAX;
    if (!(slot->control & access)) return UINT64_MAX;
    unsigned bytes = (slot->control & BAS_MASK) >> BAS_SHIFT;
    uint64_t first = slot->address + (unsigned)__builtin_ctz(bytes);
    uint64_t last = slot->address + (unsigned)(31 - __builtin_clz(bytes));
    if (address < first) return first - address;
    return address > last ? address - last : 0;
}

void aarch64_hwdebug_hit(struct kernel_task *task, struct arch_trap_frame *frame, int watch)
{
    unsigned bank = watch ? WATCH : EXECUTE;
    uint64_t address = watch ? frame->user.far : frame->user.pc;
    uint64_t compare = aarch64_untag_address(address);
    unsigned access = (frame->user.esr & (1U << 6)) ? 2U << ACCESS_SHIFT : 1U << ACCESS_SHIFT;
    struct aarch64_breakpoint_event *samples[SLOTS];
    unsigned count = 0;
    int signal = 0, replay = 0;
    {
        KERNEL_RAW_SCOPE(guard, &debug_lock);
        if (task->arch.debug_generation != kernel_cpu_current()->hwdebug_generation) return;
        const struct aarch64_hwdebug *state = task->arch.hwdebug;
        uint64_t ptrace_distance = UINT64_MAX, closest = UINT64_MAX;
        for (unsigned slots = state ? state->enabled[bank] : 0; slots; slots &= slots - 1) {
            struct aarch64_hwdebug_slot slot = aligned_slot(bank, state->slots[bank][kernel_cpu_first_in_mask(slots)]);
            uint64_t dist = distance(&slot, bank, compare, access);
            if (dist < ptrace_distance) ptrace_distance = dist;
        }
        closest = ptrace_distance;
        for (struct aarch64_breakpoint_event *event = task->arch.breakpoint_events; event; event = event->next) {
            if (event->bank != bank || !event->enabled) continue;
            uint64_t dist = distance(&event->slot, bank, compare, access);
            if (dist < closest) closest = dist;
        }
        if (closest == UINT64_MAX) return;
        signal = closest == ptrace_distance;
        for (struct aarch64_breakpoint_event *event = task->arch.breakpoint_events; event; event = event->next) {
            if (event->bank != bank || !event->enabled || distance(&event->slot, bank, compare, access) != closest)
                continue;
            replay = 1;
            __atomic_add_fetch(&event->count, 1, __ATOMIC_RELAXED);
            if (event->period && !--event->remaining) {
                event->remaining = event->period;
                if (event->borrow(event)) samples[count++] = event;
            }
        }
        if (replay) {
            task->arch.debug_replay_banks |= 1U << bank;
            __atomic_fetch_or(&task->arch.debug_flags, AARCH64_DEBUG_REPLAY, __ATOMIC_RELAXED);
            frame->user.pstate |= AARCH64_PSTATE_SS;
        }
    }
    for (unsigned i = 0; i < count; ++i) samples[i]->sample(samples[i], frame, samples[i]->address);
    if (signal) kernel_signal_force_fault(task, 5, 4, address); /* SIGTRAP/TRAP_HWBKPT */
}

void aarch64_hwdebug_step_done(struct kernel_task *task)
{
    /* Only the executing task changes its replay state. Remote changes
     * publish a separate generation for the comparator configuration. */
    task->arch.debug_replay_banks = 0;
    __atomic_fetch_and(&task->arch.debug_flags, ~AARCH64_DEBUG_REPLAY, __ATOMIC_RELAXED);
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
            KERNEL_RAW_SCOPE(guard, &debug_lock);
            error = reserve_slot(target, bank, capacity);
            if (error) break;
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
    KERNEL_RAW_SCOPE(guard, &debug_lock);
    if (state->enabled[EXECUTE] || state->enabled[WATCH])
        __atomic_fetch_or(&target->arch.debug_flags, AARCH64_DEBUG_MONITOR, __ATOMIC_RELAXED);
    else __atomic_fetch_and(&target->arch.debug_flags, ~AARCH64_DEBUG_MONITOR, __ATOMIC_RELAXED);
    change_generation(target);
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
