#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "memfd_secret line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

static unsigned records;
static size_t page_size;

static void record(const char *name)
{
    printf("ABI secretmem.%s 0 0 0 0 0 -\n", name);
    records++;
}

static void *map_shared(int fd, size_t size)
{
    void *address = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(address != MAP_FAILED);
    return address;
}

static void cross_process(int fd)
{
    volatile unsigned char *secret = map_shared(fd, page_size);
    int start[2], done[2];
    CHECK(pipe(start) == 0 && pipe(done) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char byte;
        CHECK(close(start[1]) == 0 && close(done[0]) == 0);
        CHECK(read(start[0], &byte, 1) == 1);
        secret[1] = 'b';
        CHECK(write(done[1], "r", 1) == 1);
        CHECK(read(start[0], &byte, 1) == 1 && secret[0] == 'a');
        _exit(0);
    }
    CHECK(close(start[0]) == 0 && close(done[1]) == 0);
    CHECK(write(start[1], "g", 1) == 1);
    secret[0] = 'a';
    char byte = 0;
    CHECK(read(done[0], &byte, 1) == 1 && secret[1] == 'b');
    record("shared-first-fault-across-processes");

    struct iovec local = {&byte, 1}, remote = {(void *)secret, 1};
    CHECK(process_vm_readv(child, &local, 1, &remote, 1, 0) == -1 && errno == EFAULT);
    CHECK(process_vm_writev(child, &local, 1, &remote, 1, 0) == -1 && errno == EFAULT);
    CHECK(write(start[1], "x", 1) == 1);
    CHECK(close(start[1]) == 0 && close(done[0]) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(munmap((void *)secret, page_size) == 0);
    record("no-remote-physical-page-access");
}

static void user_copy_and_lifetime(int fd)
{
    char *first = map_shared(fd, 2 * page_size);
    char *second = map_shared(fd, 2 * page_size);
    int ends[2];
    CHECK(pipe(ends) == 0 && close(fd) == 0);
    CHECK(first[0] == 'a' && first[1] == 'b');
    /* A copy to the second alias faults both of its pages from the kernel. */
    const char value[] = "cross-page";
    char received[sizeof(value)];
    CHECK(write(ends[1], value, sizeof(value)) == sizeof(value));
    CHECK(read(ends[0], second + page_size - 3, sizeof(value)) == sizeof(value));
    CHECK(write(ends[1], first + page_size - 3, sizeof(value)) == sizeof(value));
    CHECK(read(ends[0], received, sizeof(received)) == sizeof(received));
    CHECK(!memcmp(received, value, sizeof(value)));
    CHECK(munmap(first, 2 * page_size) == 0);
    CHECK(!memcmp(second + page_size - 3, value, sizeof(value)));
    CHECK(munmap(second, 2 * page_size) == 0);
    CHECK(close(ends[0]) == 0 && close(ends[1]) == 0);
    record("local-kernel-copy-and-mapping-lifetime");
}

static void fault_past_end(int fd)
{
    struct rlimit no_core = {0, 0};
    CHECK(setrlimit(RLIMIT_CORE, &no_core) == 0);
    volatile unsigned char *secret = map_shared(fd, 3 * page_size);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) _exit(secret[2 * page_size]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    CHECK(munmap((void *)secret, 3 * page_size) == 0);
    record("fault-past-file-end");
}

static void release_and_refault(void)
{
    for (unsigned round = 0; round < 8; round++) {
        int fd = syscall(SYS_memfd_secret, 0);
        CHECK(fd >= 0 && ftruncate(fd, (off_t)(16 * page_size)) == 0);
        volatile unsigned char *secret = map_shared(fd, 16 * page_size);
        for (size_t i = 0; i < 16 * page_size; i += page_size) {
            CHECK(secret[i] == 0 && secret[i + page_size - 1] == 0);
            secret[i] = secret[i + page_size - 1] = 0xff;
        }
        CHECK(munmap((void *)secret, 16 * page_size) == 0 && close(fd) == 0);
    }
    record("zero-on-new-pages-after-release");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    page_size = (size_t)sysconf(_SC_PAGESIZE);
    CHECK(page_size == 4096);
    CHECK(syscall(SYS_memfd_secret, FD_CLOEXEC) == -1 && errno == EINVAL);
    int fd = syscall(SYS_memfd_secret, O_CLOEXEC);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(ftruncate(fd, (off_t)(2 * page_size)) == 0);
    CHECK(mmap(NULL, page_size, PROT_READ, MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL);
    record("flags-and-shared-only");

    cross_process(fd);
    fault_past_end(fd);
    user_copy_and_lifetime(fd);
    release_and_refault();

    printf("ABI END %u\n", records);
    sync();
    CHECK(syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF, 0) == 0);
    return 0;
}
