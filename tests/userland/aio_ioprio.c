#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/aio_abi.h>
#include <linux/bpf.h>
#include <linux/perf_event.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../../include/kernel/trace_events.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"AIO-IOPRIO FAIL line=%d %s errno=%d\n",__LINE__,#x,errno); exit(1); } } while (0)
enum { IOPRIO_WHO_PROCESS=1, IO_RT=1, IO_BE=2, IO_INVALID=7 };
enum { PRIO_SHIFT=13, HINT_SHIFT=3 };

static long submit(aio_context_t ctx,struct iocb *request)
{
    return syscall(SYS_io_submit,ctx,1,&request);
}

static void success(aio_context_t ctx,struct iocb *request,long expected)
{
    CHECK(submit(ctx,request)==1);
    struct io_event result;
    struct timespec timeout={2,0};
    CHECK(syscall(SYS_io_getevents,ctx,1,1,&result,&timeout)==1);
    CHECK(result.obj==(uintptr_t)request && result.data==request->aio_data &&
          result.res==expected && !result.res2);
}

static void rejected(aio_context_t ctx,struct iocb *request,int error)
{
    errno=0;
    CHECK(submit(ctx,request)==-1 && errno==error);
    struct io_event result;
    struct timespec timeout={0,0};
    CHECK(!syscall(SYS_io_getevents,ctx,0,1,&result,&timeout));
}

/* Same ELF on Linux exercises only the portable AIO ABI test.
 * BoarOS additionally exposes the numeric request tag in its trace ABI. */
#define INSN(c,d,s,o,i) ((struct bpf_insn){.code=c,.dst_reg=d,.src_reg=s,.off=o,.imm=i})

struct block_trace {
    int map, program, event;
};

static struct block_trace open_block_trace(const char *dir,const char *name)
{
    char path[160];
    snprintf(path,sizeof(path),"%s/events/block/%s/id",dir,name);
    FILE *id_file=fopen(path,"r");
    unsigned id;
    CHECK(id_file && fscanf(id_file,"%u",&id)==1 && !fclose(id_file));
    union bpf_attr attr={.map_type=BPF_MAP_TYPE_ARRAY,.key_size=4,.value_size=8,.max_entries=65536};
    struct block_trace trace;
    trace.map=syscall(SYS_bpf,BPF_MAP_CREATE,&attr,sizeof(attr));
    CHECK(trace.map>=0);
    _Static_assert(offsetof(struct kernel_trace_block_issue,ioprio)==32 &&
        offsetof(struct kernel_trace_block_complete,ioprio)==32 &&
        offsetof(struct kernel_trace_block_issue,rwbs)==34 &&
        offsetof(struct kernel_trace_block_complete,rwbs)==34,"block trace layout");
    const struct bpf_insn code[]={
        INSN(0x71,2,1,34,0),              /* rwbs[0] */
        INSN(0x55,2,0,10,'R'),
        INSN(0x69,2,1,32,0),              /* u16 ioprio */
        INSN(0x63,10,2,-4,0),
        INSN(0x18,1,1,0,trace.map),INSN(0,0,0,0,0),
        INSN(0xbf,2,10,0,0),INSN(0x07,2,0,0,-4),
        INSN(0x85,0,0,0,BPF_FUNC_map_lookup_elem),
        INSN(0x15,0,0,2,0),INSN(0xb7,1,0,0,1),INSN(0xdb,0,1,0,0),
        INSN(0xb7,0,0,0,0),INSN(0x95,0,0,0,0)
    };
    char log[4096]={0};
    attr=(union bpf_attr){.prog_type=BPF_PROG_TYPE_TRACEPOINT,
        .insn_cnt=sizeof(code)/sizeof(*code),.insns=(uintptr_t)code,.license=(uintptr_t)"GPL",
        .log_level=1,.log_size=sizeof(log),.log_buf=(uintptr_t)log};
    trace.program=syscall(SYS_bpf,BPF_PROG_LOAD,&attr,sizeof(attr));
    if (trace.program<0) fprintf(stderr,"%s\n",log);
    CHECK(trace.program>=0);
    struct perf_event_attr perf={.type=PERF_TYPE_TRACEPOINT,.size=sizeof(perf),.config=id,
        .sample_period=1,.sample_type=PERF_SAMPLE_RAW,.disabled=1};
    trace.event=syscall(SYS_perf_event_open,&perf,-1,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(trace.event>=0 && !ioctl(trace.event,PERF_EVENT_IOC_SET_BPF,trace.program) &&
        !ioctl(trace.event,PERF_EVENT_IOC_ENABLE,0));
    return trace;
}

static uint64_t trace_count(struct block_trace trace,uint32_t priority)
{
    uint64_t count=0;
    union bpf_attr attr={.map_fd=trace.map,.key=(uintptr_t)&priority,.value=(uintptr_t)&count};
    CHECK(!syscall(SYS_bpf,BPF_MAP_LOOKUP_ELEM,&attr,sizeof(attr)));
    return count;
}
static void close_trace(struct block_trace trace)
{
    CHECK(!close(trace.event) && !close(trace.program) && !close(trace.map));
}

static void test_priority_at_dispatch(aio_context_t ctx,int direct,const char *data,size_t page)
{
    char dir[]="/tmp/aio-ioprio-trace.XXXXXX";
    CHECK(mkdtemp(dir) && !mount("tracefs",dir,"tracefs",0,NULL));
    struct block_trace issue=open_block_trace(dir,"block_rq_issue");
    struct block_trace complete=open_block_trace(dir,"block_rq_complete");
    unsigned priority=(IO_BE<<PRIO_SHIFT)|(1<<HINT_SHIFT)|1;
    const unsigned inherited=(IO_BE<<PRIO_SHIFT)|2;
    const unsigned later=(IO_BE<<PRIO_SHIFT)|5;
    char *result=NULL;
    CHECK(!posix_memalign((void **)&result,page,2*page));
    struct iocb req={.aio_lio_opcode=IOCB_CMD_PREAD,.aio_fildes=direct,
        .aio_flags=IOCB_FLAG_IOPRIO,.aio_reqprio=priority,
        .aio_buf=(uintptr_t)result,.aio_nbytes=page};
    uint64_t i=trace_count(issue,priority), c=trace_count(complete,priority);
    success(ctx,&req,page);
    CHECK(!memcmp(result,data,page) && trace_count(issue,priority)>i &&
        trace_count(complete,priority)>c);

    /* Both requests take the caller's priority before the worker uses them.
     * CLASS_NONE selects the same default even with IOCB_FLAG_IOPRIO set. */
    CHECK(!syscall(SYS_ioprio_set,IOPRIO_WHO_PROCESS,0,inherited));
    struct iocb second=req;
    second.aio_reqprio=0;
    second.aio_buf=(uintptr_t)(result+page);
    req.aio_flags=0;
    struct iocb *batch[]={&req,&second};
    i=trace_count(issue,inherited);c=trace_count(complete,inherited);
    uint64_t new_i=trace_count(issue,later),new_c=trace_count(complete,later);
    memset(result,0,2*page);
    CHECK(syscall(SYS_io_submit,ctx,2,batch)==2);
    CHECK(!syscall(SYS_ioprio_set,IOPRIO_WHO_PROCESS,0,later));
    struct io_event results[2];
    struct timespec timeout={2,0};
    CHECK(syscall(SYS_io_getevents,ctx,2,2,results,&timeout)==2);
    CHECK(results[0].res==(ssize_t)page && results[1].res==(ssize_t)page &&
        !memcmp(result,data,page) && !memcmp(result+page,data,page) &&
        trace_count(issue,inherited)>=i+2 && trace_count(complete,inherited)>=c+2 &&
        trace_count(issue,later)==new_i && trace_count(complete,later)==new_c);
    i=trace_count(issue,later);c=trace_count(complete,later);
    success(ctx,&req,page);
    CHECK(trace_count(issue,later)>i && trace_count(complete,later)>c);
    i=trace_count(issue,0);c=trace_count(complete,0);
    CHECK(pread(direct,result,page,0)==(ssize_t)page && !memcmp(result,data,page) &&
        trace_count(issue,0)>i && trace_count(complete,0)>c);
    printf("AIO-IOPRIO TRACE PASS explicit=%#x captured=%#x later=%#x normal=0\n",
        priority,inherited,later);
    free(result);
    close_trace(complete);close_trace(issue);
    CHECK(!umount(dir) && !rmdir(dir));
}

static void unprivileged(int fd)
{
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        /* Inherit the readable descriptor, not the parent's AIO context. */
        CHECK(getuid()==0 && !setuid(65534) && geteuid()==65534);
        aio_context_t ctx=0;
        CHECK(!syscall(SYS_io_setup,8,&ctx));
        char byte=0;
        struct iocb req={.aio_lio_opcode=IOCB_CMD_PREAD,.aio_fildes=fd,
            .aio_buf=(uintptr_t)&byte,.aio_nbytes=1,.aio_flags=IOCB_FLAG_IOPRIO,
            .aio_reqprio=IO_RT<<PRIO_SHIFT};
        rejected(ctx,&req,EPERM);
        req.aio_fildes=UINT32_MAX;
        rejected(ctx,&req,EBADF);
        req.aio_fildes=fd;
        req.aio_reqprio=(IO_BE<<PRIO_SHIFT)|7;
        success(ctx,&req,1);
        CHECK(byte=='x' && !syscall(SYS_io_destroy,ctx));
        _exit(0);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(void)
{
    setvbuf(stdout,NULL,_IONBF,0);
    struct utsname uts;
    CHECK(!uname(&uts));
    printf("AIO-IOPRIO kernel=%s\n",uts.release);
    const size_t page=sysconf(_SC_PAGESIZE);
    char *data=NULL, *result=NULL;
    CHECK(!posix_memalign((void **)&data,page,page) &&
          !posix_memalign((void **)&result,page,page));
    memset(data,'x',page);
    char path[]="/tmp/aio-ioprio.XXXXXX";
    int fd=mkstemp(path);
    CHECK(fd>=0 && write(fd,data,page)==(ssize_t)page && !fsync(fd));
    int direct=open(path,O_RDONLY|O_DIRECT);
    CHECK(direct>=0 && !unlink(path));
    aio_context_t ctx=0;
    CHECK(!syscall(SYS_io_setup,8,&ctx));
    long task_priority=(IO_BE<<PRIO_SHIFT)|6;
    CHECK(!syscall(SYS_ioprio_set,IOPRIO_WHO_PROCESS,0,task_priority));
    struct iocb req={.aio_data=0x91,.aio_lio_opcode=IOCB_CMD_PREAD,.aio_fildes=fd,
        .aio_buf=(uintptr_t)result,.aio_nbytes=1,.aio_reqprio=(int16_t)(IO_INVALID<<PRIO_SHIFT)};
    success(ctx,&req,1);             /* The flag is required to interpret aio_reqprio. */
    CHECK(result[0]=='x');
    req.aio_flags=IOCB_FLAG_IOPRIO;
    rejected(ctx,&req,EINVAL);
    req.aio_reqprio=1;                /* NONE with a nonzero level. */
    rejected(ctx,&req,EINVAL);
    req.aio_reqprio=(IO_BE<<PRIO_SHIFT)|(2<<HINT_SHIFT);
    success(ctx,&req,1);
    CHECK(syscall(SYS_ioprio_get,IOPRIO_WHO_PROCESS,0)==task_priority);
    req.aio_fildes=direct;
    req.aio_nbytes=page;
    memset(result,0,page);
    success(ctx,&req,page);
    CHECK(!memcmp(result,data,page));
    req=(struct iocb){.aio_lio_opcode=IOCB_CMD_FDSYNC,.aio_fildes=fd,
       .aio_flags=IOCB_FLAG_IOPRIO,.aio_reqprio=(int16_t)(IO_INVALID<<PRIO_SHIFT)};
    success(ctx,&req,0);             /* FDSYNC does not interpret the RW priority. */
    size_t release_len=strlen(uts.release);
    if (release_len>=7 && !strcmp(uts.release+release_len-7,"-boaros"))
        test_priority_at_dispatch(ctx,direct,data,page);
    unprivileged(fd);
    CHECK(!syscall(SYS_io_destroy,ctx) && !close(direct) && !close(fd));
    free(result);free(data);
    puts("AIO-IOPRIO PASS: hint admission, error order, default, direct, and unprivileged RT");
    if (getpid()==1) reboot(RB_POWER_OFF);
    return 0;
}
