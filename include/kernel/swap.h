#ifndef BOAROS_KERNEL_SWAP_H
#define BOAROS_KERNEL_SWAP_H

#include <stdint.h>
#include <stddef.h>
struct kernel_heap;
struct physical_page_allocator;
struct kernel_block_device;
struct kernel_cgroup;
struct kernel_mm_pagemap;
struct kernel_memory_scan;

extern unsigned kernel_swap_enabled;
int kernel_swap_control(struct kernel_heap *,struct kernel_block_device *,const char *,unsigned,int);
int kernel_swap_shutdown(void);
void kernel_swap_totals(uint64_t *,uint64_t *);
size_t kernel_swap_report(char *,size_t);
uint64_t kernel_swap_reclaim(struct kernel_cgroup *,uint64_t);
uint64_t kernel_swap_scan(struct kernel_mm_pagemap *,struct kernel_memory_scan *,uint64_t);
int kernel_cgroup_swap_reserve(struct kernel_cgroup *);
void kernel_cgroup_swap_release(struct kernel_cgroup *);
int kernel_cgroup_swap_restore(struct kernel_cgroup *,struct physical_page_allocator *,uint64_t);
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_swap_totals
#pragma weak kernel_swap_report
#pragma weak kernel_swap_enabled
#pragma weak kernel_swap_reclaim
#pragma weak kernel_swap_scan
#pragma weak kernel_cgroup_swap_reserve
#pragma weak kernel_cgroup_swap_restore
#pragma weak kernel_cgroup_swap_release
#endif
static inline int kernel_swap_active(void)
{
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
    if(!&kernel_swap_enabled)return 0;
#endif
    return __atomic_load_n(&kernel_swap_enabled,__ATOMIC_ACQUIRE);
}
#endif
