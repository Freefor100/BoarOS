#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <linux/filter.h>
#include <linux/perf_event.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(c) do {if(!(c)){fprintf(stderr,"BPF TRACE FAIL %d errno=%d: %s\n",__LINE__,errno,#c);exit(1);}}while(0)
#define I(c,d,s,o,i) ((struct bpf_insn){.code=c,.dst_reg=d,.src_reg=s,.off=o,.imm=i})
struct record {uint64_t count;int64_t first,second;};
static int bpf(unsigned cmd,union bpf_attr *a)
{
    size_t size=cmd==BPF_ENABLE_STATS?sizeof(a->enable_stats):sizeof(*a);
    return syscall(__NR_bpf,cmd,a,size);
}
static int make_map(void)
{
    union bpf_attr a={.map_type=BPF_MAP_TYPE_ARRAY,.key_size=4,.value_size=sizeof(struct record),.max_entries=1024};
    int fd=bpf(BPF_MAP_CREATE,&a);CHECK(fd>=0);return fd;
}
static struct record get(int map,uint32_t key)
{
    struct record r={0};union bpf_attr a={.map_fd=map,.key=(uintptr_t)&key,.value=(uintptr_t)&r};
    CHECK(!bpf(BPF_MAP_LOOKUP_ELEM,&a));return r;
}
static int program(int map,int enter)
{
    struct bpf_insn code[]={
        I(0xbf,6,1,0,0),I(0x85,0,0,0,14),I(0xbc,0,0,0,0),
        I(0x55,0,0,16,syscall(__NR_gettid)),
        I(0x61,1,6,8,0),I(0x63,10,1,-4,0),
        I(0x18,1,1,0,map),I(0,0,0,0,0),
        I(0xbf,2,10,0,0),I(0x07,2,0,0,-4),I(0x85,0,0,0,BPF_FUNC_map_lookup_elem),
        I(0x15,0,0,8,0),I(0xb7,1,0,0,1),I(0xdb,0,1,0,0),
        I(0x79,1,6,16,0),I(0x7b,0,1,8,0),
        I(0x79,1,6,24,0),I(0x7b,0,1,16,0),
        I(0xb7,0,0,0,0),I(0xb7,0,0,0,0),I(0x95,0,0,0,0)
    };
    if(enter!=1){code[16]=I(0x55,1,0,2,enter==2?0:-512);code[17]=I(0xb7,1,0,0,1);code[18]=I(0xdb,0,1,16,0);}
    if(enter==2)code[3]=I(0xb7,0,0,0,0);
    char log[8192]={0};union bpf_attr a={.prog_type=BPF_PROG_TYPE_TRACEPOINT,
        .insn_cnt=sizeof(code)/sizeof(code[0]),.insns=(uintptr_t)code,.license=(uintptr_t)"GPL",
        .log_level=1,.log_size=sizeof(log),.log_buf=(uintptr_t)log};
    int fd=bpf(BPF_PROG_LOAD,&a);if(fd<0)fprintf(stderr,"%s\n",log);CHECK(fd>=0);return fd;
}
static unsigned trace_id(const char *which)
{
    char path[160];snprintf(path,sizeof(path),"/sys/kernel/tracing/events/raw_syscalls/%s/id",which);
    FILE *f=fopen(path,"r");CHECK(f);unsigned id;CHECK(fscanf(f,"%u",&id)==1);fclose(f);return id;
}
static int perf(unsigned id,int pid,int cpu,int flags)
{
    struct perf_event_attr attr={.type=PERF_TYPE_TRACEPOINT,.size=sizeof(attr),.config=id,
        .sample_period=1,.sample_type=PERF_SAMPLE_RAW,.disabled=1,.wakeup_events=1};
    return syscall(__NR_perf_event_open,&attr,pid,cpu,-1,flags);
}
static int link_to(int prog,int event)
{
    union bpf_attr a={0};a.link_create.prog_fd=prog;a.link_create.target_fd=event;
    a.link_create.attach_type=BPF_PERF_EVENT;a.link_create.perf_event.bpf_cookie=0x12345678;
    int fd=bpf(BPF_LINK_CREATE,&a);CHECK(fd>=0);return fd;
}
static void cookie_test(unsigned event_id)
{
    int map=make_map();
    struct bpf_insn code[]={
        I(0xbf,6,1,0,0),I(0x62,10,0,-4,0),I(0x18,1,1,0,map),I(0,0,0,0,0),
        I(0xbf,2,10,0,0),I(0x07,2,0,0,-4),I(0x85,0,0,0,1),I(0x15,0,0,5,0),
        I(0xbf,7,0,0,0),I(0xbf,1,6,0,0),I(0x85,0,0,0,174),I(0x7b,7,0,0,0),
        I(0xb7,0,0,0,0),I(0x95,0,0,0,0)
    };
    union bpf_attr a={.prog_type=BPF_PROG_TYPE_TRACEPOINT,.insn_cnt=sizeof(code)/sizeof(code[0]),
        .insns=(uintptr_t)code,.license=(uintptr_t)"GPL"};
    int prog=bpf(BPF_PROG_LOAD,&a);CHECK(prog>=0);
    int event=perf(event_id,0,-1,PERF_FLAG_FD_CLOEXEC);CHECK(event>=0);
    int link=link_to(prog,event);CHECK(get(map,0).count==0x12345678);
    close(link);close(event);event=perf(event_id,0,-1,0);CHECK(event>=0);
    CHECK(!ioctl(event,PERF_EVENT_IOC_SET_BPF,prog));CHECK(get(map,0).count==0);
    close(event);close(prog);close(map);
}
static void enable(int fd){CHECK(!ioctl(fd,PERF_EVENT_IOC_ENABLE,0));}
static void disable(int fd){CHECK(!ioctl(fd,PERF_EVENT_IOC_DISABLE,0));}
static volatile sig_atomic_t interrupted;
static void handler(int sig){(void)sig;interrupted=1;}
static int load_program(unsigned type,const struct bpf_insn *code,unsigned count)
{
    char log[8192]={0};
    union bpf_attr a={.prog_type=type,.insn_cnt=count,.insns=(uintptr_t)code,
        .license=(uintptr_t)"GPL",.log_level=1,.log_size=sizeof(log),.log_buf=(uintptr_t)log};
    int fd=bpf(BPF_PROG_LOAD,&a);
    if(fd<0)fprintf(stderr,"%s\n",log);
    CHECK(fd>=0);
    return fd;
}
static int open_raw(int fd,const char *name,uint64_t cookie)
{
    union bpf_attr a={0};
    /* Native raw_tracepoint: name, prog_fd, padding, cookie. */
    uint64_t attr[]={ (uintptr_t)name,(uint32_t)fd,cookie };
    memcpy(&a,attr,sizeof(attr));
    return bpf(BPF_RAW_TRACEPOINT_OPEN,&a);
}
static void raw_syscall_test(int number,int result)
{
#if defined(__loongarch__)
    enum { ORIG_A0=256 };
#else
    enum { ORIG_A0=280 };
#endif
    int map=make_map();
    for(int enter=1;enter>=0;enter--){
        struct bpf_insn code[]={
            I(0xbf,6,1,0,0),I(0x79,1,6,8,0),I(0x55,1,0,19,enter?number:result),
            I(0x79,3,6,0,0),I(0x07,3,0,0,ORIG_A0),
            I(0xbf,1,10,0,0),I(0x07,1,0,0,-16),I(0xb7,2,0,0,8),
            I(0x85,0,0,0,BPF_FUNC_probe_read_kernel),I(0x55,0,0,12,0),
            I(0x79,8,10,-16,0),I(0x55,8,0,10,123),
            I(0x62,10,0,-4,enter),I(0x18,1,1,0,map),I(0,0,0,0,0),
            I(0xbf,2,10,0,0),I(0x07,2,0,0,-4),I(0x85,0,0,0,1),
            I(0x15,0,0,3,0),I(0xb7,1,0,0,1),I(0xdb,0,1,0,0),
            I(0x7b,0,8,8,0),I(0xb7,0,0,0,0),I(0x95,0,0,0,0)
        };
        int fd=load_program(BPF_PROG_TYPE_RAW_TRACEPOINT,code,sizeof(code)/sizeof(*code));
        CHECK(open_raw(fd,"boaros_nonexistent_event",0)==-1 && errno==ENOENT);
        CHECK(open_raw(fd,(void *)1,0)==-1 && errno==EFAULT);
        const char *name=enter?"sys_enter":"sys_exit";
        int link=open_raw(fd,name,0x4567);CHECK(link>=0 && fcntl(link,F_GETFD)&FD_CLOEXEC);
        char link_name[32]={0};
        struct bpf_link_info info;
        memset(&info,0,sizeof(info));
        info.raw_tracepoint.tp_name=(uintptr_t)link_name;
        info.raw_tracepoint.tp_name_len=sizeof(link_name);
        union bpf_attr query={.info={.bpf_fd=link,.info_len=sizeof(info),.info=(uintptr_t)&info}};
        CHECK(!syscall(__NR_bpf,BPF_OBJ_GET_INFO_BY_FD,&query,sizeof(query.info)));
        CHECK(info.type==BPF_LINK_TYPE_RAW_TRACEPOINT && !strcmp(name,link_name));
        CHECK(info.raw_tracepoint.tp_name_len==strlen(name)+1);
        int duplicate=dup(link);CHECK(duplicate>=0);close(link);close(fd);
        long value=syscall(number,123,456);
        CHECK(result<0?(value==-1 && errno==-result):value==result);
        CHECK(get(map,enter).count==1 && get(map,enter).first==123);
        close(duplicate);
        value=syscall(number,123,456);
        CHECK(result<0?(value==-1 && errno==-result):value==result);
        CHECK(get(map,enter).count==1);
    }
    close(map);
}

static void raw_test(void)
{
    struct bpf_insn extra[]={I(0x79,0,1,16,0),I(0x95,0,0,0,0)};
    int fd=load_program(BPF_PROG_TYPE_RAW_TRACEPOINT,extra,sizeof(extra)/sizeof(*extra));
    CHECK(open_raw(fd,"sys_enter",0)==-1 && errno==EINVAL);
    close(fd);
    raw_syscall_test(1000,-ENOSYS);
    raw_syscall_test(__NR_getpid,(int)syscall(__NR_getpid));
    raw_syscall_test(__NR_gettid,(int)syscall(__NR_gettid));
}

static void filtered_getpid(unsigned enter_id)
{
    int event=perf(enter_id,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(event>=0);
    enable(event);
    pid_t child=fork();
    CHECK(child>=0);
    if(!child){
        struct sock_filter code[]={
            BPF_STMT(BPF_LD|BPF_W|BPF_ABS,0),
            BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,__NR_getpid,0,1),
            BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|EPERM),
            BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW)
        };
        struct sock_fprog filter={.len=sizeof(code)/sizeof(*code),.filter=code};
        CHECK(!prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0));
        CHECK(!syscall(__NR_seccomp,SECCOMP_SET_MODE_FILTER,0,&filter));
        CHECK(syscall(__NR_getpid)==-1 && errno==EPERM);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(event);
}
static uint64_t program_runs(int fd)
{
    struct bpf_prog_info info={0};
    union bpf_attr a={.info={.bpf_fd=fd,.info_len=sizeof(info),.info=(uintptr_t)&info}};
    CHECK(!syscall(__NR_bpf,BPF_OBJ_GET_INFO_BY_FD,&a,sizeof(a.info)));
    return info.run_cnt;
}
static void test_run(int fd)
{
    union bpf_attr a={.test={.prog_fd=fd}};
    CHECK(!bpf(BPF_PROG_TEST_RUN,&a) && a.test.retval==73);
}
static void stats_test(void)
{
    struct bpf_insn code[]={I(0xb7,0,0,0,73),I(0x95,0,0,0,0)};
    int fd=load_program(BPF_PROG_TYPE_RAW_TRACEPOINT,code,sizeof(code)/sizeof(*code));
    test_run(fd);CHECK(!program_runs(fd));
    union bpf_attr a={.enable_stats={.type=BPF_STATS_RUN_TIME}};
    int stats=bpf(BPF_ENABLE_STATS,&a),other=bpf(BPF_ENABLE_STATS,&a);
    CHECK(stats>=0 && other>=0 && fcntl(stats,F_GETFD)&FD_CLOEXEC);
    int alias=dup(stats);CHECK(alias>=0);close(stats);
    test_run(fd);CHECK(program_runs(fd)==1);
    close(alias);test_run(fd);CHECK(program_runs(fd)==2);
    close(other);test_run(fd);CHECK(program_runs(fd)==2);
    struct rlimit saved;
    CHECK(!getrlimit(RLIMIT_NOFILE,&saved));
    struct rlimit reduced={.rlim_max=saved.rlim_max};
    CHECK(!setrlimit(RLIMIT_NOFILE,&reduced));
    CHECK(bpf(BPF_ENABLE_STATS,&a)==-1 && errno==EMFILE);
    CHECK(!setrlimit(RLIMIT_NOFILE,&saved));
    test_run(fd);CHECK(program_runs(fd)==2);
    close(fd);
}
static void queue_stack_test(void)
{
    for(unsigned type=BPF_MAP_TYPE_QUEUE;type<=BPF_MAP_TYPE_STACK;type++){
        union bpf_attr create={.map_type=type,.value_size=8,.max_entries=2};
        int map=bpf(BPF_MAP_CREATE,&create);CHECK(map>=0);
        uint64_t value=1;
        union bpf_attr op={.map_fd=map,.value=(uintptr_t)&value};
        CHECK(!bpf(BPF_MAP_UPDATE_ELEM,&op));value=2;
        CHECK(!bpf(BPF_MAP_UPDATE_ELEM,&op));value=3;
        CHECK(bpf(BPF_MAP_UPDATE_ELEM,&op)==-1 && errno==E2BIG);
        op.flags=BPF_EXIST;CHECK(!bpf(BPF_MAP_UPDATE_ELEM,&op));op.flags=0;
        CHECK(!bpf(BPF_MAP_LOOKUP_ELEM,&op));
        CHECK(value==(type==BPF_MAP_TYPE_QUEUE?2:3));
        op.value=1;
        CHECK(bpf(BPF_MAP_LOOKUP_AND_DELETE_ELEM,&op)==-1 && errno==EFAULT);
        struct bpf_insn pop[]={
            I(0x18,1,1,0,map),I(0,0,0,0,0),I(0xbf,2,10,0,0),
            I(0x07,2,0,0,-8),I(0x85,0,0,0,BPF_FUNC_map_pop_elem),
            I(0x79,0,10,-8,0),I(0x95,0,0,0,0),
        };
        int prog=load_program(BPF_PROG_TYPE_RAW_TRACEPOINT,pop,sizeof(pop)/sizeof(*pop));
        union bpf_attr run={.test={.prog_fd=prog}};
        CHECK(!bpf(BPF_PROG_TEST_RUN,&run) && run.test.retval==(type==BPF_MAP_TYPE_QUEUE?3:2));
        CHECK(!bpf(BPF_PROG_TEST_RUN,&run) && !run.test.retval);
        op.value=(uintptr_t)&value;
        CHECK(bpf(BPF_MAP_LOOKUP_ELEM,&op)==-1 && errno==ENOENT);
        close(prog);close(map);
    }
}
static unsigned event_id(const char *name)
{
    char path[160];
    snprintf(path,sizeof(path),"/sys/kernel/tracing/events/%s/id",name);
    FILE *f=fopen(path,"r");
    unsigned id;
    CHECK(f && fscanf(f,"%u",&id)==1);
    fclose(f);
    return id;
}
static void kernel_events(void)
{
    struct bpf_insn code[]={I(0xb7,0,0,0,1),I(0x95,0,0,0,0)};
    int program_fd=load_program(BPF_PROG_TYPE_TRACEPOINT,code,sizeof(code)/sizeof(*code));
    const char *names[]={"sched/sched_wakeup","sched/sched_switch","block/block_rq_issue",
        "block/block_rq_complete"};
    int event_fds[4],links[4];
    for(unsigned i=0;i<4;i++){
        event_fds[i]=perf(event_id(names[i]),-1,0,PERF_FLAG_FD_CLOEXEC);
        CHECK(event_fds[i]>=0);
        links[i]=link_to(program_fd,event_fds[i]);
        enable(event_fds[i]);
    }
    cpu_set_t cpu;
    CPU_ZERO(&cpu);CPU_SET(0,&cpu);
    CHECK(!sched_setaffinity(0,sizeof(cpu),&cpu));
    int ready[2],release[2];
    CHECK(!pipe(ready) && !pipe(release));
    pid_t child=fork();CHECK(child>=0);
    if(!child){
        size_t n=1;
        char byte;
        CHECK(write(ready[1],"x",n)==1);
        CHECK(read(release[0],&byte,n)==1);
        _exit(byte!='X');
    }
    char byte;
    CHECK(read(ready[0],&byte,1)==1);
    int fd=open("/tmp/bpf-trace-write",O_RDWR|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
    CHECK(fd>=0);
    unsigned char data[16384];
    memset(data,37,sizeof(data));
    CHECK(write(fd,data,sizeof(data))==(ssize_t)sizeof(data));
    CHECK(!fsync(fd));close(fd);
    fd=open("/tmp/bpf-trace-write",O_RDONLY|O_DIRECT|O_CLOEXEC);
    void *aligned;
    CHECK(fd>=0 && !posix_memalign(&aligned,sizeof(data),sizeof(data)));
    CHECK(pread(fd,aligned,sizeof(data),0)==(ssize_t)sizeof(data));
    CHECK(!memcmp(aligned,data,sizeof(data)));
    free(aligned);close(fd);
    CHECK(!unlink("/tmp/bpf-trace-write"));
    CHECK(write(release[1],"X",1)==1);
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(ready[0]);close(ready[1]);close(release[0]);close(release[1]);
    for(unsigned i=0;i<4;i++){
        uint64_t count=0;
        CHECK(read(event_fds[i],&count,sizeof(count))==sizeof(count));
        printf("BPF EVENT %s CPU0 count=%llu\n",names[i],(unsigned long long)count);
        CHECK(count);
        close(links[i]);close(event_fds[i]);
    }
    close(program_fd);
}
int main(int argc,char **argv)
{
    if(argc>1)return 0;
    long pid=syscall(__NR_getpid),tid=syscall(__NR_gettid);
    unsigned enter_id=trace_id("sys_enter"),exit_id=trace_id("sys_exit");
    int imap=make_map(),omap=make_map(),iprog=program(imap,1),oprog=program(omap,0);
    int in=perf(enter_id,0,-1,0),out=perf(exit_id,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(in>=0 && out>=0);CHECK(!(fcntl(in,F_GETFD)&FD_CLOEXEC));CHECK(fcntl(out,F_GETFD)&FD_CLOEXEC);
    CHECK(!ioctl(in,PERF_EVENT_IOC_SET_BPF,iprog));int link=link_to(oprog,out);
    enable(in);enable(out);
    for(int i=0;i<64;i++)CHECK(syscall(__NR_getpgid,0)>=0);
    for(int i=0;i<7;i++)CHECK(syscall(__NR_getpid,123,456)==pid);
    CHECK(syscall(__NR_gettid,789,456)==tid);
    CHECK(syscall(1000,123,456)==-1 && errno==ENOSYS);
    disable(in);disable(out);
    struct record a=get(imap,__NR_getpgid),b=get(omap,__NR_getpgid);
    CHECK(a.count==64 && a.first==0 && b.count==64 && b.first>=0);
    a=get(imap,__NR_getpid);b=get(omap,__NR_getpid);
    CHECK(a.count==7 && a.first==123 && a.second==456 && b.count==7 && b.first==pid);
    a=get(imap,__NR_gettid);b=get(omap,__NR_gettid);
    CHECK(a.count==1 && a.first==789 && a.second==456 && b.count==1 && b.first==tid);
    a=get(imap,1000);b=get(omap,1000);CHECK(a.count==1 && a.first==123 && a.second==456);
    CHECK(b.count==1 && b.first==-ENOSYS);
    CHECK(syscall(__NR_getpgid,0)>=0);CHECK(get(imap,__NR_getpgid).count==65);
    enable(in);enable(out);
    /* The child waits for the actual read entry observed by BPF before it
     * sends the signal. A pending signal before sleep is also a valid edge. */
    int pipefd[2];CHECK(!pipe(pipefd));
    struct sigaction sa={.sa_handler=handler};sigemptyset(&sa.sa_mask);CHECK(!sigaction(SIGUSR1,&sa,NULL));
    pid_t parent=getpid(),child=fork();CHECK(child>=0);
    if(!child){
        while(!get(imap,__NR_read).count)sched_yield();
        CHECK(!kill(parent,SIGUSR1));_exit(0);
    }
    char byte;CHECK(read(pipefd[0],&byte,1)==-1 && errno==EINTR && interrupted);
    int status;CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    b=get(omap,__NR_read);
    CHECK(b.count==2 && b.first==-EINTR && b.second==1);
    close(pipefd[0]);close(pipefd[1]);
    /* Closing the perf FD preserves a modern link, but closing the legacy
     * perf FD stops its program even while the program FD stays open. */
    close(in);close(out);CHECK(syscall(__NR_getpgid,0)>=0);
    CHECK(get(imap,__NR_getpgid).count==65 && get(omap,__NR_getpgid).count==66);
    union bpf_attr detach={0};detach.link_detach.link_fd=link;
    CHECK(bpf(BPF_LINK_DETACH,&detach)==-1 && errno==EOPNOTSUPP);close(link);
    CHECK(syscall(__NR_getpgid,0)>=0);CHECK(get(omap,__NR_getpgid).count==66);
    close(iprog);close(oprog);close(imap);close(omap);
    /* A shared tracepoint program sees the real child clone return and the
     * successful exec return. Neither terminating exit call has an exit event. */
    int fmap=make_map(),fprog=program(fmap,2),fevent=perf(exit_id,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(fevent>=0 && !ioctl(fevent,PERF_EVENT_IOC_SET_BPF,fprog));enable(fevent);
    child=syscall(__NR_clone,SIGCHLD,0,0,0,0);CHECK(child>=0);
    if(!child){execl(argv[0],argv[0],"exec-child",NULL);_exit(127);}
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    b=get(fmap,__NR_clone);CHECK(b.count==2 && b.second==1);
    b=get(fmap,__NR_execve);CHECK(b.count==1 && b.first==0 && b.second==1);
    CHECK(!get(fmap,__NR_exit).count && !get(fmap,__NR_exit_group).count);
    close(fevent);close(fprog);close(fmap);
    cookie_test(enter_id);
    raw_test();filtered_getpid(enter_id);stats_test();queue_stack_test();kernel_events();
    puts("BPF TRACE PASS formatted/raw syscalls, register snapshots, link lifetime, stats, maps and kernel events");
    return 0;
}
