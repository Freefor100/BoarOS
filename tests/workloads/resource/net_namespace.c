#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/nsfs.h>
#include <linux/sched.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    dprintf(2,"NETNS FAIL line=%d errno=%d %s\n",__LINE__,errno,#x);_exit(1); \
} } while (0)
#define ERROR(x,e) do { errno=0;CHECK((x)==-1 && errno==(e)); } while (0)

static char clone_stack[65536] __attribute__((aligned(16)));

static int namespace_open(const char *name)
{
    int fd=open(name,O_RDONLY|O_CLOEXEC);
    CHECK(fd>=0);
    return fd;
}

static ino_t inode_of(int fd)
{
    struct stat st;
    CHECK(!fstat(fd,&st));
    return st.st_ino;
}

static ino_t current_net(void)
{
    int fd=namespace_open("/proc/self/ns/net");
    ino_t id=inode_of(fd);
    CHECK(!close(fd));
    return id;
}

static void join(pid_t pid)
{
    int status;
    CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && WEXITSTATUS(status)==0);
}

static int clone_child(void *data)
{
    CHECK(current_net()!=*(ino_t *)data);
    return 0;
}

static void check_link(const char *name,ino_t id)
{
    char expected[64],actual[64];
    int n=snprintf(expected,sizeof(expected),"net:[%llu]",(unsigned long long)id);
    CHECK(n>0 && n<(int)sizeof(expected));
    CHECK(readlink(name,actual,sizeof(actual))==n && !memcmp(expected,actual,n));
}

int main(void)
{
    CHECK(!mkdir("/proc",0755) || errno==EEXIST);
    CHECK(!mount("proc","/proc","proc",0,NULL));
    int initial=namespace_open("/proc/self/ns/net");
    ino_t initial_id=inode_of(initial);
    int thread=namespace_open("/proc/thread-self/ns/net");
    CHECK(inode_of(thread)==initial_id && !close(thread));
    CHECK(ioctl(initial,NS_GET_NSTYPE)==CLONE_NEWNET);
    check_link("/proc/self/ns/net",initial_id);
    char path[64];
    snprintf(path,sizeof(path),"/proc/self/fd/%d",initial);
    check_link(path,initial_id);
    ERROR(setns(initial,CLONE_NEWUTS),EINVAL);

    CHECK(!unshare(CLONE_NEWNET));
    int own=namespace_open("/proc/self/ns/net");
    ino_t own_id=inode_of(own);
    CHECK(own_id!=initial_id);
    const char *named="/netns-file";
    int placeholder=open(named,O_CREAT|O_EXCL|O_RDONLY,0600);
    CHECK(placeholder>=0 && !close(placeholder));
    CHECK(!mount("/proc/self/ns/net",named,NULL,MS_BIND,NULL));
    struct statfs fs;
    CHECK(!statfs(named,&fs) && (unsigned long)fs.f_type==0x6e736673UL);

    pid_t child=clone(clone_child,clone_stack+sizeof(clone_stack),CLONE_NEWNET|SIGCHLD,&own_id);
    CHECK(child>=0);
    join(child);

    int ready[2],finish[2],pidfd=-1;
    CHECK(!pipe(ready) && !pipe(finish));
    struct clone_args args={.flags=CLONE_NEWNET|CLONE_NEWUTS|CLONE_PIDFD,
        .pidfd=(unsigned long)&pidfd,.exit_signal=SIGCHLD};
    child=syscall(SYS_clone3,&args,sizeof(args));
    CHECK(child>=0);
    char byte='x';
    if(!child) {
        CHECK(current_net()!=own_id);
        CHECK(!sethostname("netns-child",11));
        CHECK(write(ready[1],&byte,1)==1 && read(finish[0],&byte,1)==1);
        _exit(0);
    }
    CHECK(pidfd>=0 && read(ready[0],&byte,1)==1);
    snprintf(path,sizeof(path),"/proc/%d/ns/net",child);
    int child_ns=namespace_open(path);
    ino_t child_id=inode_of(child_ns);
    CHECK(child_id!=initial_id && child_id!=own_id);
    CHECK(!setns(pidfd,CLONE_NEWNET|CLONE_NEWUTS));
    CHECK(current_net()==child_id);
    char hostname[64];
    CHECK(!gethostname(hostname,sizeof(hostname)) && !strcmp(hostname,"netns-child"));
    CHECK(!close(own));
    int bound=namespace_open(named);
    CHECK(ioctl(bound,NS_GET_NSTYPE)==CLONE_NEWNET && inode_of(bound)==own_id);
    CHECK(!setns(bound,0) && current_net()==own_id);
    CHECK(write(finish[1],&byte,1)==1);
    join(child);
    CHECK(!setns(child_ns,0) && current_net()==child_id);
    ERROR(setns(pidfd,CLONE_NEWNET),ESRCH);
    CHECK(!setns(initial,CLONE_NEWNET) && current_net()==initial_id);
    CHECK(!close(child_ns) && !close(pidfd));
    CHECK(!umount2(named,MNT_DETACH) && !unlink(named));
    CHECK(!setns(bound,0) && current_net()==own_id && !close(bound));
    CHECK(!setns(initial,0) && current_net()==initial_id);

    child=fork();
    CHECK(child>=0);
    if(!child) {
        CHECK(!setuid(65534));
        ERROR(unshare(CLONE_NEWNET),EPERM);
        ERROR(setns(initial,CLONE_NEWNET),EPERM);
        _exit(0);
    }
    join(child);
    CHECK(!close(initial));
    CHECK(!close(ready[0]) && !close(ready[1]) && !close(finish[0]) && !close(finish[1]));
    CHECK(!umount("/proc"));
    puts("NETNS PASS clone clone3 unshare proc and setns");
    return 0;
}
