#include "private.h"
#include <kernel/cpu.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/mm.h>
#include <kernel/random.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/time.h>
#include <kernel/trace_events.h>
#include <kernel/uaccess.h>
#include <arch/task.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/features.h>
#endif
#include <string.h>

struct run_reservation {struct bpf_ring_reservation ring;uint32_t offset,extent;unsigned active;};
struct execution {
    struct bpf_cpu_stats stats;
    struct kernel_bpf_vm_workspace vm;
    struct kernel_bpf_program *program;
    struct kernel_task *task;
    const struct kernel_bpf_packet *packet;
    const struct arch_trap_frame *user_frame;
    void *context;
    uintptr_t registers;
    size_t registers_size;
    uint64_t cookie;
    uint32_t context_size,busy;
    uint64_t reservations_in_use;
    unsigned tail_count;
    struct kernel_bpf_program *tail_target;
    struct run_reservation reservations[64];
    unsigned char arena[];
};
static void *verify_alloc(void *opaque,size_t size)
{
    struct kernel_bpf_program *p=opaque;void *result=NULL;
    return kernel_heap_allocate(p->object.heap,size,&result)?NULL:result;
}
static void verify_free(void *opaque,void *memory)
{struct kernel_bpf_program *p=opaque;if(memory)kernel_heap_release(p->object.heap,memory);}
static void verify_log(void *opaque,const char *text,size_t size)
{
    struct kernel_bpf_program *p=opaque;
    if(!p->log_capacity)return;
    p->log_total+=size;
    uint32_t capacity=p->log_capacity-1;
    if(size>capacity){text+=size-capacity;size=capacity;p->log_length=0;}
    if(p->log_length+size>capacity){
        uint32_t discard=(uint32_t)(p->log_length+size-capacity);
        memmove(p->verification_log,p->verification_log+discard,p->log_length-discard);
        p->log_length-=discard;
    }
    memcpy(p->verification_log+p->log_length,text,size);
    p->log_length+=(uint32_t)size;p->verification_log[p->log_length]=0;
}
static int verify_map(void *opaque,uint32_t pc,const struct kernel_bpf_insn *instruction,
    struct kernel_bpf_vm_map *out)
{
    (void)instruction;struct kernel_bpf_program *p=opaque;
    uint32_t low=0,high=p->binding_count;
    while(low<high){uint32_t middle=low+(high-low)/2;
        if(p->bindings[middle].pc<pc)low=middle+1;else high=middle;}
    if(low==p->binding_count || p->bindings[low].pc!=pc)return -KERNEL_EINVAL;
    struct bpf_program_binding *binding=&p->bindings[low];
    const struct bpf_map_spec *spec=bpf_map_spec(binding->map->storage);
    *out=(struct kernel_bpf_vm_map){.object=binding->map,.value=binding->value,
        .key_size=spec->key_size,.value_size=spec->value_size,.type=spec->type,
        .flags=(spec->map_flags&128?KERNEL_BPF_MAP_READONLY:0) |
            (spec->map_flags&256?KERNEL_BPF_MAP_WRITEONLY:0) |
            (binding->value && (spec->map_flags&128) && bpf_map_is_frozen(binding->map->storage)?
                KERNEL_BPF_MAP_CONSTANT_VALUE:0)};
    return 0;
}
static int trace_access(uint32_t limit,int32_t offset,uint32_t size,int write,
    struct kernel_bpf_vm_context_access *out)
{
    if(write || offset<8 || (size!=1 && size!=2 && size!=4 && size!=8) ||
        (uint32_t)offset>limit || size>limit-(uint32_t)offset || (uint32_t)offset%size)
        return -KERNEL_EACCES;
    *out=(struct kernel_bpf_vm_context_access){.kind=KERNEL_BPF_CONTEXT_SCALAR};return 0;
}
static int context_access(void *opaque,int32_t offset,uint32_t size,int write,
    struct kernel_bpf_vm_context_access *out)
{
    struct kernel_bpf_program *p=opaque;
    *out=(struct kernel_bpf_vm_context_access){.kind=KERNEL_BPF_CONTEXT_SCALAR};
    if(p->type==BPF_TRACEPOINT){
        int error=trace_access(sizeof(struct kernel_trace_block_issue),offset,size,write,out);
        if(error)return error;
        uint32_t end=(uint32_t)offset+size;
        if(end>p->max_context_size)p->max_context_size=end;
        return 0;
    }
    if(p->type==BPF_RAW_TRACEPOINT || p->type==BPF_KPROBE){
        uint32_t limit=p->type==BPF_RAW_TRACEPOINT?12*sizeof(uint64_t):sizeof(struct arch_trap_frame);
        if(write || offset<0 || (size!=1 && size!=2 && size!=4 && size!=8) ||
            (uint32_t)offset%size || (uint32_t)offset>limit || size>limit-(uint32_t)offset)
            return -KERNEL_EACCES;
        /* Recorded during load verification, before the program is published. */
        uint32_t end=(uint32_t)offset+size;
        if(end>p->max_context_size)p->max_context_size=end;
        return 0;
    }
    if(p->type==BPF_DEVICE_PROGRAM){
        /* Only access_type permits a narrower read. Major and minor
         * are separate native 32-bit fields, never packet pointers. */
        if(write || offset<0 || (size!=4 && !(offset<4 && (size==1 || size==2))) ||
            (uint32_t)offset%size || (uint32_t)offset>12U-size)return -KERNEL_EACCES;
        return 0;
    }
    if(p->type==BPF_PERF_EVENT){
        if(write || offset<0 || (size!=1 && size!=2 && size!=4 && size!=8) ||
            (uint32_t)offset%size || (uint32_t)offset>sizeof(struct bpf_perf_context)-size)
            return -KERNEL_EACCES;
        return 0;
    }
    /* SOCKET_FILTER has no direct data/data_end access. Its cb fields are
     * private to this packet invocation; other supported metadata is read-only. */
    if(offset<0 || size!=4 || offset%4 || offset>68 || (write && (offset<48 || offset>=68)))
        return -KERNEL_EACCES;
    return 0;
}
#define ARG(kind_) ((struct kernel_bpf_vm_arg){.kind=(kind_)})
#define SIZED(kind_,size_) ((struct kernel_bpf_vm_arg){.kind=(kind_),.size_arg=(size_)})
#define DATA_MAPS ((UINT64_C(1)<<BPF_STORAGE_HASH)|(UINT64_C(1)<<BPF_STORAGE_ARRAY)| \
    (UINT64_C(1)<<BPF_STORAGE_PERCPU_HASH)|(UINT64_C(1)<<BPF_STORAGE_PERCPU_ARRAY)| \
    (UINT64_C(1)<<BPF_STORAGE_LRU_HASH)|(UINT64_C(1)<<BPF_STORAGE_LRU_PERCPU_HASH))
static int helper_prototype(void *opaque,uint32_t id,struct kernel_bpf_vm_helper *h)
{
    struct kernel_bpf_program *p=opaque;*h=(struct kernel_bpf_vm_helper){0};
    switch(id){
    case 12:
        h->map_arg=2;h->map_types=UINT64_C(1)<<BPF_STORAGE_PROG_ARRAY;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);h->args[1]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);return 0;
    case 1:case 2:case 3:
        h->map_arg=1;h->map_types=DATA_MAPS;h->args[0]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[1]=ARG(KERNEL_BPF_ARG_MAP_KEY);
        if(id==1){h->result=KERNEL_BPF_RETURN_MAP_VALUE_OR_NULL;}
        else {h->map_write=1;if(id==2){h->args[2]=ARG(KERNEL_BPF_ARG_MAP_VALUE);h->args[3]=ARG(KERNEL_BPF_ARG_SCALAR);}}
        return 0;
    case 5:case 7:case 8:case 14:case 15:case 125:return 0;
    case 16:
        h->args[0]=SIZED(KERNEL_BPF_ARG_MEM_WRITE,2);h->args[1]=ARG(KERNEL_BPF_ARG_CONST);return 0;
    case 174:
        if(p->type==BPF_SOCKET_FILTER || p->type==BPF_DEVICE_PROGRAM)return -KERNEL_EACCES;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);return 0;
    case 26:
        if(p->type!=BPF_SOCKET_FILTER)return -KERNEL_EACCES;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);h->args[1]=ARG(KERNEL_BPF_ARG_SCALAR);
        h->args[2]=SIZED(KERNEL_BPF_ARG_MEM_WRITE,4);h->args[3]=ARG(KERNEL_BPF_ARG_CONST);return 0;
    case 27:
        if(p->type!=BPF_RAW_TRACEPOINT && p->type!=BPF_TRACEPOINT && p->type!=BPF_PERF_EVENT)
            return -KERNEL_EACCES;
        h->map_arg=2;h->map_types=UINT64_C(1)<<BPF_STORAGE_STACK_TRACE;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);h->args[1]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);return 0;
    case 25:
        if(!p->gpl || p->type==BPF_SOCKET_FILTER)return -KERNEL_EACCES;
        h->map_arg=2;h->map_types=UINT64_C(1)<<BPF_STORAGE_PERF_EVENT_ARRAY;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);h->args[1]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);
        h->args[3]=SIZED(KERNEL_BPF_ARG_MEM_READ,5);h->args[4]=ARG(KERNEL_BPF_ARG_CONST);
        return 0;
    case 67:
        if(p->type!=BPF_RAW_TRACEPOINT && p->type!=BPF_TRACEPOINT && p->type!=BPF_PERF_EVENT)
            return -KERNEL_EACCES;
        h->args[0]=ARG(KERNEL_BPF_ARG_CONTEXT);h->args[1]=SIZED(KERNEL_BPF_ARG_MEM_WRITE,3);
        h->args[2]=ARG(KERNEL_BPF_ARG_CONST);h->args[3]=ARG(KERNEL_BPF_ARG_SCALAR);return 0;
    case 4:case 112:case 113:case 114:case 115:
        if(p->type==BPF_SOCKET_FILTER || p->type==BPF_DEVICE_PROGRAM || !p->gpl)return -KERNEL_EACCES;
        h->args[0]=SIZED(KERNEL_BPF_ARG_MEM_WRITE,2);h->args[1]=ARG(KERNEL_BPF_ARG_CONST);
        h->args[2]=ARG(KERNEL_BPF_ARG_ANY);return 0;
    case 87:case 88:case 89:
        h->map_arg=1;
        h->map_types=(UINT64_C(1)<<BPF_STORAGE_QUEUE)|(UINT64_C(1)<<BPF_STORAGE_STACK);
        h->map_read=id!=87;h->map_write=id!=89;
        h->args[0]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[1]=ARG(id==87?KERNEL_BPF_ARG_MAP_VALUE:KERNEL_BPF_ARG_MAP_VALUE_OUT);
        if(id==87)h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);
        return 0;
    case 130:
        h->map_arg=1;h->map_types=UINT64_C(1)<<27;h->args[0]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[1]=SIZED(KERNEL_BPF_ARG_MEM_READ,3);h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);
        h->args[3]=ARG(KERNEL_BPF_ARG_SCALAR);return 0;
    case 131:
        h->map_arg=1;h->map_types=UINT64_C(1)<<27;h->args[0]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[1]=ARG(KERNEL_BPF_ARG_CONST);h->args[2]=ARG(KERNEL_BPF_ARG_SCALAR);
        h->result=KERNEL_BPF_RETURN_RINGBUF_OR_NULL;h->size_arg=2;return 0;
    case 132:case 133:
        h->args[0]=ARG(KERNEL_BPF_ARG_RINGBUF);h->args[1]=ARG(KERNEL_BPF_ARG_SCALAR);
        h->releases_ringbuf=1;return 0;
    case 134:
        h->map_arg=1;h->map_types=UINT64_C(1)<<27;h->args[0]=ARG(KERNEL_BPF_ARG_MAP);
        h->args[1]=ARG(KERNEL_BPF_ARG_SCALAR);return 0;
    default:return -KERNEL_ENOENT;
    }
}
void bpf_runtime_environment(struct kernel_bpf_program *p)
{
    p->environment=(struct kernel_bpf_vm_env){.opaque=p,.program_type=p->type,
        .alloc=verify_alloc,.free=verify_free,.map=verify_map,.helper=helper_prototype,
        .context=context_access,.log=verify_log};
}
int bpf_program_trace_context(struct kernel_bpf_program *p,uint32_t event)
{
    if(p->type!=BPF_TRACEPOINT)return -KERNEL_EINVAL;
    size_t size=kernel_trace_size(event);
    if(!size)return -KERNEL_ENOENT;
    return p->max_context_size>size?-KERNEL_EACCES:0;
}
int bpf_runtime_prepare(struct kernel_bpf_program *p)
{
    uint32_t arena=0;int reserve=0,stack_id=0;
    for(uint32_t pc=0;pc<p->count;pc++){
        const struct kernel_bpf_insn *insn=&p->instructions[pc];
        if(insn->code!=0x85 || insn->src_reg)continue;
        reserve|=insn->imm==131;
        stack_id|=insn->imm==27;
    }
    for(uint32_t i=0;i<p->map_count;i++){
        const struct bpf_map_spec *spec=bpf_map_spec(p->maps[i]->storage);
        if(reserve && spec->type==BPF_STORAGE_RINGBUF && arena<spec->max_entries)
            arena=spec->max_entries;
        if(bpf_map_type_retires_values(spec->type))p->borrowed_map_count++;
    }
    if(p->borrowed_map_count){
        if(kernel_heap_allocate(p->object.heap,p->borrowed_map_count*sizeof(*p->borrowed_maps),
            (void **)&p->borrowed_maps))return -KERNEL_ENOMEM;
        unsigned next=0;
        for(uint32_t i=0;i<p->map_count;i++){
            struct bpf_map *map=p->maps[i]->storage;
            if(bpf_map_type_retires_values(bpf_map_spec(map)->type))
                p->borrowed_maps[next++]=map;
        }
    }
    p->execution_cpus=kernel_cpu_get_boot_count();p->arena_size=arena;
    p->execution_stride=(sizeof(struct execution)+(size_t)arena+
        (stack_id?BPF_STACK_DEPTH_MAX*sizeof(uint64_t):0)+15)&~(size_t)15;
    if(!p->execution_cpus || p->execution_stride>SIZE_MAX/p->execution_cpus)return -KERNEL_ENOMEM;
    if(kernel_heap_allocate_zeroed(p->object.heap,p->execution_cpus,p->execution_stride,&p->execution))
        return -KERNEL_ENOMEM;
    for(uint32_t i=0;i<p->map_count;i++){
        struct bpf_map_object *map=p->maps[i];
        if(bpf_map_spec(map->storage)->type==BPF_STORAGE_PROG_ARRAY){
            int error=bpf_program_array_type(map,p->type);
            if(error)return error;
        }
    }
    p->prepared=1;return 0;
}
void bpf_runtime_release(struct kernel_bpf_program *p)
{
    if(p->borrowed_maps)kernel_heap_release(p->object.heap,p->borrowed_maps);
    if(p->execution){
        for(unsigned i=0;i<p->execution_cpus;i++)
            if(((struct execution *)((char *)p->execution+i*p->execution_stride))->busy)__builtin_trap();
        kernel_heap_release(p->object.heap,p->execution);p->execution=NULL;
    }
}
static int kernel_readable(struct execution *e,uint64_t source,size_t size)
{
    if(!size)return 1;
    if(source>UINT64_MAX-size)return 0;
    uint64_t context=(uintptr_t)e->context;
    if(source>=context && source-context<=e->context_size && size<=e->context_size-(source-context))return 1;
    if(e->registers_size && source>=e->registers && source-e->registers<e->registers_size &&
        size<=e->registers_size-(source-e->registers))return 1;
    extern unsigned char __kernel_start[],__kernel_end[];
    if(source>=(uintptr_t)__kernel_start && source<=(uintptr_t)__kernel_end &&
        size<=(uintptr_t)__kernel_end-source)return 1;
    uint64_t physical;
    if(arch_direct_map_va_to_pa(source,size,&physical)!=ARCH_DIRECT_MAP_STATUS_OK)return 0;
    struct physical_page_allocator *a=e->program->object.heap->page_allocator;
    for(unsigned i=0;i<a->range_count;i++)
        if(physical>=a->ranges[i].base && physical<=a->ranges[i].end &&
            size<=a->ranges[i].end-physical)return 1;
    return 0;
}
static int probe_copy(struct execution *e,void *out,uint64_t source,uint32_t size,int user,int string)
{
    if(!size)return string?-KERNEL_EINVAL:0;
    memset(out,0,size);
    if(source>UINT64_MAX-size)return -KERNEL_EFAULT;
    struct kernel_mm *mm=NULL;
    if(user && (!e->task || kernel_task_mm_borrow_mutable(e->task,&mm)))return -KERNEL_EFAULT;
    uint32_t done=0;
    while(done<size){
        uint32_t n=size-done;const unsigned char *input;
        struct kernel_mm_user_pin pin={0};
        if(user){
            uint32_t offset=(uint32_t)((source+done)&(BOAROS_PAGE_SIZE-1));
            if(n>BOAROS_PAGE_SIZE-offset)n=BOAROS_PAGE_SIZE-offset;
            if(kernel_mm_try_pin_user_page(mm,source+done,KERNEL_MM_READ,&pin)){
                memset(out,0,size);return -KERNEL_EFAULT;
            }
            input=(const unsigned char *)pin.page+offset;
        }else{
            if(!kernel_readable(e,source+done,n)){memset(out,0,size);return -KERNEL_EFAULT;}
            input=(const void *)(uintptr_t)(source+done);
        }
        uint32_t take=0;int terminated=0;
        if(string){
            while(take<n){unsigned char c=input[take];((unsigned char *)out)[done+take++]=c;
                if(!c){terminated=1;break;}}
        }else{memcpy((char *)out+done,input,n);take=n;}
        if(user)kernel_mm_unpin_user_page(&pin);
        done+=take;
        if(terminated)return (int)done;
    }
    if(string){((char *)out)[size-1]=0;return (int)size;}
    return 0;
}
static unsigned current_cpu(void)
{
#if BOAROS_MAX_CPUS > 1
    return kernel_cpu_current()->logical_id;
#else
    return 0;
#endif
}
static uint32_t walk_user_stack(struct kernel_task *task,const struct arch_trap_frame *frame,
    void *output,uint32_t capacity,unsigned skip)
{
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64)
    if(!capacity || !frame || !task)return 0;
    struct kernel_mm *mm;
    if(kernel_task_mm_borrow_mutable(task,&mm))return 0;
    uint64_t pc=arch_frame_pc(frame),raw_fp,sp,first_return=0;
#if defined(__loongarch__)
    raw_fp=frame->regs[22];sp=frame->regs[3];
    const uint64_t alignment=15;
#elif defined(BOAROS_ARCH_AARCH64)
    raw_fp = frame->user.x[29];
    sp = aarch64_untag_address(frame->user.sp);
    pc = aarch64_untag_address(pc);
    if (pc >= AARCH64_USER_TOP) return 0;
    const uint64_t alignment = 7;
    const uint64_t pac_mask = (aarch64_user_hwcap() & AARCH64_HWCAP_PACA) ?
        aarch64_pauth_user_mask() : 0;
#else
    raw_fp=frame->s0;sp=frame->sp;first_return=frame->ra;
    const uint64_t alignment=7;
#endif
    uint32_t written=0;
    while(pc && written<capacity){
        if(skip)skip--;
        else {
            memcpy((unsigned char *)output+written*sizeof(pc),&pc,sizeof(pc));
            if (++written == capacity) break;
        }
        uint64_t record[2];
        uint64_t fp = raw_fp, address = raw_fp - sizeof(record);
#if defined(BOAROS_ARCH_AARCH64)
        /* AAPCS64 puts the frame record at x29. Keep the tag for the
         * actual read and compare addresses without tags. */
        fp = aarch64_untag_address(raw_fp);
        address = raw_fp;
#endif
        if((fp&alignment) || fp<sizeof(record) || fp<sp ||
            kernel_copy_from_user_nofault(mm,record,address,sizeof(record))!=sizeof(record))
            break;
        pc=first_return?first_return:record[1];
        first_return=0;
        sp=fp;
        uint64_t previous = record[0];
#if defined(BOAROS_ARCH_AARCH64)
        pc = aarch64_untag_address(pc & ~pac_mask);
        if (pc >= AARCH64_USER_TOP) break;
        previous = aarch64_untag_address(previous);
#endif
        raw_fp=previous>fp?record[0]:0;
    }
    return written;
#else
    (void)task;(void)frame;(void)output;(void)capacity;(void)skip;
    return 0;
#endif
}
static uint64_t reserve_record(struct execution *e,struct bpf_map *map,uint32_t size,uint64_t flags)
{
    uint32_t at=0,extent=(size+7U)&~7U;
    if(size>UINT32_MAX-7U || extent>e->program->arena_size)return 0;
    if(!extent)extent=8;
    if(e->reservations_in_use==UINT64_MAX)__builtin_trap();
    unsigned slot=0;
    while (e->reservations_in_use&(UINT64_C(1)<<slot))slot++;
    for(;;){
        uint32_t next=e->program->arena_size;struct run_reservation *nearest=NULL;
        for(unsigned i=0;i<64;i++)if(e->reservations[i].active && e->reservations[i].offset>=at &&
            (!nearest || e->reservations[i].offset<next)){nearest=&e->reservations[i];next=nearest->offset;}
        if(extent<=next-at)break;
        if(!nearest)return 0;
        at=nearest->offset+nearest->extent;
        if(at>e->program->arena_size || extent>e->program->arena_size-at)return 0;
    }
    struct run_reservation *r=&e->reservations[slot];
    if(bpf_ring_reserve(bpf_map_ring(map),size,flags,e->arena+at,extent,&r->ring))return 0;
    r->offset=at;r->extent=extent;r->active=1;
    e->reservations_in_use|=UINT64_C(1)<<slot;
    return (uintptr_t)r->ring.data;
}
static uint64_t run_helper(void *opaque,uint32_t id,const uint64_t args[5])
{
    struct execution *e=opaque;unsigned cpu=current_cpu();
    struct bpf_map_object *map=(void *)(uintptr_t)args[0];
    switch(id){
    case 1:return (uintptr_t)bpf_map_lookup_borrowed(map->storage,(const void *)(uintptr_t)args[1],cpu);
    case 2:return (uint64_t)(int64_t)bpf_map_update(map->storage,(const void *)(uintptr_t)args[1],
        (const void *)(uintptr_t)args[2],args[3],0,cpu);
    case 3:return (uint64_t)(int64_t)bpf_map_delete(map->storage,(const void *)(uintptr_t)args[1],0);
    case 5:case 125:return kernel_time_monotonic_ns();
    case 7:{
        uint32_t value;
        if(kernel_random_fill(&value,sizeof(value))!=KERNEL_RANDOM_STATUS_OK)
            value=(uint32_t)(kernel_time_monotonic_ns() ^ cpu);
        return value;
    }
    case 8:return cpu;
    case 14:{kernel_pid_t tid=0,tgid=0;
        if(e->task){(void)kernel_task_tid(e->task,&tid);(void)kernel_task_tgid(e->task,&tgid);}
        return (uint32_t)tid|((uint64_t)(uint32_t)tgid<<32);}
    case 15:{const struct kernel_credentials *c=kernel_credentials_current();return c->uid|((uint64_t)c->gid<<32);}
    case 16:{void *out=(void *)(uintptr_t)args[0];uint32_t size=(uint32_t)args[1];
        if(size)memset(out,0,size);
        if(!size)return (uint64_t)-KERNEL_EINVAL;
        if(e->task){uint32_t n=size<16?size:16;memcpy(out,e->task->comm,n);((char *)out)[size-1]=0;}
        return 0;}
    case 26:{void *out=(void *)(uintptr_t)args[2];uint32_t size=(uint32_t)args[3];
        if(!e->packet || e->packet->read(e->packet->object,(uint32_t)args[1],out,size)){
            memset(out,0,size);return (uint64_t)-KERNEL_EFAULT;}
        return 0;}
    case 25:{
        struct bpf_map_object *output=(void *)(uintptr_t)args[1];
        if(args[2]>UINT32_MAX)return (uint64_t)-KERNEL_EINVAL;
        uint32_t index=(uint32_t)args[2];
        if(index==UINT32_MAX)index=cpu;
        if(index>=bpf_map_spec(output->storage)->max_entries)return (uint64_t)-KERNEL_E2BIG;
        struct bpf_perf *event=(void *)bpf_array_slot_get(output,index);
        if(!event)return (uint64_t)-KERNEL_ENOENT;
        int status=event->raw_output?bpf_perf_output(event,cpu,0,NULL,0,
            (const void *)(uintptr_t)args[3],(uint32_t)args[4],NULL):-KERNEL_EINVAL;
        bpf_object_put(&event->object);
        return (uint64_t)(int64_t)status;
    }
    case 27:{
        uint64_t flags=args[2];
        if(flags&~UINT64_C(2047))return (uint64_t)-KERNEL_EINVAL;
        if(!(flags&(1U<<8)))return (uint64_t)-KERNEL_EOPNOTSUPP;
        struct bpf_map_object *stack=(void *)(uintptr_t)args[1];
        uint64_t *frames=(void *)(e->arena+e->program->arena_size);
        uint32_t capacity=bpf_map_spec(stack->storage)->value_size/8;
        uint32_t count=walk_user_stack(e->task,e->user_frame,frames,capacity,(uint8_t)flags);
        return (uint64_t)(int64_t)(count?bpf_map_stack_id(stack->storage,frames,count,flags):-KERNEL_EFAULT);
    }
    case 67:{
        void *buffer=(void *)(uintptr_t)args[1];uint32_t length=(uint32_t)args[2];
        uint64_t flags=args[3];
        if(length)memset(buffer,0,length);
        if(flags&~UINT64_C(511) || length%8)return (uint64_t)-KERNEL_EINVAL;
        if(!(flags&(1U<<8)))return (uint64_t)-KERNEL_EOPNOTSUPP;
        uint32_t capacity=length/8;
        if(capacity>BPF_STACK_DEPTH_MAX)capacity=BPF_STACK_DEPTH_MAX;
        uint32_t count=walk_user_stack(e->task,e->user_frame,buffer,capacity,(uint8_t)flags);
        return (uint64_t)(int64_t)(count?(int)(count*8):-KERNEL_EFAULT);
    }
    case 4:case 112:case 113:case 114:case 115:
        return (uint64_t)(int64_t)probe_copy(e,(void *)(uintptr_t)args[0],args[2],(uint32_t)args[1],
            id==112 || id==114,id==114 || id==115);
    case 87:
        return (uint64_t)(int64_t)bpf_map_update(map->storage,NULL,
            (const void *)(uintptr_t)args[1],args[2],0,cpu);
    case 88:case 89:
        return (uint64_t)(int64_t)bpf_map_sequence_read(map->storage,
            (void *)(uintptr_t)args[1],0,id==88);
    case 130:return (uint64_t)(int64_t)bpf_ring_output(bpf_map_ring(map->storage),
        (const void *)(uintptr_t)args[1],(uint32_t)args[2],args[3]);
    case 131:return reserve_record(e,map->storage,(uint32_t)args[1],args[2]);
    case 132:case 133:
        for(unsigned i=0;i<64;i++)if(e->reservations[i].active &&
            (uintptr_t)e->reservations[i].ring.data==args[0]){
            int result=bpf_ring_submit(&e->reservations[i].ring,args[1],id==133);
            e->reservations[i].active=0;
            e->reservations_in_use&=~(UINT64_C(1)<<i);
            return (uint64_t)(int64_t)result;
        }
        __builtin_trap();
    case 134:return bpf_ring_query(bpf_map_ring(map->storage),args[1]);
    case 174:return e->cookie;
    default:__builtin_trap();
    }
}
static int packet_read(void *opaque,int64_t offset,uint32_t size,uint32_t *value)
{
    struct execution *e=opaque;unsigned char bytes[4];
    if(!e->packet || (size!=1 && size!=2 && size!=4))return -1;
    if(offset<0){
        if(offset>=-INT64_C(0x100000))offset=e->packet->network_offset+offset+INT64_C(0x100000);
        else if(offset>=-INT64_C(0x200000))offset=e->packet->link_offset+offset+INT64_C(0x200000);
        else return -1;
    }
    if(e->packet->read(e->packet->object,offset,bytes,size))return -1;
    *value=0;for(unsigned i=0;i<size;i++)*value=(*value<<8)|bytes[i];return 0;
}
static uint32_t packet_length(void *opaque)
{struct execution *e=opaque;return e->packet?e->packet->length:0;}
static int ancillary(void *opaque,uint32_t selector,uint32_t a,uint32_t x,uint32_t *out)
{
    struct execution *e=opaque;const struct kernel_bpf_packet *p=e->packet;
    if(!p)return -1;
    switch(selector){
    case 0:*out=p->protocol;break;
    case 4:*out=p->packet_type;break;
    case 8:*out=p->ifindex;break;
    case 20:*out=p->mark;break;
    case 24:*out=p->queue;break;
    case 28:*out=p->hardware_type;break;
    case 32:*out=p->hash;break;
    case 36:*out=current_cpu();break;
    case 40:*out=a^x;break;
    case 44:*out=p->vlan_tci;break;
    case 48:*out=p->vlan_present;break;
    case 52:*out=p->payload_offset;break;
    case 56:{uint64_t args[5]={0};*out=(uint32_t)run_helper(e,7,args);break;}
    case 60:*out=p->vlan_protocol;break;
    case 12:case 16:{
        uint32_t end=p->length,at=a;
        *out=0;
        if(selector==16){uint16_t header[2];if(p->read(p->object,at,header,4) || header[0]<4 || header[0]>end-at)return 0;
            end=at+header[0];at+=4;}
        while(at<=end && end-at>=4){
            uint16_t header[2];if(p->read(p->object,at,header,4) || header[0]<4 || header[0]>end-at)break;
            if((header[1]&0x3fff)==x){*out=at;break;}
            uint32_t step=(header[0]+3U)&~3U;if(step>end-at)break;at+=step;
        }
        break;
    }
    default:return -1;
    }
    return 0;
}
static int tail_call(void *opaque,const uint64_t args[5])
{
    struct execution *e=opaque;
    if(e->tail_count==KERNEL_BPF_TAIL_CALL_LIMIT)return 0;
    struct bpf_map_object *map=(void *)(uintptr_t)args[1];
    struct kernel_bpf_program *target=(void *)bpf_array_slot_get(map,(uint32_t)args[2]);
    if(!target)return 0;
    if(target->max_context_size>e->context_size || target->type!=e->program->type){
        kernel_bpf_program_put(target);
        return 0;
    }
    e->tail_target=target;
    return 1;
}
static uint64_t run_program(struct kernel_bpf_program *p,struct kernel_task *task,void *context,
    uint32_t context_size,const struct kernel_bpf_packet *packet,uint64_t cookie,
    size_t registers_size,const struct arch_trap_frame *user_frame)
{
    kernel_preempt_disable();
    unsigned cpu=current_cpu();
    struct kernel_bpf_program *owned=NULL;
    struct bpf_cpu_stats *stats=NULL;
    uint64_t result=0,before=0;
    unsigned tail_count=0;
    for(;;){
        if(!p->prepared || cpu>=p->execution_cpus)__builtin_trap();
        struct execution *e=(void *)((char *)p->execution+(size_t)cpu*p->execution_stride);
        if(__atomic_load_n(&e->busy,__ATOMIC_RELAXED)){
            __atomic_fetch_add(&p->recursion_misses,1,__ATOMIC_RELAXED);
            result=0;
            break;
        }
        __atomic_store_n(&e->busy,1,__ATOMIC_RELAXED);
        e->program=p;e->task=task;e->packet=packet;e->context=context;e->context_size=context_size;
        e->user_frame=user_frame;e->cookie=cookie;e->registers_size=registers_size;
        if(registers_size)e->registers=*(const uint64_t *)context;
        e->tail_target=NULL;e->tail_count=tail_count;
        for(uint32_t i=0;i<p->borrowed_map_count;i++)bpf_map_borrow_begin(p->borrowed_maps[i]);
        struct kernel_bpf_vm_run run={.opaque=e,.context=context,.context_size=context_size,
            .helper=run_helper,.tail_call=tail_call,.packet=packet_read,
            .packet_length=packet_length,.ancillary=ancillary};
        if(!tail_count && __atomic_load_n(&bpf_stats_users,__ATOMIC_ACQUIRE)){
            stats=&e->stats;
            before=kernel_time_monotonic_ns();
        }
        int status=kernel_bpf_vm_execute(p->instructions,p->count,&p->environment,&run,&e->vm,&result);
        if(status && status!=KERNEL_BPF_VM_TAIL_CALL)__builtin_trap();
        if(e->reservations_in_use)__builtin_trap();
        for(uint32_t i=0;i<p->borrowed_map_count;i++)bpf_map_borrow_end(p->borrowed_maps[i]);
        struct kernel_bpf_program *next=e->tail_target;
        e->task=NULL;e->packet=NULL;e->context=NULL;
        __atomic_store_n(&e->busy,0,__ATOMIC_RELAXED);
        if(!next)break;
        kernel_bpf_program_put(owned);
        p=owned=next;
        tail_count++;
    }
    if(stats){
        __atomic_fetch_add(&stats->time,kernel_time_monotonic_ns()-before,__ATOMIC_RELAXED);
        __atomic_fetch_add(&stats->count,1,__ATOMIC_RELAXED);
    }
    kernel_bpf_program_put(owned);
    kernel_preempt_enable();
    return result;
}
static const struct arch_trap_frame *syscall_user_frame(struct kernel_task *task)
{
#if defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64)
#if defined(BOAROS_ARCH_AARCH64)
    if (!task || !task->arch.user_mode) return NULL;
#endif
    return task && arch_current_thread_get()==task?
        (const void *)(task->stack_high-sizeof(struct arch_trap_frame)):NULL;
#else
    (void)task;
    return NULL;
#endif
}
uint64_t bpf_runtime_run(struct kernel_bpf_program *p,struct kernel_task *task,void *context,
    uint32_t context_size,const struct kernel_bpf_packet *packet,uint64_t cookie)
{
    const struct arch_trap_frame *frame=NULL;
    if(p->type==BPF_TRACEPOINT && context_size>=sizeof(struct kernel_trace_entry)){
        unsigned type=((const struct kernel_trace_entry *)context)->type;
        if(type==KERNEL_TRACE_SYS_ENTER || type==KERNEL_TRACE_SYS_EXIT)
            frame=syscall_user_frame(task);
    }
    return run_program(p,task,context,context_size,packet,cookie,0,frame);
}
uint64_t bpf_runtime_run_raw(struct kernel_bpf_program *p,struct kernel_task *task,uint64_t args[2],
    size_t registers_size,uint64_t cookie)
{
    return run_program(p,task,args,2*sizeof(*args),NULL,cookie,registers_size,syscall_user_frame(task));
}
static unsigned perf_callchain(struct bpf_perf *event, struct kernel_task *task,
    const struct arch_trap_frame *frame, uint64_t pc, int user, uint64_t *words)
{
    const uint64_t kernel_context = (uint64_t)-128;
    const uint64_t user_context = (uint64_t)-512;
#if defined(BOAROS_ARCH_AARCH64)
    unsigned count = 0;
    unsigned remaining = event->sample_max_stack ? event->sample_max_stack : BPF_STACK_DEPTH_MAX;
    if (!user) {
        if (!(event->sample_flags & BPF_PERF_EXCLUDE_CALLCHAIN_KERNEL)) {
            words[1 + count++] = kernel_context;
            words[1 + count++] = pc;
            --remaining;
        }
        frame = syscall_user_frame(task);
    }
    if (remaining && !(event->sample_flags & BPF_PERF_EXCLUDE_CALLCHAIN_USER)) {
        unsigned nr = walk_user_stack(task, frame, words + count + 2, remaining, 0);
        if (nr) {
            words[1 + count++] = user_context;
            count += nr;
        }
    }
    words[0] = count;
    return count + 1;
#else
    (void)event;
    words[1] = user ? user_context : kernel_context;
    unsigned nr = user ? walk_user_stack(task, frame, words + 2, BPF_STACK_DEPTH_MAX, 0) : 0;
    if (!nr) {
        words[2] = pc;
        nr = 1;
    }
    words[0] = nr + 1;
    return nr + 2;
#endif
}

void bpf_perf_sample_output(struct bpf_perf *event, struct kernel_task *task,
    const void *frame, uint64_t pc, int user, uint64_t time, uint64_t address)
{
    if(!__atomic_load_n(&event->ring,__ATOMIC_ACQUIRE))return;
    uint64_t basic_words[9];
    uint64_t *words = event->sample_words ? event->sample_words : basic_words;
    uint64_t type=event->sample_type;
    unsigned count=0,cpu=current_cpu();
    struct bpf_perf_record_id identity={.cpu=cpu,.time=time};
    if(type&BPF_PERF_IDENTIFIER)words[count++]=event->object.id;
    if(type&BPF_PERF_IP)words[count++]=pc;
    if(type&BPF_PERF_TID){
        if(task && !task->idle){
            const struct kernel_pid_registry *ns=event->metadata_namespace->registry;
            if (task->group_leader)
                identity.pid=(uint32_t)kernel_pid_number_in(task->group_leader->identities[KERNEL_PID_TGID].identity,ns);
            identity.tid=(uint32_t)kernel_pid_number_in(task->identities[KERNEL_PID_TID].identity,ns);
        }
        words[count++]=identity.pid|((uint64_t)identity.tid<<32);
    }
    if(type&BPF_PERF_TIME)words[count++]=time;
    if(type&BPF_PERF_ADDR)words[count++]=address;
    if(type&BPF_PERF_ID)words[count++]=event->object.id;
    if(type&BPF_PERF_STREAM_ID)words[count++]=event->object.id;
    if(type&BPF_PERF_CPU)words[count++]=cpu;
    if(type&BPF_PERF_PERIOD){
#if defined(BOAROS_ARCH_AARCH64)
        words[count++]=event->breakpoint?1:event->sample_period;
#else
        words[count++]=event->sample_period;
#endif
    }
    if (type & BPF_PERF_CALLCHAIN) count += perf_callchain(event, task, frame, pc, user, words + count);
    (void)bpf_perf_output(event,cpu,user?2:1,words,count,NULL,0,&identity);
}

#if defined(__riscv) || defined(__loongarch__)
void bpf_runtime_perf_sample(struct bpf_perf *event,struct kernel_bpf_program *program,
    struct kernel_task *task,const void *saved_frame,int user,uint64_t time,uint64_t cookie)
{
    const struct arch_trap_frame *frame=saved_frame;
    uint64_t pc=arch_frame_pc(frame);
    if(program){
        struct bpf_perf_context *context=(void *)event->sample_words;
        *context=(struct bpf_perf_context){.pc=pc,.period=event->sample_period};
        memcpy(context->regs,frame,sizeof(context->regs));
#if defined(__loongarch__)
        context->bad_address=frame->badv;
#endif
        if(!run_program(program,task,context,sizeof(*context),NULL,cookie,0,
            user?frame:NULL))return;
    }
    bpf_perf_sample_output(event, task, frame, pc, user, time, 0);
}
#endif
void bpf_runtime_packet_context(struct bpf_skb_context *context,const struct kernel_bpf_packet *packet)
{
    *context=(struct bpf_skb_context){.length=packet->length,.packet_type=packet->packet_type,
        .mark=packet->mark,.queue=packet->queue,
        .protocol=((packet->protocol&255)<<8)|(packet->protocol>>8),
        .vlan_present=packet->vlan_present,.vlan_tci=packet->vlan_tci,
        .vlan_protocol=((packet->vlan_protocol&255)<<8)|(packet->vlan_protocol>>8),
        .ingress_ifindex=packet->ingress_ifindex,.ifindex=packet->ifindex,.hash=packet->hash};
}
uint32_t kernel_bpf_filter(struct kernel_bpf_program *p,const struct kernel_bpf_packet *packet)
{
    struct bpf_skb_context context;
    bpf_runtime_packet_context(&context,packet);
    return (uint32_t)bpf_runtime_run(p,kernel_task_current(),&context,sizeof(context),packet,0);
}
