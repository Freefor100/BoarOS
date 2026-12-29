#ifndef BOAROS_BPF_PRIVATE_H
#define BOAROS_BPF_PRIVATE_H
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/hwdebug.h>
#include <arch/aarch64/pmu.h>
#endif
#include <kernel/bpf.h>
#include <kernel/bpf_map.h>
#include <kernel/bpf_vm.h>
#include <kernel/heap.h>
#include <kernel/sync.h>
#include <kernel/raw_lock.h>
#include <kernel/wait_internal.h>
#include "abi.h"

enum { BPF_CGROUP_DEVICE = 6 };
int bpf_device_command(struct kernel_files *, struct kernel_mm *, unsigned,
    uint64_t, uint32_t, const union bpf_attribute *);

enum bpf_object_kind { BPF_OBJECT_PROGRAM=0, BPF_OBJECT_MAP,
    BPF_OBJECT_BTF, BPF_OBJECT_LINK, BPF_OBJECT_PERF, BPF_OBJECT_KINDS,
    BPF_OBJECT_STATS=BPF_OBJECT_KINDS };
struct bpf_object {
    struct bpf_object *left,*right;
    struct kernel_heap *heap;
    uint32_t references,id,uid;
    uint8_t height,kind,published,stats_enabled;
    char name[16];
};
struct bpf_btf {
    struct bpf_object object;
    unsigned char *data;
    uint32_t size,type_count;
    uint32_t *offsets;
    uint8_t kernel;
};
struct bpf_map_object {
    struct bpf_object object;
    struct bpf_map *storage;
    struct bpf_btf *btf;
    uint32_t key_type,value_type,vmlinux_type;
    uint64_t writable_bytes;
    struct kernel_mutex mapping_lock;
    struct kernel_raw_lock slots_lock;
    struct bpf_object **slots;
    uint32_t user_references,program_type;
};
struct bpf_program_binding {
    uint32_t pc;
    struct bpf_map_object *map;
    void *value;
};
struct kernel_bpf_program {
    struct bpf_object object;
    struct kernel_bpf_insn *instructions;
    struct kernel_bpf_classic_insn *classic;
    struct bpf_program_binding *bindings;
    struct bpf_map_object **maps;
    struct bpf_map **borrowed_maps;
    struct bpf_btf *btf;
    struct kernel_bpf_vm_env environment;
    uint64_t loaded_at,recursion_misses;
    uint32_t type,count,classic_count,binding_count;
    uint32_t map_count,borrowed_map_count,max_context_size;
    uint8_t gpl,prepared;
    unsigned char tag[8];
    char *verification_log;
    uint32_t log_capacity,log_length;
    uint64_t log_total;
    void *execution;
    size_t execution_stride;
    uint32_t execution_cpus,arena_size;
    void *function_info,*line_info;
    uint32_t function_count,function_size,line_count,line_size;
};
struct bpf_cpu_stats { uint64_t time,count; };
static inline struct bpf_cpu_stats *bpf_program_cpu_stats(const struct kernel_bpf_program *p,unsigned cpu)
{ return (void *)((char *)p->execution+cpu*p->execution_stride); }
static inline struct bpf_cpu_stats bpf_program_stats(const struct kernel_bpf_program *p)
{
    struct bpf_cpu_stats total={0};
    for(unsigned cpu=0;cpu<p->execution_cpus;cpu++){
        const struct bpf_cpu_stats *stats=bpf_program_cpu_stats(p,cpu);
        total.time+=__atomic_load_n(&stats->time,__ATOMIC_RELAXED);
        total.count+=__atomic_load_n(&stats->count,__ATOMIC_RELAXED);
    }
    return total;
}
extern uint32_t bpf_stats_users;
struct bpf_perf {
    struct bpf_object object;
    struct bpf_perf *next,*previous;
    struct bpf_perf *trace_program_next;
    struct kernel_bpf_program *program;
    struct kernel_task *target_task;
    struct bpf_link *link; /* weak; protected by trace lock */
    uint64_t cookie,count,read_format,registered_at,attached_at;
    int32_t pid,cpu;
    uint32_t event;
    uint8_t enabled,registered,file_closed;
    uint8_t cpu_clock,sample_linked,raw_output,pending_owner;
    struct kernel_raw_lock clock_lock;
    uint64_t clock_start;
    struct kernel_mutex mapping_lock;
    struct bpf_perf_ring *ring;
    struct bpf_perf *sample_next, *metadata_next, *target_next;
    struct kernel_pid *metadata_namespace;
    uint64_t metadata_generation, lost;
    uint32_t metadata_mask;
    uint8_t dummy, target_tracked, target_retired;
    uint64_t sample_period,sample_type,sample_flags,sample_due;
    uint32_t wakeup_events;
    uint64_t *sample_words;
#if defined(BOAROS_ARCH_AARCH64)
    struct aarch64_breakpoint_event breakpoint_event;
    struct aarch64_pmu_sample pmu_sample;
    unsigned pmu_mask;
    uint16_t sample_max_stack;
    uint8_t hardware, pmu_subscribed, breakpoint;
    uint64_t pmu_time, pmu_time_start;
#endif
};
#define BPF_PERF_SAMPLE_WORDS (BPF_STACK_DEPTH_MAX+12U)
enum {
    BPF_PERF_EXCLUDE_CALLCHAIN_KERNEL = 1U << 21,
    BPF_PERF_EXCLUDE_CALLCHAIN_USER = 1U << 22,
};
enum {
    BPF_PERF_IP=1U<<0, BPF_PERF_TID=1U<<1, BPF_PERF_TIME=1U<<2,
    BPF_PERF_ADDR=1U<<3, BPF_PERF_CALLCHAIN=1U<<5, BPF_PERF_ID=1U<<6, BPF_PERF_CPU=1U<<7,
    BPF_PERF_PERIOD=1U<<8, BPF_PERF_STREAM_ID=1U<<9, BPF_PERF_RAW=1U<<10,
    BPF_PERF_IDENTIFIER=1U<<16
};
enum {
    BPF_PERF_ATTR_MMAP=1U<<8, BPF_PERF_ATTR_COMM=1U<<9, BPF_PERF_ATTR_TASK=1U<<13,
    BPF_PERF_ATTR_MMAP_DATA=1U<<17, BPF_PERF_ATTR_SAMPLE_ID_ALL=1U<<18,
    BPF_PERF_ATTR_MMAP2=1U<<23, BPF_PERF_ATTR_COMM_EXEC=1U<<24,
};
enum {
    BPF_PERF_RECORD_MMAP=1, BPF_PERF_RECORD_LOST=2, BPF_PERF_RECORD_COMM=3,
    BPF_PERF_RECORD_EXIT=4, BPF_PERF_RECORD_FORK=7, BPF_PERF_RECORD_SAMPLE=9,
    BPF_PERF_RECORD_MMAP2=10,
};
struct bpf_perf_record_id {
    uint32_t pid, tid, cpu;
    uint64_t time;
};
int bpf_perf_mmap_begin(struct bpf_perf *,uint64_t,uint64_t,struct kernel_lock_guard *);
int bpf_perf_mmap_page(struct bpf_perf *,uint64_t,uint64_t *);
uint32_t bpf_perf_poll(struct bpf_perf *,uint32_t,struct kernel_wait_queue **);
void bpf_perf_ring_destroy(struct bpf_perf *);
int bpf_perf_output(struct bpf_perf *,unsigned,uint16_t,const uint64_t *,unsigned,
    const void *,uint32_t,const struct bpf_perf_record_id *);
int bpf_perf_metadata_output(struct bpf_perf *, uint32_t, uint16_t,
    const void *, size_t, const char *, size_t, const struct bpf_perf_record_id *);
void bpf_runtime_perf_sample(struct bpf_perf *,struct kernel_bpf_program *,
    struct kernel_task *,const void *,int,uint64_t,uint64_t);
void bpf_perf_sample_output(struct bpf_perf *, struct kernel_task *,
    const void *frame, uint64_t pc, int user, uint64_t time, uint64_t address);
struct bpf_perf_context {
#if defined(__loongarch__)
    uint64_t regs[32],original,pc,bad_address,reserved[10];
#else
    uint64_t pc,regs[31];
#endif
    uint64_t period,address;
};
struct bpf_link {
    struct bpf_object object;
    struct bpf_perf *event;
    struct kernel_bpf_program *program;
    struct bpf_link *trace_next;
    uint64_t cookie,attached_at;
    uint32_t type,trace_event;
    uint8_t detached;
};
void bpf_object_initialize(struct bpf_object *, struct kernel_heap *, unsigned kind);
int bpf_object_publish(struct bpf_object *);
void bpf_object_get(struct bpf_object *);
void bpf_object_put(struct bpf_object *);
void bpf_object_user_get(struct bpf_object *);
void bpf_object_user_put(struct bpf_object *);
struct bpf_object *bpf_object_by_id(unsigned kind,uint32_t);
int bpf_object_next_id(unsigned kind,uint32_t,uint32_t *);
struct bpf_object *bpf_object_from_file(const struct kernel_open_file_description *);
struct bpf_object *bpf_object_fd(struct kernel_files *,int32_t,unsigned kind,int *error);
enum {BPF_FD_READ=1,BPF_FD_WRITE=2};
struct bpf_map_object *bpf_map_fd(struct kernel_files *,int32_t,unsigned access,int *error);
struct bpf_map_object *bpf_map_file(const struct kernel_open_file_description *,
    unsigned access,int *error);
struct bpf_object *bpf_array_slot_get(struct bpf_map_object *,uint32_t);
int bpf_array_slot_change(struct bpf_map_object *,uint32_t,struct bpf_object *);
int bpf_program_array_type(struct bpf_map_object *,uint32_t);
int bpf_object_install(struct kernel_files *,struct bpf_object *,uint32_t flags,uint32_t fd_flags);
int bpf_object_install_prepared(struct kernel_files *,struct bpf_object *,uint32_t,uint32_t,
    int (*prepare)(struct bpf_object *));
int bpf_object_file(struct kernel_heap *,struct bpf_object *,uint32_t flags,
    struct kernel_open_file_description **);
int bpf_user_copy(struct kernel_mm *,uint64_t,void *,size_t,int from_user);
int bpf_btf_kernel_initialize(struct kernel_heap *,const void *,uint32_t);
struct bpf_btf *bpf_btf_kernel(void);
void bpf_btf_kernel_retire(void);
int bpf_btf_parse(struct kernel_heap *,unsigned char *,uint32_t,struct bpf_btf **);
int bpf_btf_type_size(const struct bpf_btf *,uint32_t,uint32_t *);
int bpf_btf_record(const struct bpf_btf *,uint32_t,const uint32_t **);
int bpf_runtime_prepare(struct kernel_bpf_program *);
void bpf_runtime_release(struct kernel_bpf_program *);
uint64_t bpf_runtime_run(struct kernel_bpf_program *,struct kernel_task *,void *,
    uint32_t context_size,const struct kernel_bpf_packet *,uint64_t cookie);
uint64_t bpf_runtime_run_raw(struct kernel_bpf_program *,struct kernel_task *,uint64_t args[2],
    size_t registers_size,uint64_t cookie);
/* The supported __sk_buff metadata prefix, owned by one packet invocation. */
struct bpf_skb_context {
    uint32_t length,packet_type,mark,queue,protocol,vlan_present,vlan_tci,vlan_protocol;
    uint32_t priority,ingress_ifindex,ifindex,tc_index,cb[5],hash;
};
void bpf_runtime_packet_context(struct bpf_skb_context *,const struct kernel_bpf_packet *);
void bpf_runtime_environment(struct kernel_bpf_program *);
int64_t bpf_program_load(struct kernel_task *,struct kernel_files *,struct kernel_mm *,
    uint64_t,uint32_t,union bpf_attribute *);
int64_t bpf_program_test(struct kernel_task *,struct kernel_files *,struct kernel_mm *,
    uint64_t,uint32_t,union bpf_attribute *);
int bpf_program_trace_context(struct kernel_bpf_program *,uint32_t event);
void bpf_program_calculate_tag(struct kernel_bpf_program *);
int bpf_object_information(struct kernel_mm *,struct bpf_object *,uint64_t,uint32_t *);
int bpf_link_detach(struct bpf_link *);
void bpf_perf_destroy(struct bpf_perf *);
void bpf_perf_close_file(struct bpf_perf *);
int bpf_perf_ioctl(struct bpf_perf *,struct kernel_task *,struct kernel_files *,
    uint64_t command,uint64_t argument);
int64_t bpf_link_create(struct kernel_files *,union bpf_attribute *);
int bpf_raw_tracepoint_open(struct kernel_files *,struct kernel_mm *,const union bpf_attribute *);
int bpf_perf_read(struct bpf_perf *,void *,size_t,size_t *);
int bpf_pin_object(const struct kernel_fs_context *,const char *,struct bpf_object *);
int bpf_get_pinned(const struct kernel_fs_context *,const char *,uint32_t,
    struct bpf_object **);
#endif
