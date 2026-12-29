#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/bpf.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { dprintf(2,"BPF DEVICE FAIL line %d errno=%d %s\n",__LINE__,errno,#x); exit(1); } } while (0)
#define ERROR(x,e) do { errno=0; CHECK((x)==-1 && errno==(e)); } while (0)

static int call(unsigned command,union bpf_attr *a)
{
    return syscall(SYS_bpf,command,a,sizeof(*a));
}
static int load(struct bpf_insn *code,unsigned count)
{
    union bpf_attr a={
        .prog_type=BPF_PROG_TYPE_CGROUP_DEVICE, .insn_cnt=count,
        .insns=(uintptr_t)code,.license=(uintptr_t)"GPL",
        .func_info_rec_size=8,.line_info_rec_size=16
    };
    return call(BPF_PROG_LOAD,&a);
}
#define INS(op,d,s,o,i) { .code=(op),.dst_reg=(d),.src_reg=(s),.off=(o),.imm=(i) }
static int policy(unsigned mask)
{
    /* Deny only the requested operations on character device 1:3. */
    struct bpf_insn code[]={
        INS(0x61,2,1,0,0),INS(0x57,2,0,0,0xffff),INS(0x55,2,0,6,BPF_DEVCG_DEV_CHAR),
        INS(0x61,2,1,4,0),INS(0x55,2,0,4,1),
        INS(0x61,2,1,8,0),INS(0x55,2,0,2,3),
        INS(0x61,2,1,0,0),INS(0x45,2,0,2,mask<<16),
        INS(0xb7,0,0,0,1),INS(0x95,0,0,0,0),
        INS(0xb7,0,0,0,0),INS(0x95,0,0,0,0),
    };
    int fd=load(code,sizeof(code)/sizeof(*code));
    CHECK(fd>=0);
    return fd;
}
static int change(int cmd,int group,int prog,unsigned flags,int replace)
{
    union bpf_attr a={.target_fd=group,.attach_bpf_fd=prog,
        .attach_type=BPF_CGROUP_DEVICE,.attach_flags=flags,.replace_bpf_fd=replace};
    return call(cmd,&a);
}
static void move(int group)
{
    int fd=openat(group,"cgroup.procs",O_WRONLY);
    CHECK(fd>=0 && write(fd,"0",1)==1 && !close(fd));
}
static void allowed(const char *path,int flags)
{
    int fd=open(path,flags);
    CHECK(fd>=0 && !close(fd));
}
static void check_rules(int child,int outer)
{
    move(child);
    allowed("/tmp/device-null",O_RDONLY);
    allowed("/tmp/device-null",O_PATH);
    allowed("/tmp/device-zero",O_RDWR);
    ERROR(open("/tmp/device-null",O_WRONLY),EPERM);
    ERROR(open("/tmp/device-null",O_RDWR),EPERM);
    ERROR(access("/tmp/device-null",W_OK),EPERM);
    ERROR(mknod("/tmp/filtered",S_IFCHR|0600,makedev(1,3)),EPERM);
    CHECK(!mknod("/tmp/permitted",S_IFCHR|0600,makedev(1,5)));
    CHECK(!unlink("/tmp/permitted"));
    move(outer);
    allowed("/tmp/device-null",O_WRONLY);
}
int main(void)
{
    CHECK(!mknod("/tmp/device-null",S_IFCHR|0666,makedev(1,3)));
    CHECK(!mknod("/tmp/device-zero",S_IFCHR|0666,makedev(1,5)));
    CHECK(!mkdir("/tmp/policy",0755));
    CHECK(!mount("cgroup2","/tmp/policy","cgroup2",0,NULL));
    int top=open("/tmp/policy",O_DIRECTORY|O_RDONLY);
    CHECK(top>=0 && !mkdirat(top,"p",0755));
    int parent=openat(top,"p",O_DIRECTORY|O_RDONLY);
    CHECK(parent>=0 && !mkdirat(parent,"c",0755));
    int child=openat(parent,"c",O_DIRECTORY|O_RDONLY);
    CHECK(child>=0);
    struct bpf_insn bad[]={ INS(0x61,0,1,12,0), INS(0x95,0,0,0,0) };
    ERROR(load(bad,2),EACCES);
    bad[0]=(struct bpf_insn)INS(0xb7,0,0,0,2);
    ERROR(load(bad,2),EINVAL);
    int write_policy=policy(BPF_DEVCG_ACC_WRITE), create_policy=policy(BPF_DEVCG_ACC_MKNOD);
    int permit=policy(0);
    unsigned multi=BPF_F_ALLOW_MULTI;
    CHECK(!change(BPF_PROG_ATTACH,parent,write_policy,multi,0));
    ERROR(change(BPF_PROG_ATTACH,parent,write_policy,multi,0),EINVAL);
    CHECK(!change(BPF_PROG_ATTACH,child,create_policy,multi,0));
    unsigned ids[2]={0};
    union bpf_attr a={0};
    a.query.target_fd=child;
    a.query.attach_type=BPF_CGROUP_DEVICE;
    a.query.prog_ids=(uintptr_t)ids;
    a.query.prog_cnt=2;
    CHECK(!call(BPF_PROG_QUERY,&a) && a.query.prog_cnt==1 && a.query.attach_flags==multi && ids[0]);
    unsigned local=ids[0];
    a.query.query_flags=BPF_F_QUERY_EFFECTIVE;
    ERROR(call(BPF_PROG_QUERY,&a),ENOSPC);
    CHECK(a.query.prog_cnt==2 && !a.query.attach_flags);
    CHECK(!call(BPF_PROG_QUERY,&a) && ids[0]==local && ids[1] && ids[1]!=ids[0]);
    pid_t pid=fork();CHECK(pid>=0);
    if (!pid) {
        CHECK(!setuid(1000));
        ERROR(call(BPF_PROG_QUERY,&a),EPERM);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    check_rules(child,top);
    /* Replacing a deny program with another deny program must never
     * expose an empty set to a process opening the device. */
    int alternate=policy(BPF_DEVCG_ACC_WRITE),gate[2];
    CHECK(!pipe(gate));
    pid=fork();CHECK(pid>=0);
    if (!pid) {
        close(gate[0]);
        move(child);
        CHECK(write(gate[1],"x",1)==1);
        for (int i=0;i<256;i++) ERROR(open("/tmp/device-null",O_WRONLY),EPERM);
        _exit(0);
    }
    char byte;
    close(gate[1]);
    CHECK(read(gate[0],&byte,1)==1 && !close(gate[0]));
    for (int i=0;i<64;i++) {
        CHECK(!change(BPF_PROG_ATTACH,parent,alternate,multi|BPF_F_REPLACE,write_policy));
        CHECK(!change(BPF_PROG_ATTACH,parent,write_policy,multi|BPF_F_REPLACE,alternate));
    }
    CHECK(waitpid(pid,&status,0)==pid && WIFEXITED(status) && !WEXITSTATUS(status));
    CHECK(!close(alternate));
    CHECK(!change(BPF_PROG_ATTACH,parent,permit,multi|BPF_F_REPLACE,write_policy));
    move(child);
    allowed("/tmp/device-null",O_WRONLY);
    ERROR(mknod("/tmp/filtered",S_IFCHR|0600,makedev(1,3)),EPERM);
    move(top);
    CHECK(!change(BPF_PROG_DETACH,parent,permit,0,0));
    CHECK(!change(BPF_PROG_DETACH,child,create_policy,0,0));
    CHECK(!change(BPF_PROG_ATTACH,parent,write_policy,0,0));
    ERROR(change(BPF_PROG_ATTACH,child,permit,multi,0),EPERM);
    CHECK(!change(BPF_PROG_DETACH,parent,0,0,0));
    CHECK(!change(BPF_PROG_ATTACH,parent,write_policy,BPF_F_ALLOW_OVERRIDE,0));
    CHECK(!change(BPF_PROG_ATTACH,child,permit,0,0));
    move(child);
    allowed("/tmp/device-null",O_WRONLY);
    CHECK(!change(BPF_PROG_DETACH,child,0,0,0));
    CHECK(!close(write_policy) && !close(create_policy) && !close(permit));
    ERROR(open("/tmp/device-null",O_WRONLY),EPERM);
    move(top);
    CHECK(!close(child) && !unlinkat(parent,"c",AT_REMOVEDIR));
    CHECK(!close(parent) && !unlinkat(top,"p",AT_REMOVEDIR));
    /* Exercise snapshots larger than the inline array, including removal
     * after all program descriptors have gone away. */
    int nested[6]={top};
    int deny=policy(BPF_DEVCG_ACC_WRITE);
    permit=policy(0);
    for (int i=1;i<6;i++) {
        CHECK(!mkdirat(nested[i-1],"d",0755));
        nested[i]=openat(nested[i-1],"d",O_DIRECTORY|O_RDONLY);
        CHECK(nested[i]>=0 && !change(BPF_PROG_ATTACH,nested[i],i==1?deny:permit,multi,0));
    }
    CHECK(!close(deny) && !close(permit));
    move(nested[5]);
    ERROR(open("/tmp/device-null",O_WRONLY),EPERM);
    move(top);
    for (int i=5;i>0;i--) CHECK(!close(nested[i]) && !unlinkat(nested[i-1],"d",AT_REMOVEDIR));
    CHECK(!close(top) && !umount("/tmp/policy") && !rmdir("/tmp/policy"));
    CHECK(!unlink("/tmp/device-null") && !unlink("/tmp/device-zero"));
    puts("BPF DEVICE PASS inherited restrictions, query, replace, detach and removal");
    return 0;
}
