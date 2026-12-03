#define _GNU_SOURCE
#include <errno.h>
#include <linux/bpf.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if(!(x)){fprintf(stderr,"BPF sampling line %d: %s (errno=%d)\n",__LINE__,#x,errno);exit(1);} } while(0)
#define I(c,d,s,o,i) { .code=(c),.dst_reg=(d),.src_reg=(s),.off=(o),.imm=(i) }
#define MAP(d,fd) I(0x18,d,1,0,fd), I(0,0,0,0,0)
#define EXIT I(0x95,0,0,0,0)

static int bpf(unsigned command,union bpf_attr *attr)
{ return (int)syscall(SYS_bpf,command,attr,sizeof(*attr)); }
static int create_map(unsigned type,unsigned value,unsigned count)
{
    union bpf_attr attr={.map_type=type,.key_size=4,.value_size=value,.max_entries=count};
    int fd=bpf(BPF_MAP_CREATE,&attr);CHECK(fd>=0);return fd;
}
static int element(int map,unsigned command,uint32_t index,void *value)
{
    union bpf_attr attr={.map_fd=(uint32_t)map,.key=(uintptr_t)&index,.value=(uintptr_t)value};
    return bpf(command,&attr);
}
static int load(unsigned type,struct bpf_insn *insns,unsigned n)
{
    char log[8192]={0};
    union bpf_attr attr={.prog_type=type,.insn_cnt=n,.insns=(uintptr_t)insns,
        .license=(uintptr_t)"GPL",.log_level=1,.log_buf=(uintptr_t)log,.log_size=sizeof(log)};
    int fd=bpf(BPF_PROG_LOAD,&attr);
    if(fd<0)fprintf(stderr,"%s\n",log);
    CHECK(fd>=0);
    return fd;
}
static unsigned run(int fd)
{
    unsigned char packet[64]={0};
    union bpf_attr attr={0};
    attr.test.prog_fd=(uint32_t)fd;attr.test.data_in=(uintptr_t)packet;
    attr.test.data_size_in=sizeof(packet);attr.test.repeat=1;
    CHECK(!bpf(BPF_PROG_TEST_RUN,&attr));
    return attr.test.retval;
}
static void tail_calls(void)
{
    int slots=create_map(BPF_MAP_TYPE_PROG_ARRAY,4,1);
    int counts=create_map(BPF_MAP_TYPE_ARRAY,8,1);
    struct bpf_insn code[]={
        I(0xbf,6,1,0,0),MAP(1,counts),I(0x62,10,0,-4,0),I(0xbf,2,10,0,0),
        I(0x07,2,0,0,-4),I(0x85,0,0,0,1),I(0x15,0,0,2,0),I(0xb7,1,0,0,1),
        I(0xdb,0,1,0,0),I(0xbf,1,6,0,0),MAP(2,slots),I(0xb7,3,0,0,0),
        I(0x85,0,0,0,12),I(0xb7,0,0,0,71),EXIT
    };
    int self=load(BPF_PROG_TYPE_SOCKET_FILTER,code,sizeof(code)/sizeof(code[0]));
    CHECK(run(self)==71);
    uint64_t counter=0;
    CHECK(!element(counts,BPF_MAP_LOOKUP_ELEM,0,&counter) && counter==1);
    CHECK(!element(slots,BPF_MAP_UPDATE_ELEM,0,&self));
    uint32_t slot_id=0;
    CHECK(!element(slots,BPF_MAP_LOOKUP_ELEM,0,&slot_id) && slot_id);
    counter=0;
    CHECK(!element(counts,BPF_MAP_UPDATE_ELEM,0,&counter));
    CHECK(run(self)==71);
    CHECK(!element(counts,BPF_MAP_LOOKUP_ELEM,0,&counter) && counter==34);
    struct bpf_insn ret[]={I(0xb7,0,0,0,39),EXIT};
    int target=load(BPF_PROG_TYPE_SOCKET_FILTER,ret,2);
    CHECK(!element(slots,BPF_MAP_UPDATE_ELEM,0,&target));
    CHECK(!close(target) && run(self)==39);
    CHECK(!element(slots,BPF_MAP_DELETE_ELEM,0,NULL) && run(self)==71);
    CHECK(!element(slots,BPF_MAP_UPDATE_ELEM,0,&self));
    CHECK(!close(self) && !close(slots) && !close(counts));
    puts("BPF TAIL CALL PASS");
}
static uint64_t monotonic_ns(void)
{
    struct timespec time;
    CHECK(!clock_gettime(CLOCK_MONOTONIC,&time));
    return (uint64_t)time.tv_sec*1000000000U+(uint64_t)time.tv_nsec;
}
static __attribute__((noinline)) uint64_t spin(uint64_t seed)
{
    for(unsigned i=0;i<8192;i++) { seed=seed*13+17; __asm__ volatile("" : "+r"(seed)); }
    return seed;
}
static __attribute__((noinline)) uint64_t drive(unsigned ms)
{
    uint64_t start=monotonic_ns(),v=1;
    while(monotonic_ns()-start<(uint64_t)ms*1000000U)v=spin(v);
    return v;
}
static void test_sample(void)
{
    cpu_set_t set;CPU_ZERO(&set);CPU_SET(0,&set);
    CHECK(!sched_setaffinity(0,sizeof(set),&set));
    struct perf_event_attr attr={.type=PERF_TYPE_SOFTWARE,.size=sizeof(attr),
        .config=PERF_COUNT_SW_BPF_OUTPUT,.sample_period=1,.sample_type=PERF_SAMPLE_RAW,.wakeup_events=1};
    int output=(int)syscall(SYS_perf_event_open,&attr,-1,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(output>=0);
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    struct perf_event_mmap_page *out=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_SHARED,output,0);
    CHECK(out!=MAP_FAILED);
    int outputs=create_map(BPF_MAP_TYPE_PERF_EVENT_ARRAY,4,1);
    int stacks=create_map(BPF_MAP_TYPE_STACK_TRACE,8*sizeof(uint64_t),16);
    CHECK(!element(outputs,BPF_MAP_UPDATE_ELEM,0,&output));
    struct bpf_insn code[]={
        I(0xbf,6,1,0,0),MAP(2,stacks),I(0xb7,3,0,0,BPF_F_USER_STACK),I(0x85,0,0,0,27),
        I(0x63,10,0,-4,0),I(0xbf,1,6,0,0),MAP(2,outputs),I(0xb7,3,0,0,0),I(0xbf,4,10,0,0),
        I(0x07,4,0,0,-4),I(0xb7,5,0,0,4),I(0x85,0,0,0,25),I(0xb7,0,0,0,1),EXIT
    };
    int prog=load(BPF_PROG_TYPE_PERF_EVENT,code,sizeof(code)/sizeof(code[0]));
    attr=(struct perf_event_attr){.type=PERF_TYPE_SOFTWARE,.size=sizeof(attr),
        .config=PERF_COUNT_SW_CPU_CLOCK,.sample_period=2000000,.disabled=1,.exclude_kernel=1,
        .sample_type=PERF_SAMPLE_IP|PERF_SAMPLE_TID|PERF_SAMPLE_CPU|PERF_SAMPLE_CALLCHAIN,
        .wakeup_events=1};
    int sample=(int)syscall(SYS_perf_event_open,&attr,0,-1,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(sample>=0 && !ioctl(sample,PERF_EVENT_IOC_SET_BPF,prog));
    struct perf_event_mmap_page *samples=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_SHARED,sample,0);
    CHECK(samples!=MAP_FAILED && !ioctl(sample,PERF_EVENT_IOC_ENABLE,0));
    volatile uint64_t value=drive(45);
    (void)value;
    CHECK(!ioctl(sample,PERF_EVENT_IOC_DISABLE,0));
    uint64_t end=__atomic_load_n(&samples->data_head,__ATOMIC_ACQUIRE);
    CHECK(end && end<=page && samples->data_offset==page && samples->data_size==page);
    const struct perf_event_header *record=(const void *)((const char *)samples+page);
    CHECK(record->type==PERF_RECORD_SAMPLE && record->size>=48);
    const uint64_t *words=(const void *)(record+1);
    CHECK(words[0] && (uint32_t)words[1]==(uint32_t)getpid() && !words[2] && words[3]>=2);
    CHECK(__atomic_load_n(&out->data_head,__ATOMIC_ACQUIRE)>=16);
    const struct perf_event_header *raw=(const void *)((const char *)out+page);
    CHECK(raw->type==PERF_RECORD_SAMPLE && raw->size>=16);
    const uint32_t *payload=(const void *)(raw+1);
    CHECK(payload[0]>=4);
    uint64_t pcs[8]={0};
    CHECK(!element(stacks,BPF_MAP_LOOKUP_ELEM,payload[1],pcs) && pcs[0]);
    value=drive(12);
    CHECK(end==__atomic_load_n(&samples->data_head,__ATOMIC_ACQUIRE));
    if(sysconf(_SC_NPROCESSORS_ONLN)>1){
        __atomic_store_n(&samples->data_tail,end,__ATOMIC_RELEASE);
        CHECK(!ioctl(sample,PERF_EVENT_IOC_ENABLE,0));
        value=drive(10);
        CPU_ZERO(&set);CPU_SET(1,&set);
        CHECK(!sched_setaffinity(0,sizeof(set),&set));
        value=drive(24);
        CHECK(!ioctl(sample,PERF_EVENT_IOC_DISABLE,0));
        uint64_t head=__atomic_load_n(&samples->data_head,__ATOMIC_ACQUIRE);
        CHECK(head>end && head<=page);
        int cpu0=0,cpu1=0;
        while(end<head) {
            record=(const void *)((const char *)samples+page+end);
            CHECK(record->type==PERF_RECORD_SAMPLE && record->size>=48 && record->size<=head-end);
            words=(const void *)(record+1);
            cpu0|=words[2]==0;
            cpu1|=words[2]==1;
            end+=record->size;
        }
        CHECK(cpu0 && cpu1);
        puts("BPF THREAD SAMPLE MIGRATION PASS");
    }
    CHECK(!close(sample) && !close(prog));
    CHECK(!munmap(samples,2*page) && !munmap(out,2*page));
    CHECK(!close(output) && !close(outputs) && !close(stacks));
    printf("BPF PERF AND USER STACK PASS (%llu)\n",(unsigned long long)value);
}
static void test_lost_samples(void)
{
    unsigned cpu=0;
    CHECK(syscall(SYS_getcpu,&cpu,NULL,NULL)==0);
    struct perf_event_attr perf={.type=PERF_TYPE_SOFTWARE,.size=sizeof(perf),
        .config=PERF_COUNT_SW_BPF_OUTPUT,.sample_period=1,.sample_type=PERF_SAMPLE_RAW};
    int fd=(int)syscall(SYS_perf_event_open,&perf,-1,cpu,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(fd>=0);
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    struct perf_event_mmap_page *ring=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    CHECK(ring!=MAP_FAILED);
    int outputs=create_map(BPF_MAP_TYPE_PERF_EVENT_ARRAY,4,cpu+1U);
    CHECK(!element(outputs,BPF_MAP_UPDATE_ELEM,cpu,&fd));
    struct bpf_insn code[]={
        MAP(2,outputs),I(0xb7,3,0,0,(int)cpu),I(0x62,10,0,-4,9),
        I(0xbf,4,10,0,0),I(0x07,4,0,0,-4),I(0xb7,5,0,0,4),I(0x85,0,0,0,25),
        I(0xb7,0,0,0,0),EXIT
    };
    int prog=load(BPF_PROG_TYPE_RAW_TRACEPOINT,code,sizeof(code)/sizeof(code[0]));
    union bpf_attr attr={0};
    attr.raw_tracepoint.name=(uintptr_t)"sys_enter";
    attr.raw_tracepoint.prog_fd=(uint32_t)prog;
    int link=bpf(BPF_RAW_TRACEPOINT_OPEN,&attr);
    CHECK(link>=0);
    for(size_t i=0;i<page/16+32;i++)CHECK(syscall(SYS_getpid)>0);
    uint64_t head=__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE);
    CHECK(head>=page-16 && head<=page);
    __atomic_store_n(&ring->data_tail,head,__ATOMIC_RELEASE);
    for(unsigned i=0;i<4;i++)CHECK(syscall(SYS_getpid)>0);
    CHECK(__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE)>head+24);
    const char *data=(const char *)ring+page;
    struct { struct perf_event_header header; uint64_t event_id,lost; } record;
    for(size_t i=0;i<sizeof(record);i++)
        ((char *)&record)[i]=data[(head+i)&(page-1U)];
    CHECK(record.header.type==PERF_RECORD_LOST && record.lost>0);
    CHECK(!close(link) && !close(prog) && !close(outputs));
    CHECK(!close(fd) && !munmap(ring,2*page));
    puts("BPF PERF RING FULL AND RECOVERY PASS");
}

int main(void)
{
    tail_calls();
    test_sample();
    test_lost_samples();
    puts("BPF SAMPLING PASS");
    return 0;
}
