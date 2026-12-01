#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/sendfile.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/uio.h>
#include <unistd.h>

static const char *stage;
static void diagnostic_text(const char *text)
{ (void)write(STDERR_FILENO, text, strlen(text)); }
static void diagnostic_number(unsigned value)
{
    char digits[16], *end = digits + sizeof(digits), *start = end;
    do { *--start = '0' + value % 10; value /= 10; } while (value);
    (void)write(STDERR_FILENO, start, (size_t)(end - start));
}
static int failure(unsigned line, const char *expression)
{
    unsigned error = (unsigned)errno;
    diagnostic_text("fat32 failure stage="); diagnostic_text(stage);
    diagnostic_text(" line="); diagnostic_number(line);
    diagnostic_text(" errno="); diagnostic_number(error);
    diagnostic_text(": "); diagnostic_text(expression); diagnostic_text("\n");
    return 1;
}
#define CHECK(expr) do { if (!(expr)) return failure(__LINE__, #expr); } while (0)
#define FAILS(expr, expected) do { errno = 0; CHECK((expr) == -1 && errno == (expected)); } while (0)
#define BASE "/fat-test/boaros-probe"
#define LONG BASE "/Long Unicode 文件😀.txt"
#define MOVED BASE "/Moved long name.txt"
#define LIMITED BASE "/LIMIT.BIN"
#define LIMIT_MAP BASE "/LIMITMAP.BIN"
static unsigned char expected[65536], actual[65536];

static int contents(int fd, const void *data, size_t n)
{
    return n <= sizeof(actual) && pread(fd, actual, n, 0) == (ssize_t)n &&
        !memcmp(actual, data, n);
}

static int named(const char *path, const void *data, size_t n)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    int same = contents(fd, data, n);
    return close(fd) == 0 && same;
}

static int limit_signal(const sigset_t *set, int present)
{
    struct timespec zero = {0};
    siginfo_t info;
    errno = 0;
    int result = sigtimedwait(set, &info, &zero);
    return present ? result == SIGXFSZ && info.si_signo == SIGXFSZ
                   : result == -1 && errno == EAGAIN;
}

static int limit_mapping_contents(int fd, size_t page)
{
    if (page > sizeof(actual) || pread(fd, actual, page, 0) != (ssize_t)page)
        return 0;
    for (size_t i = 0; i < page; ++i)
        if (actual[i] != (i == 17 ? 'M' : 0)) return 0;
    struct stat st;
    return fstat(fd, &st) == 0 && st.st_size == (off_t)page;
}

static int file_size_limit(size_t page)
{
    struct rlimit saved, limited;
    struct stat st;
    sigset_t set, oldmask;
    CHECK(getrlimit(RLIMIT_FSIZE, &saved) == 0 && sigemptyset(&set) == 0 &&
          sigaddset(&set, SIGXFSZ) == 0 &&
          sigprocmask(SIG_BLOCK, &set, &oldmask) == 0 && limit_signal(&set, 0));
    int fd = open(LIMITED, O_CREAT | O_EXCL | O_RDWR, 0644);
    int mapped = open(LIMIT_MAP, O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(fd >= 0 && mapped >= 0 && ftruncate(mapped, (off_t)page) == 0);
    volatile unsigned char *shared = mmap(0, page, PROT_READ | PROT_WRITE,
                                           MAP_SHARED, mapped, 0);
    CHECK(shared != MAP_FAILED);
    /* 先接纳这一页的修改；下调限制不撤销旧脏页，也不缩小已有文件。 */
    shared[17] = 'M';
    limited = saved;
    limited.rlim_cur = 8;
    CHECK(setrlimit(RLIMIT_FSIZE, &limited) == 0);

    CHECK(write(fd, "ABCDEF", 6) == 6 && lseek(fd, 0, SEEK_CUR) == 6 &&
          fstat(fd, &st) == 0 && st.st_size == 6 &&
          write(fd, "ghij", 4) == 2 && lseek(fd, 0, SEEK_CUR) == 8 &&
          contents(fd, "ABCDEFgh", 8) && fstat(fd, &st) == 0 &&
          st.st_size == 8 && limit_signal(&set, 0));
    FAILS(write(fd, "!", 1), EFBIG);
    CHECK(lseek(fd, 0, SEEK_CUR) == 8 && contents(fd, "ABCDEFgh", 8) &&
          limit_signal(&set, 1) && limit_signal(&set, 0));
    CHECK(write(fd, "", 0) == 0 && limit_signal(&set, 0));
    CHECK(lseek(fd, 3, SEEK_SET) == 3 && pwrite(fd, "YZ", 2, 7) == 1 &&
          lseek(fd, 0, SEEK_CUR) == 3 && contents(fd, "ABCDEFgY", 8) &&
          fstat(fd, &st) == 0 && st.st_size == 8 && limit_signal(&set, 0));
    FAILS(ftruncate(fd, 9), EFBIG);
    CHECK(contents(fd, "ABCDEFgY", 8) && lseek(fd, 0, SEEK_CUR) == 3 &&
          fstat(fd, &st) == 0 && st.st_size == 8 &&
          limit_signal(&set, 1) && limit_signal(&set, 0));
    CHECK(ftruncate(fd, 6) == 0 && lseek(fd, 0, SEEK_CUR) == 3 &&
          contents(fd, "ABCDEF", 6) && fstat(fd, &st) == 0 &&
          st.st_size == 6 && limit_signal(&set, 0));

    struct iovec vector[2] = {{"12", 2}, {"345", 3}};
    CHECK(lseek(fd, 5, SEEK_SET) == 5 && writev(fd, vector, 2) == 3 &&
          lseek(fd, 0, SEEK_CUR) == 8 && contents(fd, "ABCDE123", 8) &&
          fstat(fd, &st) == 0 && st.st_size == 8 && limit_signal(&set, 0));
    FAILS(writev(fd, vector, 2), EFBIG);
    CHECK(lseek(fd, 0, SEEK_CUR) == 8 && limit_signal(&set, 1) &&
          limit_signal(&set, 0) && ftruncate(fd, 6) == 0 &&
          fstat(fd, &st) == 0 && st.st_size == 6);
    int append = open(LIMITED, O_WRONLY | O_APPEND);
    CHECK(append >= 0 && lseek(append, 1, SEEK_SET) == 1 &&
          write(append, "xyZQ", 4) == 2 && lseek(append, 0, SEEK_CUR) == 8 &&
          lseek(fd, 0, SEEK_CUR) == 8 && contents(fd, "ABCDE1xy", 8) &&
          fstat(fd, &st) == 0 && st.st_size == 8 && limit_signal(&set, 0));
    FAILS(write(append, "!", 1), EFBIG);
    CHECK(lseek(append, 0, SEEK_CUR) == 8 && contents(fd, "ABCDE1xy", 8) &&
          limit_signal(&set, 1) && limit_signal(&set, 0) && close(append) == 0);
    CHECK(msync((void *)shared, page, MS_SYNC) == 0 && fsync(mapped) == 0 &&
          limit_mapping_contents(mapped, page) && limit_signal(&set, 0) &&
          munmap((void *)shared, page) == 0 && fsync(fd) == 0 &&
          close(mapped) == 0 && close(fd) == 0);
    CHECK(setrlimit(RLIMIT_FSIZE, &saved) == 0 && limit_signal(&set, 0) &&
          sigprocmask(SIG_SETMASK, &oldmask, 0) == 0);
    return 0;
}

static unsigned char direct_data[32768] __attribute__((aligned(16384)));
static int direct_contract(void)
{
    stage="direct";
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    int fd=open(BASE "/DIRECT.BIN",O_CREAT|O_RDWR|O_DIRECT,0600);CHECK(fd>=0);
    memset(direct_data,0x41,sizeof(direct_data));
    /* FAT growth uses the documented buffered fallback, including unaligned I/O. */
    CHECK(pwrite(fd,direct_data+1,7,0)==7);
    CHECK(ftruncate(fd,0)==0);
    CHECK(pwrite(fd,direct_data,2*page,0)==(ssize_t)(2*page));
    FAILS(pwrite(fd,direct_data+1,512,0),EINVAL);
    FAILS(pread(fd,direct_data,511,0),EINVAL);
    struct iovec bad[2]={{direct_data,256},{direct_data+256,256}};
    FAILS(preadv(fd,bad,2,0),EINVAL);
    unsigned char *map=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    CHECK(map!=MAP_FAILED);
    map[0]=0x62;
    CHECK(pread(fd,direct_data,page,0)==(ssize_t)page && direct_data[0]==0x62);
    /* Revoke/refault the very mapping supplying or receiving the user bytes. */
    map[0]=0x63;
    CHECK(pwrite(fd,map,page,page)==(ssize_t)page);
    CHECK(map[page]==0x63);
    CHECK(pread(fd,map,page,page)==(ssize_t)page && map[0]==0x63);
    CHECK(munmap(map,2*page)==0);
    void *fault=mmap(NULL,page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(fault!=MAP_FAILED);
    FAILS(pwrite(fd,fault,page,0),EFAULT);
    FAILS(pread(fd,fault,page,0),EFAULT);
    CHECK(munmap(fault,page)==0);
    CHECK(pread(fd,direct_data,page,0)==(ssize_t)page);
    CHECK(ftruncate(fd,page+17)==0);
    CHECK(pread(fd,direct_data,page,page)==17);
    CHECK(pwrite(fd,direct_data+1,31,page+1)==31);
    CHECK(ftruncate(fd,0)==0);
    CHECK(pread(fd,direct_data,page,0)==0);
    CHECK(pwrite(fd,direct_data,page,0)==(ssize_t)page);
    void *partial=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(partial!=MAP_FAILED && mprotect((char *)partial+page,page,PROT_NONE)==0);
    CHECK(ftruncate(fd,0)==0);
    CHECK(pwrite(fd,partial,2*page,0)==(ssize_t)page);
    CHECK(pwrite(fd,direct_data+1,1,page+1)==1);
    CHECK(munmap(partial,2*page)==0);
    CHECK(ftruncate(fd,page)==0);
    CHECK(mknod("/dev/dio-loop",S_IFBLK|0600,makedev(7,0))==0);
    int loop=open("/dev/dio-loop",O_RDWR|O_DIRECT);CHECK(loop>=0);
    CHECK(ioctl(loop,0x4c00,fd)==0);
    CHECK(pwrite(loop,direct_data,512,0)==512);
    CHECK(pread(loop,direct_data,512,0)==512);
    CHECK(ioctl(loop,0x4c01,0)==0 && close(loop)==0 && unlink("/dev/dio-loop")==0);
    int other=open(BASE "/COPY.BIN",O_CREAT|O_RDWR|O_TRUNC,0600);CHECK(other>=0);
    off_t at=0;CHECK(sendfile(other,fd,&at,page)==(ssize_t)page);
    CHECK(lseek(fd,0,SEEK_SET)==0);at=0;
    CHECK(sendfile(fd,other,&at,page)==(ssize_t)page);
    int channel[2];CHECK(pipe(channel)==0);
    at=0;CHECK(splice(fd,&at,channel[1],NULL,page,0)==(ssize_t)page);
    at=0;CHECK(splice(channel[0],NULL,fd,&at,page,0)==(ssize_t)page);
    CHECK(close(channel[0])==0 && close(channel[1])==0);
    CHECK(close(other)==0 && unlink(BASE "/COPY.BIN")==0);
    int copy=dup(fd);CHECK(copy>=0);
    int flags=fcntl(copy,F_GETFL);CHECK(flags&O_DIRECT);
    CHECK(fcntl(copy,F_SETFL,flags&~O_DIRECT)==0 && !(fcntl(fd,F_GETFL)&O_DIRECT));
    CHECK(fcntl(fd,F_SETFL,flags)==0);
    CHECK(close(copy)==0 && close(fd)==0 && unlink(BASE "/DIRECT.BIN")==0);
    puts("BoarOS: FAT32 direct/fallback checks ok");
    return 0;
}

static int block_attributes(dev_t device)
{
    stage="sysfs-partition";
    CHECK(mkdir("/sys",0755)==0 || errno==EEXIST);
    CHECK(!mount("sysfs","/sys","sysfs",0,NULL));
    char number[64],alias[96],target[96],bytes[64];
    int length=snprintf(number,sizeof(number),"%u:%u\n",major(device),minor(device));
    CHECK(length>0);
    int fd=open("/sys/block/vdb/vdb2/dev",O_RDONLY);
    CHECK(fd>=0 && read(fd,bytes,sizeof(bytes))==length && !memcmp(bytes,number,length) && !close(fd));
    snprintf(alias,sizeof(alias),"/sys/dev/block/%u:%u",major(device),minor(device));
    CHECK(readlink(alias,target,sizeof(target))==(ssize_t)strlen("../../block/vdb/vdb2") &&
          !memcmp(target,"../../block/vdb/vdb2",strlen("../../block/vdb/vdb2")));
    fd=open("/sys/class/block/vdb2/partition",O_RDONLY);
    CHECK(fd>=0 && read(fd,bytes,sizeof(bytes))==2 && !memcmp(bytes,"2\n",2) && !close(fd));
    fd=open("/sys/block/vdb/queue/logical_block_size",O_RDONLY);
    CHECK(fd>=0 && read(fd,bytes,sizeof(bytes))==4 && !memcmp(bytes,"512\n",4) && !close(fd));
    CHECK(!mknod("/dev/loop-control",S_IFCHR|0600,makedev(10,237)) || errno==EEXIST);
    int control=open("/dev/loop-control",O_RDWR);
    CHECK(control>=0);
    struct stat st;
    CHECK(stat("/sys/block/loop37",&st)==-1 && errno==ENOENT);
    CHECK(ioctl(control,0x4c80,37)==37);
    fd=open("/sys/block/loop37/dev",O_RDONLY);
    CHECK(fd>=0 && !ioctl(control,0x4c81,37));
    CHECK(stat("/sys/block/loop37",&st)==-1 && errno==ENOENT);
    CHECK(ioctl(control,0x4c80,37)==37);
    int replacement=open("/sys/block/loop37/dev",O_RDONLY);
    CHECK(replacement>=0 && read(replacement,bytes,sizeof(bytes))==5 &&
          !memcmp(bytes,"7:37\n",5));
    FAILS(read(fd,bytes,sizeof(bytes)),ENODEV);
    CHECK(!close(fd) && !close(replacement) && !ioctl(control,0x4c81,37) && !close(control));
    CHECK(!umount("/sys"));
    return 0;
}

static int mount_permissions(const char *device)
{
    stage="mount-permissions";
    CHECK(!mount(device,"/fat-test","vfat",0,"uid=4207,gid=4208,umask=0077,fmask=0137"));
    struct stat st;
    CHECK(!stat("/fat-test",&st) && st.st_uid==4207 && st.st_gid==4208 && (st.st_mode&0777)==0700);
    int fd=open("/fat-test/MASK.CHK",O_CREAT|O_EXCL|O_RDWR,0600);
    CHECK(fd>=0 && !fstat(fd,&st) && st.st_uid==4207 && st.st_gid==4208 && (st.st_mode&0777)==0640);
    CHECK(write(fd,"mask",4)==4);
    CHECK(!fchmod(fd,0440) && !fstat(fd,&st) && (st.st_mode&0777)==0440 && !close(fd));
    CHECK(!umount("/fat-test"));
    int fs=syscall(SYS_fsopen,"vfat",0);
    CHECK(fs>=0 && !syscall(SYS_fsconfig,fs,1,"source",device,0) &&
          !syscall(SYS_fsconfig,fs,1,"dmask","0027",0) &&
          !syscall(SYS_fsconfig,fs,6,NULL,NULL,0));
    int tree=syscall(SYS_fsmount,fs,0,0);
    CHECK(tree>=0 && !syscall(SYS_move_mount,tree,"",AT_FDCWD,"/fat-test",4));
    CHECK(!close(tree) && !close(fs));
    CHECK(!stat("/fat-test",&st) && (st.st_mode&0777)==0750);
    CHECK(!mkdir("/fat-overlay",0755) &&
          !mount("overlay","/fat-overlay","overlay",MS_RDONLY,"lowerdir=/fat-test"));
    CHECK(named("/fat-overlay/MASK.CHK","mask",4) && !umount("/fat-overlay") && !rmdir("/fat-overlay"));
    CHECK(!unlink("/fat-test/MASK.CHK") && !umount("/fat-test"));
    return 0;
}

int main(int argc, char **argv)
{
    const char *device = argc > 1 ? argv[1] : "/dev/vdb2";
    stage = "mount";
    CHECK(argc <= 2);
    struct stat node;
    if (stat(device, &node) < 0) {
        CHECK(errno == ENOENT && !strcmp(device, "/dev/vdb2"));
        CHECK(mkdir("/dev", 0755) == 0 || errno == EEXIST);
        CHECK(mknod(device, S_IFBLK | 0600, makedev(252, 18)) == 0 && stat(device, &node) == 0);
    }
    CHECK(S_ISBLK(node.st_mode));
    if (!strcmp(device, "/dev/vdb2")) CHECK(node.st_rdev == makedev(252, 18));
    if (!strcmp(device, "/dev/vdb2")) CHECK(!block_attributes(node.st_rdev));
    CHECK(mkdir("/fat-test", 0755) == 0 || errno == EEXIST);
    CHECK(!mount_permissions(device));
    CHECK(mount(device, "/fat-test", "vfat", 0, 0) == 0);
    /* 独占自己的目录；旧失败留下的文件必须由调用者检查，不能偷偷覆盖。 */
    CHECK(mkdir(BASE, 0755) == 0);
    CHECK(direct_contract()==0);
    CHECK(mkdir(BASE "/first", 0755) == 0 && mkdir(BASE "/second", 0755) == 0 &&
          mkdir(BASE "/first/sub", 0755) == 0);

    stage = "names-and-vectors";
    int shortfd = open(BASE "/SHORT.TXT", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(shortfd >= 0 && write(shortfd, "SHORT", 5) == 5 && fsync(shortfd) == 0 &&
          close(shortfd) == 0 && named(BASE "/short.txt", "SHORT", 5));
    int fd = open(LONG, O_CREAT | O_EXCL | O_RDWR, 0644);
    for (size_t j = 0; j < 32768; j++) expected[j] = (j * 37U + 19U) % 251;
    CHECK(fd >= 0 && write(fd, expected, 32768) == 32768 && lseek(fd, 0, SEEK_SET) == 0 &&
          read(fd, actual, 32768) == 32768 && !memcmp(actual, expected, 32768) &&
          lseek(fd, 0, SEEK_CUR) == 32768 && contents(fd, expected, 32768));
    DIR *dir = opendir(BASE);
    CHECK(dir != 0);
    struct dirent *entry;
    int saw_long = 0, saw_short = 0;
    errno = 0;
    while ((entry = readdir(dir))) {
        saw_long += !strcmp(entry->d_name, "Long Unicode 文件😀.txt");
        saw_short += !strcmp(entry->d_name, "SHORT.TXT");
    }
    CHECK(errno == 0 && saw_long == 1 && saw_short == 1 && closedir(dir) == 0);
    char left[] = "vector", right[] = "-tail!";
    struct iovec out[2] = {{left, 6}, {right, 6}};
    char in_left[5], in_right[7];
    struct iovec in[2] = {{in_left, sizeof(in_left)}, {in_right, sizeof(in_right)}};
    CHECK(lseek(fd, 7, SEEK_SET) == 7 && pwritev(fd, out, 2, 32765) == 12 &&
          lseek(fd, 0, SEEK_CUR) == 7 && preadv(fd, in, 2, 32765) == 12 &&
          lseek(fd, 0, SEEK_CUR) == 7 && !memcmp(in_left, "vecto", 5) &&
          !memcmp(in_right, "r-tail!", 7));
    memcpy(expected + 32765, "vector-tail!", 12);
    CHECK(contents(fd, expected, 32777));

    stage = "truncate-zero";
    CHECK(ftruncate(fd, 513) == 0 && ftruncate(fd, 32777) == 0);
    memset(expected + 513, 0, 32777 - 513);
    CHECK(contents(fd, expected, 32777) && pwrite(fd, "LAST", 4, 32773) == 4);
    memcpy(expected + 32773, "LAST", 4);
    CHECK(fsync(fd) == 0 && contents(fd, expected, 32777));

    stage = "rename-open-unlink";
    int old = open(MOVED, O_CREAT | O_EXCL | O_RDWR, 0644);
    struct stat original, renamed, replaced;
    CHECK(old >= 0 && write(old, "OLD", 3) == 3 && fstat(fd, &original) == 0 &&
          fstat(old, &replaced) == 0 && original.st_ino != replaced.st_ino);
    CHECK(rename(LONG, MOVED) == 0 && stat(MOVED, &renamed) == 0 &&
          renamed.st_ino == original.st_ino && contents(fd, expected, 32777) &&
          contents(old, "OLD", 3) && close(old) == 0);
    FAILS(access(LONG, F_OK), ENOENT);
    int alias = open(BASE "/moved LONG NAME.TXT", O_RDONLY);
    CHECK(alias >= 0 && fstat(alias, &renamed) == 0 && renamed.st_ino == original.st_ino &&
          contents(alias, expected, 32777) && close(alias) == 0);
    CHECK(unlink(MOVED) == 0 && contents(fd, expected, 32777));
    FAILS(access(MOVED, F_OK), ENOENT);
    int reused = open(MOVED, O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(reused >= 0 && fstat(reused, &renamed) == 0 && renamed.st_ino != original.st_ino &&
          write(reused, "PERSIST", 7) == 7 && pwrite(fd, "LIVE", 4, 0) == 4 &&
          pread(fd, actual, 4, 0) == 4 && !memcmp(actual, "LIVE", 4) &&
          fsync(fd) == 0 && close(fd) == 0 && fsync(reused) == 0 && close(reused) == 0);

    stage = "dirfd-case-alias-rename";
    int sub = open(BASE "/FIRST/sub", O_RDONLY | O_DIRECTORY);
    CHECK(sub >= 0 && fstat(sub, &original) == 0 &&
          rename(BASE "/first/sub", BASE "/second/Moved directory") == 0);
    int child = openat(sub, "child.txt", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(child >= 0 && write(child, "CHILD", 5) == 5 && fsync(child) == 0 && close(child) == 0 &&
          named(BASE "/second/Moved directory/child.txt", "CHILD", 5) &&
          stat(BASE "/SECOND/moved DIRECTORY", &renamed) == 0 &&
          original.st_ino == renamed.st_ino);
    int parent = openat(sub, "..", O_RDONLY | O_DIRECTORY);
    CHECK(parent >= 0 && fstat(parent, &original) == 0 && stat(BASE "/second", &renamed) == 0 &&
          original.st_ino == renamed.st_ino && close(parent) == 0 && close(sub) == 0);

    stage = "shared-private-mapping";
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page >= 4096 && page <= 32768);
    size_t length = (size_t)page * 2;
    fd = open(BASE "/MAPPED.BIN", O_CREAT | O_EXCL | O_RDWR, 0644);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)length) == 0);
    volatile unsigned char *shared = mmap(0, length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED && shared[17] == 0);
    shared[17] = 'S';
    volatile unsigned char *private = mmap(0, length, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    CHECK(private != MAP_FAILED && private[17] == 'S');
    private[17] = 'P';
    shared[page + 19] = 'T';
    CHECK(private[17] == 'P' && shared[17] == 'S' &&
          msync((void *)shared, length, MS_SYNC) == 0 && fsync(fd) == 0 &&
          pread(fd, actual, 1, 17) == 1 && actual[0] == 'S' &&
          pread(fd, actual, 1, page + 19) == 1 && actual[0] == 'T' &&
          munmap((void *)private, length) == 0);
    stage = "mapped-truncate-tail";
    /* 只触碰保留的末页；截断后第二页已越过 EOF，访问它应产生 SIGBUS。 */
    shared[700] = 'X';
    CHECK(ftruncate(fd, 513) == 0 && shared[512] == 0 && shared[700] == 0);
    CHECK(msync((void *)shared, (size_t)page, MS_SYNC) == 0 && fstat(fd, &original) == 0 &&
          original.st_size == 513 && ftruncate(fd, (off_t)length) == 0 &&
          shared[700] == 0 && shared[page + 19] == 0);
    shared[page + 19] = 'R';
    CHECK(msync((void *)shared, length, MS_SYNC) == 0 && fsync(fd) == 0 && close(fd) == 0);
    FAILS(umount("/fat-test"), EBUSY);
    CHECK(munmap((void *)shared, length) == 0);
    memset(expected, 0, length);
    expected[17] = 'S'; expected[page + 19] = 'R';
    CHECK(named(BASE "/MAPPED.BIN", expected, length));

    stage = "file-size-limit";
    if (file_size_limit((size_t)page)) return 1;

    stage = "readonly-remount";
    CHECK(umount("/fat-test") == 0 && mount(device, "/fat-test", "vfat", MS_RDONLY, 0) == 0 &&
          named(MOVED, "PERSIST", 7) && named(BASE "/short.txt", "SHORT", 5) &&
          named(BASE "/MAPPED.BIN", expected, length) &&
          named(BASE "/second/Moved directory/child.txt", "CHILD", 5));
    fd = open(LIMIT_MAP, O_RDONLY);
    CHECK(named(LIMITED, "ABCDE1xy", 8) && fd >= 0 &&
          limit_mapping_contents(fd, (size_t)page) && close(fd) == 0);
    FAILS(open(BASE "/new", O_CREAT | O_RDWR, 0644), EROFS);
    FAILS(mkdir(BASE "/newdir", 0755), EROFS);
    FAILS(unlink(MOVED), EROFS);
    FAILS(rename(MOVED, BASE "/newname"), EROFS);
    FAILS(truncate(BASE "/MAPPED.BIN", 0), EROFS);

    stage = "cleanup-unmount";
    CHECK(umount("/fat-test") == 0 && mount(device, "/fat-test", "vfat", 0, 0) == 0);
    CHECK(unlink(MOVED) == 0 && unlink(BASE "/SHORT.TXT") == 0 &&
          unlink(LIMITED) == 0 && unlink(LIMIT_MAP) == 0 &&
          unlink(BASE "/MAPPED.BIN") == 0 && unlink(BASE "/second/Moved directory/child.txt") == 0 &&
          rmdir(BASE "/second/Moved directory") == 0 && rmdir(BASE "/second") == 0 &&
          rmdir(BASE "/first") == 0 && rmdir(BASE) == 0 && umount("/fat-test") == 0);
    static const char success[] = "BoarOS: FAT32 user syscall checks ok\n";
    CHECK(write(STDOUT_FILENO, success, sizeof(success) - 1) == sizeof(success) - 1);
    return 0;
}
