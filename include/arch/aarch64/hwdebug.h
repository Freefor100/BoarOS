#ifndef BOAROS_ARCH_AARCH64_HWDEBUG_H
#define BOAROS_ARCH_AARCH64_HWDEBUG_H

#define AARCH64_DEBUG_STEP 1
#define AARCH64_DEBUG_MONITOR 2

#ifndef __ASSEMBLER__
#include <stdint.h>

enum { AARCH64_NT_ARM_HW_BREAK = 0x402, AARCH64_NT_ARM_HW_WATCH = 0x403 };
#define AARCH64_HWDEBUG_SLOTS 16

struct aarch64_hwdebug_slot { uint64_t address; uint32_t control, pad; };
struct aarch64_hwdebug_regset {
    uint32_t info, pad;
    struct aarch64_hwdebug_slot slots[AARCH64_HWDEBUG_SLOTS];
};

struct aarch64_hwdebug;
struct arch_trap_frame;
struct kernel_heap;
struct kernel_task;

struct aarch64_breakpoint_event {
    struct aarch64_breakpoint_event *next;
    struct aarch64_hwdebug_slot slot;
    uint64_t address, count, period, remaining;
    unsigned bank, enabled, reserved;
    int (*borrow)(struct aarch64_breakpoint_event *);
    void (*sample)(struct aarch64_breakpoint_event *, const struct arch_trap_frame *, uint64_t address);
};

enum { AARCH64_DEBUG_PERF = 4, AARCH64_DEBUG_REPLAY = 8 };

void aarch64_hwdebug_init_cpu(unsigned logical);
unsigned aarch64_hwdebug_prepare(struct kernel_task *task, unsigned flags);
void aarch64_hwdebug_hit(struct kernel_task *, struct arch_trap_frame *, int watch);
void aarch64_hwdebug_step_done(struct kernel_task *);
int aarch64_breakpoint_reserve(struct kernel_task *, struct aarch64_breakpoint_event *,
                               uint64_t address, uint64_t length, unsigned type);
void aarch64_breakpoint_release(struct kernel_task *, struct aarch64_breakpoint_event *);
void aarch64_breakpoint_enable(struct kernel_task *, struct aarch64_breakpoint_event *, int enable);
void aarch64_hwdebug_exec(struct kernel_task *task);
void aarch64_hwdebug_dispose(struct kernel_task *task, struct kernel_heap *heap);
void aarch64_hwdebug_read(const struct kernel_task *task, unsigned note, struct aarch64_hwdebug_regset *regs);
int aarch64_hwdebug_ptrace(struct kernel_task *caller, struct kernel_task *target,
                           struct kernel_heap *heap, unsigned note, uint64_t iovec, int writing);

#endif
#endif
