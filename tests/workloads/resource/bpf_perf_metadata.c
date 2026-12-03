#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "perf metadata line %d: %s (errno=%d)\n", __LINE__, #x, errno); \
    exit(1); \
} } while (0)

enum { FORMAT_LOST = 1 << 4 };

struct record_identity {
    uint32_t pid, tid;
    uint64_t time, id, stream_id;
    uint32_t cpu, reserved;
    uint64_t identifier;
};

struct mapping_record {
    uint32_t pid, tid;
    uint64_t address, length, offset;
    uint32_t major, minor;
    uint64_t inode, generation;
    uint32_t prot, flags;
};

struct task_record {
    uint32_t pid, ppid, tid, ptid;
    uint64_t time;
};

static void secure_exec(const char *path,size_t page)
{
    int file=open(path,O_RDONLY|O_CLOEXEC);
    CHECK(file>=0 && !fchmod(file,04755) && !close(file));
    int start[2];
    CHECK(!pipe2(start,O_CLOEXEC));
    pid_t child=fork();
    CHECK(child>=0);
    if(!child){
        char token;
        close(start[1]);
        CHECK(read(start[0],&token,1)==1);
        CHECK(!setresuid(1000,1000,1000));
        CHECK(!prctl(PR_SET_NAME,"before-setuid",0,0,0));
        execl(path,path,"setuid-exec",NULL);
        _exit(127);
    }
    CHECK(!close(start[0]));
    struct perf_event_attr attr={.size=sizeof(attr),.type=PERF_TYPE_SOFTWARE,
        .config=PERF_COUNT_SW_DUMMY,.disabled=1,.comm=1,.comm_exec=1,.task=1,.exclude_kernel=1};
    int fd=(int)syscall(SYS_perf_event_open,&attr,child,-1,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(fd>=0);
    struct perf_event_mmap_page *ring=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    CHECK(ring!=MAP_FAILED && !ioctl(fd,PERF_EVENT_IOC_ENABLE,0));
    CHECK(write(start[1],"x",1)==1 && !close(start[1]));
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    uint64_t end=__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE);
    CHECK(end && end<=ring->data_size);
    unsigned previous=0;
    for(uint64_t at=0;at<end;){
        const unsigned char *data=(const unsigned char *)ring+ring->data_offset+at;
        struct perf_event_header header;
        memcpy(&header,data,sizeof(header));
        CHECK(header.size>=sizeof(header) && header.size<=end-at);
        if(header.type==PERF_RECORD_COMM){
            CHECK(header.size>sizeof(header)+2*sizeof(uint32_t));
            const char *name=(const char *)data+sizeof(header)+2*sizeof(uint32_t);
            CHECK(memchr(name,0,header.size-(name-(const char *)data))!=NULL);
            previous+=!strcmp(name,"before-setuid");
            CHECK(strcmp(name,"after-setuid"));
        }
        at+=header.size;
    }
    CHECK(previous==1 && !munmap(ring,2*page) && !close(fd));
}

int main(int argc, char **argv)
{
    if(argc>1){
        if(!strcmp(argv[1],"setuid-exec")){
            CHECK(getuid()==1000 && geteuid()==0);
            CHECK(!prctl(PR_SET_NAME,"after-setuid",0,0,0));
        }
        return 0;
    }
    cpu_set_t cpu;
    CPU_ZERO(&cpu);
    CPU_SET(0,&cpu);
    CHECK(!sched_setaffinity(0,sizeof(cpu),&cpu));
    struct perf_event_attr attr={.size=sizeof(attr),.type=PERF_TYPE_SOFTWARE,
        .config=PERF_COUNT_SW_DUMMY,.disabled=1,.comm=1,.comm_exec=1,.task=1,
        .mmap=1,.mmap2=1,.sample_id_all=1,.exclude_kernel=1,
        .sample_type=PERF_SAMPLE_TID|PERF_SAMPLE_TIME|PERF_SAMPLE_ID|
            PERF_SAMPLE_STREAM_ID|PERF_SAMPLE_CPU|PERF_SAMPLE_IDENTIFIER,
        .read_format=PERF_FORMAT_ID|FORMAT_LOST};
    int fd=(int)syscall(SYS_perf_event_open,&attr,-1,0,-1,PERF_FLAG_FD_CLOEXEC);
    CHECK(fd>=0);
    uint64_t id;
    CHECK(!ioctl(fd,PERF_EVENT_IOC_ID,&id) && id);
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    size_t size=9*page;
    struct perf_event_mmap_page *ring=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    CHECK(ring!=MAP_FAILED && ring->data_size==8*page);
    CHECK(!prctl(PR_SET_NAME,"pre-enable",0,0,0));
    uint64_t start=__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE);
    CHECK(start==0);
    CHECK(!ioctl(fd,PERF_EVENT_IOC_ENABLE,0));
    CHECK(!prctl(PR_SET_NAME,"perf-fixture",0,0,0));
    int executable=open(argv[0],O_RDONLY|O_CLOEXEC);
    CHECK(executable>=0);
    struct stat inode;
    CHECK(!fstat(executable,&inode) && inode.st_size>=(off_t)(2*page));
    void *mapping=mmap(NULL,page,PROT_READ|PROT_EXEC,MAP_PRIVATE,executable,(off_t)page);
    CHECK(mapping!=MAP_FAILED && !close(executable));
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        execl(argv[0],argv[0],"after-exec",NULL);
        _exit(127);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!ioctl(fd,PERF_EVENT_IOC_DISABLE,0));
    uint64_t end=__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE);
    CHECK(end>start && end<=ring->data_size);
    CHECK(!prctl(PR_SET_NAME,"post-disable",0,0,0));
    CHECK(__atomic_load_n(&ring->data_head,__ATOMIC_ACQUIRE)==end);

    uint32_t self=(uint32_t)getpid();
    unsigned comm=0,mmap2=0,fork_record=0,exec_record=0,exec_map=0,exit_record=0;
    for (uint64_t at=start; at<end;) {
        const unsigned char *data=(const unsigned char *)ring+ring->data_offset+at;
        struct perf_event_header header;
        memcpy(&header,data,sizeof(header));
        CHECK(!(header.size&7U) && header.size>=sizeof(header)+sizeof(struct record_identity) &&
            header.size<=end-at);
        struct record_identity identity;
        memcpy(&identity,data+header.size-sizeof(identity),sizeof(identity));
        CHECK(identity.id==id && identity.stream_id==id && identity.identifier==id &&
            identity.time && !identity.cpu && !identity.reserved);
        const unsigned char *body=data+sizeof(header);
        size_t body_size=header.size-sizeof(header)-sizeof(identity);
        if (header.type==PERF_RECORD_COMM) {
            uint32_t pid[2];
            CHECK(body_size>sizeof(pid));
            memcpy(pid,body,sizeof(pid));
            const char *name=(const char *)body+sizeof(pid);
            CHECK(memchr(name,0,body_size-sizeof(pid))!=NULL);
            if (pid[0]==self && pid[1]==self && !strcmp(name,"perf-fixture")) {
                CHECK(!(header.misc&PERF_RECORD_MISC_COMM_EXEC) && identity.pid==self);
                comm++;
            }
            if (pid[0]==(uint32_t)child && (header.misc&PERF_RECORD_MISC_COMM_EXEC)) exec_record++;
        } else if (header.type==PERF_RECORD_MMAP2) {
            struct mapping_record record;
            CHECK(body_size>sizeof(record));
            memcpy(&record,body,sizeof(record));
            const char *name=(const char *)body+sizeof(record);
            CHECK(memchr(name,0,body_size-sizeof(record))!=NULL);
            if (record.pid==self && record.address==(uintptr_t)mapping) {
                CHECK(record.tid==self && identity.pid==self && identity.tid==self &&
                    record.length==page && record.offset==page && record.inode==inode.st_ino &&
                    record.major==major(inode.st_dev) && record.minor==minor(inode.st_dev) &&
                    record.prot==(PROT_READ|PROT_EXEC) && record.flags==MAP_PRIVATE &&
                    !strcmp(name,argv[0]));
                mmap2++;
            }
            if (record.pid==(uint32_t)child && record.inode==inode.st_ino &&
                (record.prot&PROT_EXEC) && !strcmp(name,argv[0])) exec_map++;
        } else if (header.type==PERF_RECORD_FORK || header.type==PERF_RECORD_EXIT) {
            struct task_record record;
            CHECK(body_size==sizeof(record));
            memcpy(&record,body,sizeof(record));
            if (record.pid==(uint32_t)child) {
                CHECK(record.tid==(uint32_t)child && record.ppid==self && record.ptid==self && record.time);
                if (header.type==PERF_RECORD_FORK) fork_record++;
                else exit_record++;
            }
        }
        at+=header.size;
    }
    CHECK(comm==1 && mmap2==1 && fork_record==1 && exec_record==1 && exec_map && exit_record==1);
    uint64_t values[3];
    CHECK(read(fd,values,sizeof(values))==sizeof(values) && !values[0] && values[1]==id && !values[2]);
    CHECK(!munmap(mapping,page) && !munmap(ring,size) && !close(fd));
    secure_exec(argv[0],page);
    puts("BPF PERF METADATA PASS");
    return 0;
}
