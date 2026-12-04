#ifndef BOAROS_KERNEL_STACK_H
#define BOAROS_KERNEL_STACK_H

#include <kernel/page.h>

/* RISC-V and AArch64 can take a supervisor trap on the task stack while a layered
 * filesystem operation is using it. The guard page is outside the allocation. */
#if defined(__riscv) || defined(BOAROS_ARCH_AARCH64)
#define KERNEL_STACK_ORDER 2U
#else
#define KERNEL_STACK_ORDER 1U
#endif
#define KERNEL_STACK_PAGES (UINT64_C(1) << KERNEL_STACK_ORDER)
#define KERNEL_STACK_BYTES (BOAROS_PAGE_SIZE * KERNEL_STACK_PAGES)
#define KERNEL_STACK_GUARD_BYTES 16U
#define KERNEL_STACK_MINIMUM_RESERVE 1024U

#endif
