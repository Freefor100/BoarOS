#ifndef BOAROS_USERLAND_TMPFS_H
#define BOAROS_USERLAND_TMPFS_H

#include <sys/mount.h>
#include <sys/stat.h>

static int tmpfs_cross_page_copy(int fd)
{
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    unsigned char *p=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    if (p==MAP_FAILED) return 17;
    unsigned char *span=p+page-11;
    memset(span,0x5a,32);
    if (pwrite(fd,span,32,0)!=32) return 18;
    memset(span,0,32);
    if (pread(fd,span,32,0)!=32) return 19;
    for (unsigned i=0;i<32;i++) if (span[i]!=0x5a) return 20;
    if (mprotect(p+page,page,PROT_NONE)) return 21;
    memset(span,0xab,11);
    if (write(fd,span,32)!=11 || lseek(fd,0,SEEK_CUR)!=11) return 22;
    unsigned char check[32];
    if (pread(fd,check,32,0)!=32) return 23;
    for (unsigned i=0;i<32;i++) if (check[i]!=(i<11?0xab:0x5a)) return 24;
    memset(span,0,11);
    if (read(fd,span,21)!=11 || lseek(fd,0,SEEK_CUR)!=22) return 25;
    for (unsigned i=0;i<11;i++) if (span[i]!=0x5a) return 26;
    /* A failed first copy must release the new page. Extend the file after
     * each partial write to expose both sides of the initialized interval. */
    if (ftruncate(fd,0) || pwrite(fd,p+page,32,7)!=-1 || errno!=EFAULT) return 28;
    struct stat st;
    if (fstat(fd,&st) || st.st_size || st.st_blocks) return 29;
    for (int fault=0;fault<=1;fault++) {
        size_t n=fault ? 11U : 32U;
        unsigned char *src=fault ? span : p;
        memset(src,0x71,n);
        if (ftruncate(fd,0) || pwrite(fd,src,32,7)!=(ssize_t)n ||
            ftruncate(fd,page) || pread(fd,p,page,0)!=(ssize_t)page) return 30;
        for (size_t i=0;i<page;i++)
            if (p[i]!=(i>=7 && i<7+n ? 0x71 : 0)) return 31;
    }
    if (munmap(p,2*page) || ftruncate(fd,0) || ftruncate(fd,8192)) return 27;
    return 0;
}

/* musl 1.2.5 shm_open maps names to /dev/shm and adds CLOEXEC/NOFOLLOW.
 * Pipes supply ordering; shared-file futex support is not a prerequisite. */
static int check_tmpfs_shm(void)
{
    int made_dev = mkdir("/dev", 0755) == 0;
    if (!made_dev && errno != EEXIST) return 1;
    int made_shm = mkdir("/dev/shm", 01777) == 0;
    if (!made_shm && errno != EEXIST) return 2;
    if (mount("none", "/dev/shm", "tmpfs", 0,
              "size=32768,nr_inodes=16,mode=1777")) return 3;
    const char *name = "/boaros-shm-contract";
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || !(fcntl(fd, F_GETFD) & FD_CLOEXEC) || ftruncate(fd, 8192))
        return 4;
    errno = 0;
    if (shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600) != -1 || errno != EEXIST)
        return 5;
    int copied=tmpfs_cross_page_copy(fd);
    if (copied) return copied;
    volatile unsigned char *shared = mmap(0, 8192, PROT_READ | PROT_WRITE,
                                          MAP_SHARED, fd, 0);
    if (shared == MAP_FAILED || shared[0] || shared[4096]) return 6;
    shared[0] = 'A';
    int ready[2], ack[2];
    if (pipe(ready) || pipe(ack)) return 7;
    pid_t child = fork();
    if (child < 0) return 8;
    if (!child) {
        close(ready[0]); close(ack[1]);
        int opened = shm_open(name, O_RDWR, 0);
        volatile unsigned char *alias = opened < 0 ? MAP_FAILED :
            mmap(0, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, opened, 0);
        if (alias == MAP_FAILED || alias == shared || alias[0] != 'A' ||
            shared[0] != 'A') _exit(31);
        alias[0] = 'B';
        alias[4096] = 'C';
        char signal;
        if (write(ready[1], "r", 1) != 1 || read(ack[0], &signal, 1) != 1 ||
            signal != 'u' || alias[1] != 'D') _exit(32);
        errno = 0;
        int replacement = shm_open(name, O_RDONLY, 0);
        char value;
        if (replacement < 0 || pread(replacement, &value, 1, 0) != 1 ||
            value != 'N' || alias[0] != 'B' || shared[4096] != 'C') _exit(33);
        if (close(replacement) || close(opened) || close(fd) ||
            munmap((void *)alias, 8192) || munmap((void *)shared, 8192)) _exit(34);
        close(ready[1]); close(ack[0]);
        _exit(0);
    }
    close(ready[1]); close(ack[0]);
    char signal;
    if (read(ready[0], &signal, 1) != 1 || shared[0] != 'B' ||
        shared[4096] != 'C' || shm_unlink(name)) return 9;
    errno = 0;
    if (shm_open(name, O_RDONLY, 0) != -1 || errno != ENOENT) return 10;
    int fresh = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fresh < 0 || ftruncate(fresh, 4096) || pwrite(fresh, "N", 1, 0) != 1 ||
        shared[0] != 'B') return 11;
    shared[1] = 'D';
    int status;
    if (write(ack[1], "u", 1) != 1 || waitpid(child, &status, 0) != child)
        return 12;
    if (!WIFEXITED(status)) return 100 + WTERMSIG(status);
    if (WEXITSTATUS(status)) return WEXITSTATUS(status);
    if (close(ready[0]) || close(ack[1]) || close(fd) || close(fresh) ||
        shm_unlink(name)) return 13;
    errno = 0;
    if (umount("/dev/shm") != -1 || errno != EBUSY || shared[0] != 'B') return 14;
    if (munmap((void *)shared, 8192) || umount("/dev/shm")) return 15;
    if ((made_shm && rmdir("/dev/shm")) || (made_dev && rmdir("/dev"))) return 16;
    return 0;
}

#endif
