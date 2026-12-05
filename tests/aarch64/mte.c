#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "AArch64 MTE line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

#ifndef PROT_MTE
#define PROT_MTE 0x20
#endif
#ifndef SA_EXPOSE_TAGBITS
#define SA_EXPOSE_TAGBITS 0x800
#endif

static unsigned records;
static size_t page;
static volatile sig_atomic_t fault;
static volatile uintptr_t signal_address, context_address;
static volatile sig_atomic_t handler_tco_cleared;

static void record(const char *name, unsigned value)
{
    printf("ABI mte.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static uintptr_t tag(const void *address, unsigned value)
{
    return (uintptr_t)address | ((uint64_t)value << 56);
}

static unsigned get_tag(void *address)
{
    __asm__ volatile(".arch_extension memtag\n\tldg %0, [%0]" : "+r"(address) :: "memory");
    return ((uintptr_t)address >> 56) & 15U;
}

static void set_tag(void *address, unsigned value)
{
    uintptr_t tagged = tag(address, value);
    __asm__ volatile(".arch_extension memtag\n\tstg %0, [%0]" :: "r"(tagged) : "memory");
}

static unsigned load(uintptr_t address)
{
    unsigned value;
    __asm__ volatile("ldrb %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static void store(uintptr_t address, unsigned value)
{
    __asm__ volatile("strb %w0, [%1]" :: "r"(value), "r"(address) : "memory");
}

static void *anonymous(int protections, int kind)
{
    void *mapping = mmap(NULL, page, protections, kind | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    return mapping;
}

static void control(unsigned long mode, unsigned long picks)
{
    unsigned long state = PR_TAGGED_ADDR_ENABLE | mode | (picks << PR_MTE_TAG_SHIFT);
    CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, state, 0UL, 0UL, 0UL) == 0);
    CHECK(prctl(PR_GET_TAGGED_ADDR_CTRL, 0UL, 0UL, 0UL, 0UL) == (int)state);
}

static void on_fault(int signal, siginfo_t *info, void *context)
{
    if (signal != SIGSEGV || (info->si_code != SEGV_MTESERR && info->si_code != SEGV_MTEAERR)) _exit(2);
    ucontext_t *user = context;
    signal_address = (uintptr_t)info->si_addr;
    context_address = user->uc_mcontext.fault_address;
    fault = info->si_code;
    if (fault == SEGV_MTESERR) user->uc_mcontext.pc += 4; /* Skip the test's single faulting load. */
}

static int tco(void)
{
    uint64_t value;
    __asm__ volatile(".arch_extension memtag\n\tmrs %0, tco" : "=r"(value));
    return !!(value & (UINT64_C(1) << 25));
}

static void on_usr1(int signal)
{
    handler_tco_cleared = signal == SIGUSR1 && !tco();
}

static void check_modes(void *mapping)
{
    CHECK(get_tag(mapping) == 0);
    set_tag(mapping, 6);
    control(PR_MTE_TCF_NONE, 1UL << 6);
    store((uintptr_t)mapping, 23);
    CHECK(load((uintptr_t)mapping) == 23 && get_tag(mapping) == 6);
    uint64_t random_tag;
    __asm__ volatile(".arch_extension memtag\n\tirg %0, %1" : "=r"(random_tag) : "r"(mapping));
    CHECK(random_tag == tag(mapping, 6));
    record("tag-generation-ignore", 1);

    struct sigaction action = {.sa_sigaction = on_fault, .sa_flags = SA_SIGINFO | SA_EXPOSE_TAGBITS};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGSEGV, &action, NULL) == 0);
    control(PR_MTE_TCF_SYNC, 0);
    CHECK(load(tag(mapping, 6)) == 23 && !fault);
    (void)load(tag(mapping, 7));
    CHECK(fault == SEGV_MTESERR && signal_address == tag(mapping, 7) && context_address == (uintptr_t)mapping);
    fault = 0;
    CHECK(signal(SIGUSR1, on_usr1) != SIG_ERR);
    __asm__ volatile(".arch_extension memtag\n\tmsr tco, #1" ::: "memory");
    CHECK(load(tag(mapping, 7)) == 23 && !fault);
    CHECK(raise(SIGUSR1) == 0 && handler_tco_cleared && tco());
    __asm__ volatile(".arch_extension memtag\n\tmsr tco, #0" ::: "memory");
    action.sa_flags = SA_SIGINFO;
    CHECK(sigaction(SIGSEGV, &action, NULL) == 0);
    (void)load(tag(mapping, 7));
    CHECK(fault == SEGV_MTESERR && signal_address == (uintptr_t)mapping);
    record("sync-fault-and-override", 1);

    fault = 0;
    control(PR_MTE_TCF_ASYNC | PR_MTE_TCF_SYNC, 0);
    store(tag(mapping, 7), 41);
    for (unsigned retry = 0; retry < 32 && !fault; retry++) CHECK(syscall(SYS_getpid) > 0);
    CHECK(fault == SEGV_MTEAERR && signal_address == 0);
    CHECK(load(tag(mapping, 6)) == 41);
    fault = 0;
    control(PR_MTE_TCF_ASYNC, 0);
    (void)load(tag(mapping, 7));
    for (unsigned retry = 0; retry < 32 && !fault; retry++) CHECK(syscall(SYS_getpid) > 0);
    CHECK(fault == SEGV_MTEAERR && signal_address == 0);
    record("async-fault-and-combined-mode", 1);
}

static void check_mapping(void *mapping)
{
    control(PR_MTE_TCF_SYNC, 0);
    CHECK(mprotect(mapping, page, PROT_NONE) == 0 && mprotect(mapping, page, PROT_READ | PROT_WRITE) == 0);
    CHECK(get_tag(mapping) == 6 && load(tag(mapping, 6)) == 41);
    cpu_set_t available;
    CHECK(sched_getaffinity(0, sizeof(available), &available) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(prctl(PR_GET_TAGGED_ADDR_CTRL, 0UL, 0UL, 0UL, 0UL) == (PR_TAGGED_ADDR_ENABLE | PR_MTE_TCF_SYNC));
        CHECK(load(tag(mapping, 6)) == 41 && get_tag(mapping) == 6);
        if (CPU_ISSET(1, &available)) {
            cpu_set_t secondary;
            CPU_ZERO(&secondary);
            CPU_SET(1, &secondary);
            CHECK(sched_setaffinity(0, sizeof(secondary), &secondary) == 0 && sched_getcpu() == 1);
            CHECK(load(tag(mapping, 6)) == 41 && get_tag(mapping) == 6);
        }
        set_tag(mapping, 5);
        store(tag(mapping, 5), 17);
        CHECK(get_tag(mapping) == 5 && load(tag(mapping, 5)) == 17);
        execl("/init", "/init", "after-exec", NULL);
        _exit(1);
    }
    int result;
    CHECK(waitpid(child, &result, 0) == child && WIFEXITED(result) && WEXITSTATUS(result) == 0);
    CHECK(get_tag(mapping) == 6 && load(tag(mapping, 6)) == 41);
    CHECK(madvise(mapping, page, MADV_DONTNEED) == 0);
    CHECK(get_tag(mapping) == 0 && load((uintptr_t)mapping) == 0);
    record("sticky-mapping-cow-and-refault", 1);
}

static void check_native_copy(void *mapping)
{
    control(PR_MTE_TCF_SYNC, 0);
    set_tag(mapping, 6);
    store(tag(mapping, 6), 41);
    int ends[2];
    CHECK(pipe(ends) == 0);
    CHECK(write(ends[1], (void *)tag(mapping, 7), 1) == -1 && errno == EFAULT);
    CHECK(write(ends[1], (void *)tag(mapping, 6), 1) == 1);
    CHECK(read(ends[0], (void *)tag(mapping, 7), 1) == -1 && errno == EFAULT);
    CHECK(read(ends[0], (void *)tag(mapping, 6), 1) == 1 && load(tag(mapping, 6)) == 41);
    struct iovec vector = {(void *)tag(mapping, 6), 1};
    CHECK(writev(ends[1], &vector, 1) == 1 && readv(ends[0], &vector, 1) == 1);
    CHECK(close(ends[0]) == 0 && close(ends[1]) == 0);
    record("sync-native-user-copy", 1);
}

static void check_backings(void)
{
    const int rw = PROT_READ | PROT_WRITE;
    int regular = open("/init", O_RDONLY);
    CHECK(regular >= 0);
    CHECK(mmap(NULL, page, PROT_READ | PROT_MTE, MAP_PRIVATE, regular, 0) == MAP_FAILED && errno == EINVAL);
    void *readonly = mmap(NULL, page, PROT_READ, MAP_PRIVATE, regular, 0);
    CHECK(readonly != MAP_FAILED && mprotect(readonly, page, PROT_READ | PROT_MTE) == -1 && errno == EINVAL);
    CHECK(munmap(readonly, page) == 0 && close(regular) == 0);

    int fd = syscall(SYS_memfd_create, "tagged-file", MFD_CLOEXEC);
    CHECK(fd >= 0 && ftruncate(fd, (off_t)page) == 0);
    void *first = mmap(NULL, page, rw | PROT_MTE, MAP_SHARED, fd, 0);
    void *second = mmap(NULL, page, rw, MAP_SHARED, fd, 0);
    CHECK(first != MAP_FAILED && second != MAP_FAILED && get_tag(first) == 0);
    set_tag(first, 13);
    store(tag(first, 13), 95);
    CHECK(mprotect(second, page, rw | PROT_MTE) == 0);
    CHECK(get_tag(second) == 13 && load(tag(second, 13)) == 95);
    CHECK(munmap(first, page) == 0 && munmap(second, page) == 0 && close(fd) == 0);

    void *shared = anonymous(rw | PROT_MTE, MAP_SHARED);
    CHECK(get_tag(shared) == 0);
    set_tag(shared, 8);
    store(tag(shared, 8), 51);
    CHECK(load(tag(shared, 8)) == 51 && munmap(shared, page) == 0);
    record("backing-and-shared-tags", 1);
}

int main(int argc, char **argv)
{
    if (argc == 2 && argv[1][0] == 'a') {
        CHECK(prctl(PR_GET_TAGGED_ADDR_CTRL, 0UL, 0UL, 0UL, 0UL) == 0 && !tco());
        return 0;
    }
    page = (size_t)sysconf(_SC_PAGESIZE);
    CHECK(page == 4096);
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    unsigned available = !!(getauxval(AT_HWCAP2) & HWCAP2_MTE);
    record("capability", available);
    const int rw = PROT_READ | PROT_WRITE;
    void *mapping = anonymous(rw | PROT_MTE, MAP_PRIVATE);
    if (available) {
        check_modes(mapping);
        check_native_copy(mapping);
        check_mapping(mapping);
        check_backings();
    } else {
        CHECK(mprotect(mapping, page, rw | PROT_MTE) == -1 && errno == EINVAL);
        CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, PR_MTE_TCF_SYNC, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        record("tag-generation-ignore", 0);
        record("sync-fault-and-override", 0);
        record("async-fault-and-combined-mode", 0);
        record("sync-native-user-copy", 0);
        record("sticky-mapping-cow-and-refault", 0);
        record("backing-and-shared-tags", 0);
    }
    CHECK(munmap(mapping, page) == 0);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
