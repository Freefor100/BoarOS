#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { fprintf(stderr, "AArch64 remote COW line %d: %s, errno=%d\n", __LINE__, #test, errno); exit(1); } \
} while (0)

static void pin(int cpu)
{
    cpu_set_t choice;
    CPU_ZERO(&choice);
    CPU_SET(cpu, &choice);
    CHECK(sched_setaffinity(0, sizeof(choice), &choice) == 0);
    CHECK(sched_getcpu() == cpu);
}

static void huge_pool(char size)
{
    const char line[] = {size, '\n'};
    int fd = open("/proc/sys/vm/nr_hugepages", O_WRONLY);
    CHECK(fd >= 0 && write(fd, line, sizeof(line)) == sizeof(line) && close(fd) == 0);
}

static void replace_remote(int target_cpu, size_t size, int flags, int stopped)
{
    atomic_uint *stage = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(stage != MAP_FAILED);
    atomic_init(stage, 0);
    unsigned char *page = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | flags, -1, 0);
    CHECK(page != MAP_FAILED);
    if (flags & MAP_HUGETLB) CHECK(((uintptr_t)page & (size - 1)) == 0);
    volatile unsigned char *first = page, *last = page + size - 1;
    *first = 19;
    *last = 31;
    page[size / 2] = 47;

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pin(target_cpu);
        CHECK(*first == 19 && *last == 31);
        if (stopped) {
            CHECK(raise(SIGSTOP) == 0);
        } else {
            atomic_store_explicit(stage, 1, memory_order_release);
            /* Keep both addresses warm while the parent writes through another MM. */
            while (atomic_load_explicit(stage, memory_order_acquire) == 1) {
                unsigned a = *first, b = *last;
                CHECK((a == 19 || a == 53) && (b == 31 || b == 67));
            }
        }
        CHECK(*first == 53 && *last == 67 && page[size / 2] == 47);
        _exit(0);
    }
    int status;
    if (stopped) {
        CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
        /* Run a different address space on the target CPU before editing
         * the stopped child's mappings from the original CPU. */
        pin(target_cpu);
        pin(0);
    } else {
        while (!atomic_load_explicit(stage, memory_order_acquire)) {
            CHECK(waitpid(child, &status, WNOHANG) == 0);
            CHECK(sched_yield() == 0);
        }
    }
    unsigned char bytes[] = {53, 67};
    struct iovec local = {bytes, sizeof(bytes)};
    struct iovec remote[] = {{page, 1}, {page + size - 1, 1}};
    CHECK(process_vm_writev(child, &local, 1, remote, 2, 0) == sizeof(bytes));
    CHECK(*first == 19 && *last == 31 && page[size / 2] == 47);
    if (stopped) CHECK(kill(child, SIGCONT) == 0);
    else atomic_store_explicit(stage, 2, memory_order_release);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(munmap(page, size) == 0 && munmap(stage, 4096) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
    int target_cpu = CPU_ISSET(1, &allowed) ? 1 : 0;
    pin(0);
    puts("ABI BEGIN 1");
    replace_remote(target_cpu, 4096, 0, 0);
    puts("ABI remote-cow.base 0 0 0 0 0 -");
    replace_remote(target_cpu, 4096, 0, 1);
    puts("ABI remote-cow.base-stopped 0 0 0 0 0 -");
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    huge_pool('4');
    replace_remote(target_cpu, 2 * 1024 * 1024, MAP_HUGETLB, 0);
    puts("ABI remote-cow.huge 0 0 0 0 0 -");
    replace_remote(target_cpu, 2 * 1024 * 1024, MAP_HUGETLB, 1);
    huge_pool('0');
    CHECK(umount("/proc") == 0);
    puts("ABI remote-cow.huge-stopped 0 0 0 0 0 -");
    sync();
    puts("ABI END 4");
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
