#ifndef BOAROS_KERNEL_STACK_H
#define BOAROS_KERNEL_STACK_H

#include <kernel/page.h>

/* Instrumented RISC-V paths can nest a second trap on top of cost accounting.
 * The guard page is outside this physical allocation. */
#if defined(__riscv) && BOAROS_COST_DIAGNOSTICS
#define KERNEL_STACK_ORDER 2U
#else
#define KERNEL_STACK_ORDER 1U
#endif
#define KERNEL_STACK_PAGES (UINT64_C(1) << KERNEL_STACK_ORDER)
#define KERNEL_STACK_BYTES (BOAROS_PAGE_SIZE * KERNEL_STACK_PAGES)
#define KERNEL_STACK_GUARD_BYTES 16U
#define KERNEL_STACK_MINIMUM_RESERVE 1024U

#endif
