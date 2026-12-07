#ifndef BOAROS_ARCH_AARCH64_TAGGED_H
#define BOAROS_ARCH_AARCH64_TAGGED_H

#include <stdint.h>

struct kernel_task;

enum {
    AARCH64_PR_SET_TAGGED_ADDR_CTRL = 55,
    AARCH64_PR_GET_TAGGED_ADDR_CTRL = 56,
    AARCH64_PR_TAGGED_ADDR_ENABLE = 1,
    AARCH64_PR_MTE_TCF_SYNC = 1U << 1,
    AARCH64_PR_MTE_TCF_ASYNC = 1U << 2,
    AARCH64_PR_MTE_TCF_MASK = 3U << 1,
    AARCH64_PR_MTE_TAG_SHIFT = 3,
    AARCH64_PR_MTE_TAG_MASK = 0xffffU << AARCH64_PR_MTE_TAG_SHIFT,
    AARCH64_NT_ARM_TAGGED_ADDR_CTRL = 0x409,
};

int aarch64_set_tagged_addr_ctrl(struct kernel_task *, uint64_t control);
unsigned aarch64_tagged_addr_disabled(void);
void aarch64_set_tagged_addr_disabled(unsigned disabled);
int aarch64_tagged_addr_ptrace(struct kernel_task *, struct kernel_task *, uint64_t address, int writing);

#endif
