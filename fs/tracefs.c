#include "bpf_fs.h"
#include <kernel/bpf.h>
#include <kernel/errno.h>
#include <kernel/trace_events.h>
#include <string.h>

struct trace_field {
    const char *declaration;
    size_t offset,size;
    int sign;
};
#define FIELD(type, member, declaration, sign) \
    {declaration,offsetof(struct type,member),sizeof(((struct type *)0)->member),sign}
static const struct trace_field common_fields[]={
    FIELD(kernel_trace_entry,type,"unsigned short common_type",0),
    FIELD(kernel_trace_entry,flags,"unsigned char common_flags",0),
    FIELD(kernel_trace_entry,preempt_count,"unsigned char common_preempt_count",0),
    FIELD(kernel_trace_entry,pid,"int common_pid",1),
};
static const struct trace_field sys_enter[]={
    FIELD(kernel_trace_sys_enter,id,"long id",1),
    FIELD(kernel_trace_sys_enter,args,"unsigned long args[6]",0),
};
static const struct trace_field sys_exit[]={
    FIELD(kernel_trace_sys_exit,id,"long id",1),
    FIELD(kernel_trace_sys_exit,ret,"long ret",1),
};
static const struct trace_field sched_wakeup[]={
    FIELD(kernel_trace_sched_wakeup,comm,"char comm[16]",1),
    FIELD(kernel_trace_sched_wakeup,pid,"int pid",1),
    FIELD(kernel_trace_sched_wakeup,prio,"int prio",1),
    FIELD(kernel_trace_sched_wakeup,target_cpu,"int target_cpu",1),
    FIELD(kernel_trace_sched_wakeup,event_ns,"uint64_t event_ns",0),
};
static const struct trace_field sched_switch[]={
    FIELD(kernel_trace_sched_switch,prev_comm,"char prev_comm[16]",1),
    FIELD(kernel_trace_sched_switch,prev_pid,"int prev_pid",1),
    FIELD(kernel_trace_sched_switch,prev_prio,"int prev_prio",1),
    FIELD(kernel_trace_sched_switch,prev_state,"long prev_state",1),
    FIELD(kernel_trace_sched_switch,next_comm,"char next_comm[16]",1),
    FIELD(kernel_trace_sched_switch,next_pid,"int next_pid",1),
    FIELD(kernel_trace_sched_switch,next_prio,"int next_prio",1),
    FIELD(kernel_trace_sched_switch,event_ns,"uint64_t event_ns",0),
};
static const struct trace_field block_rq_issue[]={
    FIELD(kernel_trace_block_issue,dev,"unsigned int dev",0),
    FIELD(kernel_trace_block_issue,sector,"uint64_t sector",0),
    FIELD(kernel_trace_block_issue,nr_sector,"unsigned int nr_sector",0),
    FIELD(kernel_trace_block_issue,bytes,"unsigned int bytes",0),
    FIELD(kernel_trace_block_issue,ioprio,"unsigned short ioprio",0),
    FIELD(kernel_trace_block_issue,rwbs,"char rwbs[10]",1),
    FIELD(kernel_trace_block_issue,comm,"char comm[16]",1),
    FIELD(kernel_trace_block_issue,cmd,"__data_loc char[] cmd",1),
    FIELD(kernel_trace_block_issue,event_ns,"uint64_t event_ns",0),
    FIELD(kernel_trace_block_issue,request_id,"uint64_t request_id",0),
};
static const struct trace_field block_rq_complete[]={
    FIELD(kernel_trace_block_complete,dev,"unsigned int dev",0),
    FIELD(kernel_trace_block_complete,sector,"uint64_t sector",0),
    FIELD(kernel_trace_block_complete,nr_sector,"unsigned int nr_sector",0),
    FIELD(kernel_trace_block_complete,error,"int error",1),
    FIELD(kernel_trace_block_complete,ioprio,"unsigned short ioprio",0),
    FIELD(kernel_trace_block_complete,rwbs,"char rwbs[10]",1),
    FIELD(kernel_trace_block_complete,cmd,"__data_loc char[] cmd",1),
    FIELD(kernel_trace_block_complete,event_ns,"uint64_t event_ns",0),
    FIELD(kernel_trace_block_complete,request_id,"uint64_t request_id",0),
};
#undef FIELD

struct trace_format {
    const struct trace_field *fields;
    unsigned count;
    const char *print;
};
#define FORMAT(fields, print) {fields,sizeof(fields)/sizeof((fields)[0]),print}
static const struct trace_format formats[KERNEL_TRACE_COUNT]={
    [KERNEL_TRACE_SYS_ENTER]=FORMAT(sys_enter,
        "\"NR %ld (%lx, %lx, %lx, %lx, %lx, %lx)\", REC->id, REC->args[0], REC->args[1], REC->args[2], REC->args[3], REC->args[4], REC->args[5]"),
    [KERNEL_TRACE_SYS_EXIT]=FORMAT(sys_exit,"\"NR %ld = %ld\", REC->id, REC->ret"),
    [KERNEL_TRACE_SCHED_WAKEUP]=FORMAT(sched_wakeup,"\"pid=%d target_cpu=%d\", REC->pid, REC->target_cpu"),
    [KERNEL_TRACE_SCHED_SWITCH]=FORMAT(sched_switch,"\"prev_pid=%d next_pid=%d\", REC->prev_pid, REC->next_pid"),
    [KERNEL_TRACE_BLOCK_ISSUE]=FORMAT(block_rq_issue,"\"sector=%llu bytes=%u\", REC->sector, REC->bytes"),
    [KERNEL_TRACE_BLOCK_COMPLETE]=FORMAT(block_rq_complete,"\"sector=%llu error=%d\", REC->sector, REC->error"),
};
#undef FORMAT
static char *text(char *out,const char *in)
{size_t n=strlen(in);memcpy(out,in,n);return out+n;}
static char *number(char *out,uint64_t n)
{char digits[20];unsigned count=0;do{digits[count++]=(char)('0'+n%10);n/=10;}while(n);while(count)*out++=digits[--count];return out;}
static char *write_field(char *out,const struct trace_field *field)
{
    out=text(out,"\tfield:");out=text(out,field->declaration);
    out=text(out,";\toffset:");out=number(out,field->offset);
    out=text(out,";\tsize:");out=number(out,field->size);
    out=text(out,";\tsigned:");out=number(out,field->sign);
    return text(out,";\n");
}
static size_t write_format(char *out,unsigned id)
{
    char *start=out;
    out=text(out,"name: ");out=text(out,kernel_trace_name(id));
    out=text(out,"\nID: ");out=number(out,id);out=text(out,"\nformat:\n");
    for(unsigned i=0;i<sizeof(common_fields)/sizeof(*common_fields);i++)
        out=write_field(out,&common_fields[i]);
    *out++='\n';
    for(unsigned i=0;i<formats[id].count;i++)out=write_field(out,&formats[id].fields[i]);
    out=text(out,"\nprint fmt: ");out=text(out,formats[id].print);*out++='\n';
    return (size_t)(out-start);
}
static int dropped_snapshot(uint64_t key,uint64_t generation,struct kernel_heap *heap,
    char **data,size_t *length)
{
    (void)key;(void)generation;
    if(kernel_heap_allocate(heap,21,(void **)data))return -KERNEL_ENOMEM;
    char *end=number(*data,kernel_bpf_trace_dropped());*end++='\n';
    *length=(size_t)(end-*data);
    return 0;
}
int kernel_tracefs_mount(struct kernel_heap *heap,uint64_t flags,struct kernel_vfs_mount **out)
{
    struct mount_workspace {
        struct bpf_fs_entry entries[5+3*(KERNEL_TRACE_COUNT-1)];
        char available[256];
        char format[KERNEL_TRACE_COUNT-1][1536];
        char ids[KERNEL_TRACE_COUNT-1][4];
    } *work;
    if(kernel_heap_allocate(heap,sizeof(*work),(void **)&work))return -KERNEL_ENOMEM;
    static const char *const classes[]={"raw_syscalls","sched","block"};
    unsigned count=0;
#define DIR(p,n) ((struct bpf_fs_entry){p,n,0,0,KERNEL_VFS_S_IFDIR|0555,0})
#define FILE(p,n,d,s) ((struct bpf_fs_entry){p,n,d,s,KERNEL_VFS_S_IFREG|0444,0})
    work->entries[count++]=FILE(1,"available_events",work->available,0);
    work->entries[count++]=DIR(1,"events");
    for(unsigned c=0;c<3;c++)work->entries[count++]=DIR(3,classes[c]);
    char *available=work->available;
    for(unsigned id=1;id<KERNEL_TRACE_COUNT;id++){
        unsigned category=(id-1)/2;
        char *id_text=work->ids[id-1],*format=work->format[id-1];
        char *end=number(id_text,id);*end++='\n';
        const char *name=kernel_trace_name(id);
        available=text(available,classes[category]);*available++=':';
        available=text(available,name);*available++='\n';
        uint64_t directory=count+2;
        work->entries[count++]=DIR(4+category,name);
        work->entries[count++]=FILE(directory,"id",id_text,(size_t)(end-id_text));
        work->entries[count++]=FILE(directory,"format",format,write_format(format,id));
    }
    work->entries[0].size=(size_t)(available-work->available);
#undef DIR
#undef FILE
    const struct bpf_fs_attribute attributes[]={{.parent=1,.name="dropped_events",
        .snapshot=dropped_snapshot}};
    int error=bpf_metadata_mount_attributes(heap,flags,0x74726163,work->entries,count,
        attributes,sizeof(attributes)/sizeof(*attributes),out);
    kernel_heap_release(heap,work);
    return error;
}
