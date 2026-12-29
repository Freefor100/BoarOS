#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/prctl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { dprintf(2,"CGROUP FAIL line=%d errno=%d %s\n",__LINE__,errno,#x); exit(1); } } while (0)
struct args { uint64_t flags,pidfd,ctid,ptid,signal,stack,stack_size,tls,set_tid,set_tid_size,cgroup; };
static const char *base="/tmp/cg-test";
static int dir, root, procs;
static void write_fd(int fd,const char *text)
{ CHECK(write(fd,text,strlen(text))==(ssize_t)strlen(text)); }
static void contents_at(int parent,const char *name,char *buf,size_t capacity)
{
    int fd=openat(parent,name,O_RDONLY);CHECK(fd>=0);
    ssize_t total=0,n;
    while ((n=read(fd,buf+total,capacity-1-(size_t)total))>0) { total+=n;CHECK((size_t)total<capacity-1); }
    CHECK(n==0);buf[total]=0;CHECK(!close(fd));
}
static int contains(int parent,pid_t id)
{
    char buf[4096];contents_at(parent,"cgroup.procs",buf,sizeof(buf));
    char wanted[32];snprintf(wanted,sizeof(wanted),"%d\n",id);
    char *p=strstr(buf,wanted);return p && (p==buf||p[-1]=='\n');
}
static void location(const char *expected)
{ char b[4096];int fd=open("/proc/self",O_RDONLY|O_DIRECTORY);CHECK(fd>=0);contents_at(fd,"cgroup",b,sizeof(b));CHECK(!close(fd));CHECK(!strcmp(b,expected)); }
static void deny_syscall(unsigned number,unsigned error)
{
    struct sock_filter f[]={BPF_STMT(BPF_LD|BPF_W|BPF_ABS,0),
        BPF_JUMP(BPF_JMP|BPF_JEQ|BPF_K,number,0,1),
        BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ERRNO|error),BPF_STMT(BPF_RET|BPF_K,SECCOMP_RET_ALLOW)};
    struct sock_fprog p={.len=4,.filter=f};
    CHECK(!syscall(SYS_seccomp,SECCOMP_SET_MODE_FILTER,0,&p));
}
static pid_t into(int fd)
{ struct args a={.flags=UINT64_C(0x200000000),.signal=SIGCHLD,.cgroup=(unsigned)fd};return syscall(435,&a,sizeof(a)); }
static void wait_ok(pid_t child)
{int s;CHECK(waitpid(child,&s,0)==child);CHECK(WIFEXITED(s)&&WEXITSTATUS(s)==0);}
static int ready[2],release_child[2];
static void put_at(int directory,const char *name,const char *value)
{
    int file=openat(directory,name,O_WRONLY);
    CHECK(file>=0);
    write_fd(file,value);
    CHECK(!close(file));
}
static void expect_at(int directory,const char *name,const char *expected)
{
    char text[32];
    contents_at(directory,name,text,sizeof(text));
    CHECK(!strcmp(text,expected));
}
static void *unexpected_thread(void *argument)
{
    (void)argument;
    _exit(10);
}
static void pids_controller(void)
{
    char controllers[256];
    contents_at(root,"cgroup.controllers",controllers,sizeof(controllers));
    CHECK(strstr(controllers,"pids"));
    put_at(root,"cgroup.subtree_control","+pids");
    put_at(dir,"cgroup.subtree_control","+pids");
    put_at(dir,"pids.max","1");
    CHECK(!mkdirat(dir,"limited",0755));
    int limited=openat(dir,"limited",O_PATH|O_DIRECTORY);
    CHECK(limited>=0);
    expect_at(limited,"pids.current","0\n");
    expect_at(limited,"pids.max","max\n");
    pid_t child=into(limited);
    CHECK(child>=0);
    if(!child) {
        CHECK(fork()==-1 && errno==EAGAIN);
        pthread_t thread;
        CHECK(pthread_create(&thread,NULL,unexpected_thread,NULL)==EAGAIN);
        write_fd(ready[1],"R");
        char byte;
        CHECK(read(release_child[0],&byte,1)==1);
        _exit(0);
    }
    char byte;
    CHECK(read(ready[0],&byte,1)==1);
    expect_at(limited,"pids.current","1\n");
    CHECK(into(limited)==-1 && errno==EAGAIN);
    expect_at(dir,"pids.events","max 3\n");
    expect_at(dir,"pids.events.local","max 3\n");
    expect_at(limited,"pids.events","max 0\n");
    put_at(limited,"pids.max","0");
    pid_t migrated=fork();
    CHECK(migrated>=0);
    if(!migrated) {
        CHECK(read(release_child[0],&byte,1)==1);
        _exit(0);
    }
    char pid[32];
    snprintf(pid,sizeof(pid),"%d",migrated);
    put_at(limited,"cgroup.procs",pid);
    expect_at(dir,"pids.current","2\n");
    expect_at(limited,"pids.current","2\n");
    expect_at(limited,"pids.peak","2\n");
    write_fd(release_child[1],"XX");
    siginfo_t information;
    CHECK(!waitid(P_PID,child,&information,WEXITED|WNOWAIT));
    expect_at(limited,"pids.current","2\n");
    wait_ok(child);
    expect_at(limited,"pids.current","1\n");
    wait_ok(migrated);
    expect_at(limited,"pids.current","0\n");
    put_at(limited,"pids.max","max");
    child=into(limited);
    CHECK(child>=0);
    if(!child)_exit(0);
    wait_ok(child);
    CHECK(!close(limited) && !unlinkat(dir,"limited",AT_REMOVEDIR));
    put_at(dir,"cgroup.subtree_control","-pids");
    put_at(root,"cgroup.subtree_control","-pids");
    puts("PIDS controller fork thread clone3 migration hierarchical events and reap PASS");
}
static void *thread(void *unused)
{
    (void)unused;write_fd(ready[1],"R");char c;CHECK(read(release_child[0],&c,1)==1);
    char b[256];int fd=open("/proc/thread-self",O_RDONLY|O_DIRECTORY);CHECK(fd>=0);contents_at(fd,"cgroup",b,sizeof(b));CHECK(!close(fd));CHECK(!strcmp(b,"0::/boaros-test/a\n"));return 0;
}
static void *exec_after_leader(void *unused)
{
    (void)unused;
    for (;;) {
        char b[1024];int fd=open("/proc/self",O_RDONLY|O_DIRECTORY);CHECK(fd>=0);
        contents_at(fd,"stat",b,sizeof(b));CHECK(!close(fd));char *state=strrchr(b,')');CHECK(state);
        if (state[2]=='Z') break;
        sched_yield();
    }
    write_fd(ready[1],"R");char token;CHECK(read(release_child[0],&token,1)==1);
    char b[256];int fd=open("/proc/thread-self",O_RDONLY|O_DIRECTORY);CHECK(fd>=0);
    contents_at(fd,"cgroup",b,sizeof(b));CHECK(!close(fd));CHECK(!strcmp(b,"0::/boaros-test/a\n"));
    char *args[]={"cgroup","exec-child",0};execv("/proc/thread-self/exe",args);CHECK(0);return 0;
}

static void write_error_at(int dirfd,const char *name,const char *value,int error)
{
    int fd=openat(dirfd,name,O_WRONLY);
    CHECK(fd>=0);
    CHECK(write(fd,value,strlen(value))==-1 && errno==error);
    CHECK(!close(fd));
}

static void delegate_file(int dirfd,const char *name)
{ CHECK(!fchownat(dirfd,name,1000,1000,0)); }

static void namespace_child(int delegated,int sibling)
{
    CHECK(!setgroups(0,NULL) && !setgid(1000) && !setuid(1000));
    CHECK(!prctl(PR_SET_DUMPABLE,1,0,0,0));
    CHECK(!unshare(CLONE_NEWUSER|CLONE_NEWNS|CLONE_NEWCGROUP));
    put_at(AT_FDCWD,"/proc/self/uid_map","0 1000 1\n");
    put_at(AT_FDCWD,"/proc/self/setgroups","deny\n");
    put_at(AT_FDCWD,"/proc/self/gid_map","0 1000 1\n");
    CHECK(geteuid()==0);
    int nsfd=open("/proc/self/ns/cgroup",O_RDONLY);
    CHECK(nsfd>=0 && ioctl(nsfd,0xb703)==CLONE_NEWCGROUP);
    location("0::/\n");

    CHECK(!mount("none","/tmp/cg-ns-view","cgroup2",0,0));
    int view=open("/tmp/cg-ns-view",O_DIRECTORY|O_RDONLY);
    CHECK(view>=0);
    struct stat visible,original;
    CHECK(!fstat(view,&visible) && !fstat(delegated,&original) && visible.st_ino==original.st_ino);
    CHECK(fstatat(view,"../cg-ns-view/sibling",&visible,0)==-1 && errno==ENOENT);
    CHECK(mount("none","/tmp/cg-ns-global","cgroup2",0,0)==-1 && errno==EBUSY);
    write_error_at(view,"pids.max","max",EPERM);
    write_error_at(sibling,"cgroup.procs","0",ENOENT);
    char outside_pid[32];
    snprintf(outside_pid,sizeof(outside_pid),"%ld",(long)getppid());
    write_error_at(view,"cgroup.procs",outside_pid,ENOENT);
    CHECK(into(sibling)==-1 && errno==ENOENT);

    CHECK(!mkdirat(view,"leaf",0755));
    int leaf=openat(view,"leaf",O_DIRECTORY|O_RDONLY);
    CHECK(leaf>=0);
    put_at(leaf,"cgroup.procs","0");
    location("0::/leaf\n");
    put_at(view,"cgroup.subtree_control","+pids");
    put_at(leaf,"pids.max","max");

    int fsfd=syscall(SYS_fsopen,"cgroup2",0);
    CHECK(fsfd>=0);
    CHECK(!unshare(CLONE_NEWCGROUP));
    location("0::/\n");
    CHECK(!syscall(SYS_fsconfig,fsfd,6,NULL,NULL,0));
    int mounted=syscall(SYS_fsmount,fsfd,0,0);
    CHECK(mounted>=0);
    CHECK(!syscall(SYS_move_mount,mounted,"",AT_FDCWD,"/tmp/cg-ns-new",4));
    CHECK(!close(mounted) && !close(fsfd));
    CHECK(!stat("/tmp/cg-ns-new/leaf",&visible));
    CHECK(!setns(nsfd,CLONE_NEWCGROUP));
    location("0::/leaf\n");

    int hold[2];CHECK(!pipe(hold));
    pid_t child=fork();CHECK(child>=0);
    if(!child) {
        char byte;
        CHECK(!close(hold[1]) && read(hold[0],&byte,1)==0);
        _exit(0);
    }
    CHECK(fork()==-1 && errno==EAGAIN);
    CHECK(!close(hold[0]) && !close(hold[1]));
    wait_ok(child);
    char events[64];
    contents_at(view,"pids.events.local",events,sizeof(events));
    CHECK(!strcmp(events,"max 1\n"));
    CHECK(!close(nsfd) && !close(leaf) && !close(view));
    CHECK(!umount("/tmp/cg-ns-new") && !umount("/tmp/cg-ns-view"));
    puts("CGROUP NS PASS subtree mount, opened context, delegation and ancestor limit");
}

static int cgroup_namespace_case(void)
{
    CHECK(!unshare(CLONE_NEWNS));
    CHECK(!mount(NULL,"/",NULL,MS_PRIVATE|MS_REC,NULL));
    CHECK(!mkdir("/tmp/cg-ns-global",0755));
    CHECK(!mkdir("/tmp/cg-ns-view",0755));
    CHECK(!mkdir("/tmp/cg-ns-new",0755));
    CHECK(!mount("none","/tmp/cg-ns-global","cgroup2",0,"nsdelegate"));
    int global=open("/tmp/cg-ns-global",O_RDONLY|O_DIRECTORY);
    CHECK(global>=0);
    put_at(global,"cgroup.subtree_control","+pids");
    CHECK(!mkdirat(global,"delegated",0755) && !mkdirat(global,"sibling",0755));
    int delegated=openat(global,"delegated",O_RDONLY|O_DIRECTORY);
    int sibling=openat(global,"sibling",O_RDONLY|O_DIRECTORY);
    CHECK(delegated>=0 && sibling>=0);
    put_at(delegated,"pids.max","2");
    delegate_file(global,"delegated");
    delegate_file(delegated,"cgroup.procs");
    delegate_file(delegated,"cgroup.subtree_control");
    delegate_file(delegated,"pids.max");
    CHECK(!fchmodat(global,"cgroup.procs",0666,0) && !fchmodat(sibling,"cgroup.procs",0666,0));

    struct args a={.flags=UINT64_C(0x200000000)|CLONE_NEWCGROUP,.signal=SIGCHLD,.cgroup=(unsigned)delegated};
    pid_t child=syscall(SYS_clone3,&a,sizeof(a));CHECK(child>=0);
    if(!child){location("0::/\n");namespace_child(delegated,sibling);_exit(0);}
    wait_ok(child);
    CHECK(!fchmodat(global,"cgroup.procs",0644,0));
    CHECK(!unlinkat(delegated,"leaf",AT_REMOVEDIR));
    CHECK(!close(delegated) && !close(sibling));
    CHECK(!unlinkat(global,"delegated",AT_REMOVEDIR) && !unlinkat(global,"sibling",AT_REMOVEDIR));
    put_at(global,"cgroup.subtree_control","-pids");
    CHECK(!close(global) && !umount("/tmp/cg-ns-global"));
    CHECK(!rmdir("/tmp/cg-ns-global") && !rmdir("/tmp/cg-ns-view") && !rmdir("/tmp/cg-ns-new"));
    puts("CGROUP NS COMPLETE");
    return 0;
}


static uint64_t ns_clock(clockid_t clock)
{
    struct timespec now;
    CHECK(!clock_gettime(clock,&now));
    return (uint64_t)now.tv_sec*1000000000+now.tv_nsec;
}

static unsigned long long limit_value(int dirfd,const char *name)
{
    char text[64];
    contents_at(dirfd,name,text,sizeof(text));
    return strtoull(text,NULL,10);
}

static pid_t spend_cpu(int group,int start_read,uint64_t *result)
{
    pid_t pid=fork();CHECK(pid>=0);
    if(pid)return pid;
    put_at(group,"cgroup.procs","0");
    char byte;CHECK(read(start_read,&byte,1)==1);
    uint64_t start=ns_clock(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t end=ns_clock(CLOCK_MONOTONIC)+750000000;
    while(ns_clock(CLOCK_MONOTONIC)<end)
        for(unsigned i=0;i<2000;i++)__asm__ volatile("" ::: "memory");
    *result=ns_clock(CLOCK_PROCESS_CPUTIME_ID)-start;
    _exit(0);
}

static void run_cpu_groups(int light,int heavy,int quota,const cpu_set_t *available)
{
    uint64_t *runtime=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    CHECK(runtime!=MAP_FAILED);
    int gate[2];CHECK(!pipe(gate));
    pid_t first=spend_cpu(light,gate[0],runtime);
    pid_t second=spend_cpu(heavy,gate[0],runtime+1);
    pid_t third=spend_cpu(heavy,gate[0],runtime+2);
    CHECK(write(gate[1],"abc",3)==3);
    wait_ok(first);wait_ok(second);wait_ok(third);
    uint64_t aggregate=runtime[1]+runtime[2];
    printf("CGROUP CPU weight %llu / %llu ns\n",(unsigned long long)runtime[0],(unsigned long long)aggregate);
    CHECK(runtime[0]>40000000 && aggregate>runtime[0]*2 && aggregate<runtime[0]*5);
    pid_t limited=spend_cpu(quota,gate[0],runtime);
    uint64_t wall=ns_clock(CLOCK_MONOTONIC);
    CHECK(write(gate[1],"a",1)==1);
    wait_ok(limited);
    wall=ns_clock(CLOCK_MONOTONIC)-wall;
    printf("CGROUP CPU inherited quota %llu ns over %llu ns\n",
        (unsigned long long)runtime[0],(unsigned long long)wall);
    CHECK(runtime[0]*100>wall*12 && runtime[0]*100<wall*31);
    if(CPU_ISSET(1,available)) {
        cpu_set_t cpu;CPU_ZERO(&cpu);CPU_SET(1,&cpu);
        CHECK(!sched_setaffinity(0,sizeof(cpu),&cpu));
        second=spend_cpu(quota,gate[0],runtime+1);
        CPU_ZERO(&cpu);CPU_SET(0,&cpu);
        CHECK(!sched_setaffinity(0,sizeof(cpu),&cpu));
        first=spend_cpu(quota,gate[0],runtime);
        wall=ns_clock(CLOCK_MONOTONIC);
        CHECK(write(gate[1],"ab",2)==2);
        wait_ok(first);wait_ok(second);
        wall=ns_clock(CLOCK_MONOTONIC)-wall;
        aggregate=runtime[0]+runtime[1];
        printf("CGROUP CPU two-core quota %llu ns over %llu ns\n",
            (unsigned long long)aggregate,(unsigned long long)wall);
        CHECK(runtime[0]>0 && runtime[1]>0 && aggregate*100>wall*12 && aggregate*100<wall*31);
    }
    CHECK(!close(gate[0]) && !close(gate[1]) && !munmap(runtime,4096));
}

static void run_memory_groups(int parent,int leaf)
{
    int control[2],progress[2];CHECK(!pipe(control) && !pipe(progress));
    size_t bytes=2U<<20;
    pid_t child=fork();CHECK(child>=0);
    if(!child) {
        CHECK(!close(control[1]) && !close(progress[0]));
        put_at(leaf,"cgroup.procs","0");
        unsigned char *area=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        CHECK(area!=MAP_FAILED);
        CHECK(!madvise(area,bytes,MADV_NOHUGEPAGE));
        CHECK(!madvise(area,bytes,MADV_POPULATE_WRITE));
        int file=open("/tmp/cg-res-pages",O_CREAT|O_TRUNC|O_RDWR,0600);
        CHECK(file>=0 && !unlink("/tmp/cg-res-pages"));
        CHECK(write(file,area,256U<<10)==256U<<10);
        CHECK(write(progress[1],"a",1)==1);
        char byte;CHECK(read(control[0],&byte,1)==1);
        size_t excessive=12U<<20;
        void *more=mmap(NULL,excessive,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        CHECK(more!=MAP_FAILED);
        CHECK(!madvise(more,excessive,MADV_NOHUGEPAGE));
        CHECK(madvise(more,excessive,MADV_POPULATE_WRITE)==-1 && errno==ENOMEM);
        CHECK(!close(file) && !munmap(more,excessive) && !munmap(area,bytes));
        _exit(0);
    }
    CHECK(!close(control[0]) && !close(progress[1]));
    char byte;CHECK(read(progress[0],&byte,1)==1);
    uint64_t outside=limit_value(parent,"memory.current"),inside=limit_value(leaf,"memory.current");
    printf("CGROUP MEMORY resident ancestor %llu leaf %llu\n",
        (unsigned long long)outside,(unsigned long long)inside);
    CHECK(outside>=inside && inside>=bytes+(256U<<10) && outside<=8U<<20);
    char stats[4096];
    contents_at(leaf,"memory.stat",stats,sizeof(stats));
    char *anon_row=strstr(stats,"anon "),*file_row=strstr(stats,"\nfile ");
    CHECK(anon_row && file_row);
    uint64_t anon=strtoull(anon_row+5,NULL,10),file=strtoull(file_row+6,NULL,10);
    CHECK(anon>=bytes && file>=(256U<<10) && anon+file<=inside);
    CHECK(write(control[1],"a",1)==1);
    int status;CHECK(waitpid(child,&status,0)==child);
    CHECK((WIFEXITED(status) && WEXITSTATUS(status)==0) ||
           (WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL));
    uint64_t remaining=limit_value(parent,"memory.current");
    printf("CGROUP MEMORY remaining %llu\n",(unsigned long long)remaining);
    CHECK(remaining<bytes);
    CHECK(!close(control[1]) && !close(progress[0]));
}

static void pressure_child(int group,int expect_kill)
{
    pid_t pid=fork();
    CHECK(pid>=0);
    if(!pid) {
        put_at(group,"cgroup.procs","0");
        size_t size=6U<<20;
        volatile char *area=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        CHECK(area!=MAP_FAILED && !madvise((void *)area,size,MADV_NOHUGEPAGE));
        for(size_t i=0;i<size;i+=(size_t)sysconf(_SC_PAGESIZE))area[i]=1;
        _exit(0);
    }
    if(!expect_kill)wait_ok(pid);
    else {
        int status;
        CHECK(waitpid(pid,&status,0)==pid && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
    }
}

/* Sibling pressure must preserve the hard floor. Switching only the floor
 * to best-effort permits reclaim, without losing the contents of the file. */
static void run_memory_protection(int parent,int leaf)
{
    int syncfd[2],done[2];
    CHECK(!pipe(syncfd) && !pipe(done));
    CHECK(!mkdirat(parent,"writer",0755));
    int writer=openat(parent,"writer",O_RDONLY|O_DIRECTORY);
    CHECK(writer>=0);
    expect_at(leaf,"memory.min","0\n");
    expect_at(leaf,"memory.low","0\n");
    put_at(parent,"memory.swap.max","0");
    expect_at(parent,"memory.swap.max","0\n");
    put_at(leaf,"memory.min","4M");
    int fd=open("/cg-protection-data",O_CREAT|O_EXCL|O_RDWR,0600);
    CHECK(fd>=0 && !unlink("/cg-protection-data"));
    static unsigned char buf[16384];
    memset(buf,0x5a,sizeof(buf));
    pid_t pid=fork();CHECK(pid>=0);
    if(!pid) {
        CHECK(!close(syncfd[0]) && !close(done[1]));
        put_at(leaf,"cgroup.procs","0");
        for(unsigned i=0;i<256;i++)CHECK(write(fd,buf,sizeof(buf))==sizeof(buf));
        CHECK(!fsync(fd) && write(syncfd[1],"a",1)==1);
        char byte;CHECK(read(done[0],&byte,1)==1);
        _exit(0);
    }
    char byte;
    CHECK(!close(syncfd[1]) && !close(done[0]) && read(syncfd[0],&byte,1)==1);
    pressure_child(writer,1);
    CHECK(limit_value(leaf,"memory.current")>=(4U<<20));
    put_at(leaf,"memory.low","4M");
    put_at(leaf,"memory.min","0");
    pressure_child(writer,0);
    CHECK(limit_value(leaf,"memory.current")<(3U<<20));
    char events[512];contents_at(leaf,"memory.events",events,sizeof(events));
    char *low=strstr(events,"low ");
    CHECK(low && strtoull(low+4,NULL,10)>0);
    CHECK(write(done[1],"a",1)==1);wait_ok(pid);
    CHECK(!close(syncfd[0]) && !close(done[1]));
    for(unsigned i=0;i<256;i++) {
        memset(buf,0,sizeof(buf));
        CHECK(pread(fd,buf,sizeof(buf),(off_t)i*sizeof(buf))==sizeof(buf));
        for(size_t j=0;j<sizeof(buf);j++)CHECK(buf[j]==0x5a);
    }
    CHECK(!close(fd) && !close(writer) && !unlinkat(parent,"writer",AT_REMOVEDIR));
}

static int cgroup_resource_case(void)
{
    cpu_set_t available;CHECK(!sched_getaffinity(0,sizeof(available),&available));
    cpu_set_t cpu;CPU_ZERO(&cpu);CPU_SET(0,&cpu);
    CHECK(!sched_setaffinity(0,sizeof(cpu),&cpu));
    CHECK(!unshare(CLONE_NEWNS));
    CHECK(!mount(NULL,"/",NULL,MS_REC|MS_PRIVATE,NULL));
    CHECK(!mkdir("/tmp/cg-res",0755) && !mount("none","/tmp/cg-res","cgroup2",0,NULL));
    int top=open("/tmp/cg-res",O_RDONLY|O_DIRECTORY);CHECK(top>=0);
    put_at(top,"cgroup.subtree_control","+cpu +memory");
    const char *const names[]={"light","heavy","outer"};
    int groups[3];
    for(unsigned i=0;i<3;i++) {
        CHECK(!mkdirat(top,names[i],0755));
        groups[i]=openat(top,names[i],O_RDONLY|O_DIRECTORY);
        CHECK(groups[i]>=0);
    }
    put_at(groups[1],"cpu.weight","300");
    put_at(groups[2],"cpu.max","20000 100000");
    put_at(groups[2],"memory.max","8388608");
    put_at(groups[2],"cgroup.subtree_control","+cpu +memory");
    CHECK(!mkdirat(groups[2],"leaf",0755));
    int leaf=openat(groups[2],"leaf",O_RDONLY|O_DIRECTORY);CHECK(leaf>=0);
    put_at(leaf,"cpu.max","max");
    put_at(leaf,"memory.max","max");
    char limit[64];contents_at(groups[2],"cpu.max",limit,sizeof(limit));
    CHECK(!strcmp(limit,"20000 100000\n"));
    run_cpu_groups(groups[0],groups[1],leaf,&available);
    run_memory_groups(groups[2],leaf);
    put_at(groups[2],"cpu.max","max");
    run_memory_protection(groups[2],leaf);
    CHECK(!close(leaf) && !unlinkat(groups[2],"leaf",AT_REMOVEDIR));
    for(unsigned i=0;i<3;i++)CHECK(!close(groups[i]) && !unlinkat(top,names[i],AT_REMOVEDIR));
    put_at(top,"cgroup.subtree_control","-memory -cpu");
    CHECK(!close(top) && !umount("/tmp/cg-res") && !rmdir("/tmp/cg-res"));
    puts("CGROUP RESOURCES COMPLETE");
    return 0;
}

struct holder { pid_t pid; int release; };

static void fill_anon(unsigned mib)
{
    size_t bytes=(size_t)mib<<20, page=sysconf(_SC_PAGESIZE);
    volatile char *p=mmap(NULL,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(p!=MAP_FAILED && madvise((void *)p,bytes,MADV_NOHUGEPAGE)==0);
    for(size_t i=0;i<bytes;i+=page)p[i]=1;
}

static struct holder hold_pages(int group,unsigned mib,const char *adjust,int file)
{
    int started[2],stop[2];
    CHECK(!pipe(started) && !pipe(stop));
    pid_t pid=fork();CHECK(pid>=0);
    if(!pid) {
        close(started[0]);close(stop[1]);
        put_at(group,"cgroup.procs","0");
        if(adjust) {
            put_at(AT_FDCWD,"/proc/self/oom_score_adj",adjust);
            char value[24];contents_at(AT_FDCWD,"/proc/thread-self/oom_score_adj",value,sizeof(value));
            CHECK(atoi(value)==atoi(adjust));
        }
        if(file<0)fill_anon(mib);
        else {
            static char data[16384];
            memset(data,0x5a,sizeof(data));
            for(unsigned i=0;i<mib*64;i++)
                CHECK(write(file,data,sizeof(data))==sizeof(data));
        }
        write_fd(started[1],"a");
        char token;CHECK(read(stop[0],&token,1)==1);
        _exit(0);
    }
    close(started[1]);close(stop[0]);
    char token;CHECK(read(started[0],&token,1)==1);close(started[0]);
    return (struct holder){pid,stop[1]};
}

static void finish_holder(struct holder h,int killed)
{
    if(killed) {
        int status;CHECK(waitpid(h.pid,&status,0)==h.pid);
        CHECK(WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL);
    } else {
        write_fd(h.release,"q");wait_ok(h.pid);
    }
    close(h.release);
}

static uint64_t high_events(int group)
{
    char events[512];
    contents_at(group,"memory.events",events,sizeof(events));
    char *row=strstr(events,"\nhigh ");
    CHECK(row);
    return strtoull(row+6,NULL,10);
}

/* Lower only the parent threshold after the child is resident. With no
 * swap the next allocation must make progress and encounter backpressure. */
static void run_memory_high(int parent,int leaf)
{
    int ready_pipe[2],resume[2];
    CHECK(!pipe(ready_pipe) && !pipe(resume));
    expect_at(parent,"memory.high","max\n");
    expect_at(leaf,"memory.high","max\n");
    put_at(parent,"memory.swap.max","0");
    uint64_t before=high_events(parent),local=high_events(leaf);
    pid_t child=fork();
    CHECK(child>=0);
    if(!child) {
        CHECK(!close(ready_pipe[0]) && !close(resume[1]));
        put_at(leaf,"cgroup.procs","0");
        size_t initial=4U<<20,extra=64U*(size_t)sysconf(_SC_PAGESIZE);
        unsigned char *data=mmap(NULL,initial+extra,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
        CHECK(data!=MAP_FAILED);
        /* Linux builds without transparent huge pages reject this hint. */
        CHECK(!madvise(data,initial+extra,MADV_NOHUGEPAGE) || errno==EINVAL);
        CHECK(!madvise(data,initial,MADV_POPULATE_WRITE));
        data[0]=0x67;
        write_fd(ready_pipe[1],"a");
        char token;
        CHECK(read(resume[0],&token,1)==1);
        uint64_t begin=ns_clock(CLOCK_MONOTONIC);
        CHECK(!madvise(data+initial,extra,MADV_POPULATE_WRITE));
        uint64_t elapsed=ns_clock(CLOCK_MONOTONIC)-begin;
        CHECK(data[0]==0x67 && !data[initial+extra-1]);
        CHECK(write(ready_pipe[1],&elapsed,sizeof(elapsed))==sizeof(elapsed));
        CHECK(read(resume[0],&token,1)==1);
        _exit(0);
    }
    CHECK(!close(ready_pipe[1]) && !close(resume[0]));
    char token;
    CHECK(read(ready_pipe[0],&token,1)==1);
    int limit=openat(parent,"memory.high",O_WRONLY|O_NONBLOCK);
    CHECK(limit>=0);
    write_fd(limit,"3584K");
    CHECK(!close(limit));
    CHECK(limit_value(parent,"memory.current")>=(4U<<20));
    CHECK(limit_value(parent,"memory.high")==3584U*1024);
    write_fd(resume[1],"b");
    uint64_t elapsed;
    CHECK(read(ready_pipe[0],&elapsed,sizeof(elapsed))==sizeof(elapsed));
    uint64_t after=high_events(parent);
    printf("CGROUP HIGH elapsed_ns=%llu parent_events=%llu\n",
           (unsigned long long)elapsed,(unsigned long long)(after-before));
    CHECK(after>before && high_events(leaf)==local);
    CHECK(elapsed>=10000000 && limit_value(parent,"memory.current")>limit_value(parent,"memory.high"));
    put_at(parent,"memory.high","max");
    put_at(parent,"memory.swap.max","max");
    write_fd(resume[1],"c");
    wait_ok(child);
    CHECK(!close(ready_pipe[0]) && !close(resume[1]));
    puts("CGROUP HIGH ancestor pressure PASS");
}

static uint64_t read_mem_stat(int group, const char *name)
{
    char stats[8192];
    contents_at(group,"memory.stat",stats,sizeof(stats));
    char *field=strstr(stats,name);CHECK(field);
    return strtoull(field+strlen(name),NULL,10);
}

static void high_permissions(int parent)
{
    struct stat s;
    CHECK(!fstatat(parent,"memory.high",&s,0) && (s.st_mode&0777)==0644);
    write_error_at(parent,"memory.high","invalid",EINVAL);
    for (int allowed=0;allowed<2;allowed++) {
        if (allowed) delegate_file(parent,"memory.high");
        pid_t child=fork();CHECK(child>=0);
        if (!child) {
            CHECK(!setgid(1000) && !setuid(1000));
            int fd=openat(parent,"memory.high",O_WRONLY|O_NONBLOCK);
            if (!allowed) CHECK(fd==-1 && errno==EACCES);
            else { CHECK(fd>=0);write_fd(fd,"32M");CHECK(!close(fd)); }
            _exit(0);
        }
        wait_ok(child);
        if (!allowed) expect_at(parent,"memory.high","max\n");
    }
    CHECK(limit_value(parent,"memory.high")==32U<<20);
    CHECK(!fchownat(parent,"memory.high",0,0,0));
    put_at(parent,"memory.high","max");
    puts("CGROUP HIGH write permissions PASS");
}

struct high_result { uint64_t ns, cpu; };
/* Both subgroups are below the parent's limit in isolation. Stop each
 * worker before it can release either its charge or its file, so the
 * other cannot avoid the limit just by running second. */
static void high_pair(int parent,int left,int right,int cached)
{
    const size_t page=sysconf(_SC_PAGESIZE), initial=1024*page, extra=64*page, file_size=256*page;
    int groups[]={left,right}, ready_fd[2][2], go[2][2], files[2]={-1,-1};
    pid_t workers[2];
    uint64_t before_child[]={high_events(left),high_events(right)};
    put_at(parent,"memory.swap.max","0");
    for (int i=0;i<2;i++) {
        if (cached) {
            char name[]="/tmp/pressure-XXXXXX";
            files[i]=mkstemp(name);CHECK(files[i]>=0 && !unlink(name));
        }
        CHECK(!pipe(ready_fd[i]) && !pipe(go[i]));
        workers[i]=fork();CHECK(workers[i]>=0);
        if (!workers[i]) {
            close(ready_fd[i][0]);close(go[i][1]);
            put_at(groups[i],"cgroup.procs","0");
            unsigned char *area=mmap(NULL,initial+extra,PROT_READ|PROT_WRITE,
                MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
            CHECK(area!=MAP_FAILED);
            CHECK(!madvise(area,initial+extra,MADV_NOHUGEPAGE) || errno==EINVAL);
            CHECK(!madvise(area,initial,MADV_POPULATE_WRITE));
            memset(area,0x41+i,initial);
            if (cached) {
                for (size_t done=0;done<file_size;) {
                    size_t n=file_size-done;
                    if (n>65536) n=65536;
                    ssize_t written=write(files[i],area+done,n);
                    CHECK(written>0);done+=(size_t)written;
                }
            }
            write_fd(ready_fd[i][1],"a");
            char token; CHECK(read(go[i][0],&token,1)==1);
            struct high_result result={ns_clock(CLOCK_MONOTONIC),ns_clock(CLOCK_PROCESS_CPUTIME_ID)};
            CHECK(!madvise(area+initial,extra,MADV_POPULATE_WRITE));
            result.cpu=ns_clock(CLOCK_PROCESS_CPUTIME_ID)-result.cpu;
            result.ns=ns_clock(CLOCK_MONOTONIC)-result.ns;
            CHECK(area[0]==0x41+i && area[initial-1]==0x41+i && !area[initial+extra-1]);
            CHECK(write(ready_fd[i][1],&result,sizeof(result))==sizeof(result));
            CHECK(read(go[i][0],&token,1)==1);
            _exit(0);
        }
        close(ready_fd[i][1]);close(go[i][0]);
    }
    char token;
    for (int i=0;i<2;i++) CHECK(read(ready_fd[i][0],&token,1)==1);
    uint64_t used=limit_value(parent,"memory.current");
    uint64_t high=(used-used/32)&~(page-1);
    CHECK(limit_value(left,"memory.current")<high && limit_value(right,"memory.current")<high);
    uint64_t before=high_events(parent);
    char text[64];snprintf(text,sizeof(text),"%llu",(unsigned long long)high);
    int fd=openat(parent,"memory.high",O_WRONLY|O_NONBLOCK);CHECK(fd>=0);
    write_fd(fd,text);CHECK(!close(fd));
    CHECK(limit_value(parent,"memory.high")==high && high_events(parent)==before);
    uint64_t dirty=read_mem_stat(parent,"file_dirty ");
    uint64_t writeback=read_mem_stat(parent,"file_writeback ");
    for (int i=0;i<2;i++) write_fd(go[i][1],"b");
    if (cached) for (int i=0;i<2;i++) CHECK(!fsync(files[i]));
    struct high_result r[2];
    for (int i=0;i<2;i++) CHECK(read(ready_fd[i][0],&r[i],sizeof(r[i]))==sizeof(r[i]));
    uint64_t current=limit_value(parent,"memory.current"),events=high_events(parent)-before;
    printf("CGROUP HIGH siblings cached=%d used=%lu high=%lu current=%lu dirty=%lu writeback=%lu events=%lu elapsed_us=%lu,%lu cpu_us=%lu,%lu\n",
        cached,used,high,current,dirty,writeback,events,r[0].ns/1000,r[1].ns/1000,r[0].cpu/1000,r[1].cpu/1000);
    CHECK(high_events(left)==before_child[0] && high_events(right)==before_child[1]);
    CHECK(events);
    /* One charged batch per worker, with up to sixteen retries each.
     * Additional charges are possible on a fresh process stack. */
    if (!cached) {
        CHECK(current>high && events>=34);
        CHECK(r[0].ns>10000000 && r[1].ns>10000000);
    } else {
        CHECK(current<used+2*extra);
    }
    put_at(parent,"memory.high","max");
    put_at(parent,"memory.swap.max","max");
    for(int i=0;i<2;i++) {
        write_fd(go[i][1],"c");wait_ok(workers[i]);
        CHECK(!close(go[i][1]) && !close(ready_fd[i][0]));
        if (cached) {
            unsigned char value=0;
            CHECK(pread(files[i],&value,1,file_size-1)==1 && value==0x41+i && !close(files[i]));
        }
    }
}

static int oom_case(void)
{
    CHECK(!unshare(CLONE_NEWNS));
    CHECK(!mount(NULL,"/",NULL,MS_PRIVATE|MS_REC,NULL));
    CHECK(!mkdir("/tmp/cg-oom",0755) && !mount("none","/tmp/cg-oom","cgroup2",0,NULL));
    int top=open("/tmp/cg-oom",O_DIRECTORY|O_RDONLY);CHECK(top>=0);
    put_at(top,"cgroup.subtree_control","+memory");
    CHECK(!mkdirat(top,"parent",0755));
    int parent=openat(top,"parent",O_RDONLY|O_DIRECTORY);CHECK(parent>=0);
    put_at(parent,"cgroup.subtree_control","+memory");
    CHECK(!mkdirat(parent,"leaf",0755) && !mkdirat(parent,"other",0755));
    int leaf=openat(parent,"leaf",O_RDONLY|O_DIRECTORY);
    int other=openat(parent,"other",O_RDONLY|O_DIRECTORY);
    CHECK(leaf>=0 && other>=0);
    high_permissions(parent);
    high_pair(parent,leaf,other,0);
    high_pair(parent,leaf,other,1);
    run_memory_high(parent,leaf);
    int file=open("/cg-oom-data",O_CREAT|O_EXCL|O_RDWR,0600);
    CHECK(file>=0 && !unlink("/cg-oom-data"));
    struct holder cached=hold_pages(leaf,8,NULL,file);
    CHECK(limit_value(parent,"memory.current")>=(8U<<20));
    int high=openat(parent,"memory.high",O_WRONLY|O_NONBLOCK);CHECK(high>=0);
    write_fd(high,"6M");
    CHECK(limit_value(parent,"memory.current")>(6U<<20));
    CHECK(!fcntl(high,F_SETFL,0));
    write_fd(high,"6M");
    CHECK(limit_value(parent,"memory.current")<=(6U<<20));
    CHECK(!close(high));
    put_at(parent,"memory.high","max");
    int max=openat(parent,"memory.max",O_WRONLY|O_NONBLOCK);CHECK(max>=0);
    write_fd(max,"4M");
    CHECK(limit_value(parent,"memory.current")>(4U<<20));
    CHECK(!fcntl(max,F_SETFL,0));
    write_fd(max,"4M");
    CHECK(limit_value(parent,"memory.current")<=(4U<<20));
    CHECK(!close(max));
    finish_holder(cached,0);
    unsigned char data[4096];
    CHECK(pread(file,data,sizeof(data),0)==sizeof(data));
    for(unsigned i=0;i<sizeof(data);i++)CHECK(data[i]==0x5a);
    CHECK(!close(file));
    puts("CGROUP nonblocking and synchronous reclaim PASS");fflush(stdout);

    put_at(parent,"memory.max","max");
    CHECK(!mkdirat(top,"outside",0755));
    int outside=openat(top,"outside",O_RDONLY|O_DIRECTORY);CHECK(outside>=0);
    struct holder unrelated=hold_pages(outside,28,NULL,-1);
    struct holder big=hold_pages(leaf,12,NULL,-1);
    struct holder small=hold_pages(other,3,NULL,-1);
    put_at(parent,"memory.max","6M");
    CHECK(limit_value(parent,"memory.current")<=(6U<<20));
    finish_holder(big,1); finish_holder(small,0);
    puts("CGROUP largest address space PASS");fflush(stdout);

    put_at(parent,"memory.max","16M");
    big=hold_pages(leaf,12,NULL,-1);
    small=hold_pages(other,6,NULL,-1);
    finish_holder(big,1);finish_holder(small,0);
    puts("CGROUP smaller allocating process survived PASS");fflush(stdout);

    put_at(parent,"memory.max","max");
    big=hold_pages(leaf,9,NULL,-1);
    small=hold_pages(other,4,"1000",-1);
    put_at(parent,"memory.max","10M");
    /* Linux scales the adjustment in whole units of limit_pages/1000. */
    int adjusted=((10U<<20)/sysconf(_SC_PAGESIZE))>=1000;
    finish_holder(adjusted?small:big,1);finish_holder(adjusted?big:small,0);
    put_at(parent,"memory.max","max");
    big=hold_pages(leaf,20,NULL,-1);
    small=hold_pages(other,8,"1000",-1);
    put_at(parent,"memory.max","24M");
    finish_holder(small,1);finish_holder(big,0);
    puts("CGROUP score adjustment PASS");fflush(stdout);

    put_at(parent,"memory.max","max");
    put_at(parent,"memory.oom.group","1");
    struct holder exempt=hold_pages(other,10,"-1000",-1);
    big=hold_pages(leaf,6,NULL,-1);
    small=hold_pages(other,2,NULL,-1);
    put_at(parent,"memory.max","13M");
    finish_holder(big,1);finish_holder(small,1);finish_holder(exempt,0);
    finish_holder(unrelated,0);
    CHECK(!close(outside) && !unlinkat(top,"outside",AT_REMOVEDIR));
    char events[512];contents_at(parent,"memory.events",events,sizeof(events));
    printf("%s",events);
    CHECK(strstr(events,"oom_group_kill 1\n") && strstr(events,"oom_kill 6\n"));
    /* The new limit remains visible even if every process is exempt. */
    put_at(parent,"memory.oom.group","0");
    put_at(parent,"memory.max","max");
    struct holder survivor=hold_pages(leaf,5,"-1000",-1);
    put_at(parent,"memory.max","2M");
    CHECK(limit_value(parent,"memory.max")==2U<<20);
    CHECK(limit_value(parent,"memory.current")>2U<<20);
    put_at(parent,"memory.max","max");
    finish_holder(survivor,0);
    CHECK(!close(leaf) && !close(other));
    CHECK(!unlinkat(parent,"leaf",AT_REMOVEDIR) && !unlinkat(parent,"other",AT_REMOVEDIR));
    CHECK(!close(parent) && !unlinkat(top,"parent",AT_REMOVEDIR));
    CHECK(!close(top) && !umount("/tmp/cg-oom") && !rmdir("/tmp/cg-oom"));
    puts("CGROUP OOM COMPLETE");return 0;
}

int main(int argc,char **argv)
{
    if(argc==2 && !strcmp(argv[1],"oom"))return oom_case();
    if(argc==2 && !strcmp(argv[1],"namespace"))return cgroup_namespace_case();
    if(argc==2 && !strcmp(argv[1],"resources"))return cgroup_resource_case();
    if (argc==2 && !strcmp(argv[1],"exec-child")) {location("0::/boaros-test/a\n");return 0;}
    mkdir("/proc",0755);if (mount("proc","/proc","proc",0,0)&&errno!=EBUSY)CHECK(0);
    mkdir("/tmp",01777);CHECK(!mkdir(base,0755));CHECK(!mount("none",base,"cgroup2",0,0));
    root=open(base,O_RDONLY|O_DIRECTORY);CHECK(root>=0);
    CHECK(!mkdirat(root,"boaros-test",0755));dir=openat(root,"boaros-test",O_PATH|O_DIRECTORY);CHECK(dir>=0);
    CHECK(!mkdirat(dir,"a",0755));int a=openat(dir,"a",O_PATH|O_DIRECTORY);CHECK(a>=0);
    procs=openat(a,"cgroup.procs",O_WRONLY|O_TRUNC);CHECK(procs>=0);
    char b[256];contents_at(a,"cgroup.type",b,sizeof(b));CHECK(!strcmp(b,"domain\n"));
    CHECK(!mkdir("/tmp/cg-alias",0755));CHECK(!mount("none","/tmp/cg-alias","cgroup2",0,0));
    int alias=open("/tmp/cg-alias/boaros-test/a",O_RDONLY|O_DIRECTORY);CHECK(alias>=0);
    struct stat x,y;CHECK(!fstat(a,&x)&&!fstat(alias,&y));CHECK(x.st_ino==y.st_ino&&x.st_dev==y.st_dev);
    CHECK(!mkdirat(a,"cached",0755));int old=openat(a,"cached",O_PATH|O_DIRECTORY);CHECK(old>=0);
    CHECK(!fstat(old,&x));CHECK(!unlinkat(alias,"cached",AT_REMOVEDIR));CHECK(!mkdirat(alias,"cached",0755));
    int fresh=openat(a,"cached",O_PATH|O_DIRECTORY);CHECK(fresh>=0);CHECK(!fstat(fresh,&y));CHECK(x.st_ino!=y.st_ino);
    errno=0;CHECK(into(old)==-1&&errno==ENOENT);CHECK(!close(old)&&!close(fresh));CHECK(!unlinkat(a,"cached",AT_REMOVEDIR));
    CHECK(!close(alias));CHECK(!umount("/tmp/cg-alias"));CHECK(!rmdir("/tmp/cg-alias"));
    CHECK(!mkdir("/tmp/cg-ro",0755));CHECK(!mount("none","/tmp/cg-ro","cgroup2",MS_RDONLY,0));
    errno=0;CHECK(open("/tmp/cg-ro/boaros-test/a/cgroup.procs",O_WRONLY)==-1&&errno==EROFS);
    CHECK(!umount("/tmp/cg-ro"));CHECK(!rmdir("/tmp/cg-ro"));
    int control=openat(a,"cgroup.type",O_RDONLY);CHECK(control>=0);
    errno=0;CHECK(mmap(0,4096,PROT_READ,MAP_PRIVATE,control,0)==MAP_FAILED&&errno==ENODEV);CHECK(!close(control));
    puts("CGROUP CASE hierarchy PASS");
    CHECK(!pipe(ready)&&!pipe(release_child));
    pid_t child=into(a);CHECK(child>=0);
    if (!child) { location("0::/boaros-test/a\n");CHECK(contains(a,getpid()));write_fd(ready[1],"R");char c;CHECK(read(release_child[0],&c,1)==1);_exit(0); }
    char token;CHECK(read(ready[0],&token,1)==1);CHECK(contains(a,child));
    errno=0;CHECK(unlinkat(dir,"a",AT_REMOVEDIR)==-1&&errno==EBUSY);
    write_fd(release_child[1],"X");wait_ok(child);CHECK(!contains(a,child));
    CHECK(!mkdirat(dir,"zombie",0755));int zombie=openat(dir,"zombie",O_PATH|O_DIRECTORY);CHECK(zombie>=0);
    child=into(zombie);CHECK(child>=0);if(!child)_exit(0);
    siginfo_t info={0};CHECK(!waitid(P_PID,child,&info,WEXITED|WNOWAIT));CHECK(info.si_pid==child);
    char path[64];snprintf(path,sizeof(path),"/proc/%d",child);int zproc=open(path,O_RDONLY|O_DIRECTORY);CHECK(zproc>=0);
    contents_at(zproc,"cgroup",b,sizeof(b));CHECK(!strcmp(b,"0::/boaros-test/zombie\n"));
    CHECK(!unlinkat(dir,"zombie",AT_REMOVEDIR));contents_at(zproc,"cgroup",b,sizeof(b));CHECK(!strcmp(b,"0::/boaros-test/zombie (deleted)\n"));
    CHECK(!close(zproc)&&!close(zombie));wait_ok(child);
    puts("CGROUP CASE atomic-clone-exit PASS");
    errno=0;CHECK(into(-1)==-1&&errno==EINVAL); // unsigned fd exceeds INT_MAX
    errno=0;CHECK(into(procs)==-1&&errno==EBADF);
    int ordinary=open("/tmp",O_RDONLY|O_DIRECTORY);CHECK(ordinary>=0);errno=0;CHECK(into(ordinary)==-1&&errno==EBADF);CHECK(!close(ordinary));
    struct args bad={.flags=UINT64_C(0x200001000),.signal=SIGCHLD,.cgroup=(unsigned)a,.pidfd=1};
    errno=0;CHECK(syscall(435,&bad,sizeof(bad))==-1&&errno==EFAULT);CHECK(!contains(a,getpid()));
    CHECK(!mkdirat(dir,"dead",0755));int dead=openat(dir,"dead",O_PATH|O_DIRECTORY);CHECK(dead>=0);CHECK(!unlinkat(dir,"dead",AT_REMOVEDIR));errno=0;CHECK(into(dead)==-1&&errno==ENOENT);CHECK(!close(dead));
    child=fork();CHECK(child>=0);
    if(!child){
        CHECK(!prctl(PR_SET_NO_NEW_PRIVS,1,0,0,0));deny_syscall(SYS_getppid,EPERM);
        errno=0;CHECK(into(procs)==-1&&errno==EBADF);
        pid_t filtered=into(a);CHECK(filtered>=0);
        if(!filtered){location("0::/boaros-test/a\n");errno=0;CHECK(syscall(SYS_getppid)==-1&&errno==EPERM);_exit(0);}
        wait_ok(filtered);deny_syscall(435,EACCES);errno=0;CHECK(into(a)==-1&&errno==EACCES);_exit(0);
    }
    wait_ok(child);CHECK(!contains(a,child));
    puts("CGROUP CASE fd-and-rollback PASS");
    child=fork();CHECK(child>=0);
    if (!child) {
        pthread_t t;CHECK(!pthread_create(&t,0,thread,0));CHECK(read(ready[0],&token,1)==1);
        write_fd(procs,"0");location("0::/boaros-test/a\n");
        pid_t nested=fork();CHECK(nested>=0);if(!nested){location("0::/boaros-test/a\n");_exit(0);}wait_ok(nested);
        write_fd(release_child[1],"X");CHECK(!pthread_join(t,0));_exit(0);
    }
    wait_ok(child);
    child=fork();CHECK(child>=0);
    if(!child){pthread_t t;CHECK(!pthread_create(&t,0,exec_after_leader,0));syscall(SYS_exit,0);__builtin_unreachable();}
    CHECK(read(ready[0],&token,1)==1);char pidtext[32];snprintf(pidtext,sizeof(pidtext),"%d",child);write_fd(procs,pidtext);
    CHECK(contains(a,child));write_fd(release_child[1],"X");wait_ok(child);
    puts("CGROUP CASE group-migration-inheritance PASS");
    child=fork();CHECK(child>=0);
    if (!child) {
        CHECK(!setgid(1000)&&!setuid(1000));
        errno=0;CHECK(into(a)==-1&&errno==EACCES);
        write_fd(procs,"0"); // root opener remains authorized after the caller drops uid
        location("0::/boaros-test/a\n");_exit(0);
    }
    wait_ok(child);
    child=fork();CHECK(child>=0);
    if(!child){CHECK(!ptrace(PTRACE_TRACEME,0,0,0));raise(SIGSTOP);CHECK(!setgid(1000)&&!setuid(1000));
        errno=0;CHECK(into(a)==-1&&errno==EACCES);_exit(0);}
    int trace_status;CHECK(waitpid(child,&trace_status,0)==child&&WIFSTOPPED(trace_status));
    CHECK(!ptrace(PTRACE_SETOPTIONS,child,0,PTRACE_O_TRACEFORK));CHECK(!ptrace(PTRACE_CONT,child,0,0));wait_ok(child);
    puts("CGROUP CASE delegation-opener PASS");
    pids_controller();
    CHECK(!close(procs));CHECK(!close(a));CHECK(!unlinkat(dir,"a",AT_REMOVEDIR));CHECK(!close(dir));
    CHECK(!unlinkat(root,"boaros-test",AT_REMOVEDIR));CHECK(!close(root));
    CHECK(!umount(base));CHECK(!rmdir(base));
    /* Preserve an unmounted hierarchy until shutdown, not until last umount. */
    CHECK(!mkdir(base,0755));CHECK(!mount("none",base,"cgroup2",0,0));
    root=open(base,O_RDONLY|O_DIRECTORY);CHECK(root>=0);CHECK(!mkdirat(root,"shutdown-owner",0755));CHECK(!close(root));
    CHECK(!umount(base));CHECK(!mount("none",base,"cgroup2",0,0));
    root=open(base,O_RDONLY|O_DIRECTORY);CHECK(root>=0);CHECK(!fstatat(root,"shutdown-owner",&x,0));CHECK(!close(root));
    CHECK(!umount(base));CHECK(!rmdir(base));
    close(ready[0]);close(ready[1]);close(release_child[0]);close(release_child[1]);
    puts("CGROUP END 5");return 0;
}
