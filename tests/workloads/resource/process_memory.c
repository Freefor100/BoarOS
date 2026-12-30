#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#define CHECK(x) do {if(!(x)){dprintf(2,"PROCESS_MEMORY FAIL line=%d errno=%d %s\n",__LINE__,errno,#x);_exit(1);}}while(0)
#define ERROR(x,e) do {errno=0;CHECK((x)==-1&&errno==(e));}while(0)
static size_t page;
static void byte(int fd){CHECK(write(fd,"x",1)==1);}
static void await(int fd){char x;CHECK(read(fd,&x,1)==1&&x=='x');}
static void joined(pid_t c){int s;CHECK(waitpid(c,&s,0)==c&&WIFEXITED(s)&&!WEXITSTATUS(s));}

/* Guard pages keep the tested address range separate from the runtime. */
static void check_smaps_range(pid_t pid, const volatile unsigned char *address,
    size_t length, size_t rss, size_t pss, int dirty)
{
    char path[64], line[512];
    snprintf(path,sizeof(path),"/proc/%d/smaps",pid);
    FILE *f=fopen(path,"r");CHECK(f);
    size_t resident=SIZE_MAX,share=SIZE_MAX,shared=SIZE_MAX,private=SIZE_MAX;
    size_t shared_clean=SIZE_MAX,private_clean=SIZE_MAX,dirty_share=SIZE_MAX;
    int in=0;
    while (fgets(line,sizeof(line),f)) {
        unsigned long start,end;
        if (sscanf(line,"%lx-%lx",&start,&end)==2) {
            if (in) break;
            in=start==(uintptr_t)address && end-start==length;
        } else if (in) {
            if (sscanf(line,"Rss: %zu",&resident)==1 ||
                sscanf(line,"Pss: %zu",&share)==1 ||
                sscanf(line,"Shared_Clean: %zu",&shared_clean)==1 ||
                sscanf(line,"Shared_Dirty: %zu",&shared)==1 ||
                sscanf(line,"Private_Clean: %zu",&private_clean)==1 ||
                sscanf(line,"Private_Dirty: %zu",&private)==1) continue;
            (void)sscanf(line,"Pss_Dirty: %zu",&dirty_share);
        }
    }
    CHECK(!ferror(f) && !fclose(f) && in);
    CHECK(resident==rss/1024 && share==pss/1024);
    CHECK(shared+shared_clean==(pss<rss?resident:0));
    CHECK(private+private_clean==(pss==rss?resident:0));
    CHECK(private+shared==(dirty?resident:0) && dirty_share==(dirty?share:0));
}

static void check_smaps(pid_t pid, const volatile unsigned char *address,
    size_t rss, size_t pss, int dirty)
{
    check_smaps_range(pid,address,page,rss,pss,dirty);
}

static void sparse_smaps(void)
{
    enum { pages=69 };
    unsigned char *area=mmap(NULL,(pages+2)*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(area!=MAP_FAILED);
    unsigned char *data=area+page, present[pages];
    CHECK(!mprotect(data,pages*page,PROT_READ|PROT_WRITE));
    /* Sequential faults may populate neighbouring pages. Make the holes
     * explicit after the last write, including one at a batch boundary. */
    for (unsigned i=0;i<pages;i++) data[i*page]=1;
    const unsigned holes[]={3,32,52};
    for (unsigned i=0;i<sizeof(holes)/sizeof(holes[0]);i++)
        CHECK(!madvise(data+holes[i]*page,page,MADV_DONTNEED));
    size_t resident=(pages-sizeof(holes)/sizeof(holes[0]))*page;
    int done[2];CHECK(!pipe(done));
    pid_t child=fork();CHECK(child>=0);
    if (!child) {await(done[0]);_exit(0);}
    check_smaps_range(child,data,pages*page,resident,resident/2,1);
    byte(done[1]);
    int status;
    CHECK(waitpid(child,&status,0)==child && !status);
    check_smaps_range(getpid(),data,pages*page,resident,resident,1);
    CHECK(!mincore(data,pages*page,present));
    for (unsigned i=0;i<pages;i++)
        CHECK((present[i]&1U)==(i!=3 && i!=32 && i!=52));
    CHECK(!close(done[0]) && !close(done[1]) && !munmap(area,(pages+2)*page));
}

static void smaps_sharing(void)
{
    sparse_smaps();
    unsigned char *area=mmap(NULL,5*page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(area!=MAP_FAILED);
    volatile unsigned char *data=area+page,*zero=area+3*page;
    CHECK(!mprotect(area+page,page,PROT_READ|PROT_WRITE));
    CHECK(!mprotect(area+3*page,page,PROT_READ));
    *data=61;CHECK(!*zero);
    int to[2],from[2];CHECK(!pipe(to)&&!pipe(from));
    pid_t c=fork();CHECK(c>=0);
    if (!c) {
        await(to[0]);CHECK(*data==61 && !*zero);
        *data=93;byte(from[1]);await(to[0]);CHECK(*data==93);
        _exit(0);
    }
    check_smaps(getpid(),data,page,page/2,1);
    check_smaps(c,data,page,page/2,1);
    check_smaps(c,zero,0,0,0);
    byte(to[1]);await(from[0]);CHECK(*data==61);
    check_smaps(getpid(),data,page,page,1);
    check_smaps(c,data,page,page,1);
    byte(to[1]);joined(c);
    CHECK(!close(to[0])&&!close(to[1])&&!close(from[0])&&!close(from[1]));
    int fd=memfd_create("smaps",0);CHECK(fd>=0 && !ftruncate(fd,page));
    for (size_t i=1;i<=3;i+=2)
        CHECK(mmap(area+i*page,page,PROT_READ|PROT_WRITE,MAP_FIXED|MAP_SHARED,fd,0)==area+i*page);
    CHECK(!*data && !*zero);
    check_smaps(getpid(),data,page,page/2,0);
    CHECK(!mprotect(area+page,page,PROT_READ));
    CHECK(!mprotect(area+page,page,PROT_READ|PROT_WRITE));
    *data=73;CHECK(*zero==73);
    check_smaps(getpid(),data,page,page/2,1);
    check_smaps(getpid(),zero,page,page/2,0);
    CHECK(!munmap(area+page,page));
    check_smaps(getpid(),zero,page,page,1);
    CHECK(!ftruncate(fd,2*page) && pwrite(fd,"w",1,page)==1);
    CHECK(mmap(area+3*page,page,PROT_READ,MAP_FIXED|MAP_SHARED,fd,page)==area+3*page);
    CHECK(*zero=='w');
    check_smaps(getpid(),zero,page,page,1);
    CHECK(mmap(area+page,page,PROT_READ|PROT_WRITE,
        MAP_FIXED|MAP_SHARED|MAP_ANONYMOUS,-1,0)==area+page);
    CHECK(!*data);
    check_smaps(getpid(),data,page,page,0);
    *data=0;
    check_smaps(getpid(),data,page,page,1);
    CHECK(!close(fd) && !munmap(area,5*page));
    puts("PROCESS_MEMORY CASE smaps-cow-zero-alias PASS");
}

static void process_advice(void)
{
    unsigned char *p=mmap(NULL,3*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(p!=MAP_FAILED);
    memset(p,0x59,3*page);
    CHECK(!madvise(p,page,20) && p[0]==0x59);
    CHECK(!mlock(p,page));
    ERROR(madvise(p,page,20),EINVAL);
    ERROR(madvise(p,page,MADV_DONTNEED),EINVAL);
    CHECK(!madvise(p,1,24) && !p[0] && p[page]==0x59);
    ERROR(madvise(p,page,MADV_DONTNEED),EINVAL);
    CHECK(!munlock(p,page));
    int self=syscall(434,getpid(),0);
    CHECK(self>=0);
    struct iovec vec[9]={{p+page,3},{p+2*page+1,1}};
    ERROR(syscall(440,-1,vec,1,20,1),EINVAL);
    ERROR(syscall(440,-1,vec,1,20,0),EBADF);
    ERROR(syscall(440,-1,(void *)-1,1,20,0),EFAULT);
    ERROR(syscall(440,self,vec,1025,20,0),EINVAL);
    ERROR(syscall(440,self,NULL,0,-1,0),EINVAL);
    CHECK(syscall(440,self,vec,2,MADV_DONTNEED,0)==3 && !p[page] && p[2*page]==0x59);
    for(unsigned i=0;i<9;i++)vec[i]=(struct iovec){p+2*page,2};
    CHECK(syscall(440,self,vec,9,20,0)==18 && p[2*page]==0x59);
    CHECK(syscall(440,-10000,vec,1,20,0)==2 && syscall(440,-10001,vec,1,20,0)==2);
    CHECK(!close(self));
    int gate[2];CHECK(!pipe(gate));
    pid_t child=fork();CHECK(child>=0);
    if(!child) {
        await(gate[0]);
        CHECK(p[2*page]==0x59);
        _exit(0);
    }
    int fd=syscall(434,child,0);
    CHECK(fd>=0);
    ERROR(syscall(440,fd,vec,1,MADV_DONTNEED,0),EINVAL);
    CHECK(syscall(440,fd,vec,1,20,0)==2);
    byte(gate[1]);joined(child);
    ERROR(syscall(440,fd,vec,1,20,0),ESRCH);
    CHECK(!close(fd) && !close(gate[0]) && !close(gate[1]) && !munmap(p,3*page));
    puts("PROCESS_MEMORY CASE madvise-locked-cold-pidfd-prefix PASS");
}
static void permissions(void)
{
    pid_t helper=fork();CHECK(helper>=0);
    if(!helper){
        struct {uint32_t version;int32_t pid;} header={0x20080522,0};
        struct {uint32_t effective,permitted,inheritable;} caps[2]={{0}};
        CHECK(!syscall(SYS_capset,&header,caps));
        int to[2],from[2];CHECK(!pipe(to)&&!pipe(from));pid_t child=fork();CHECK(child>=0);
        if(!child){
            CHECK(!prctl(PR_SET_DUMPABLE,1));byte(from[1]);await(to[0]);
            CHECK(!prctl(PR_SET_DUMPABLE,0));byte(from[1]);await(to[0]);_exit(0);
        }
        await(from[0]);unsigned char value=1;struct iovec iov={&value,1};
        int fd=syscall(434,child,0);
        CHECK(fd>=0);
        struct iovec range={(void *)((uintptr_t)&value & ~(page-1)),1};
        ERROR(syscall(440,fd,&range,1,20,0),EPERM);
        byte(to[1]);await(from[0]);
        ERROR(syscall(440,fd,&range,1,20,0),EACCES);
        CHECK(!close(fd));
        ERROR(process_vm_readv(child,&iov,1,&iov,1,0),EPERM);
        ERROR(process_vm_writev(child,&iov,1,&iov,1,0),EPERM);
        byte(to[1]);joined(child);_exit(0);
    }
    joined(helper);puts("PROCESS_MEMORY CASE realcreds-dumpable-denial PASS");
}
static void mapping_permissions(const unsigned char *address, const char *expected)
{
    FILE *maps = fopen("/proc/self/maps", "r");
    CHECK(maps);
    char line[512], mode[5];
    unsigned long begin, end;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx %4s", &begin, &end, mode) == 3 &&
                (uintptr_t)address >= begin && (uintptr_t)address < end) {
            if (strcmp(mode, expected)) {
                dprintf(2, "map permissions %s, expected %s\n", mode, expected);
                CHECK(0);
            }
            CHECK(!fclose(maps));
            return;
        }
    }
    CHECK(0);
}

static void write_only_mapping(void)
{
#ifdef __riscv
    const char *private_mode = "rw-p", *shared_mode = "rw-s";
#else
    const char *private_mode = "-w-p", *shared_mode = "-w-s";
#endif
    unsigned char *data = mmap(NULL, page * 2, PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(data != MAP_FAILED);
    mapping_permissions(data, private_mode);
    CHECK(*(volatile unsigned char *)data == 0);
    *(volatile unsigned char *)data = 39;
    CHECK(*(volatile unsigned char *)data == 39);
    CHECK(!mprotect(data, page, PROT_READ | PROT_WRITE));
    mapping_permissions(data, "rw-p");
    mapping_permissions(data + page, private_mode);
    CHECK(!mprotect(data, page, PROT_WRITE));
    mapping_permissions(data, private_mode);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        mapping_permissions(data, private_mode);
        CHECK(*(volatile unsigned char *)data == 39);
        *(volatile unsigned char *)data = 83;
        CHECK(*(volatile unsigned char *)data == 83);
        _exit(0);
    }
    joined(child);
    CHECK(*(volatile unsigned char *)data == 39 && !munmap(data, page * 2));

    char name[] = "/tmp/write-only-map-XXXXXX";
    int fd = mkstemp(name);
    CHECK(fd >= 0 && !unlink(name) && !ftruncate(fd, page));
    data = mmap(NULL, page, PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(data != MAP_FAILED);
    mapping_permissions(data, shared_mode);
    CHECK(*(volatile unsigned char *)data == 0);
    *(volatile unsigned char *)data = 71;
    CHECK(!msync(data, page, MS_SYNC));
    CHECK(*(volatile unsigned char *)data == 71);
    CHECK(!munmap(data, page) && !close(fd));
    puts("PROCESS_MEMORY CASE logical-write-only-permissions PASS");
}

static void replaced_mm(const char *program)
{
    int fd=memfd_create("exec-share",0);
    CHECK(fd>=0 && !ftruncate(fd,page) && pwrite(fd,"s",1,0)==1);
    volatile unsigned char *shared=mmap(NULL,page,PROT_READ,MAP_SHARED,fd,0);
    CHECK(shared!=MAP_FAILED && *shared=='s');
    int to[2],from[2];CHECK(!pipe(to)&&!pipe(from));pid_t c=fork();CHECK(c>=0);
    if(!c){
        char input[24],output[24],backing[24];
        snprintf(input,sizeof(input),"%d",to[0]);snprintf(output,sizeof(output),"%d",from[1]);
        snprintf(backing,sizeof(backing),"%d",fd);
        execl(program,program,"--exec-child",input,output,backing,(char *)0);_exit(1);
    }
    uintptr_t pointer;CHECK(read(from[0],&pointer,sizeof(pointer))==sizeof(pointer));
    /* exec replaced the private address space, but both mappings of the
     * inherited file must still contribute to its proportional size. */
    check_smaps(getpid(),shared,page,page/2,1);
    unsigned char value=0;struct iovec local={&value,1},remote={(void *)pointer,1};
    CHECK(process_vm_readv(c,&local,1,&remote,1,0)==1&&value==119);
    value=123;CHECK(process_vm_writev(c,&local,1,&remote,1,0)==1);
    byte(to[1]);joined(c);
    check_smaps(getpid(),shared,page,page,1);
    CHECK(!munmap((void *)shared,page) && !close(fd));
    CHECK(!close(to[0])&&!close(to[1])&&!close(from[0])&&!close(from[1]));
    puts("PROCESS_MEMORY CASE exec-new-mm PASS");
}
int main(int argc,char **argv)
{
    page=sysconf(_SC_PAGESIZE);CHECK(page==4096||page==16384);
    if(argc==5&&!strcmp(argv[1],"--exec-child")){
        int input=atoi(argv[2]),output=atoi(argv[3]);
        unsigned char *p=mmap(0,page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);CHECK(p!=MAP_FAILED);
        volatile unsigned char *s=mmap(NULL,page,PROT_READ,MAP_SHARED,atoi(argv[4]),0);
        CHECK(s!=MAP_FAILED && *s=='s');
        p[0]=119;uintptr_t pointer=(uintptr_t)p;CHECK(write(output,&pointer,sizeof(pointer))==sizeof(pointer));
        await(input);CHECK(p[0]==123);_exit(0);
    }
    char input[16]="remote-memory",output[16]={0};
    struct iovec local={output,sizeof(output)},remote={input,sizeof(input)};
    CHECK(process_vm_readv(getpid(),&local,1,&remote,1,0)==16&&!memcmp(input,output,16));
    puts("PROCESS_MEMORY CASE self-read PASS");
    ERROR(process_vm_readv(getpid(),0,0,0,0,1),EINVAL);
    CHECK(process_vm_readv(-1,0,0,(void *)-1,1025,0)==0);
    CHECK(process_vm_readv(-1,&local,1,0,0,0)==0);
    ERROR(process_vm_readv(-1,&local,1,&remote,1,0),ESRCH);
    ERROR(process_vm_readv(getpid(),(void *)-1,1,&remote,1,0),EFAULT);
    ERROR(process_vm_readv(getpid(),&local,1025,&remote,1,0),EINVAL);
    remote.iov_len=SIZE_MAX;ERROR(process_vm_readv(getpid(),&local,1,&remote,1,0),EINVAL);
    remote=(struct iovec){(void *)-1,1};ERROR(process_vm_readv(getpid(),&local,1,&remote,1,0),EFAULT);
    puts("PROCESS_MEMORY CASE validation-order PASS");
    unsigned char *p=mmap(0,3*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);CHECK(p!=MAP_FAILED);
    memset(p,41,3*page);CHECK(!mprotect(p+page,page,PROT_NONE));
    local=(struct iovec){output,8};remote=(struct iovec){p+page-4,8};
    CHECK(process_vm_readv(getpid(),&local,1,&remote,1,0)==4);
    CHECK(process_vm_writev(getpid(),&local,1,&remote,1,0)==4);
    struct iovec crossing={p+page-4,8}, valid={input,8};
    CHECK(process_vm_readv(getpid(),&crossing,1,&valid,1,0)==4);
    CHECK(!memcmp(p+page-4,input,4));
    valid.iov_base=output;
    CHECK(process_vm_writev(getpid(),&crossing,1,&valid,1,0)==4);
    CHECK(!memcmp(input,output,4));
    CHECK(!mprotect(p+page,page,PROT_READ));remote=(struct iovec){p+page,8};
    ERROR(process_vm_writev(getpid(),&local,1,&remote,1,0),EFAULT);
    struct iovec many[9];for(unsigned i=0;i<9;i++)many[i]=(struct iovec){p+2*page+i,1};
    local=(struct iovec){output,9};CHECK(process_vm_readv(getpid(),&local,1,many,9,0)==9);
    puts("PROCESS_MEMORY CASE partial-readonly-heap-iov PASS");
    int to[2],from[2];CHECK(!pipe(to)&&!pipe(from));pid_t c=fork();CHECK(c>=0);
    if(!c){byte(from[1]);await(to[0]);CHECK(p[0]==73&&p[2*page]==41);byte(from[1]);_exit(0);}
    await(from[0]);unsigned char value=73;local=(struct iovec){&value,1};remote=(struct iovec){p,1};
    CHECK(process_vm_writev(c,&local,1,&remote,1,0)==1&&p[0]==41);
    byte(to[1]);await(from[0]);joined(c);
    ERROR(process_vm_readv(c,&local,1,&remote,1,0),ESRCH);
    CHECK(!close(to[0])&&!close(to[1])&&!close(from[0])&&!close(from[1])&&!munmap(p,3*page));
    puts("PROCESS_MEMORY CASE child-cow-exit PASS");
    smaps_sharing();process_advice();permissions();write_only_mapping();replaced_mm(argv[0]);
    puts("PROCESS_MEMORY PASS");return 0;
}
