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
struct kernel_heap;
struct kernel_task;

void aarch64_hwdebug_init_cpu(unsigned logical);
void aarch64_hwdebug_prepare(const struct aarch64_hwdebug *state);
void aarch64_hwdebug_exec(struct kernel_task *task);
void aarch64_hwdebug_dispose(struct kernel_task *task, struct kernel_heap *heap);
void aarch64_hwdebug_read(const struct kernel_task *task, unsigned note, struct aarch64_hwdebug_regset *regs);
int aarch64_hwdebug_ptrace(struct kernel_task *caller, struct kernel_task *target,
                           struct kernel_heap *heap, unsigned note, uint64_t iovec, int writing);

#endif
#endif
