#ifndef BOAROS_KERNEL_BPF_H
#define BOAROS_KERNEL_BPF_H
#include <stddef.h>
#include <stdint.h>
#include <kernel/trace_events.h>

struct kernel_task;
struct kernel_cpu;
struct kernel_heap;
struct kernel_mm;
struct kernel_lock_guard;
struct kernel_files;
struct kernel_open_file_description;
struct kernel_bpf_program;
struct kernel_bpf_classic_insn;
struct kernel_vfs_mount;
struct kernel_vfs_path;
struct kernel_cgroup;
enum { KERNEL_DEVICE_BLOCK=1, KERNEL_DEVICE_CHAR=2 };
enum { KERNEL_DEVICE_MKNOD=1, KERNEL_DEVICE_READ=2, KERNEL_DEVICE_WRITE=4 };

#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
extern uint32_t kernel_bpf_device_groups;
static inline int kernel_bpf_device_active(void)
{ return __atomic_load_n(&kernel_bpf_device_groups,__ATOMIC_ACQUIRE)!=0; }
int kernel_bpf_device_check(unsigned type,uint64_t device,unsigned access);
void kernel_bpf_device_release(struct kernel_cgroup *);
#else
static inline int kernel_bpf_device_active(void){return 0;}
static inline int kernel_bpf_device_check(unsigned type,uint64_t device,unsigned access)
{(void)type;(void)device;(void)access;return 0;}
static inline void kernel_bpf_device_release(struct kernel_cgroup *g){(void)g;}
#endif

int64_t kernel_bpf_syscall(struct kernel_task *, uint32_t command,
    uint64_t attribute, uint32_t size);
int64_t kernel_bpf_perf_open(struct kernel_task *, uint64_t attribute,
    int32_t pid, int32_t cpu, int32_t group, uint64_t flags);
int kernel_bpf_unprivileged_get(void);
int kernel_bpf_unprivileged_set(unsigned);

int kernel_bpf_program_fd(struct kernel_files *, int32_t fd,
    uint32_t type, struct kernel_bpf_program **);
int kernel_bpf_classic_create(struct kernel_heap *,
    const struct kernel_bpf_classic_insn *, uint32_t count,
    struct kernel_bpf_program **);
void kernel_bpf_program_get(struct kernel_bpf_program *);
void kernel_bpf_program_put(struct kernel_bpf_program *);
uint32_t kernel_bpf_program_classic(const struct kernel_bpf_program *,
    const struct kernel_bpf_classic_insn **);

/* The protocol owns the packet and its header positions for the entire run.
 * Reads borrow immutable bytes; returning an error is a packet bounds failure. */
struct kernel_bpf_packet {
    void *object;
    uint32_t length, protocol, ifindex, ingress_ifindex, packet_type, mark, queue, hash;
    uint32_t hardware_type,payload_offset,vlan_tci,vlan_present,vlan_protocol;
    int32_t network_offset, link_offset;
    int (*read)(void *, int64_t offset, void *, uint32_t length);
};
uint32_t kernel_bpf_filter(struct kernel_bpf_program *,
    const struct kernel_bpf_packet *);

#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
extern uint32_t kernel_bpf_trace_mask;
#define KERNEL_BPF_PERF_SAMPLE (1U<<31)
#define KERNEL_BPF_DEFERRED_MASK ((1U<<KERNEL_TRACE_SCHED_WAKEUP)| \
    (1U<<KERNEL_TRACE_SCHED_SWITCH)|(1U<<KERNEL_TRACE_BLOCK_ISSUE)| \
    (1U<<KERNEL_TRACE_BLOCK_COMPLETE))
/* This test admits work only. The slow path acquires the subscription or
 * generation independently before accessing any published object. */
static inline uint32_t kernel_bpf_events_active(uint32_t mask)
{
#if defined(BOAROS_ARCH_AARCH64)
    /* Software clock sampling and perf metadata have separate producers. */
    mask &= KERNEL_BPF_DEFERRED_MASK | (1U<<KERNEL_TRACE_SYS_ENTER) | (1U<<KERNEL_TRACE_SYS_EXIT);
    if (!mask) return 0;
#endif
#if defined(__loongarch__)
    uint32_t active;
    __asm__ volatile("pcalau12i %0, %%pc_hi20(kernel_bpf_trace_mask)\n\t"
                     "ld.w %0, %0, %%pc_lo12(kernel_bpf_trace_mask)"
                     : "=&r"(active) : "m"(kernel_bpf_trace_mask));
    return active&mask;
#else
    return __atomic_load_n(&kernel_bpf_trace_mask,__ATOMIC_RELAXED)&mask;
#endif
}
static inline int kernel_bpf_event_active(unsigned id)
{ return kernel_bpf_events_active(1U<<id)!=0; }
static inline int kernel_bpf_trace_active(void)
{ return kernel_bpf_events_active((1U<<KERNEL_TRACE_SYS_ENTER)|(1U<<KERNEL_TRACE_SYS_EXIT))!=0; }
void kernel_bpf_trace_capture(unsigned id,void *record);
void kernel_bpf_trace_drain(struct kernel_cpu *);
#if defined(BOAROS_ARCH_AARCH64)
static inline uint64_t kernel_bpf_perf_next_event(void){return 0;}
#else
void kernel_bpf_perf_sample(const void *frame,int from_user);
uint64_t kernel_bpf_perf_next_event(void);
#endif
uint64_t kernel_bpf_trace_dropped(void);
void kernel_bpf_sched_wakeup(const struct kernel_task *,unsigned target_cpu);
void kernel_bpf_sched_switch(const struct kernel_task *,const struct kernel_task *);
void kernel_bpf_trace_enter_slow(struct kernel_task *, uint64_t nr,
    const uint64_t arguments[6]);
void kernel_bpf_trace_exit_slow(struct kernel_task *, uint64_t nr,int64_t result,
    uint64_t original,unsigned pc_advance);
static inline void kernel_bpf_trace_enter(struct kernel_task *task, uint64_t nr,
    const uint64_t arguments[6])
{
    if (__builtin_expect(kernel_bpf_event_active(KERNEL_TRACE_SYS_ENTER), 0))
        kernel_bpf_trace_enter_slow(task, nr, arguments);
}
static inline void kernel_bpf_trace_exit_pc(struct kernel_task *task,uint64_t nr,int64_t result,
    uint64_t original,unsigned pc_advance)
{
    if (__builtin_expect(kernel_bpf_events_active((1U<<KERNEL_TRACE_SYS_EXIT)|KERNEL_BPF_DEFERRED_MASK), 0))
        kernel_bpf_trace_exit_slow(task,nr,result,original,pc_advance);
}
static inline void kernel_bpf_trace_exit(struct kernel_task *task,uint64_t nr,int64_t result,
    uint64_t original)
{ kernel_bpf_trace_exit_pc(task,nr,result,original,4); }
#else
#if defined(__aarch64__)
extern uint32_t kernel_bpf_trace_mask;
static inline int kernel_bpf_trace_active(void)
{
    return (__atomic_load_n(&kernel_bpf_trace_mask, __ATOMIC_RELAXED) &
            ((1U << KERNEL_TRACE_SYS_ENTER) | (1U << KERNEL_TRACE_SYS_EXIT))) != 0;
}
void kernel_bpf_trace_enter_slow(struct kernel_task *, uint64_t nr, const uint64_t arguments[6]);
void kernel_bpf_trace_exit_slow(struct kernel_task *, uint64_t nr, int64_t result, uint64_t original);
static inline void kernel_bpf_trace_enter(struct kernel_task *task, uint64_t nr,
    const uint64_t arguments[6])
{
    if (__builtin_expect(__atomic_load_n(&kernel_bpf_trace_mask, __ATOMIC_RELAXED) &
                         (1U << KERNEL_TRACE_SYS_ENTER), 0))
        kernel_bpf_trace_enter_slow(task, nr, arguments);
}
static inline void kernel_bpf_trace_exit(struct kernel_task *task, uint64_t nr,
    int64_t result, uint64_t original)
{
    if (__builtin_expect(__atomic_load_n(&kernel_bpf_trace_mask, __ATOMIC_RELAXED) &
                         (1U << KERNEL_TRACE_SYS_EXIT), 0))
        kernel_bpf_trace_exit_slow(task, nr, result, original);
}
#else
void kernel_bpf_trace_enter(struct kernel_task *, uint64_t nr,
    const uint64_t arguments[6]);
void kernel_bpf_trace_exit(struct kernel_task *, uint64_t nr, int64_t result,uint64_t original);
int kernel_bpf_trace_active(void);
#endif
static inline uint32_t kernel_bpf_events_active(uint32_t mask){(void)mask;return 0;}
static inline int kernel_bpf_event_active(unsigned id){(void)id;return 0;}
static inline void kernel_bpf_trace_capture(unsigned id,void *record){(void)id;(void)record;}
static inline void kernel_bpf_trace_drain(struct kernel_cpu *cpu){(void)cpu;}
#define KERNEL_BPF_PERF_SAMPLE (1U<<31)
#define KERNEL_BPF_DEFERRED_MASK 0U
static inline uint64_t kernel_bpf_perf_next_event(void){return 0;}
static inline uint64_t kernel_bpf_trace_dropped(void){return 0;}
static inline void kernel_bpf_sched_wakeup(const struct kernel_task *t,unsigned n){(void)t;(void)n;}
static inline void kernel_bpf_sched_switch(const struct kernel_task *a,const struct kernel_task *b)
{(void)a;(void)b;}
#endif

/* The MM retains the OFD as its mapping source, independently of the FD. */
/* On success guard holds freeze serialization until VMA publication. */
int kernel_bpf_mmap_begin(struct kernel_open_file_description *, uint64_t,
    uint64_t length, int writable, struct kernel_lock_guard *, uint64_t **write_bytes);
int kernel_bpf_mmap_page(struct kernel_open_file_description *, uint64_t,
    int writable, uint64_t *physical);
int kernel_bpf_fdinfo(const struct kernel_open_file_description *, char *, size_t,
    size_t *);
const char *kernel_bpf_fd_name(const struct kernel_open_file_description *);

int kernel_bpf_initialize(struct kernel_heap *);
int kernel_bpf_shutdown(struct kernel_heap *);
const void *kernel_bpf_kernel_btf(uint32_t *size);
const char *kernel_bpf_filesystem_type(const struct kernel_vfs_mount *);
int kernel_bpffs_mount(struct kernel_heap *, uint64_t flags,
    struct kernel_vfs_mount **);
int kernel_tracefs_mount(struct kernel_heap *, uint64_t flags,
    struct kernel_vfs_mount **);
int kernel_sysfs_mount(struct kernel_heap *, uint64_t flags,
    struct kernel_vfs_mount **);
#endif
