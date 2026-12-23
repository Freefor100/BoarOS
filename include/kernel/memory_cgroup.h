#ifndef BOAROS_KERNEL_MEMORY_CGROUP_H
#define BOAROS_KERNEL_MEMORY_CGROUP_H

#include <stdint.h>

/* The first three counters partition the charged pages. The remaining
 * counters describe subsets and never enter memory.max admission. */
enum kernel_memory_class {
    CG_MEM_ANON, CG_MEM_CACHE, CG_MEM_SHMEM,
    CG_MEM_DIRTY, CG_MEM_WRITEBACK, CG_MEM_ANON_THP, CG_MEM_COUNT
};
struct kernel_cgroup;
struct physical_page_allocator;
int kernel_cgroup_memory_charge(struct physical_page_allocator *,const uint64_t *,unsigned,unsigned,enum kernel_memory_class);
void kernel_cgroup_memory_release(struct kernel_cgroup *,uint64_t,enum kernel_memory_class);
void kernel_cgroup_memory_adjust(struct kernel_cgroup *,enum kernel_memory_class,int64_t);
struct kernel_cgroup *kernel_cgroup_get(struct kernel_cgroup *);
void kernel_cgroup_put(struct kernel_cgroup *);
struct kernel_cgroup *kernel_cgroup_memory_owner(void);
int kernel_cgroup_memory_charge_owner(struct physical_page_allocator *,const uint64_t *,
    unsigned,struct kernel_cgroup *,int contiguous);
void physical_page_set_cgroup_owner(struct physical_page_allocator *,uint64_t,struct kernel_cgroup *,enum kernel_memory_class);
extern unsigned kernel_cgroup_active_mask;
#define KERNEL_CGROUP_MEMORY_CONTROL 4U

#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_cgroup_memory_charge
#pragma weak kernel_cgroup_memory_release
#pragma weak kernel_cgroup_memory_adjust
#pragma weak kernel_cgroup_get
#pragma weak kernel_cgroup_put
#pragma weak kernel_cgroup_memory_owner
#pragma weak kernel_cgroup_memory_charge_owner
#pragma weak kernel_cgroup_active_mask
#endif

static inline int kernel_memory_charge_pages(struct physical_page_allocator *allocator,
    const uint64_t *pages,unsigned count,unsigned order,enum kernel_memory_class type)
{
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
    if (!kernel_cgroup_memory_charge || !&kernel_cgroup_active_mask) return 0;
#endif
    if (!(__atomic_load_n(&kernel_cgroup_active_mask,__ATOMIC_ACQUIRE)&KERNEL_CGROUP_MEMORY_CONTROL))return 0;
    return kernel_cgroup_memory_charge(allocator,pages,count,order,type);
}
static inline struct kernel_cgroup *kernel_memory_owner_acquire(void)
{
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
    if (!kernel_cgroup_memory_owner || !&kernel_cgroup_active_mask)return 0;
#endif
    if (!(__atomic_load_n(&kernel_cgroup_active_mask,__ATOMIC_ACQUIRE)&KERNEL_CGROUP_MEMORY_CONTROL))return 0;
    return kernel_cgroup_memory_owner();
}

#endif
