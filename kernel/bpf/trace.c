#include "private.h"
#include <kernel/accounting.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/task.h>
#include <kernel/trace_events.h>
#include <kernel/uaccess.h>
#include <kernel/time.h>
#if defined(__riscv) || defined(__loongarch__)
#include <kernel/task_state.h>
#include <arch/task.h>
#endif
#include <string.h>

/* The list borrows events. A final put unlinks before freeing, while readers
 * acquire only nonzero references under the same lock. Programs and events
 * stay owned across a run; no raw lock spans verification, the VM or uaccess. */
static struct kernel_raw_lock trace_lock={
    .rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED
};
struct trace_slot {
    struct bpf_perf *first,*last;
    struct bpf_link *raw;
    uint64_t generation;
};
static struct trace_slot trace_slots[KERNEL_TRACE_COUNT];
uint32_t kernel_bpf_trace_mask;
static uint32_t raw_trace_mask;
static unsigned trace_running[BOAROS_MAX_CPUS];

static void publish_generation(struct trace_slot *slot,uint64_t generation)
{ __atomic_store_n(&slot->generation,generation,__ATOMIC_RELEASE); }
static void trace_activate(unsigned id)
{ __atomic_fetch_or(&kernel_bpf_trace_mask,1U<<id,__ATOMIC_RELEASE); }
static void trace_deactivate_if_empty(unsigned id)
{
    struct trace_slot *slot=&trace_slots[id];
    if(!slot->first && !slot->raw)
        __atomic_fetch_and(&kernel_bpf_trace_mask,~(1U<<id),__ATOMIC_RELEASE);
}
enum { PERF_TYPE_SOFTWARE=1, PERF_TYPE_TRACEPOINT=2 };
enum { PERF_COUNT_SW_CPU_CLOCK=0, PERF_FORMAT_ID=4, PERF_FLAG_FD_CLOEXEC=8 };
enum {
    PERF_ATTR_DISABLED=1, PERF_ATTR_EXCLUDE_USER=1U<<4,
    PERF_ATTR_EXCLUDE_KERNEL=1U<<5, PERF_ATTR_EXCLUDE_HV=1U<<6,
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
    int perfmon=kernel_credentials_capable(credentials,KERNEL_CAP_PERFMON) ||
        kernel_credentials_capable(credentials,KERNEL_CAP_SYS_ADMIN);
    if(!perfmon && (!software || !(a.flags&PERF_ATTR_EXCLUDE_KERNEL)))return -KERNEL_EACCES;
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
        if(a.config!=PERF_COUNT_SW_CPU_CLOCK){error=-KERNEL_ENOENT;goto target_error;}
        if(cpu!=-1){error=-KERNEL_EOPNOTSUPP;goto target_error;}
    } else if(a.type!=PERF_TYPE_TRACEPOINT ||
        (a.config>=KERNEL_TRACE_COUNT || !kernel_trace_size((unsigned)a.config))){
        error=-KERNEL_ENOENT;goto target_error;
    }
    /* RAW/period=1/wakeup=1 is the standard libbpf tracepoint attach
     * configuration. BPF output goes to its map ring; no perf sample mmap is
     * advertised. Other PMU, inherited, sample and clock options are absent. */
    uint64_t allowed_flags=PERF_ATTR_DISABLED;
    if(software)allowed_flags|=PERF_ATTR_EXCLUDE_USER|PERF_ATTR_EXCLUDE_KERNEL|PERF_ATTR_EXCLUDE_HV;
    if((a.flags&~allowed_flags) || a.period>(software?0U:1U) ||
        (a.sample_type&~(software?UINT64_C(0):UINT64_C(1)<<10)) ||
        (a.read_format&~(uint64_t)PERF_FORMAT_ID) || a.wakeup>(software?0U:1U) || a.bp_type ||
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
    if(software) {
        kernel_raw_lock_init(&event->clock_lock,KERNEL_RAW_RANK_OBJECT);
        if(event->enabled)event->clock_start=kernel_task_scheduled_ns(target);
    }
    error=bpf_object_publish(&event->object);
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
        trace_activate(event->event);
    }
    if(!error)error=bpf_object_install(files,&event->object,2,(flags&PERF_FLAG_FD_CLOEXEC)?1:0);
    bpf_object_put(&event->object);return error;
target_error:
    if(target)kernel_task_lookup_put(target);
    return error;
}
void bpf_perf_destroy(struct bpf_perf *event)
{
    if(event->cpu_clock) {
        kernel_task_lookup_put(event->target_task);
        return;
    }
    struct kernel_bpf_program *program;
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(event->link)__builtin_trap();
        if(event->registered){
            struct trace_slot *slot=&trace_slots[event->event];
            if(event->previous)event->previous->next=event->next;
            else __atomic_store_n(&slot->first,event->next,__ATOMIC_RELEASE);
            if(event->next)event->next->previous=event->previous;else slot->last=event->previous;
            event->registered=0;
            trace_deactivate_if_empty(event->event);
        }
        program=event->program;event->program=NULL;event->enabled=0;
    }
    kernel_bpf_program_put(program);
    if(event->target_task)kernel_task_lookup_put(event->target_task);
}
void bpf_perf_close_file(struct bpf_perf *event)
{
    if(event->cpu_clock)return;
    struct kernel_bpf_program *program=NULL;
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        event->file_closed=1;
        if(!event->link){
            event->enabled=0;program=event->program;event->program=NULL;
        }
    }
    kernel_bpf_program_put(program);
}
static int attach(struct bpf_perf *event,struct kernel_bpf_program *program,struct bpf_link *link)
{
    if(event->cpu_clock)return -KERNEL_EINVAL;
    int error=bpf_program_trace_context(program,event->event);
    if(error)return error;
    KERNEL_RAW_SCOPE(lock,&trace_lock);
    if(event->file_closed)return -KERNEL_ENODEV;
    if(event->program)return -KERNEL_EEXIST;
    unsigned count=0;
    struct trace_slot *slot=&trace_slots[event->event];
    for(struct bpf_perf *p=slot->first;p;p=p->next)
        if(p->program)count++;
    if(count>=64)return -KERNEL_E2BIG; /* Linux BPF_TRACE_MAX_PROGS */
    kernel_bpf_program_get(program);event->program=program;event->link=link;
    event->cookie=link?link->cookie:0;
    event->attached_at=slot->generation+1;
    publish_generation(slot,event->attached_at);
    if(link)link->detached=0;
    return 0;
}

static void cpu_clock_control(struct bpf_perf *event,uint64_t command)
{
    KERNEL_RAW_SCOPE(lock,&event->clock_lock);
    if(command==0x2400 && !event->enabled) {
        event->clock_start=kernel_task_scheduled_ns(event->target_task);
        event->enabled=1;
    } else if(command==0x2401 && event->enabled) {
        event->count+=kernel_task_scheduled_ns(event->target_task)-event->clock_start;
        event->enabled=0;
    } else if(command==0x2403) {
        if(event->enabled)event->clock_start=kernel_task_scheduled_ns(event->target_task);
        event->count=0;
    }
}

int bpf_perf_ioctl(struct bpf_perf *event,struct kernel_task *task,struct kernel_files *files,
    uint64_t command,uint64_t argument)
{
    if(command==UINT64_C(0x40042408)){
        if(event->cpu_clock)return -KERNEL_EINVAL;
        struct kernel_bpf_program *program;
        int error=kernel_bpf_program_fd(files,(int32_t)argument,BPF_TRACEPOINT,&program);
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
        if(event->cpu_clock) {
            cpu_clock_control(event,command);
            return 0;
        }
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(command==0x2403)event->count=0;else event->enabled=command==0x2400;
        return 0;
    }
    return -KERNEL_ENOTTY;
}
int bpf_perf_read(struct bpf_perf *event,void *buffer,size_t capacity,size_t *length)
{
    uint64_t values[2];size_t size=event->read_format&PERF_FORMAT_ID?16:8;
    if(capacity<size)return -KERNEL_ENOSPC;
    {
        KERNEL_RAW_SCOPE(lock,event->cpu_clock?&event->clock_lock:&trace_lock);
        values[0]=event->count;values[1]=event->object.id;
        if(event->cpu_clock && event->enabled)
            values[0]+=kernel_task_scheduled_ns(event->target_task)-event->clock_start;
    }
    memcpy(buffer,values,size);*length=size;return 0;
}
int64_t bpf_link_create(struct kernel_files *files,union bpf_attribute *a)
{
    if(a->link.attach_type!=41 || a->link.flags)return -KERNEL_EINVAL;
    for(size_t i=BPF_END(union bpf_attribute,link.cookie);i<sizeof(*a);i++)
        if(((const unsigned char *)a)[i])return -KERNEL_EINVAL;
    int error;struct kernel_bpf_program *program;
    error=kernel_bpf_program_fd(files,(int32_t)a->link.program_fd,BPF_TRACEPOINT,&program);
    if(error)return error;
    struct bpf_perf *event=(void *)bpf_object_fd(files,(int32_t)a->link.target_fd,BPF_OBJECT_PERF,&error);
    if(!event){kernel_bpf_program_put(program);return error;}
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
    {
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        if(link->detached)return 0;
        struct bpf_perf *event=link->event;
        if(!event){
            struct bpf_link **cursor=&trace_slots[link->trace_event].raw;
            while(*cursor!=link)cursor=&(*cursor)->trace_next;
            *cursor=link->trace_next;
            link->detached=1;
            if(!trace_slots[link->trace_event].raw)
                __atomic_fetch_and(&raw_trace_mask,~(1U<<link->trace_event),__ATOMIC_RELEASE);
            trace_deactivate_if_empty(link->trace_event);
            return 0;
        }
        if(event->link!=link || event->program!=link->program)__builtin_trap();
        event->link=NULL;program=event->program;event->program=NULL;event->cookie=0;
        link->detached=1;
        if(event->file_closed)event->enabled=0;
    }
    kernel_bpf_program_put(program);return 0;
}
static int event_get(struct bpf_perf *event)
{
    uint32_t old=__atomic_load_n(&event->object.references,__ATOMIC_RELAXED);
    while(old){
        if(old==UINT32_MAX)__builtin_trap();
        if(__atomic_compare_exchange_n(&event->object.references,&old,old+1,1,
            __ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return 1;
    }
    return 0;
}
static void trace_run(struct kernel_task *task,uint32_t type,void *context,uint32_t size,
    uint64_t generation,int recursive)
{
    kernel_preempt_disable();
#if BOAROS_MAX_CPUS > 1
    unsigned cpu=kernel_cpu_current()->logical_id;
#else
    unsigned cpu=0;
#endif
    struct trace_slot *slot=&trace_slots[type];
    struct bpf_perf *event=NULL;
    uint64_t last=0;
    uint32_t accepted=1;
    if(recursive || __atomic_exchange_n(&trace_running[cpu],1,__ATOMIC_RELAXED)){
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        for(struct bpf_perf *p=slot->first;p && p->registered_at<=generation;p=p->next)
            if(p->program && p->attached_at<=generation)
                __atomic_fetch_add(&p->program->recursion_misses,1,__ATOMIC_RELAXED);
        kernel_raw_lock_release(&lock);
        kernel_preempt_enable();
        return;
    }
    for(;;){
        struct bpf_perf *next;
        struct kernel_bpf_program *program=NULL;
        uint64_t cookie=0;
        {
            KERNEL_RAW_SCOPE(lock,&trace_lock);
            next=event && event->registered?event->next:slot->first;
            while(next && next->registered_at<=generation){
                if(next->registered_at>last && next->program && next->attached_at<=generation &&
                    event_get(next))break;
                next=next->next;
            }
            if(next && next->registered_at>generation)next=NULL;
            if(next){
                last=next->registered_at;
                program=next->program;cookie=next->cookie;
                kernel_bpf_program_get(program);
            }
        }
        if(event)bpf_object_put(&event->object);
        event=next;
        if(!event)break;
        accepted&=(uint32_t)bpf_runtime_run(program,task,context,size,NULL,cookie);
        kernel_bpf_program_put(program);
    }
    /* The shared event programs run independently of the per-open counter
     * filter. Their combined return value qualifies the perf event. */
    if(accepted){
        KERNEL_RAW_SCOPE(lock,&trace_lock);
        for(event=slot->first;event && event->registered_at<=generation;event=event->next)
            if(event->enabled && (!event->target_task || event->target_task==task) &&
                (event->cpu<0 || (unsigned)event->cpu==cpu) &&
                __atomic_load_n(&event->object.references,__ATOMIC_RELAXED))event->count++;
    }
    __atomic_store_n(&trace_running[cpu],0,__ATOMIC_RELAXED);
    kernel_preempt_enable();
}

#if !defined(__riscv) && !defined(__loongarch__)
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
    struct kernel_bpf_program *program;
    uint64_t cookie;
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
    for(;;){
        program=NULL;
        {
            KERNEL_RAW_SCOPE(lock,&trace_lock);
            for(struct bpf_link *link=slot->raw;link;link=link->trace_next)
                if(link->attached_at<=generation && (!previous || link->attached_at<previous) &&
                    __atomic_load_n(&link->object.references,__ATOMIC_RELAXED)){
                    previous=link->attached_at;
                    program=link->program;cookie=link->cookie;
                    kernel_bpf_program_get(program);
                    break;
                }
        }
        if(!program)break;
        bpf_runtime_run_raw(program,task,args,sizeof(regs),cookie);
        kernel_bpf_program_put(program);
    }
}
#endif

#if defined(__riscv) || defined(__loongarch__)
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
    kernel_pid_t tid;if(kernel_task_tid(task,&tid))__builtin_trap();
    struct kernel_trace_sys_enter entry={.common={.type=KERNEL_TRACE_SYS_ENTER,.pid=tid},.id=(long)nr};
    memcpy(entry.args,args,sizeof(entry.args));
    trace_run(task,KERNEL_TRACE_SYS_ENTER,&entry,sizeof(entry),generation,0);
}
#if defined(__riscv) || defined(__loongarch__)
void kernel_bpf_trace_exit_slow(struct kernel_task *task,uint64_t nr,int64_t result,
    uint64_t original,unsigned pc_advance)
#else
void kernel_bpf_trace_exit(struct kernel_task *task,uint64_t nr,int64_t result,uint64_t original)
#endif
{
    struct trace_slot *slot=&trace_slots[KERNEL_TRACE_SYS_EXIT];
    if(!(__atomic_load_n(&kernel_bpf_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_EXIT)))return;
    uint64_t generation=__atomic_load_n(&slot->generation,__ATOMIC_ACQUIRE);
#if defined(__riscv) || defined(__loongarch__)
    if(__atomic_load_n(&raw_trace_mask,__ATOMIC_ACQUIRE)&(1U<<KERNEL_TRACE_SYS_EXIT))
        raw_syscall(task,KERNEL_TRACE_SYS_EXIT,(uint64_t)result,original,pc_advance,generation);
#else
    (void)original;
#endif
    if(!__atomic_load_n(&slot->first,__ATOMIC_ACQUIRE))return;
    kernel_pid_t tid;if(kernel_task_tid(task,&tid))__builtin_trap();
    struct kernel_trace_sys_exit entry={.common={.type=KERNEL_TRACE_SYS_EXIT,.pid=tid},.id=(long)nr,.ret=result};
    trace_run(task,KERNEL_TRACE_SYS_EXIT,&entry,sizeof(entry),generation,0);
}

#if defined(__riscv) || defined(__loongarch__)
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
    unsigned head,count;
    uint64_t dropped;
    struct trace_record records[TRACE_PENDING_CAPACITY];
} pending_records[BOAROS_MAX_CPUS];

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
    if(pending->count==TRACE_PENDING_CAPACITY){
        __atomic_fetch_add(&pending->dropped,1,__ATOMIC_RELAXED);
    }else{
        unsigned tail=(pending->head+pending->count)%TRACE_PENDING_CAPACITY;
        struct trace_record *item=&pending->records[tail];
        item->actor=actor;item->generation=generation;
        item->recursive=__atomic_load_n(&trace_running[index],__ATOMIC_RELAXED);
        memcpy(&item->payload,record,kernel_trace_size(id));
        pending->count++;
        cpu->bpf_trace_pending=1;
    }
    if(!cpu->preempt_depth)kernel_bpf_trace_drain(cpu);
    arch_interrupt_restore(irq);
}
void kernel_bpf_trace_drain(struct kernel_cpu *cpu)
{
    if(!cpu->bpf_trace_pending || cpu->preempt_depth)return;
    struct trace_pending *pending=&pending_records[trace_cpu(cpu)];
    kernel_preempt_disable();
    while(pending->count){
        struct trace_record item=pending->records[pending->head];
        pending->head=(pending->head+1)%TRACE_PENDING_CAPACITY;
        pending->count--;
        unsigned id=item.payload.entry.type;
        trace_run(item.actor,id,&item.payload,(uint32_t)kernel_trace_size(id),
            item.generation,item.recursive);
    }
    cpu->bpf_trace_pending=0;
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
