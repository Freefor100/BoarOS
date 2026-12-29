/* Run only in a disposable guest with an unused mkswap-formatted second disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fs.h>
#include <sys/stat.h>
#include <sys/shm.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(c) do { if(!(c)){dprintf(2,"SWAP FAIL %d %s errno=%d\n",__LINE__,#c,errno);exit(1);} }while(0)
static size_t page;
static int map;
static uint64_t entry(void *p)
{
    uint64_t value;
    CHECK(pread(map,&value,8,(uintptr_t)p/page*8)==8);
    return value;
}
static void put(const char *path,const char *value)
{
    int fd=open(path,O_WRONLY);CHECK(fd>=0);
    CHECK(write(fd,value,strlen(value))==(ssize_t)strlen(value));CHECK(!close(fd));
}
static uint64_t get(const char *path)
{
    char b[64]={0};int fd=open(path,O_RDONLY);CHECK(fd>=0);
    CHECK(read(fd,b,sizeof(b)-1)>0);close(fd);return strtoull(b,NULL,10);
}
static unsigned long used(void)
{
    struct sysinfo info;CHECK(!sysinfo(&info));
    return (info.totalswap-info.freeswap)*info.mem_unit;
}
static unsigned char *allocate(size_t len)
{
    unsigned char *p=mmap(NULL,len,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    CHECK(p!=MAP_FAILED && !madvise(p,len,MADV_NOHUGEPAGE));
    for(size_t i=0;i<len;i++)p[i]=(unsigned char)(i*13+i/page+1);
    return p;
}
static void verify(const unsigned char *p,size_t len)
{
    for(size_t i=0;i<len;i++)CHECK(p[i]==(unsigned char)(i*13+i/page+1));
}
static void child_ok(pid_t pid)
{
    int status;CHECK(waitpid(pid,&status,0)==pid);if(status)printf("child status %x\n",status);CHECK(WIFEXITED(status) && !WEXITSTATUS(status));
}
static unsigned long cached_kib(void)
{
    char b[2048]={0};
    int fd=open("/proc/meminfo",O_RDONLY);
    CHECK(fd>=0 && read(fd,b,sizeof(b)-1)>0);
    close(fd);
    char *p=strstr(b,"SwapCached:");
    CHECK(p);
    return strtoul(p+11,NULL,10);
}

static void aliases(const char *dev)
{
    unsigned char *p=allocate(4*page);
    CHECK(!madvise(p,4*page,MADV_PAGEOUT) && used()==4*page);
    CHECK(cached_kib()==4*page/1024);
    unsigned char vec[4];
    CHECK(!mincore(p,4*page,vec) && (vec[0]&1) && (vec[3]&1));
    uint64_t original=entry(p);
    pid_t pid=fork();CHECK(pid>=0);
    if(!pid) {
        close(map);map=open("/proc/self/pagemap",O_RDONLY);
        CHECK(entry(p)==original && used()==4*page);
        p[0]=44;
        CHECK(p[0]==44 && used()==4*page);
        CHECK(!munmap(p,4*page));
        _exit(0);
    }
    child_ok(pid);
    CHECK(entry(p)==original && used()==4*page);
    verify(p,4*page);
    CHECK(!munmap(p,4*page) && !used() && !cached_kib());
    puts("SWAP fork inherits slots, private writes isolated");

    p=allocate(3*page);
    int ready[2],resume[2];CHECK(!pipe(ready) && !pipe(resume));
    pid=fork();CHECK(pid>=0);
    if(!pid) {
        uint64_t slot;
        close(map);map=open("/proc/self/pagemap",O_RDONLY);
        close(resume[0]);close(ready[1]);
        CHECK(read(ready[0],&slot,sizeof(slot))==sizeof(slot));
        CHECK(!madvise(p,3*page,MADV_PAGEOUT));
        CHECK(entry(p)==slot && used()==3*page);
        CHECK(write(resume[1],"d",1)==1);
        char c;
        CHECK(read(ready[0],&c,1)==1);
        verify(p,3*page);
        _exit(0);
    }
    close(resume[1]);close(ready[0]);
    CHECK(!madvise(p,3*page,MADV_PAGEOUT) && used()==3*page);
    original=entry(p);
    CHECK(write(ready[1],&original,sizeof(original))==sizeof(original));
    char done;
    CHECK(read(resume[0],&done,1)==1);
    CHECK(!syscall(SYS_swapoff,dev));
    p[0]=77;CHECK(write(ready[1],"a",1)==1);
    child_ok(pid);
    close(ready[1]);close(resume[0]);
    CHECK(!munmap(p,3*page) && !cached_kib());
    CHECK(!syscall(SYS_swapon,dev,0x8007));
    puts("SWAP resident COW aliases and concurrent drain passed");

    p=mmap(NULL,4*page,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    CHECK(p!=MAP_FAILED);
    for(size_t i=0;i<4*page;i++)p[i]=(unsigned char)(i*13+i/page+1);
    int sync[2];CHECK(!pipe(sync));pid=fork();CHECK(pid>=0);
    if(!pid) {
        char token;
        close(sync[1]);CHECK(read(sync[0],&token,1)==1);
        close(map);map=open("/proc/self/pagemap",O_RDONLY);
        CHECK(entry(p)>>62==1);
        verify(p,4*page);
        p[0]=73;
        _exit(0);
    }
    close(sync[0]);
    CHECK(!madvise(p,4*page,MADV_PAGEOUT));
    printf("SWAP shared used=%lu entry=%llx\n",used(),(unsigned long long)entry(p));
    CHECK(used()==4*page && entry(p)>>62==1);
    CHECK(!mincore(p,4*page,vec) && (vec[0]&1) && (vec[3]&1));
    CHECK(write(sync[1],"x",1)==1);close(sync[1]);child_ok(pid);
    CHECK(p[0]==73 && !used());
    CHECK(!madvise(p,4*page,MADV_PAGEOUT) && used()==4*page);
    CHECK(!madvise(p,page,MADV_REMOVE) && !*p && used()==3*page);
    CHECK(!munmap(p,4*page) && !used());
    puts("SWAP anonymous shared aliases and discard passed");

    int id=shmget(IPC_PRIVATE,page*4,0600|IPC_CREAT);
    CHECK(id>=0);
    p=shmat(id,NULL,0);unsigned char *q=shmat(id,NULL,0);
    CHECK(p!=(void *)-1 && q!=(void *)-1);
    *p=58;CHECK(*q==58);
    CHECK(!shmctl(id,SHM_LOCK,NULL));
    CHECK(!madvise(p,page,MADV_PAGEOUT) && !used());
    CHECK(!shmctl(id,SHM_UNLOCK,NULL));
    CHECK(!madvise(p,page,MADV_PAGEOUT) && used()==page);
    CHECK(entry(p)==entry(q) && entry(p)>>62==1);
    struct shm_info info;
    CHECK(syscall(SYS_shmctl,0,SHM_INFO,&info)>=0 && info.shm_swp==1);
    CHECK(*q==58);*q=65;CHECK(*p==65);
    CHECK(!madvise(q,page,MADV_PAGEOUT) && used()==page);
    CHECK(!shmdt(q) && !shmdt(p) && used()==page);
    CHECK(!syscall(SYS_swapoff,dev));
    p=shmat(id,NULL,0);CHECK(p!=(void *)-1 && *p==65);
    CHECK(!syscall(SYS_swapon,dev,0x8007));
    CHECK(!madvise(p,page,MADV_PAGEOUT) && used()==page);
    CHECK(!shmctl(id,IPC_RMID,NULL) && !shmdt(p) && !used() && !cached_kib());
    puts("SWAP System V lock, aliases, swapoff and removal passed");
}

static void file_area(void)
{
    const char *path="/swap-test";
    unsigned char *header=calloc(1,page);
    CHECK(header);
    *(uint32_t *)(header+1024)=1;
    *(uint32_t *)(header+1028)=63;
    memcpy(header+page-10,"SWAPSPACE2",10);
    int fd=open(path,O_CREAT|O_RDWR|O_EXCL,0600);
    CHECK(fd>=0 && write(fd,header,page)==(ssize_t)page && !ftruncate(fd,64*page));
    CHECK(!close(fd));
    CHECK(syscall(SYS_swapon,path,0)==-1 && errno==EINVAL);
    fd=open(path,O_RDWR);
    CHECK(fd>=0 && lseek(fd,page,SEEK_SET)==(off_t)page);
    for(unsigned i=1;i<64;i++)CHECK(write(fd,header,page)==(ssize_t)page);
    int block=0;
    CHECK(!ioctl(fd,FIBMAP,&block) && block>0);
    block=-1;
    CHECK(ioctl(fd,FIBMAP,&block)==-1 && errno==EINVAL);
    CHECK(syscall(SYS_swapon,path,0)==-1 && errno==EBUSY);
    CHECK(!close(fd) && !link(path,"/swap-link"));
    CHECK(!syscall(SYS_swapon,path,0x8009));
    CHECK(syscall(SYS_swapon,"/swap-link",0)==-1 && errno==EBUSY);
    CHECK(open(path,O_WRONLY)==-1 && errno==ETXTBSY);
    CHECK(truncate(path,0)==-1);
    CHECK(unlink(path)==-1 && errno==EPERM);
    CHECK(rename(path,"/swap-renamed")==-1);
    unsigned char *p=allocate(80*page);
    CHECK(!madvise(p,80*page,MADV_PAGEOUT) && used()==80*page);
    CHECK((entry(p)&31)==1 && (entry(p+63*page)&31)==0);
    CHECK(!syscall(SYS_swapoff,"/swap-link") && used()==17*page);
    verify(p,80*page);
    CHECK(!munmap(p,80*page) && !used());
    CHECK(!truncate(path,0) && !unlink(path) && !unlink("/swap-link"));
    free(header);
    puts("SWAP file pin, holes, aliases, priority and spill passed");
}

int main(int argc,char **argv)
{
    if(argc!=2 || strcmp(argv[1],"guest-test"))return 2;
    setbuf(stdout,NULL);
    page=sysconf(_SC_PAGESIZE);
    map=open("/proc/self/pagemap",O_RDONLY);CHECK(map>=0);
    const char *dev="/dev/vdb";
    CHECK(syscall(SYS_swapon,dev,0x80000000U)==-1 && errno==EINVAL);
    CHECK(syscall(SYS_swapoff,dev)==-1 && errno==EINVAL);
    pid_t child=fork();CHECK(child>=0);
    if(!child) {
        CHECK(!setuid(1000));
        CHECK(syscall(SYS_swapon,dev,0)==-1 && errno==EPERM);
        _exit(0);
    }
    child_ok(child);
    CHECK(!syscall(SYS_swapon,dev,0x8007));
    CHECK(syscall(SYS_swapon,dev,0)==-1 && errno==EBUSY);
    CHECK(open(dev,O_RDWR|O_EXCL)==-1 && errno==EBUSY);
    struct sysinfo info;CHECK(!sysinfo(&info) && info.totalswap>0 && used()==0);
    char report[512]={0};int fd=open("/proc/swaps",O_RDONLY);
    CHECK(fd>=0 && read(fd,report,sizeof(report)-1)>0 && strstr(report,dev));close(fd);
    puts("SWAP activated");
    file_area();
    aliases(dev);
    size_t len=32*page;
    unsigned char *p=allocate(len);
    CHECK(!madvise(p,len,MADV_PAGEOUT));
    printf("SWAP pageout used=%lu entry=%llx\n",used(),(unsigned long long)entry(p));
    CHECK(used()==len && entry(p)>>62==1);
    CHECK(!madvise(p,page,MADV_WILLNEED) && used()==len-page);
    verify(p,len);
    CHECK(!used() && entry(p)>>63);
    CHECK(!mlock(p,page));
    CHECK(madvise(p,page,MADV_PAGEOUT)==-1 && errno==EINVAL);
    CHECK(!munlock(p,page));
    CHECK(!madvise(p,len,MADV_PAGEOUT));
    CHECK(!madvise(p,page,MADV_DONTNEED) && !entry(p) && !*p);
    for(size_t i=0;i<page;i++)p[i]=(unsigned char)(i*13+1);
    child=fork();CHECK(child>=0);
    if(!child) {verify(p,len);p[0]=33;_exit(0);}
    child_ok(child);verify(p,len);
    CHECK(!munmap(p,len));p=allocate(len);
    CHECK(!madvise(p,len,MADV_PAGEOUT) && used());
    CHECK(!munmap(p,len) && !used());
    puts("SWAP data and fork passed");
    CHECK(!mkdir("/cg",0755) && !mount("none","/cg","cgroup2",0,NULL));
    put("/cg/cgroup.subtree_control","+memory");
    CHECK(!mkdir("/cg/a",0755));
    child=fork();CHECK(child>=0);
    if(!child) {
        put("/cg/a/cgroup.procs","0");
        put("/cg/a/memory.swap.max","0");
        unsigned char *b=allocate(4U<<20);
        CHECK(!madvise(b,page,MADV_PAGEOUT) && !used());
        put("/cg/a/memory.swap.max","8M");
        /* Cold advice retains data until pressure. A four-page deficit
         * should select the marked run before the normal scan cursor. */
        unsigned char vec[6];
        CHECK(!madvise(b+40*page,4*page,MADV_COLD));
        CHECK(!mincore(b+39*page,6*page,vec) && !used());
        for(unsigned i=0;i<6;i++)CHECK(vec[i]&1);
        char soft[32];
        snprintf(soft,sizeof(soft),"%llu",(unsigned long long)(get("/cg/a/memory.current")-4*page));
        put("/cg/a/memory.high",soft);
        CHECK(!mincore(b+39*page,6*page,vec) && (vec[0]&1) && (vec[5]&1));
        for(unsigned i=1;i<=4;i++)CHECK(!(vec[i]&1));
        put("/cg/a/memory.high","max");
        verify(b,4U<<20);
        CHECK(!used());
        put("/cg/a/memory.max","3M");
        printf("SWAP pressure resident=%llu swap=%llu\n",(unsigned long long)get("/cg/a/memory.current"),
            (unsigned long long)get("/cg/a/memory.swap.current"));
        CHECK(get("/cg/a/memory.current")<=(3U<<20) && get("/cg/a/memory.swap.current")>0);
        CHECK(syscall(SYS_swapoff,dev)==-1 && errno==ENOMEM);
        verify(b,4U<<20);
        CHECK(get("/cg/a/memory.current")<=(3U<<20));
        put("/cg/a/memory.max","max");
        verify(b,4U<<20);
        CHECK(!madvise(b,4U<<20,MADV_PAGEOUT) && used());
        _exit(0);
    }
    child_ok(child);
    CHECK(!used() && !get("/cg/a/memory.swap.current"));
    child=fork();CHECK(child>=0);
    if(!child) {
        put("/cg/a/cgroup.procs","0");
        size_t size=64*page;
        unsigned char *b=mmap(NULL,size,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
        CHECK(b!=MAP_FAILED);
        for(size_t i=0;i<size;i++)b[i]=(unsigned char)(i*13+i/page+1);
        char limit[32];snprintf(limit,sizeof(limit),"%zu",48*page);
        put("/cg/a/memory.max",limit);
        CHECK(get("/cg/a/memory.swap.current")>=16*page);
        verify(b,size);
        CHECK(get("/cg/a/memory.current")<=48*page);
        put("/cg/a/memory.max","max");
        CHECK(!munmap(b,size));
        _exit(0);
    }
    child_ok(child);
    CHECK(!used() && !get("/cg/a/memory.swap.current"));
    puts("SWAP shared reclaim under memory.max passed");
    CHECK(!rmdir("/cg/a") && !umount("/cg"));
    p=allocate(len);
    CHECK(!madvise(p,len,MADV_PAGEOUT) && used()==len);
    CHECK(!mprotect(p,page,PROT_NONE));
    CHECK(!syscall(SYS_swapoff,dev) && !sysinfo(&info) && !info.totalswap);
    CHECK(!mprotect(p,page,PROT_READ));
    verify(p,len);CHECK(!munmap(p,len));
    fd=open(dev,O_RDWR|O_EXCL);CHECK(fd>=0);close(fd);
    CHECK(!syscall(SYS_swapon,dev,0));
    puts("SWAP PASS");return 0;
}
