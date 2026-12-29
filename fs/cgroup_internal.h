#ifndef BOAROS_FS_CGROUP_INTERNAL_H
#define BOAROS_FS_CGROUP_INTERNAL_H
#include <kernel/vfs.h>
#include <kernel/memory_cgroup.h>
#include <kernel/raw_lock.h>
#include <kernel/cpu.h>
#include <kernel/cpu_config.h>
#include <stdint.h>
struct kernel_task;
struct kernel_heap;
struct kernel_credentials;
struct kernel_open_file_description;
struct kernel_namespace;
struct cgroup_node;
#define KERNEL_CGROUP_FILES 24U
enum { CGROUP_PIDS=1U, CGROUP_CPU=2U, CGROUP_MEMORY=4U };
struct kernel_cgroup_control {
    const struct kernel_namespace *ns;
    uint64_t flags;
};
/* Topology, attributes, node aliases and membership are synchronized with
 * kernel_wait_domain; get is
 * safe under that lock, final put must run outside it. NULL task membership
 * denotes root and carries no reference. Each child owns its parent. */
struct kernel_cgroup {
    struct kernel_heap *heap;
    struct kernel_cgroup *parent, *children, *next, *all_next;
    struct cgroup_node *nodes;
    uint32_t refs;
    uint64_t members, id;
    struct bpf_device_set *devices;
    uint64_t device_revision;
    uint64_t dying_members;
    uint64_t pids_inode, pids_current, pids_peak, pids_limit, pids_events, pids_events_local;
    uint64_t cpu_inode,memory_inode;
    unsigned linked, registered, subtree;
    struct kernel_raw_lock cpu_bandwidth;
    uint64_t cpu_quota,cpu_period,cpu_start,cpu_used;
    uint64_t cpu_vruntime[BOAROS_MAX_CPUS],cpu_child_clock[BOAROS_MAX_CPUS];
    uint32_t cpu_weight;
    uint64_t memory_pages[CG_MEM_COUNT],memory_limit;
    uint64_t memory_min,memory_low,memory_high,swap_limit,swap_pages;
    uint64_t memory_events[CG_EVENT_COUNT];
    bool oom_group;
    uint64_t protection_epoch,effective_min,effective_low,low_scan,low_floor;
    struct kernel_cgroup *retired_next,*scan_child;
    struct kernel_vfs_stat stat[KERNEL_CGROUP_FILES];
    char name[256];
};
static inline uint64_t cgroup_resident_pages(const struct kernel_cgroup *g)
{
    return __atomic_load_n(&g->memory_pages[CG_MEM_ANON],__ATOMIC_RELAXED) +
           __atomic_load_n(&g->memory_pages[CG_MEM_CACHE],__ATOMIC_RELAXED) +
           __atomic_load_n(&g->memory_pages[CG_MEM_SHMEM],__ATOMIC_RELAXED);
}
struct kernel_cgroup *kernel_cgroup_root(void);
struct kernel_cgroup *kernel_cgroup_get(struct kernel_cgroup *);
void kernel_cgroup_put(struct kernel_cgroup *);
struct kernel_namespace *kernel_cgroup_namespace_initial(void);
struct kernel_namespace *kernel_cgroup_namespace_current(void);
int kernel_cgroup_namespace_create(struct kernel_heap *,struct kernel_namespace *,struct kernel_namespace **);
void kernel_cgroup_namespace_set_root(struct kernel_namespace *,struct kernel_cgroup *);
struct kernel_cgroup *kernel_cgroup_namespace_root(const struct kernel_namespace *);
bool kernel_cgroup_nsdelegate(void);
int kernel_cgroup_parse_options(const char *options,bool *delegate);
void kernel_cgroup_apply_options(bool delegate);
int kernel_cgroup_mount_path(const struct kernel_namespace *ns,char *path,size_t size);
int kernel_cgroup_from_file(struct kernel_open_file_description *,struct kernel_cgroup **);
/* Both permission checks require kernel_wait_domain. */
int kernel_cgroup_permission(struct kernel_cgroup *,struct kernel_cgroup *,const struct kernel_credentials *,
    const struct kernel_namespace *);
int kernel_cgroup_migration_permission(struct kernel_cgroup *,struct kernel_cgroup *,
    const struct kernel_credentials *,const struct kernel_namespace *,struct kernel_cgroup **);
int kernel_cgroup_domain_locked(const struct kernel_cgroup *);
int kernel_cgroup_pids_check_locked(struct kernel_cgroup *);
void kernel_cgroup_task_add_locked(struct kernel_cgroup *);
void kernel_cgroup_task_depart_locked(struct kernel_cgroup *);
void kernel_cgroup_task_release_locked(struct kernel_cgroup *);
void kernel_cgroup_pids_move_locked(struct kernel_cgroup *,struct kernel_cgroup *,
    struct kernel_cgroup *,unsigned);
int kernel_cgroup_file(const struct kernel_vfs_file *);
int kernel_cgroup_shutdown(struct kernel_heap *);
int kernel_cgroup_mount(struct kernel_heap *,uint64_t,struct kernel_vfs_mount **);
extern unsigned kernel_cgroup_active_mask;
extern uint64_t kernel_memory_revision;
void kernel_cgroup_enforce_max(struct kernel_cgroup *);
void kernel_cgroup_enforce_high(struct kernel_cgroup *);
void kernel_cgroup_high_return(struct kernel_task *,uint64_t);
int kernel_cgroup_fault_pressure(struct kernel_task *);
void kernel_cgroup_oom_done(struct kernel_task *);
void kernel_cgroup_cpu_changed_locked(void);
bool kernel_cgroup_memory_pending(void);
void kernel_cgroup_memory_drain(void);
struct kernel_cpu;
void kernel_cgroup_cpu_charge(struct kernel_task *,uint64_t);
uint64_t kernel_cgroup_cpu_throttled(const struct kernel_task *,uint64_t);
uint64_t kernel_cgroup_cpu_delay(const struct kernel_task *,uint64_t);
int kernel_cgroup_cpu_compare(const struct kernel_task *,const struct kernel_task *,unsigned);
void kernel_cgroup_cpu_pick(const struct kernel_task *,unsigned);
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_cgroup_enforce_max
#pragma weak kernel_cgroup_enforce_high
#pragma weak kernel_cgroup_active_mask
#pragma weak kernel_cgroup_cpu_changed_locked
#endif
static inline bool kernel_cgroup_cpu_active(void)
{
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
    if(!&kernel_cgroup_active_mask)return false;
#endif
    return (__atomic_load_n(&kernel_cgroup_active_mask,__ATOMIC_ACQUIRE)&CGROUP_CPU)!=0;
}
static inline unsigned kernel_cgroup_cpu_number(const struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return cpu->logical_id;
#else
    (void)cpu;return 0;
#endif
}
/* Scheduler supplies these operations; they do not expose tasks to VFS. */
int kernel_cgroup_move(struct kernel_cgroup *,int32_t,int,const struct kernel_credentials *,const struct kernel_namespace *);
int kernel_cgroup_members_snapshot(struct kernel_cgroup *,int,struct kernel_heap *,char **,size_t *);
int kernel_cgroup_populated(struct kernel_cgroup *);
#endif
