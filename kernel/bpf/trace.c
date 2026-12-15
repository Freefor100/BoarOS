#include "private.h"
#include <kernel/accounting.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/perf_metadata.h>
#include <kernel/task.h>
#include <kernel/trace_events.h>
#include <kernel/uaccess.h>
#include <kernel/time.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/pmu.h>
#include <kernel/task_state.h>
#endif
#if defined(__riscv) || defined(__loongarch__)
#include <kernel/task_state.h>
#include <arch/task.h>
#include <arch/timer.h>
#include <arch/smp.h>
#include <kernel/scheduler.h>
#include <kernel/fs_context.h>
#include <kernel/open_file.h>
#include <kernel/wait_internal.h>
#endif
#include <string.h>

/* A final put unlinks an event before freeing it. The formatted dispatcher
 * borrows the program it will run. No raw lock spans the VM or uaccess. */
static struct kernel_raw_lock trace_lock={
    .rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED
};
#define TRACE_MAX_PROGRAMS 64U
struct trace_invocation {
    struct kernel_bpf_program *program;
    uint64_t cookie;
};
struct trace_execution {
    unsigned running;
    struct trace_invocation programs[TRACE_MAX_PROGRAMS];
};
struct trace_slot {
    struct bpf_perf *first,*last;
    struct bpf_perf *programs;
    struct bpf_link *raw;
    uint64_t generation;
    unsigned program_count;
};
static struct trace_slot trace_slots[KERNEL_TRACE_COUNT];
uint32_t kernel_bpf_trace_mask;
static uint32_t raw_trace_mask;
static struct trace_execution trace_executions[BOAROS_MAX_CPUS];
static struct bpf_perf *samplers;
static struct bpf_perf *metadata_first, *metadata_last;
static uint64_t metadata_generation;
static unsigned metadata_users[4];
static unsigned sampler_tasks;
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
static int trace_pending_get(struct kernel_heap *heap);
static void trace_pending_put(struct kernel_heap *heap);
#endif
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64)
static struct bpf_perf *tracked_tasks;
#endif

static void publish_generation(struct trace_slot *slot,uint64_t generation)
{ __atomic_store_n(&slot->generation,generation,__ATOMIC_RELEASE); }
static void trace_activate(unsigned id)
{ __atomic_fetch_or(&kernel_bpf_trace_mask,1U<<id,__ATOMIC_RELEASE); }
static void trace_refresh(unsigned id)
{
    struct trace_slot *slot=&trace_slots[id];
    if(slot->raw){trace_activate(id);return;}
    for(struct bpf_perf *event=slot->first;event;event=event->next)
        if(event->enabled || event->program){trace_activate(id);return;}
    __atomic_fetch_and(&kernel_bpf_trace_mask,~(1U<<id),__ATOMIC_RELEASE);
}

static void trace_program_add(struct trace_slot *slot,struct bpf_perf *event)
{
    /* Preserve perf event registration order across out-of-order attaches. */
    struct bpf_perf **at=&slot->programs;
    while(*at && (*at)->registered_at<event->registered_at)
        at=&(*at)->trace_program_next;
    event->trace_program_next=*at;
    *at=event;
    slot->program_count++;
}

static void trace_program_remove(struct bpf_perf *event)
{
    if(event->cpu_clock || !event->program)return;
    struct trace_slot *slot=&trace_slots[event->event];
    struct bpf_perf **at=&slot->programs;
    while(*at!=event)at=&(*at)->trace_program_next;
    *at=event->trace_program_next;
    event->trace_program_next=NULL;
    slot->program_count--;
}
enum { PERF_TYPE_HARDWARE=0, PERF_TYPE_SOFTWARE=1, PERF_TYPE_TRACEPOINT=2, PERF_TYPE_RAW=4, PERF_TYPE_BREAKPOINT=5 };
enum { PERF_COUNT_SW_CPU_CLOCK=0, PERF_COUNT_SW_TASK_CLOCK=1, PERF_COUNT_SW_DUMMY=9,
    PERF_COUNT_SW_BPF_OUTPUT=10, PERF_FORMAT_TIME_ENABLED=1, PERF_FORMAT_TIME_RUNNING=2,
    PERF_FORMAT_ID=4, PERF_FORMAT_LOST=16,
    PERF_FLAG_FD_CLOEXEC=8 };
enum {
    PERF_ATTR_DISABLED=1, PERF_ATTR_PINNED=1U<<2, PERF_ATTR_EXCLUDE_USER=1U<<4,
    PERF_ATTR_EXCLUDE_KERNEL=1U<<5, PERF_ATTR_EXCLUDE_HV=1U<<6, PERF_ATTR_FREQ=1U<<10,
    PERF_ATTR_EXCLUDE_GUEST=1U<<20, PERF_ATTR_KSYMBOL=1U<<29,
};
struct perf_attribute {
    uint32_t type,size;
    uint64_t config,period,sample_type,read_format,flags;
    uint32_t wakeup,bp_type;
    uint64_t config1,config2,branch_type,regs_user;
    uint32_t stack_user,clock;
    uint64_t regs_intr;
    uint32_t aux_watermark;
    uint16_t max_stack,reserved;
    uint32_t aux_size,aux_action;
    uint64_t signal_data,config3,config4;
};
_Static_assert(sizeof(struct perf_attribute)==144,"perf_event_attr ABI");
static int perf_attributes(struct kernel_mm *mm,uint64_t address,struct perf_attribute *a)
{
    uint32_t size;
    int error=bpf_user_copy(mm,address+4,&size,4,1);
    if(error)return error;
    if(!size)size=64;
    if(size<64 || size>BOAROS_PAGE_SIZE)goto wrong_size;
    error=bpf_user_copy(mm,address,a,size<sizeof(*a)?size:sizeof(*a),1);
    if(error)return error;
    for(uint32_t offset=sizeof(*a);offset<size;){
        unsigned char tail[64];size_t count=size-offset;
        if(count>sizeof(tail))count=sizeof(tail);
        error=bpf_user_copy(mm,address+offset,tail,count,1);
        if(error)return error;
        for(size_t i=0;i<count;i++)if(tail[i])goto wrong_size;
        offset+=(uint32_t)count;
    }
    a->size=size;
    if((a->flags>>40) || a->reserved || (a->aux_action&~7U) ||
        (a->sample_type>>25) || (a->read_format&~31U))return -KERNEL_EINVAL;
    return 0;
wrong_size:
    size=sizeof(*a);
    error=bpf_user_copy(mm,address+4,&size,4,0);
    return error?error:-KERNEL_E2BIG;
}
static void sampler_update(struct bpf_perf *event,int enabled)
{
    if(!event->sample_period)return;
    uint64_t now=0;
    if(enabled>0)now=event->target_task?kernel_task_scheduled_ns(event->target_task):kernel_time_raw_ns();
    KERNEL_RAW_SCOPE(guard,&trace_lock);
    if(enabled>=0 && enabled!=__atomic_load_n(&event->enabled,__ATOMIC_ACQUIRE))return;
    enabled=enabled>0;
    if(enabled==event->sample_linked)return;
    if(enabled){
        event->sample_due=now+event->sample_period;
        event->sample_next=samplers;
        samplers=event;
        event->sample_linked=1;
        if(event->target_task)__atomic_add_fetch(&sampler_tasks,1U,__ATOMIC_RELAXED);
        __atomic_fetch_or(&kernel_bpf_trace_mask,KERNEL_BPF_PERF_SAMPLE,__ATOMIC_RELEASE);
    }else{
        struct bpf_perf **link=&samplers;
        while(*link!=event)link=&(*link)->sample_next;
        *link=event->sample_next;
        event->sample_linked=0;
        if(event->target_task)__atomic_sub_fetch(&sampler_tasks,1U,__ATOMIC_RELAXED);
        if(!samplers)__atomic_fetch_and(&kernel_bpf_trace_mask,~KERNEL_BPF_PERF_SAMPLE,__ATOMIC_RELEASE);
    }
}
static void sampler_kick(void)
{
#if defined(__riscv) || defined(__loongarch__)
    kernel_scheduler_deadline_changed();
#if BOAROS_MAX_CPUS > 1
    struct kernel_cpu *local=kernel_cpu_current();
    for(unsigned i=0;i<kernel_cpu_get_boot_count();i++){
        struct kernel_cpu *remote=arch_smp_cpu(i);
        if(remote && remote!=local && kernel_cpu_online(remote))
            kernel_cpu_notify(remote,ARCH_IPI_DEADLINE);
    }
#endif
#endif
}

static void metadata_update(struct bpf_perf *event, int enabled)
{
    if(!event->metadata_mask)return;
    KERNEL_RAW_SCOPE(guard,&trace_lock);
    if(enabled>=0 && enabled!=__atomic_load_n(&event->enabled,__ATOMIC_ACQUIRE))return;
    int linked=event->metadata_generation!=0;
    if((enabled>0)==linked)return;
    if(enabled>0){
        if(++metadata_generation==0)__builtin_trap();
        event->metadata_generation=metadata_generation;
        if(metadata_last)metadata_last->metadata_next=event;
        else metadata_first=event;
        metadata_last=event;
    }else{
        struct bpf_perf *previous=NULL;
        struct bpf_perf **link=&metadata_first;
        while(*link!=event){previous=*link;link=&previous->metadata_next;}
        *link=event->metadata_next;
        if(metadata_last==event)metadata_last=previous;
        event->metadata_next=NULL;
        event->metadata_generation=0;
    }
    uint32_t changed=0;
    for(unsigned i=0;i<4;i++){
        uint32_t bit=KERNEL_PERF_COMM<<i;
        if(!(event->metadata_mask&bit))continue;
        if(enabled>0?metadata_users[i]++==0:--metadata_users[i]==0)changed|=bit;
    }
    if(enabled>0)__atomic_fetch_or(&kernel_bpf_trace_mask,changed,__ATOMIC_RELEASE);
    else __atomic_fetch_and(&kernel_bpf_trace_mask,~changed,__ATOMIC_RELEASE);
}

#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64)
static int track_task_event(struct kernel_task *actor,struct bpf_perf *event,int perfmon)
{
    KERNEL_RAW_SCOPE(guard,&trace_lock);
    KERNEL_RAW_SCOPE(identity,&kernel_wait_domain);
    /* Serialize admission with the exec path's removal of old monitoring. */
    int error=kernel_task_perf_clock_authorize_locked(actor,event->target_task,perfmon);
    if(error)return error;
    event->target_next=tracked_tasks;
    tracked_tasks=event;
    event->target_tracked=1;
    __atomic_fetch_or(&kernel_bpf_trace_mask,KERNEL_PERF_TRACKED_TASK,__ATOMIC_RELEASE);
    return 0;
}

static void untrack_task_event_locked(struct bpf_perf *event)
{
    if(!event->target_tracked)return;
    struct bpf_perf **link=&tracked_tasks;
    while(*link!=event)link=&(*link)->target_next;
    *link=event->target_next;
    event->target_next=NULL;
    event->target_tracked=0;
    if(!tracked_tasks)
        __atomic_fetch_and(&kernel_bpf_trace_mask,~KERNEL_PERF_TRACKED_TASK,__ATOMIC_RELEASE);
}
#endif

#if defined(BOAROS_ARCH_AARCH64)
static int perf_event_try_get(struct bpf_perf *event);

static int breakpoint_borrow(struct aarch64_breakpoint_event *owner)
{
    struct bpf_perf *event = (void *)((char *)owner - offsetof(struct bpf_perf, breakpoint_event));
    return perf_event_try_get(event);
}

static void breakpoint_sample(struct aarch64_breakpoint_event *owner, const struct arch_trap_frame *frame,
                              uint64_t address)
{
    struct bpf_perf *event = (void *)((char *)owner - offsetof(struct bpf_perf, breakpoint_event));
    bpf_perf_sample_output(event, event->target_task, frame, frame->user.pc, 1, kernel_time_raw_ns(), address);
    bpf_object_put(&event->object);
}

static uint64_t hardware_time(const struct bpf_perf *event)
{
    return event->target_task ? kernel_task_scheduled_ns(event->target_task) : kernel_time_raw_ns();
}

static void hardware_sample_output(struct aarch64_pmu_sample *sample, uint64_t pc,
    const struct arch_trap_frame *user_frame)
{
    struct bpf_perf *event = (void *)((char *)sample - offsetof(struct bpf_perf, pmu_sample));
    if (!__atomic_load_n(&event->ring, __ATOMIC_ACQUIRE)) return;
    int user = user_frame != NULL;
    if (event->sample_flags & (user ? PERF_ATTR_EXCLUDE_USER : PERF_ATTR_EXCLUDE_KERNEL)) {
        /* The CPU can take the interrupt after crossing an exception level. */
        __atomic_fetch_add(&sample->missed, 1, __ATOMIC_RELAXED);
        return;
    }
    bpf_perf_sample_output(event, kernel_cpu_current()->accounting_owner, user_frame, pc, user,
                           kernel_time_raw_ns(), 0);
}

static uint64_t hardware_count(struct bpf_perf *event)
{
    if (event->breakpoint) return __atomic_load_n(&event->breakpoint_event.count, __ATOMIC_RELAXED);
    if (event->sample_period)
        return aarch64_pmu_sample_value(event->target_task, event->cpu, &event->pmu_sample);
    return event->pmu_subscribed ? aarch64_pmu_value(event->target_task, event->cpu, event->pmu_mask) : 0;
}

static void hardware_enable(struct bpf_perf *event)
{
    if (event->breakpoint) {
        event->clock_start = hardware_count(event);
        event->pmu_time_start = hardware_time(event);
        __atomic_store_n(&event->enabled, 1, __ATOMIC_RELAXED);
        aarch64_breakpoint_enable(event->target_task, &event->breakpoint_event, 1);
        return;
    }
    if (event->sample_period) {
        event->clock_start = __atomic_load_n(&event->pmu_sample.value, __ATOMIC_RELAXED);
        event->pmu_time_start = hardware_time(event);
        __atomic_store_n(&event->enabled, 1, __ATOMIC_RELAXED);
        aarch64_pmu_enable_sample(event->target_task, event->cpu, 1);
        return;
    }
    if (event->pmu_mask) {
        aarch64_pmu_subscribe(event->target_task, event->cpu, event->pmu_mask, 1);
        event->pmu_subscribed = 1;
    }
    event->clock_start = hardware_count(event);
    event->pmu_time_start = hardware_time(event);
    event->enabled = 1;
}

static void hardware_unsubscribe(struct bpf_perf *event)
{
    if (!event->pmu_subscribed) return;
    aarch64_pmu_subscribe(event->target_task, event->cpu, event->pmu_mask, 0);
    event->pmu_subscribed = 0;
}

static int64_t hardware_perf_open(struct kernel_task *task, struct kernel_files *files,
                                  const struct perf_attribute *a, int32_t pid, int32_t cpu,
                                  int32_t group, uint64_t flags, int perfmon)
{
    int breakpoint = a->type == PERF_TYPE_BREAKPOINT;
    uint64_t allowed = PERF_ATTR_DISABLED | PERF_ATTR_PINNED | PERF_ATTR_EXCLUDE_USER |
        PERF_ATTR_EXCLUDE_KERNEL | PERF_ATTR_EXCLUDE_HV | PERF_ATTR_EXCLUDE_GUEST;
    uint64_t sample_fields = BPF_PERF_IP | BPF_PERF_TID | BPF_PERF_TIME | BPF_PERF_ID |
        BPF_PERF_STREAM_ID | BPF_PERF_CPU | BPF_PERF_PERIOD | BPF_PERF_IDENTIFIER | BPF_PERF_CALLCHAIN;
    if (breakpoint) sample_fields |= BPF_PERF_ADDR;
    int callchain = (a->sample_type & BPF_PERF_CALLCHAIN) != 0;
    if (callchain) allowed |= BPF_PERF_EXCLUDE_CALLCHAIN_KERNEL | BPF_PERF_EXCLUDE_CALLCHAIN_USER;
    if (a->flags & ~allowed) return -KERNEL_EINVAL;
    if (flags & 7U || group != -1 ||
        (a->period ? (a->sample_type & ~sample_fields) : a->sample_type || a->wakeup) ||
        (!breakpoint && (a->bp_type || a->config1 || a->config2)) ||
        a->branch_type || a->regs_user || a->stack_user || a->clock ||
        a->regs_intr || a->aux_watermark || (!callchain && a->max_stack) || a->aux_size || a->aux_action ||
        a->signal_data || a->config3 || a->config4 ||
        (a->read_format & ~(uint64_t)(PERF_FORMAT_TIME_ENABLED | PERF_FORMAT_TIME_RUNNING |
                                      PERF_FORMAT_ID | PERF_FORMAT_LOST)))
        return -KERNEL_EOPNOTSUPP;
    if (a->max_stack > BPF_STACK_DEPTH_MAX) return -KERNEL_EOVERFLOW;
    if ((!breakpoint && a->period && (a->period < AARCH64_PMU_MIN_SAMPLE_PERIOD || a->period > INT32_MAX)) ||
        (breakpoint && (a->config || a->period >> 63)))
        return -KERNEL_EINVAL;
    if (pid < -1 || cpu < -1 || (pid == -1 && cpu == -1)) return -KERNEL_EINVAL;
    if (cpu >= 0 && (unsigned)cpu >= kernel_cpu_get_boot_count()) return -KERNEL_ENODEV;
    if (pid != -1 && cpu != -1) return -KERNEL_EOPNOTSUPP;
    if (!perfmon && (cpu >= 0 || !(a->flags & PERF_ATTR_EXCLUDE_KERNEL))) return -KERNEL_EACCES;
    if (breakpoint && (pid == -1 || (a->flags & PERF_ATTR_EXCLUDE_USER)))
        return -KERNEL_EOPNOTSUPP;

    unsigned mask = 0;
    if (!breakpoint) {
        unsigned supported;
        if (a->config == (a->type == PERF_TYPE_RAW ? 0x11U : 0U))
            supported = AARCH64_PMU_USER_CYCLES | AARCH64_PMU_KERNEL_CYCLES;
        else if (a->config == (a->type == PERF_TYPE_RAW ? 0x08U : 1U))
            supported = AARCH64_PMU_USER_INSTRUCTIONS | AARCH64_PMU_KERNEL_INSTRUCTIONS;
        else return -KERNEL_ENOENT;
        mask = supported;
        if (a->flags & PERF_ATTR_EXCLUDE_USER)
            mask &= ~(AARCH64_PMU_USER_CYCLES | AARCH64_PMU_USER_INSTRUCTIONS);
        if (a->flags & PERF_ATTR_EXCLUDE_KERNEL)
            mask &= ~(AARCH64_PMU_KERNEL_CYCLES | AARCH64_PMU_KERNEL_INSTRUCTIONS);
        if (!aarch64_pmu_available(mask ? mask : supported)) return -KERNEL_ENOENT;
        if (a->period && !mask) return -KERNEL_EINVAL;
    }

    struct kernel_task *target = NULL;
    if (pid != -1) {
        if (!pid) {
            kernel_pid_t tid;
            if (kernel_task_user_tid(task, &tid)) __builtin_trap();
            pid = (int32_t)tid;
        }
        target = kernel_task_find_user_tid(task, pid);
        if (!target) return -KERNEL_ESRCH;
        int error = kernel_task_perf_clock_authorize(task, target, perfmon);
        if (error) { kernel_task_lookup_put(target); return error; }
    }

    struct bpf_perf *event = NULL;
    if (kernel_heap_allocate_zeroed(files->heap, 1, sizeof(*event), (void **)&event)) {
        if (target) kernel_task_lookup_put(target);
        return -KERNEL_ENOMEM;
    }
    bpf_object_initialize(&event->object, files->heap, BPF_OBJECT_PERF);
    kernel_mutex_init(&event->mapping_lock, 12, (uintptr_t)event);
    event->hardware = 1;
    event->breakpoint = breakpoint;
    event->pid = pid;
    event->cpu = cpu;
    event->target_task = target;
    event->pmu_mask = mask;
    event->read_format = a->read_format;
    if (breakpoint) {
        /* Linux's software-event path reports one occurrence per sample
         * when PERF_SAMPLE_PERIOD is requested on a fixed-period event. */
        event->breakpoint_event.period = a->period && (a->sample_type & BPF_PERF_PERIOD) ? 1 : a->period;
        event->breakpoint_event.borrow = breakpoint_borrow;
        event->breakpoint_event.sample = breakpoint_sample;
        int error = aarch64_breakpoint_reserve(target, &event->breakpoint_event, a->config1, a->config2, a->bp_type);
        if (error) { bpf_object_put(&event->object); return error; }
    }
    if (a->period) {
        kernel_raw_lock_init(&event->clock_lock, KERNEL_RAW_RANK_OBJECT);
        if (!breakpoint) {
            event->pmu_sample.period = (uint32_t)a->period;
            event->pmu_sample.overflow = hardware_sample_output;
            int error = aarch64_pmu_reserve_sample(target, cpu, &event->pmu_sample, mask);
            if (error) { bpf_object_put(&event->object); return error; }
        }
        event->metadata_namespace = kernel_task_identity_get_current(KERNEL_PID_TID);
        event->sample_period = a->period;
        event->sample_type = a->sample_type;
        event->sample_flags = a->flags;
        event->wakeup_events = a->wakeup;
        if (callchain) {
            event->sample_max_stack = a->max_stack ? a->max_stack : BPF_STACK_DEPTH_MAX;
            if (kernel_heap_allocate(files->heap, (event->sample_max_stack + 12U) * sizeof(uint64_t),
                                     (void **)&event->sample_words)) {
                bpf_object_put(&event->object);
                return -KERNEL_ENOMEM;
            }
        }
    }
    if (!breakpoint && !(a->flags & PERF_ATTR_DISABLED)) hardware_enable(event);
    int error = bpf_object_publish(&event->object);
    if (!error && target) error = track_task_event(task, event, perfmon);
    if (!error && breakpoint && !(a->flags & PERF_ATTR_DISABLED)) {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&event->mapping_lock, &guard);
        if (!event->target_retired) hardware_enable(event);
    }
    if (!error) error = bpf_object_install(files, &event->object, 2, !!(flags & PERF_FLAG_FD_CLOEXEC));
    bpf_object_put(&event->object);
    return error;
}

static void hardware_control_locked(struct bpf_perf *event, uint64_t command)
{
    if (command == 0x2400 && !event->enabled && !event->target_retired) {
        hardware_enable(event);
    } else if (command == 0x2401 && event->enabled) {
        if (event->breakpoint) {
            __atomic_store_n(&event->enabled, 0, __ATOMIC_RELAXED);
            aarch64_breakpoint_enable(event->target_task, &event->breakpoint_event, 0);
        } else if (event->sample_period) {
            __atomic_store_n(&event->enabled, 0, __ATOMIC_RELAXED);
            aarch64_pmu_enable_sample(event->target_task, event->cpu, 0);
        }
        event->count += hardware_count(event) - event->clock_start;
        event->pmu_time += hardware_time(event) - event->pmu_time_start;
        event->enabled = 0;
        hardware_unsubscribe(event);
    } else if (command == 0x2403) {
        if (event->enabled) event->clock_start = hardware_count(event);
        event->count = 0;
    }
}

static int hardware_perf_read(struct bpf_perf *event, void *buffer, size_t capacity, size_t *length)
{
    uint64_t values[5];
    unsigned fields = 1U + !!(event->read_format & PERF_FORMAT_TIME_ENABLED) +
        !!(event->read_format & PERF_FORMAT_TIME_RUNNING) + !!(event->read_format & PERF_FORMAT_ID) +
        !!(event->read_format & PERF_FORMAT_LOST);
    size_t bytes = fields * sizeof(values[0]);
    if (capacity < bytes) return -KERNEL_ENOSPC;
    unsigned size = 1;
    uint64_t elapsed;
    {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&event->mapping_lock, &guard);
        values[0] = event->count;
        elapsed = event->pmu_time;
        if (event->enabled) {
            values[0] += hardware_count(event) - event->clock_start;
            elapsed += hardware_time(event) - event->pmu_time_start;
        }
    }
    if (event->read_format & PERF_FORMAT_TIME_ENABLED) values[size++] = elapsed;
    if (event->read_format & PERF_FORMAT_TIME_RUNNING) values[size++] = elapsed;
    if (event->read_format & PERF_FORMAT_ID) values[size++] = event->object.id;
    if (event->read_format & PERF_FORMAT_LOST) {
        uint64_t lost = 0;
        if (event->sample_period) {
            KERNEL_RAW_SCOPE(guard, &event->clock_lock);
            lost = event->lost + __atomic_load_n(&event->pmu_sample.missed, __ATOMIC_RELAXED);
        }
        values[size++] = lost;
    }
    memcpy(buffer, values, bytes);
    *length = bytes;
    return 0;
}
#endif

int64_t kernel_bpf_perf_open(struct kernel_task *task,uint64_t address,
    int32_t pid,int32_t cpu,int32_t group,uint64_t flags)
{
    if(flags&~15ULL)return -KERNEL_EINVAL;
    struct kernel_mm *mm;struct kernel_files *files;
    if(kernel_task_mm_borrow_mutable(task,&mm) || kernel_task_files_borrow(task,&files))
        __builtin_trap();
    struct perf_attribute a={0};int error=perf_attributes(mm,address,&a);
    if(error)return error;
    const struct kernel_credentials *credentials=kernel_credentials_current();
    int software=a.type==PERF_TYPE_SOFTWARE;
    int output=software && a.config==PERF_COUNT_SW_BPF_OUTPUT;
    int dummy=software && a.config==PERF_COUNT_SW_DUMMY;
    int sample=software && !output && !dummy && a.period!=0;
    int perfmon=kernel_credentials_capable(credentials,KERNEL_CAP_PERFMON) ||
        kernel_credentials_capable(credentials,KERNEL_CAP_SYS_ADMIN);
#if defined(BOAROS_ARCH_AARCH64)
    if (a.type == PERF_TYPE_HARDWARE || a.type == PERF_TYPE_RAW || a.type == PERF_TYPE_BREAKPOINT)
        return hardware_perf_open(task, files, &a, pid, cpu, group, flags, perfmon);
#endif
    if(!perfmon && (!software || output || cpu>=0 || !(a.flags&PERF_ATTR_EXCLUDE_KERNEL)))return -KERNEL_EACCES;
    if(a.period>>63)return -KERNEL_EINVAL;
    if(flags&7)return -KERNEL_EOPNOTSUPP;
    if(group!=-1){
        struct bpf_object *object=bpf_object_fd(files,group,BPF_OBJECT_PERF,&error);
        if(!object)return error==-KERNEL_EINVAL?-KERNEL_EBADF:error;
        bpf_object_put(object);return -KERNEL_EOPNOTSUPP;
    }
    struct kernel_task *target=NULL;
    if(pid!=-1){
        kernel_pid_t tid;
        if(pid==0){if(kernel_task_user_tid(task,&tid))__builtin_trap();pid=(int32_t)tid;}
        target=kernel_task_find_user_tid(task,pid);
        if(!target)return -KERNEL_ESRCH;
        if(software) {
            error=kernel_task_perf_clock_authorize(task,target,perfmon);
            if(error)goto target_error;
        } else if(!kernel_task_has_user_context(target)){error=-KERNEL_ESRCH;goto target_error;}
    }
    if(cpu < -1 || (cpu==-1 && pid==-1)){error=-KERNEL_EINVAL;goto target_error;}
    if(cpu>=0 && (uint32_t)cpu>=kernel_cpu_get_boot_count()){
        error=-KERNEL_ENODEV;goto target_error;
    }
    if(software) {
        if(a.config!=PERF_COUNT_SW_CPU_CLOCK && a.config!=PERF_COUNT_SW_TASK_CLOCK && !dummy && !output){
            error=-KERNEL_ENOENT;goto target_error;
        }
        if((!sample && !output && !dummy && cpu!=-1) || (output && (cpu<0 || pid!=-1))){
            error=-KERNEL_EOPNOTSUPP;goto target_error;
        }
    } else if(a.type!=PERF_TYPE_TRACEPOINT ||
        (a.config>=KERNEL_TRACE_COUNT || !kernel_trace_size((unsigned)a.config))){
        error=-KERNEL_ENOENT;goto target_error;
    }
    /* libbpf uses RAW/period=1/wakeup=1 for formatted tracepoint attachments.
     * Software sampling and BPF output use the perf mmap ring. */
    uint64_t allowed_flags=PERF_ATTR_DISABLED;
    if(software)allowed_flags|=PERF_ATTR_EXCLUDE_USER|PERF_ATTR_EXCLUDE_KERNEL|
        PERF_ATTR_EXCLUDE_HV|PERF_ATTR_EXCLUDE_GUEST;
    if(sample)allowed_flags|=PERF_ATTR_FREQ;
    uint64_t metadata_flags=BPF_PERF_ATTR_MMAP|BPF_PERF_ATTR_COMM|BPF_PERF_ATTR_TASK|
        BPF_PERF_ATTR_MMAP_DATA|BPF_PERF_ATTR_MMAP2|BPF_PERF_ATTR_COMM_EXEC;
    /* The interpreted kernel has no runtime-published code symbols. */
    if(software && !output)allowed_flags|=metadata_flags|BPF_PERF_ATTR_SAMPLE_ID_ALL|PERF_ATTR_KSYMBOL;
    uint64_t supported=BPF_PERF_IP|BPF_PERF_TID|BPF_PERF_TIME|BPF_PERF_CALLCHAIN|
        BPF_PERF_ID|BPF_PERF_CPU|BPF_PERF_PERIOD|BPF_PERF_STREAM_ID|BPF_PERF_IDENTIFIER;
    uint64_t id_bits=BPF_PERF_TID|BPF_PERF_TIME|BPF_PERF_ID|BPF_PERF_STREAM_ID|
        BPF_PERF_CPU|BPF_PERF_IDENTIFIER;
    /* perf retries optional attr features after a kernel EINVAL. */
    if(a.flags&~allowed_flags){error=-KERNEL_EINVAL;goto target_error;}
    if((!sample && a.period>1) ||
        (a.sample_type&~(sample?supported:output || !software?BPF_PERF_RAW:
            a.flags&BPF_PERF_ATTR_SAMPLE_ID_ALL?id_bits:0)) ||
        (output && a.sample_type!=BPF_PERF_RAW) ||
        (a.read_format&~(uint64_t)(PERF_FORMAT_ID|PERF_FORMAT_LOST)) ||
        (!sample && !output && a.wakeup>1U) || a.bp_type ||
        a.config1 || a.config2 || a.branch_type || a.regs_user || a.stack_user ||
        a.clock || a.regs_intr || a.aux_watermark || a.max_stack || a.aux_size ||
        a.aux_action || a.signal_data || a.config3 || a.config4){
        error=-KERNEL_EOPNOTSUPP;goto target_error;
    }
    struct bpf_perf *event=NULL;
    if(kernel_heap_allocate_zeroed(files->heap,1,sizeof(*event),(void **)&event)){
        error=-KERNEL_ENOMEM;goto target_error;
    }
    bpf_object_initialize(&event->object,files->heap,BPF_OBJECT_PERF);
    event->pid=pid;event->cpu=cpu;event->event=(uint32_t)a.config;
    event->target_task=target;event->read_format=a.read_format;event->enabled=!(a.flags&PERF_ATTR_DISABLED);
    event->cpu_clock=software;
    event->raw_output=output;
    event->dummy=dummy;
    event->sample_type=a.sample_type;
    event->sample_flags=a.flags;
    event->wakeup_events=a.wakeup;
#if defined(__riscv) || defined(__loongarch__)
    if(sample || (a.flags&metadata_flags))
        event->metadata_namespace=kernel_task_identity_get_current(KERNEL_PID_TID);
#endif
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
    if(!software && a.config>=KERNEL_TRACE_SCHED_WAKEUP){
        error=trace_pending_get(files->heap);
        if(error){bpf_object_put(&event->object);return error;}
        event->pending_owner=1;
    }
#endif
    if(software) {
        kernel_raw_lock_init(&event->clock_lock,KERNEL_RAW_RANK_OBJECT);
        kernel_mutex_init(&event->mapping_lock,12,(uintptr_t)event);
        if(a.flags&BPF_PERF_ATTR_COMM)event->metadata_mask|=KERNEL_PERF_COMM;
        if(a.flags&(BPF_PERF_ATTR_MMAP|BPF_PERF_ATTR_MMAP2))event->metadata_mask|=KERNEL_PERF_MMAP_EXEC;
        if(a.flags&BPF_PERF_ATTR_MMAP_DATA)event->metadata_mask|=KERNEL_PERF_MMAP_DATA;
        if(event->metadata_mask || (a.flags&BPF_PERF_ATTR_TASK))event->metadata_mask|=KERNEL_PERF_TASK;
        if(event->enabled && !output && !dummy)
            event->clock_start=target?kernel_task_scheduled_ns(target):kernel_time_raw_ns();
        if(sample){
            if(a.flags&PERF_ATTR_FREQ){
                if(a.period>100000U){bpf_object_put(&event->object);return -KERNEL_EINVAL;}
                a.period=UINT64_C(1000000000)/a.period;
            }
            if(a.period<10000U){bpf_object_put(&event->object);return -KERNEL_EINVAL;}
            if(kernel_heap_allocate(files->heap,BPF_PERF_SAMPLE_WORDS*sizeof(uint64_t),
                (void **)&event->sample_words)){
                bpf_object_put(&event->object);return -KERNEL_ENOMEM;
            }
            event->sample_period=a.period;
        }
    }
    error=bpf_object_publish(&event->object);
#if defined(__riscv) || defined(__loongarch__)
    if(!error && software && target)error=track_task_event(task,event,perfmon);
#endif
    if(!error && !software){
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        struct trace_slot *slot=&trace_slots[event->event];
        event->registered_at=slot->generation+1;
        event->previous=slot->last;
        if(slot->last)slot->last->next=event;
        else __atomic_store_n(&slot->first,event,__ATOMIC_RELEASE);
        slot->last=event;
        event->registered=1;
        publish_generation(slot,event->registered_at);
        trace_refresh(event->event);
    }
    if(!error)error=bpf_object_install(files,&event->object,2,(flags&PERF_FLAG_FD_CLOEXEC)?1:0);
    if(error>=0 && event->enabled){
        metadata_update(event,1);
        if(sample){sampler_update(event,1);sampler_kick();}
    }
    bpf_object_put(&event->object);return error;
target_error:
    if(target)kernel_task_lookup_put(target);
    return error;
}
void bpf_perf_destroy(struct bpf_perf *event)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (event->hardware) {
        {
            KERNEL_RAW_SCOPE(guard, &trace_lock);
            untrack_task_event_locked(event);
        }
        if (event->breakpoint) aarch64_breakpoint_release(event->target_task, &event->breakpoint_event);
        if (event->sample_period) {
            if (!event->breakpoint) {
                if (event->enabled) aarch64_pmu_enable_sample(event->target_task, event->cpu, 0);
                aarch64_pmu_release_sample(event->target_task, event->cpu, &event->pmu_sample);
            }
            bpf_perf_ring_destroy(event);
            kernel_task_identity_put(event->metadata_namespace);
            if (event->sample_words) kernel_heap_release(event->object.heap, event->sample_words);
        } else hardware_unsubscribe(event);
        if (event->target_task) kernel_task_lookup_put(event->target_task);
        return;
    }
#endif
    if(event->cpu_clock) {
        metadata_update(event,-1);
        sampler_update(event,-1);
#if defined(__riscv) || defined(__loongarch__)
        if(event->target_task){
            KERNEL_RAW_SCOPE(guard,&trace_lock);
            untrack_task_event_locked(event);
        }
        if(event->metadata_namespace)kernel_task_identity_put(event->metadata_namespace);
#endif
        if(event->target_task)kernel_task_lookup_put(event->target_task);
        bpf_perf_ring_destroy(event);
        if(event->sample_words)kernel_heap_release(event->object.heap,event->sample_words);
        return;
    }
    struct kernel_bpf_program *program;
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(event->link)__builtin_trap();
        trace_program_remove(event);
        if(event->registered){
            struct trace_slot *slot=&trace_slots[event->event];
            if(event->previous)event->previous->next=event->next;
            else __atomic_store_n(&slot->first,event->next,__ATOMIC_RELEASE);
            if(event->next)event->next->previous=event->previous;else slot->last=event->previous;
            event->registered=0;
            trace_refresh(event->event);
        }
        program=event->program;event->program=NULL;event->enabled=0;
    }
    kernel_bpf_program_put(program);
    if(event->target_task)kernel_task_lookup_put(event->target_task);
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
    if(event->pending_owner)trace_pending_put(event->object.heap);
#endif
}
void bpf_perf_close_file(struct bpf_perf *event)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (event->hardware) return;
#endif
    if(event->cpu_clock && !event->sample_period && !event->metadata_mask)return;
    struct kernel_bpf_program *program=NULL;
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        event->file_closed=1;
        if(!event->link){
            trace_program_remove(event);
            __atomic_store_n(&event->enabled,0,__ATOMIC_RELAXED);
            program=event->program;event->program=NULL;
        }
        if(!event->cpu_clock)trace_refresh(event->event);
    }
    if(event->sample_period && !__atomic_load_n(&event->enabled,__ATOMIC_RELAXED))
        sampler_update(event,0);
    metadata_update(event,0);
    kernel_bpf_program_put(program);
}
static int attach(struct bpf_perf *event,struct kernel_bpf_program *program,struct bpf_link *link)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (event->hardware) return -KERNEL_EINVAL;
#endif
    int error=event->cpu_clock?
        (!event->sample_period || program->type!=BPF_PERF_EVENT?-KERNEL_EINVAL:0):
        bpf_program_trace_context(program,event->event);
    if(error)return error;
    KERNEL_RAW_SCOPE(lock,&trace_lock);
    if(event->file_closed || __atomic_load_n(&event->target_retired,__ATOMIC_RELAXED))
        return -KERNEL_ENODEV;
    if(event->program)return -KERNEL_EEXIST;
    struct trace_slot *slot=&trace_slots[event->event];
    if(!event->cpu_clock && slot->program_count==TRACE_MAX_PROGRAMS)
        return -KERNEL_E2BIG; /* Linux BPF_TRACE_MAX_PROGS */
    kernel_bpf_program_get(program);event->program=program;event->link=link;
    event->cookie=link?link->cookie:0;
    if(!event->cpu_clock){
        event->attached_at=slot->generation+1;
        trace_program_add(slot,event);
        publish_generation(slot,event->attached_at);
        trace_activate(event->event);
    }
    if(link)link->detached=0;
    return 0;
}

static void cpu_clock_control(struct bpf_perf *event,uint64_t command)
{
    KERNEL_RAW_SCOPE(lock,&event->clock_lock);
    uint64_t now=event->raw_output || event->dummy?0:event->target_task?
        kernel_task_scheduled_ns(event->target_task):kernel_time_raw_ns();
    if(command==0x2400 && !event->enabled && !event->target_retired) {
        event->clock_start=now;
        __atomic_store_n(&event->enabled,1,__ATOMIC_RELAXED);
    } else if(command==0x2401 && event->enabled) {
        event->count+=now-event->clock_start;
        __atomic_store_n(&event->enabled,0,__ATOMIC_RELAXED);
    } else if(command==0x2403) {
        if(event->enabled)event->clock_start=now;
        event->count=0;
    }
}

int bpf_perf_ioctl(struct bpf_perf *event,struct kernel_task *task,struct kernel_files *files,
    uint64_t command,uint64_t argument)
{
    if(command==UINT64_C(0x40042408)){
        struct kernel_bpf_program *program;
        int error=kernel_bpf_program_fd(files,(int32_t)argument,
            event->cpu_clock?BPF_PERF_EVENT:BPF_TRACEPOINT,&program);
        if(error)return error;
        error=attach(event,program,NULL);kernel_bpf_program_put(program);return error;
    }
    if(command==UINT64_C(0x80082407)){
        struct kernel_mm *mm;
        if(kernel_task_mm_borrow_mutable(task,&mm))__builtin_trap();
        uint64_t id=event->object.id;
        return bpf_user_copy(mm,argument,&id,sizeof(id),0);
    }
    if(command==0x2400 || command==0x2401 || command==0x2403){
        if(argument&~UINT64_C(1))return -KERNEL_EINVAL;
#if defined(BOAROS_ARCH_AARCH64)
        if (event->hardware) {
            KERNEL_LOCK_SCOPE(guard);
            kernel_mutex_lock(&event->mapping_lock, &guard);
            hardware_control_locked(event, command);
            return 0;
        }
#endif
        if(event->cpu_clock) {
            cpu_clock_control(event,command);
            if(command!=0x2403)metadata_update(event,command==0x2400);
            if(event->sample_period && command!=0x2403) {
                sampler_update(event,command==0x2400);
                sampler_kick();
            }
            return 0;
        }
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(command==0x2403)event->count=0;
        else {
            event->enabled=command==0x2400;
            trace_refresh(event->event);
        }
        return 0;
    }
    return -KERNEL_ENOTTY;
}
int bpf_perf_read(struct bpf_perf *event,void *buffer,size_t capacity,size_t *length)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (event->hardware) return hardware_perf_read(event, buffer, capacity, length);
#endif
    uint64_t values[3];unsigned count=1;
    if(event->read_format&PERF_FORMAT_ID)values[count++]=event->object.id;
    size_t size=(count+!!(event->read_format&PERF_FORMAT_LOST))*sizeof(values[0]);
    if(capacity<size)return -KERNEL_ENOSPC;
    {
        KERNEL_RAW_SCOPE(lock,event->cpu_clock?&event->clock_lock:&trace_lock);
        values[0]=event->count;
        if(event->read_format&PERF_FORMAT_LOST)values[count]=event->lost;
        if(event->cpu_clock && event->enabled && !event->raw_output && !event->dummy){
            uint64_t now=event->target_task?kernel_task_scheduled_ns(event->target_task):kernel_time_raw_ns();
            values[0]+=now-event->clock_start;
        }
    }
    memcpy(buffer,values,size);*length=size;return 0;
}
int64_t bpf_link_create(struct kernel_files *files,union bpf_attribute *a)
{
    if(a->link.attach_type!=41 || a->link.flags)return -KERNEL_EINVAL;
    for(size_t i=BPF_END(union bpf_attribute,link.cookie);i<sizeof(*a);i++)
        if(((const unsigned char *)a)[i])return -KERNEL_EINVAL;
    int error;struct kernel_bpf_program *program;
    struct bpf_perf *event=(void *)bpf_object_fd(files,(int32_t)a->link.target_fd,BPF_OBJECT_PERF,&error);
    if(!event)return error;
    error=kernel_bpf_program_fd(files,(int32_t)a->link.program_fd,
        event->cpu_clock?BPF_PERF_EVENT:BPF_TRACEPOINT,&program);
    if(error){bpf_object_put(&event->object);return error;}
    struct bpf_link *link=NULL;
    if(kernel_heap_allocate_zeroed(files->heap,1,sizeof(*link),(void **)&link)){
        bpf_object_put(&event->object);kernel_bpf_program_put(program);return -KERNEL_ENOMEM;
    }
    bpf_object_initialize(&link->object,files->heap,BPF_OBJECT_LINK);
    link->event=event;link->program=program;link->cookie=a->link.cookie;
    link->type=7;link->detached=1;
    error=attach(event,program,link);
    if(!error)error=bpf_object_publish(&link->object);
    if(!error)error=bpf_object_install(files,&link->object,2,1);
    bpf_object_put(&link->object);return error;
}
static int attach_raw(struct bpf_object *object)
{
    int error=bpf_object_publish(object);
    if(error)return error;
    struct bpf_link *link=(void *)object;
    unsigned id=link->trace_event;
    KERNEL_RAW_SCOPE(lock,&trace_lock);
    struct trace_slot *slot=&trace_slots[id];
    link->attached_at=slot->generation+1;
    link->trace_next=slot->raw;
    slot->raw=link;
    link->detached=0;
    publish_generation(slot,link->attached_at);
    __atomic_fetch_or(&raw_trace_mask,1U<<id,__ATOMIC_RELEASE);
    trace_activate(id);
    return 0;
}
int bpf_raw_tracepoint_open(struct kernel_files *files,struct kernel_mm *mm,
    const union bpf_attribute *a)
{
    struct kernel_bpf_program *program;
    int error=kernel_bpf_program_fd(files,(int32_t)a->raw.fd,BPF_RAW_TRACEPOINT,&program);
    if(error)return error;
    char name[128];
    size_t copied;
    enum kernel_uaccess_status status=kernel_copy_string_from_user(mm,name,a->raw.name,sizeof(name),&copied);
    if(status==KERNEL_UACCESS_STATUS_FAULT){error=-KERNEL_EFAULT;goto out;}
    unsigned id=0;
    if(!status && !strcmp(name,"sys_enter"))id=KERNEL_TRACE_SYS_ENTER;
    if(!status && !strcmp(name,"sys_exit"))id=KERNEL_TRACE_SYS_EXIT;
    if(!id){error=-KERNEL_ENOENT;goto out;}
    if(program->max_context_size>2*sizeof(uint64_t)){error=-KERNEL_EINVAL;goto out;}
    struct bpf_link *link;
    if(kernel_heap_allocate_zeroed(files->heap,1,sizeof(*link),(void **)&link)){
        error=-KERNEL_ENOMEM;goto out;
    }
    bpf_object_initialize(&link->object,files->heap,BPF_OBJECT_LINK);
    link->program=program;
    link->type=1; /* BPF_LINK_TYPE_RAW_TRACEPOINT */
    link->trace_event=id;
    link->cookie=a->raw.cookie;
    link->detached=1;
    error=bpf_object_install_prepared(files,&link->object,2,1,attach_raw);
    bpf_object_put(&link->object);
    return error;
out:
    kernel_bpf_program_put(program);
    return error;
}
int bpf_link_detach(struct bpf_link *link)
{
    struct kernel_bpf_program *program=NULL;
    struct bpf_perf *event=link->event;
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(link->detached)return 0;
        if(!event){
            struct bpf_link **cursor=&trace_slots[link->trace_event].raw;
            while(*cursor!=link)cursor=&(*cursor)->trace_next;
            *cursor=link->trace_next;
            link->detached=1;
            if(!trace_slots[link->trace_event].raw)
                __atomic_fetch_and(&raw_trace_mask,~(1U<<link->trace_event),__ATOMIC_RELEASE);
            trace_refresh(link->trace_event);
            return 0;
        }
        if(event->link!=link || event->program!=link->program)__builtin_trap();
        trace_program_remove(event);
        event->link=NULL;program=event->program;event->program=NULL;event->cookie=0;
        link->detached=1;
        if(event->file_closed)__atomic_store_n(&event->enabled,0,__ATOMIC_RELAXED);
        if(!event->cpu_clock)trace_refresh(event->event);
    }
    if(event->sample_period && !__atomic_load_n(&event->enabled,__ATOMIC_RELAXED))
        sampler_update(event,0);
    kernel_bpf_program_put(program);return 0;
}
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64)
static int perf_event_try_get(struct bpf_perf *event)
{
    uint32_t refs=__atomic_load_n(&event->object.references,__ATOMIC_RELAXED);
    while(refs){
        if(refs==UINT32_MAX)__builtin_trap();
        if(__atomic_compare_exchange_n(&event->object.references,&refs,refs+1,1,
            __ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
    }
    return 0;
}

/* Linux record misc extensions share bit 13, with meaning set by type. */
#define PERF_MISC_USER 2U
#define PERF_MISC_EXTENSION (1U<<13)

void kernel_perf_retire_task(const struct kernel_task *task)
{
    for(;;){
        struct bpf_perf *event;
        int borrowed;
        {
            KERNEL_RAW_SCOPE(guard,&trace_lock);
            for(event=tracked_tasks;event && event->target_task!=task;event=event->target_next){}
            if(!event)return;
            borrowed=perf_event_try_get(event);
            untrack_task_event_locked(event);
        }
        if(!borrowed)continue;
#if defined(BOAROS_ARCH_AARCH64)
        if (event->hardware) {
            {
                KERNEL_LOCK_SCOPE(guard);
                kernel_mutex_lock(&event->mapping_lock, &guard);
                hardware_control_locked(event, 0x2401);
                event->target_retired = 1;
            }
            bpf_object_put(&event->object);
            continue;
        }
#endif
        {
            KERNEL_RAW_SCOPE(guard,&event->clock_lock);
            __atomic_store_n(&event->target_retired,1,__ATOMIC_RELAXED);
            if(event->enabled && !event->dummy)
                event->count+=kernel_task_scheduled_ns(task)-event->clock_start;
            __atomic_store_n(&event->enabled,0,__ATOMIC_RELAXED);
        }
        metadata_update(event,0);
        sampler_update(event,0);
        bpf_object_put(&event->object);
    }
}
#endif

#if defined(__riscv) || defined(__loongarch__)
void kernel_perf_identity_capture_locked(struct kernel_perf_identity *id,
    const struct kernel_task *task)
{
    if(!task)return;
    *id=(struct kernel_perf_identity){task,task->identities[KERNEL_PID_TGID].identity,
        task->identities[KERNEL_PID_TID].identity};
    if(id->pid)kernel_pid_get(id->pid);
    if(id->tid)kernel_pid_get(id->tid);
}

void kernel_perf_identity_release(struct kernel_perf_identity *id)
{
    if(id->pid)kernel_task_identity_put(id->pid);
    if(id->tid)kernel_task_identity_put(id->tid);
}

struct perf_mapping_record {
    uint32_t pid,tid;
    uint64_t address,length,offset;
    uint32_t major,minor;
    uint64_t inode,generation;
    uint32_t prot,flags;
};
_Static_assert(sizeof(struct perf_mapping_record)==64,"PERF_RECORD_MMAP2 payload");

struct perf_metadata_record {
    struct kernel_perf_identity subject,parent;
    uint32_t interest,type;
    unsigned cpu;
    uint64_t time,generation;
    const char *name;
    int exec;
    struct perf_mapping_record mapping;
};

static void prepare_metadata(struct perf_metadata_record *record)
{
#if BOAROS_MAX_CPUS > 1
    record->cpu=kernel_cpu_current()->logical_id;
#endif
    record->time=kernel_time_raw_ns();
    KERNEL_RAW_SCOPE(guard,&trace_lock);
    record->generation=metadata_generation;
}

static void output_metadata(struct bpf_perf *event,struct perf_metadata_record *record,size_t length)
{
    const struct kernel_pid_registry *ns=event->metadata_namespace->registry;
    uint32_t pid=(uint32_t)kernel_pid_number_in(record->subject.pid,ns);
    uint32_t tid=(uint32_t)kernel_pid_number_in(record->subject.tid,ns);
    struct bpf_perf_record_id identity={pid,tid,record->cpu,record->time};
    if(record->type==BPF_PERF_RECORD_FORK || record->type==BPF_PERF_RECORD_EXIT){
        uint32_t ppid=(uint32_t)kernel_pid_number_in(record->parent.pid,ns);
        uint32_t ptid=(uint32_t)kernel_pid_number_in(record->parent.tid,ns);
        struct { uint32_t pid,ppid,tid,ptid; uint64_t time; } task={
            pid,ppid,tid,record->type==BPF_PERF_RECORD_FORK?ptid:ppid,record->time};
        if(record->type==BPF_PERF_RECORD_FORK){identity.pid=ppid;identity.tid=ptid;}
        (void)bpf_perf_metadata_output(event,record->type,0,&task,sizeof(task),NULL,0,&identity);
    }else if(record->type==BPF_PERF_RECORD_COMM){
        uint32_t comm[2]={pid,tid};
        uint16_t misc=record->exec && (event->sample_flags&BPF_PERF_ATTR_COMM_EXEC)?
            PERF_MISC_EXTENSION:0;
        (void)bpf_perf_metadata_output(event,record->type,misc,comm,sizeof(comm),
            record->name,length,&identity);
    }else{
        struct perf_mapping_record *mapping=&record->mapping;
        mapping->pid=pid;mapping->tid=tid;
        int mmap2=!!(event->sample_flags&BPF_PERF_ATTR_MMAP2);
        uint32_t type=mmap2?BPF_PERF_RECORD_MMAP2:BPF_PERF_RECORD_MMAP;
        uint16_t misc=PERF_MISC_USER;
        if(record->interest==KERNEL_PERF_MMAP_DATA)misc|=PERF_MISC_EXTENSION;
        (void)bpf_perf_metadata_output(event,type,misc,mapping,
            mmap2?sizeof(*mapping):offsetof(struct perf_mapping_record,major),
            record->name,length,&identity);
    }
}

static void deliver_metadata(struct perf_metadata_record *record)
{
    size_t length=record->name?strlen(record->name)+1U:0;
    uint64_t cursor=0;
    for(;;){
        struct bpf_perf *batch[8];
        unsigned count=0;
        {
            KERNEL_RAW_SCOPE(guard,&trace_lock);
            for(struct bpf_perf *event=metadata_first;event;event=event->metadata_next){
                uint64_t generation=event->metadata_generation;
                if(generation<=cursor)continue;
                if(generation>record->generation)break;
                cursor=generation;
                if(!(event->metadata_mask&record->interest) ||
                    (event->cpu>=0 && (unsigned)event->cpu!=record->cpu) ||
                    (event->target_task && event->target_task!=record->subject.task &&
                        (record->type!=BPF_PERF_RECORD_FORK || event->target_task!=record->parent.task)) ||
                    !__atomic_load_n(&event->ring,__ATOMIC_ACQUIRE) || !perf_event_try_get(event))continue;
                batch[count++]=event;
                if(count==sizeof(batch)/sizeof(batch[0]))break;
            }
        }
        for(unsigned i=0;i<count;i++){
            output_metadata(batch[i],record,length);
            bpf_object_put(&batch[i]->object);
        }
        if(count<sizeof(batch)/sizeof(batch[0]))return;
    }
}

void kernel_perf_task_event(int fork,const struct kernel_task *task,const struct kernel_task *parent)
{
    struct perf_metadata_record record={.interest=KERNEL_PERF_TASK,
        .type=fork?BPF_PERF_RECORD_FORK:BPF_PERF_RECORD_EXIT};
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        kernel_perf_identity_capture_locked(&record.subject,task);
        kernel_perf_identity_capture_locked(&record.parent,fork?parent:task->parent);
    }
    prepare_metadata(&record);
    deliver_metadata(&record);
    kernel_perf_identity_release(&record.subject);
    kernel_perf_identity_release(&record.parent);
}

void kernel_perf_comm_event(const struct kernel_perf_identity *id,const char name[16],int exec)
{
    struct perf_metadata_record record={.subject=*id,.interest=KERNEL_PERF_COMM,
        .type=BPF_PERF_RECORD_COMM,.name=name,.exec=exec};
    prepare_metadata(&record);
    deliver_metadata(&record);
}

static void record_mapping(struct kernel_task *task,struct kernel_mm_proc_map *row)
{
    uint32_t interest=(row->permissions&KERNEL_MM_EXECUTE)?KERNEL_PERF_MMAP_EXEC:KERNEL_PERF_MMAP_DATA;
    if(!kernel_bpf_events_active(interest))return;
    struct perf_metadata_record record={.interest=interest,.type=BPF_PERF_RECORD_MMAP,
        .mapping={.address=row->start,.length=row->end-row->start,.offset=row->offset,
            .prot=row->permissions&(KERNEL_MM_READ|KERNEL_MM_WRITE|KERNEL_MM_EXECUTE),
            .flags=(row->shared?1U:2U)|((row->flags&KERNEL_VMA_LOCKED)?0x2000U:0)}};
    if(row->kind==KERNEL_VMA_KIND_HUGETLB_SHARED || row->kind==KERNEL_VMA_KIND_HUGETLB_PRIVATE)
        record.mapping.flags|=0x40000U;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        kernel_perf_identity_capture_locked(&record.subject,task);
    }
    prepare_metadata(&record);
    struct kernel_heap *heap=task->files.heap;
    char *path_name=NULL;
    if(row->file){
        struct kernel_vfs_stat stat={0};
        struct kernel_vfs_path *path=kernel_open_file_path(row->file);
        if(path){
            const struct kernel_vfs_file *file=kernel_open_file_vfs_borrow(row->file);
            if(file && !kernel_vfs_fstat(file,&stat)){
                struct kernel_vfs_handle handle={0};
                kernel_vfs_encode_handle(path,&handle);
                record.mapping.generation=handle.generation;
            }
            const struct kernel_fs_context *fs=NULL;
            record.name="//enomem";
            if(!kernel_task_fs_context_borrow(task,&fs) &&
                !kernel_heap_allocate(heap,KERNEL_FS_PATH_MAX,(void **)&path_name)){
                KERNEL_FS_PATHS(paths,fs);
                record.name=kernel_vfs_path_link_string(path,paths.root,path_name,KERNEL_FS_PATH_MAX)?
                    "//toolong":path_name;
            }
        }else{
            (void)kernel_open_file_pseudo_stat(row->file,&stat);
            switch(kernel_open_file_kind(row->file)){
            case KERNEL_OPEN_FILE_KIND_BPF:record.name=kernel_bpf_fd_name(row->file);break;
            case KERNEL_OPEN_FILE_KIND_SECRETMEM:record.name="/secretmem (deleted)";break;
            case KERNEL_OPEN_FILE_KIND_IO_URING:record.name="anon_inode:[io_uring]";break;
            default:break;
            }
        }
        record.mapping.major=(uint32_t)(((stat.dev>>8)&0xfff)|((stat.dev>>32)&0xfffff000));
        record.mapping.minor=(uint32_t)((stat.dev&0xff)|((stat.dev>>12)&0xffffff00));
        record.mapping.inode=stat.ino;
    }
    if(!record.name){
        switch(row->role){
        case KERNEL_VMA_ROLE_VDSO:record.name="[vdso]";break;
        case KERNEL_VMA_ROLE_VVAR:record.name="[vvar]";break;
        case KERNEL_VMA_ROLE_STACK:record.name="[stack]";break;
        case KERNEL_VMA_ROLE_HEAP:record.name="[heap]";break;
        default:record.name="//anon";break;
        }
    }
    deliver_metadata(&record);
    if(path_name)kernel_heap_release(heap,path_name);
    kernel_perf_identity_release(&record.subject);
}

void kernel_perf_mmap_event(struct kernel_task *task,uint64_t address,uint64_t length,
    uint64_t offset,unsigned permissions,unsigned mapping_flags,struct kernel_open_file_description *file)
{
    struct kernel_mm_proc_map map={.start=address,.end=address+length,.offset=offset,
        .permissions=permissions,.shared=(mapping_flags&3U)==1U,.file=file};
    if(mapping_flags&0x2000U)map.flags|=KERNEL_VMA_LOCKED;
    if(mapping_flags&0x40000U)map.kind=KERNEL_VMA_KIND_HUGETLB_PRIVATE;
    record_mapping(task,&map);
}

void kernel_perf_exec_maps(struct kernel_task *task,const struct kernel_mm *mm)
{
    struct kernel_mm_proc_map *rows=NULL;
    uint32_t count;
    struct kernel_heap *heap=task->files.heap;
    if(kernel_mm_proc_maps_snapshot(mm,heap,&rows,&count))return;
    for(uint32_t i=0;i<count;i++){
        record_mapping(task,&rows[i]);
        if(rows[i].file)(void)kernel_open_file_release(&rows[i].file);
    }
    if(rows)kernel_heap_release(heap,rows);
}
#endif

static inline __attribute__((always_inline)) void
trace_count_locked(const struct trace_slot *slot,const struct kernel_task *task,
    uint64_t generation,unsigned cpu)
{
    for(struct bpf_perf *event=slot->first;event && event->registered_at<=generation;
        event=event->next)
        if(event->enabled && (!event->target_task || event->target_task==task) &&
            (event->cpu<0 || (unsigned)event->cpu==cpu) &&
            __atomic_load_n(&event->object.references,__ATOMIC_RELAXED))
            event->count++;
}

/* One acquisition fixes the complete program order. Each entry keeps its
 * program and cookie across detach. The caller pins this CPU until release. */
static unsigned trace_snapshot(struct trace_slot *slot,struct trace_execution *execution,
    const struct kernel_task *task,uint64_t generation,unsigned cpu,int recursive)
{
    KERNEL_RAW_SCOPE(lock,&trace_lock);
    struct bpf_perf *event=slot->programs;
    unsigned count=0;
    if(recursive || __atomic_load_n(&execution->running,__ATOMIC_RELAXED)){
        for(;event && event->registered_at<=generation;event=event->trace_program_next)
            if(event->attached_at<=generation)
                __atomic_fetch_add(&event->program->recursion_misses,1,__ATOMIC_RELAXED);
        return 0;
    }
    for(;event && event->registered_at<=generation;event=event->trace_program_next){
        if(event->attached_at>generation ||
            !__atomic_load_n(&event->object.references,__ATOMIC_RELAXED))continue;
        kernel_bpf_program_get(event->program);
        execution->programs[count++]=(struct trace_invocation){event->program,event->cookie};
    }
    if(count)__atomic_store_n(&execution->running,1,__ATOMIC_RELAXED);
    else trace_count_locked(slot,task,generation,cpu);
    return count;
}

struct trace_syscall_data {
    uint64_t number;
    const uint64_t *arguments;
    int64_t result;
};

static void trace_run(struct kernel_task *task,uint32_t type,void *context,uint32_t size,
    uint64_t generation,int recursive,const struct trace_syscall_data *syscall)
{
    kernel_preempt_disable();
#if BOAROS_MAX_CPUS > 1
    unsigned cpu=kernel_cpu_current()->logical_id;
#else
    unsigned cpu=0;
#endif
    struct trace_slot *slot=&trace_slots[type];
    struct trace_execution *execution=&trace_executions[cpu];
    unsigned count=trace_snapshot(slot,execution,task,generation,cpu,recursive);
    if(!count){
        kernel_preempt_enable();
        return;
    }

    union {
        struct kernel_trace_sys_enter enter;
        struct kernel_trace_sys_exit exit;
    } payload;
    if(syscall){
        kernel_pid_t tid;
        if(kernel_task_tid(task,&tid))__builtin_trap();
        if(type==KERNEL_TRACE_SYS_ENTER){
            payload.enter=(struct kernel_trace_sys_enter){
                .common={.type=type,.pid=tid},.id=(long)syscall->number};
            memcpy(payload.enter.args,syscall->arguments,sizeof(payload.enter.args));
            context=&payload.enter;
            size=sizeof(payload.enter);
        }else{
            payload.exit=(struct kernel_trace_sys_exit){
                .common={.type=type,.pid=tid},.id=(long)syscall->number,.ret=syscall->result};
            context=&payload.exit;
            size=sizeof(payload.exit);
        }
    }

    uint32_t accepted=1;
    for(unsigned i=0;i<count;i++){
        const struct trace_invocation *entry=&execution->programs[i];
        accepted&=(uint32_t)bpf_runtime_run(entry->program,task,context,size,NULL,entry->cookie);
        kernel_bpf_program_put(entry->program);
    }
    /* Counting is a live commit after filtering. Disable, reset and close
     * serialize here without changing the program snapshot already in use. */
    if(accepted){
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        trace_count_locked(slot,task,generation,cpu);
    }
    __atomic_store_n(&execution->running,0,__ATOMIC_RELAXED);
    kernel_preempt_enable();
}

#define TRACE_RUN_BATCH 8U /* Raw links have a separate registration path. */

#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
int kernel_bpf_trace_active(void)
{
    return __atomic_load_n(&kernel_bpf_trace_mask,__ATOMIC_ACQUIRE)&
        ((1U<<KERNEL_TRACE_SYS_ENTER)|(1U<<KERNEL_TRACE_SYS_EXIT));
}
#endif

#if defined(__riscv) || defined(__loongarch__)
/* Native register layouts from the fixed Linux architecture ptrace.h headers. */
static void raw_syscall(struct kernel_task *task,unsigned id,uint64_t value,uint64_t original,
    unsigned pc_advance,uint64_t generation)
{
    struct trace_slot *slot=&trace_slots[id];
    uint64_t previous=0;
    const struct arch_trap_frame *frame=(const void *)(task->stack_high-sizeof(*frame));
#if defined(BOAROS_ARCH_LOONGARCH)
    struct {
        uint64_t regs[32],orig_a0,era,badvaddr,crmd,prmd,euen,ecfg,estat;
    } regs;
    memcpy(regs.regs,frame->regs,sizeof(regs.regs));
    regs.orig_a0=original;regs.era=frame->era+pc_advance;regs.badvaddr=frame->badv;
    regs.prmd=frame->prmd;regs.estat=frame->estat;
    __asm__ volatile("csrrd %0, 0" : "=r"(regs.crmd));
    __asm__ volatile("csrrd %0, 2" : "=r"(regs.euen));
    __asm__ volatile("csrrd %0, 4" : "=r"(regs.ecfg));
    regs.regs[4]=id==KERNEL_TRACE_SYS_EXIT?value:(uint64_t)-KERNEL_ENOSYS;
#else
    struct {
        uint64_t epc,gprs[31],status,badaddr,cause,orig_a0;
    } regs={.epc=frame->sepc+pc_advance,.status=frame->sstatus,.badaddr=frame->stval,
        .cause=frame->scause,.orig_a0=original};
    memcpy(regs.gprs,frame,sizeof(regs.gprs));
    regs.gprs[9]=id==KERNEL_TRACE_SYS_EXIT?value:(uint64_t)-KERNEL_ENOSYS;
#endif
    uint64_t args[]={ (uintptr_t)&regs,value };
    struct trace_invocation batch[TRACE_RUN_BATCH];
    for(;;){
        unsigned count=0;
        {
            KERNEL_RAW_SCOPE(lock,&trace_lock);
            for(struct bpf_link *link=slot->raw;link;link=link->trace_next){
                if(link->attached_at>generation || (previous && link->attached_at>=previous) ||
                    !__atomic_load_n(&link->object.references,__ATOMIC_RELAXED))continue;
                kernel_bpf_program_get(link->program);
                previous=link->attached_at;
                batch[count++]=(struct trace_invocation){.program=link->program,.cookie=link->cookie};
                if(count==TRACE_RUN_BATCH)break;
            }
        }
        for(unsigned i=0;i<count;i++){
            bpf_runtime_run_raw(batch[i].program,task,args,sizeof(regs),batch[i].cookie);
            kernel_bpf_program_put(batch[i].program);
        }
        if(count<TRACE_RUN_BATCH)break;
    }
}
#endif

#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
void kernel_bpf_trace_enter_slow(struct kernel_task *task,uint64_t nr,const uint64_t args[6])
#else
void kernel_bpf_trace_enter(struct kernel_task *task,uint64_t nr,const uint64_t args[6])
#endif
{
    struct trace_slot *slot=&trace_slots[KERNEL_TRACE_SYS_ENTER];
    if(!(__atomic_load_n(&kernel_bpf_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_ENTER)))return;
    uint64_t generation=__atomic_load_n(&slot->generation,__ATOMIC_ACQUIRE);
#if defined(__riscv) || defined(__loongarch__)
    if(__atomic_load_n(&raw_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_ENTER))
        raw_syscall(task,KERNEL_TRACE_SYS_ENTER,nr,args[0],4,generation);
#endif
    if(!__atomic_load_n(&slot->first,__ATOMIC_ACQUIRE))return;
    const struct trace_syscall_data syscall={.number=nr,.arguments=args};
    trace_run(task,KERNEL_TRACE_SYS_ENTER,NULL,0,generation,0,&syscall);
}
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
void kernel_bpf_trace_exit_slow(struct kernel_task *task,uint64_t nr,int64_t result,
    uint64_t original,unsigned pc_advance)
#elif defined(__aarch64__)
void kernel_bpf_trace_exit_slow(struct kernel_task *task,uint64_t nr,int64_t result,uint64_t original)
#else
void kernel_bpf_trace_exit(struct kernel_task *task,uint64_t nr,int64_t result,uint64_t original)
#endif
{
    struct trace_slot *slot=&trace_slots[KERNEL_TRACE_SYS_EXIT];
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
    struct kernel_cpu *cpu=kernel_cpu_current();
    if(cpu->bpf_trace_pending)kernel_bpf_trace_drain(cpu);
#endif
    if(!(__atomic_load_n(&kernel_bpf_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_EXIT)))return;
    uint64_t generation=__atomic_load_n(&slot->generation,__ATOMIC_ACQUIRE);
#if defined(__riscv) || defined(__loongarch__)
    if(__atomic_load_n(&raw_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_EXIT))
        raw_syscall(task,KERNEL_TRACE_SYS_EXIT,(uint64_t)result,original,pc_advance,generation);
#else
    (void)original;
#if defined(BOAROS_AARCH64_ROOT)
    (void)pc_advance;
#endif
#endif
    if(!__atomic_load_n(&slot->first,__ATOMIC_ACQUIRE))return;
    const struct trace_syscall_data syscall={.number=nr,.result=result};
    trace_run(task,KERNEL_TRACE_SYS_EXIT,NULL,0,generation,0,&syscall);
}

#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_AARCH64_ROOT)
union trace_payload {
    struct kernel_trace_entry entry;
    struct kernel_trace_sched_wakeup wakeup;
    struct kernel_trace_sched_switch change;
    struct kernel_trace_block_issue issue;
    struct kernel_trace_block_complete complete;
};
struct trace_record {
    struct kernel_task *actor;
    uint64_t generation;
    unsigned recursive;
    union trace_payload payload;
};
#define TRACE_PENDING_CAPACITY 64U
static struct trace_pending {
    struct kernel_raw_lock lock;
    unsigned head,count;
    uint64_t dropped;
    struct trace_record *records;
} pending_records[BOAROS_MAX_CPUS]={
    [0 ... BOAROS_MAX_CPUS-1]={
        .lock={.rank=KERNEL_RAW_RANK_WAIT_QUEUE+1,.initialized=KERNEL_RAW_INITIALIZED}
    }
};
static struct trace_record *pending_storage;
static struct kernel_heap *pending_heap;
static unsigned pending_users;

static int trace_pending_get(struct kernel_heap *heap)
{
    struct trace_record *candidate=NULL;
    unsigned cpus=kernel_cpu_get_boot_count();
    KERNEL_RAW_SCOPE(control,&trace_lock);
    if(!pending_storage){
        kernel_raw_lock_release(&control);
        if(kernel_heap_allocate(heap,cpus*TRACE_PENDING_CAPACITY*sizeof(*candidate),(void **)&candidate))
            return -KERNEL_ENOMEM;
        kernel_raw_lock_acquire(&trace_lock,&control);
    }
    if(!pending_storage){
        pending_storage=candidate;
        pending_heap=heap;
        candidate=NULL;
        for(unsigned i=0;i<cpus;i++){
            struct trace_pending *pending=&pending_records[i];
            KERNEL_RAW_SCOPE(queue,&pending->lock);
            pending->records=pending_storage+i*TRACE_PENDING_CAPACITY;
        }
    }
    if(pending_heap!=heap)__builtin_trap();
    if(++pending_users==0)__builtin_trap();
    kernel_raw_lock_release(&control);
    if(candidate)kernel_heap_release(heap,candidate);
    return 0;
}

static void trace_pending_put(struct kernel_heap *heap)
{
    KERNEL_RAW_SCOPE(control,&trace_lock);
    if(!pending_users || pending_heap!=heap)__builtin_trap();
    if(--pending_users)return;
    for(unsigned i=0;i<kernel_cpu_get_boot_count();i++){
        struct trace_pending *pending=&pending_records[i];
        KERNEL_RAW_SCOPE(queue,&pending->lock);
        pending->records=NULL;
        pending->head=pending->count=0;
    }
    struct trace_record *storage=pending_storage;
    pending_storage=NULL;
    pending_heap=NULL;
    kernel_raw_lock_release(&control);
    kernel_heap_release(heap,storage);
}

static unsigned trace_cpu(const struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return cpu->logical_id;
#else
    (void)cpu;return 0;
#endif
}
uint64_t kernel_bpf_trace_dropped(void)
{
    uint64_t result=0;
    for(unsigned cpu=0;cpu<kernel_cpu_get_boot_count();cpu++)
        result+=__atomic_load_n(&pending_records[cpu].dropped,__ATOMIC_RELAXED);
    return result;
}
void kernel_bpf_trace_capture(unsigned id,void *record)
{
    uintptr_t irq=arch_interrupt_save();
    struct kernel_cpu *cpu=kernel_cpu_current();
    unsigned index=trace_cpu(cpu);
    struct trace_pending *pending=&pending_records[index];
    uint64_t generation=__atomic_load_n(&trace_slots[id].generation,__ATOMIC_ACQUIRE);
    struct kernel_task *actor=arch_current_thread_get();
    struct kernel_trace_entry *entry=record;
    kernel_pid_t tid=0;
    if(actor && !actor->idle)(void)kernel_task_tid(actor,&tid);
    *entry=(struct kernel_trace_entry){.type=(uint16_t)id,.pid=tid};

    /* The running stack owns actor until the next handoff. The outer
     * exclusion ends and drains these records before another stack can run. */
    {
        KERNEL_RAW_SCOPE(queue,&pending->lock);
        if(pending->records && pending->count==TRACE_PENDING_CAPACITY){
            __atomic_fetch_add(&pending->dropped,1,__ATOMIC_RELAXED);
        }else if(pending->records){
            unsigned tail=(pending->head+pending->count)%TRACE_PENDING_CAPACITY;
            struct trace_record *item=&pending->records[tail];
            item->actor=actor;item->generation=generation;
            item->recursive=__atomic_load_n(&trace_executions[index].running,__ATOMIC_RELAXED);
            memcpy(&item->payload,record,kernel_trace_size(id));
            pending->count++;
            cpu->bpf_trace_pending=1;
        }
    }
    if(!cpu->preempt_depth)kernel_bpf_trace_drain(cpu);
    arch_interrupt_restore(irq);
}
void kernel_bpf_trace_drain(struct kernel_cpu *cpu)
{
    if(!cpu->bpf_trace_pending || cpu->preempt_depth)return;
    struct trace_pending *pending=&pending_records[trace_cpu(cpu)];
    kernel_preempt_disable();
    for(;;){
        struct trace_record item;
        {
            KERNEL_RAW_SCOPE(queue,&pending->lock);
            if(!pending->count){cpu->bpf_trace_pending=0;break;}
            item=pending->records[pending->head];
            pending->head=(pending->head+1)%TRACE_PENDING_CAPACITY;
            pending->count--;
        }
        unsigned id=item.payload.entry.type;
        trace_run(item.actor,id,&item.payload,(uint32_t)kernel_trace_size(id),
            item.generation,item.recursive,NULL);
    }
    kernel_preempt_enable();
}

static int task_priority(const struct kernel_task *task)
{
    uint64_t effective=__atomic_load_n(&task->scheduling.execution_priority,__ATOMIC_RELAXED);
    int priority=(int32_t)effective;
    return priority?99-priority:120+(int32_t)(effective>>32);
}
static int32_t trace_tid(const struct kernel_task *task)
{
    kernel_pid_t tid=0;
    if(!task->idle)(void)kernel_task_tid(task,&tid);
    return tid;
}
void kernel_bpf_sched_wakeup(const struct kernel_task *task,unsigned target_cpu)
{
    struct kernel_trace_sched_wakeup event={.pid=trace_tid(task),
        .prio=task_priority(task),.target_cpu=(int32_t)target_cpu,
        .event_ns=kernel_time_monotonic_ns()};
    memcpy(event.comm,task->comm,sizeof(event.comm));
    kernel_bpf_trace_capture(KERNEL_TRACE_SCHED_WAKEUP,&event);
}
void kernel_bpf_sched_switch(const struct kernel_task *previous,const struct kernel_task *next)
{
    int64_t state=0;
    switch(__atomic_load_n(&previous->state,__ATOMIC_RELAXED)){
    case KERNEL_THREAD_STATE_BLOCKED:
        state=kernel_wait_record_interruptible(&previous->wait)?1:2;
        break;
    case KERNEL_THREAD_STATE_STOPPED:state=4;break;
    case KERNEL_THREAD_STATE_EXITED:case KERNEL_THREAD_STATE_GROUP_DEAD:state=16;break;
    case KERNEL_THREAD_STATE_ZOMBIE:state=32;break;
    default:break;
    }
    struct kernel_trace_sched_switch event={.prev_pid=trace_tid(previous),
        .prev_prio=task_priority(previous),.prev_state=state,.next_pid=trace_tid(next),
        .next_prio=task_priority(next),.event_ns=kernel_time_monotonic_ns()};
    memcpy(event.prev_comm,previous->comm,sizeof(event.prev_comm));
    memcpy(event.next_comm,next->comm,sizeof(event.next_comm));
    kernel_bpf_trace_capture(KERNEL_TRACE_SCHED_SWITCH,&event);
}
#endif

#if defined(__riscv) || defined(__loongarch__)
static int sampler_matches(const struct bpf_perf *event,const struct kernel_task *task,unsigned cpu)
{
    return (event->cpu<0 || (unsigned)event->cpu==cpu) &&
        (!event->target_task || event->target_task==task);
}
static unsigned sample_cpu_number(const struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return cpu->logical_id;
#else
    (void)cpu;
    return 0;
#endif
}

uint64_t kernel_bpf_perf_next_event(void)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_task *task=cpu->current;
    uint64_t scheduled=task && !task->idle && __atomic_load_n(&sampler_tasks,__ATOMIC_RELAXED)?
        kernel_task_scheduled_ns(task):0;
    uint64_t raw=kernel_time_raw_ns(),delay=UINT64_MAX;
    {
        KERNEL_RAW_SCOPE(guard,&trace_lock);
        for(struct bpf_perf *event=samplers;event;event=event->sample_next){
            if(!sampler_matches(event,task,sample_cpu_number(cpu)))continue;
            uint64_t now=event->target_task?scheduled:raw;
            uint64_t until=event->sample_due>now?event->sample_due-now:1;
            if(until<delay)delay=until;
        }
    }
    if(delay==UINT64_MAX)return 0;
    uint64_t deadline;
    enum kernel_time_status status=kernel_time_deadline_from_raw(raw+delay,&deadline);
    if(status==KERNEL_TIME_STATUS_DEADLINE_PASSED)return arch_time_read()+1U;
    return status==KERNEL_TIME_STATUS_OK?deadline:0;
}


void kernel_bpf_perf_sample(const void *frame,int user)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_task *task=cpu->current;
    uint64_t scheduled=task && !task->idle && __atomic_load_n(&sampler_tasks,__ATOMIC_RELAXED)?
        kernel_task_scheduled_ns(task):0;
    uint64_t raw=kernel_time_raw_ns();
    uint32_t last=0;
    for(;;){
        struct bpf_perf *ready=NULL;
        struct kernel_bpf_program *program=NULL;
        uint64_t cookie=0;
        int skipped=0;
        {
            KERNEL_RAW_SCOPE(guard,&trace_lock);
            for(struct bpf_perf *event=samplers;event;event=event->sample_next){
                if(event->object.id<=last || (ready && event->object.id>=ready->object.id) ||
                    !sampler_matches(event,task,sample_cpu_number(cpu)))continue;
                uint64_t now=event->target_task?scheduled:raw;
                if(event->sample_due<=now)ready=event;
            }
            if(!ready)break;
            last=ready->object.id;
            uint64_t now=ready->target_task?scheduled:raw;
            uint64_t elapsed=(now-ready->sample_due)%ready->sample_period;
            ready->sample_due=now+ready->sample_period-elapsed;
            if((ready->sample_flags&(user?PERF_ATTR_EXCLUDE_USER:PERF_ATTR_EXCLUDE_KERNEL)) ||
                !perf_event_try_get(ready))skipped=1;
            else if(ready->program){
                program=ready->program;
                cookie=ready->cookie;
                kernel_bpf_program_get(program);
            }
        }
        if(skipped)continue;
        bpf_runtime_perf_sample(ready,program,task,frame,user,raw,cookie);
        kernel_bpf_program_put(program);
        bpf_object_put(&ready->object);
    }
}
#endif
