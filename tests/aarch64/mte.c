#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/memfd.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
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
#ifndef PTRACE_PEEKMTETAGS
#define PTRACE_PEEKMTETAGS 33
#define PTRACE_POKEMTETAGS 34
#endif
#ifndef PT_AARCH64_MEMTAG_MTE
#define PT_AARCH64_MEMTAG_MTE 0x70000002U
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

static const char preference0[] = "/sys/devices/system/cpu/cpu0/mte_tcf_preferred";
static const char preference1[] = "/sys/devices/system/cpu/cpu1/mte_tcf_preferred";

static void read_preference(const char *path, const char *expected)
{
    int fd = open(path, O_RDONLY);
    char buffer[8] = {0};
    CHECK(fd >= 0 && read(fd, buffer, sizeof(buffer) - 1) == (ssize_t)strlen(expected));
    CHECK(strcmp(buffer, expected) == 0 && read(fd, buffer, 1) == 0 && close(fd) == 0);
}

static void write_preference(const char *mode, int expected_errno)
{
    int fd = open(preference0, O_WRONLY);
    CHECK(fd >= 0);
    size_t length = strlen(mode);
    ssize_t result = write(fd, mode, length);
    if (expected_errno) CHECK(result == -1 && errno == expected_errno);
    else CHECK(result == (ssize_t)length);
    CHECK(close(fd) == 0);
}

static void pin_cpu(unsigned cpu)
{
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(cpu, &affinity);
    CHECK(sched_setaffinity(0, sizeof(affinity), &affinity) == 0 && sched_getcpu() == (int)cpu);
}

static void expect_tag_fault(void *mapping, int code)
{
    for (unsigned retry = 0; retry < 32 && !fault; ++retry) CHECK(syscall(SYS_getpid) > 0);
    CHECK(fault == code && signal_address == (code == SEGV_MTESERR ? (uintptr_t)mapping : 0));
}

static void check_effective_mode(void *mapping, int load_code, int store_code)
{
    store(tag(mapping, 6), 23);
    fault = 0;
    (void)load(tag(mapping, 7));
    expect_tag_fault(mapping, load_code);
    fault = 0;
    store(tag(mapping, 7), 41);
    expect_tag_fault(mapping, store_code);
    CHECK(load(tag(mapping, 6)) == (store_code == SEGV_MTESERR ? 23U : 41U));
    fault = 0;
}

static void check_preferred_mode(unsigned available)
{
    CHECK(mkdir("/sys", 0755) == 0 || errno == EEXIST);
    CHECK(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0);
    if (!available) {
        CHECK(open(preference0, O_RDONLY) == -1 && errno == ENOENT);
        CHECK(umount("/sys") == 0);
        record("preferred-mode-and-asymmetric-faults", 0);
        return;
    }

    uint64_t pfr1;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    unsigned asymmetric = ((pfr1 >> 8) & 15U) >= 3;
    cpu_set_t affinity;
    CHECK(sched_getaffinity(0, sizeof(affinity), &affinity) == 0);
    int dual = CPU_ISSET(1, &affinity);
    pin_cpu(0);
    read_preference(preference0, "async\n");
    if (dual) read_preference(preference1, "async\n");
    write_preference("sync-extra", EINVAL);
    read_preference(preference0, "async\n");
    write_preference("sync\n", 0);
    read_preference(preference0, "sync\n");
    if (dual) read_preference(preference1, "async\n");

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(setgid(65534) == 0 && setuid(65534) == 0);
        read_preference(preference0, "sync\n");
        CHECK(open(preference0, O_WRONLY) == -1 && errno == EACCES);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    void *mapping = anonymous(PROT_READ | PROT_WRITE | PROT_MTE, MAP_PRIVATE);
    set_tag(mapping, 6);
    const unsigned combined = PR_MTE_TCF_SYNC | PR_MTE_TCF_ASYNC;
    control(combined, 0);
    check_effective_mode(mapping, SEGV_MTESERR, SEGV_MTESERR);
    if (dual) {
        pin_cpu(1);
        CHECK(prctl(PR_GET_TAGGED_ADDR_CTRL, 0UL, 0UL, 0UL, 0UL) == (PR_TAGGED_ADDR_ENABLE | combined));
        check_effective_mode(mapping, SEGV_MTEAERR, SEGV_MTEAERR);
        pin_cpu(0);
        check_effective_mode(mapping, SEGV_MTESERR, SEGV_MTESERR);
    }
    write_preference("asymm", asymmetric ? 0 : EINVAL);
    read_preference(preference0, asymmetric ? "asymm\n" : "sync\n");
    if (asymmetric) {
        if (dual) {
            pin_cpu(1);
            check_effective_mode(mapping, SEGV_MTEAERR, SEGV_MTEAERR);
            pin_cpu(0);
        } else control(combined, 0);
        check_effective_mode(mapping, SEGV_MTESERR, SEGV_MTEAERR);

        int ends[2];
        CHECK(pipe(ends) == 0);
        CHECK(write(ends[1], (void *)tag(mapping, 7), 1) == -1 && errno == EFAULT);
        CHECK(write(ends[1], (void *)tag(mapping, 6), 1) == 1);
        CHECK(read(ends[0], (void *)tag(mapping, 7), 1) == 1 && !fault);
        CHECK(syscall(SYS_getpid) > 0 && !fault && close(ends[0]) == 0 && close(ends[1]) == 0);
        control(PR_MTE_TCF_ASYNC, 0);
        check_effective_mode(mapping, SEGV_MTEAERR, SEGV_MTEAERR);
        control(PR_MTE_TCF_SYNC, 0);
        check_effective_mode(mapping, SEGV_MTESERR, SEGV_MTESERR);
    }
    write_preference("async\n", 0);
    CHECK(munmap(mapping, page) == 0 && sched_setaffinity(0, sizeof(affinity), &affinity) == 0);
    CHECK(umount("/sys") == 0);
    record("preferred-mode-and-asymmetric-faults", 1 + asymmetric);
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

static void check_ptrace(int available)
{
    const int rw = PROT_READ | PROT_WRITE;
    unsigned char *mapping = mmap(NULL, 3 * page, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    if (available) {
        CHECK(mprotect(mapping, 2 * page, rw | PROT_MTE) == 0);
        set_tag(mapping + page - 16, 3);
        set_tag(mapping + page, 12);
        set_tag(mapping + 2 * page - 16, 5);
        CHECK(mprotect(mapping, page, PROT_READ) == 0);
    }
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, NULL, NULL) == 0 && raise(SIGSTOP) == 0);
        if (available) {
            CHECK(get_tag(mapping + page - 16) == 7 && get_tag(mapping + page) == 13);
            CHECK(get_tag(mapping + 2 * page - 16) == 9);
            CHECK(munmap(mapping, 3 * page) == 0);
        }
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
    unsigned char tags[3] = {0};
    struct iovec iov = {tags, sizeof(tags)};
    if (available) {
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping + page - 9, &iov) == 0);
        CHECK(iov.iov_len == 3 && tags[0] == 3 && tags[1] == 12 && tags[2] == 0);
        tags[0] = 0xf7;
        tags[1] = 0x8d;
        iov.iov_len = 2;
        CHECK(ptrace(PTRACE_POKEMTETAGS, child, mapping + page - 9, &iov) == 0 && iov.iov_len == 2);
        tags[0] = 0;
        tags[1] = 0xff;
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping + 2 * page - 16, &iov) == 0);
        CHECK(iov.iov_len == 1 && tags[0] == 5 && tags[1] == 0xff);
        iov.iov_len = 2;
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping + 2 * page, &iov) == -1 && errno == EIO &&
              iov.iov_len == 2);
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, (void *)16, &iov) == -1 && errno == EIO);
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping, (void *)16) == -1 && errno == EFAULT);
        iov.iov_len = 0;
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping, &iov) == -1 && errno == EFAULT);
        unsigned char *buffer = mmap(NULL, 2 * page, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(buffer != MAP_FAILED && mprotect(buffer + page, page, PROT_NONE) == 0);
        iov = (struct iovec){buffer + page - 1, 2};
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping + page - 16, &iov) == 0);
        CHECK(iov.iov_len == 1 && buffer[page - 1] == 7);
        iov = (struct iovec){buffer + page, 1};
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping, &iov) == -1 && errno == EFAULT);
        CHECK(ptrace(PTRACE_POKEMTETAGS, child, mapping, &iov) == -1 && errno == EFAULT);
        CHECK(ptrace(PTRACE_POKEMTETAGS, child, mapping + 2 * page, &iov) == -1 && errno == EIO);
        buffer[page - 1] = 9;
        iov = (struct iovec){buffer + page - 1, 2};
        CHECK(ptrace(PTRACE_POKEMTETAGS, child, mapping + 2 * page - 16, &iov) == 0 && iov.iov_len == 1);
        CHECK(munmap(buffer, 2 * page) == 0);
        CHECK(get_tag(mapping + page - 16) == 3 && get_tag(mapping + page) == 12 &&
              get_tag(mapping + 2 * page - 16) == 5);
    } else {
        CHECK(ptrace(PTRACE_PEEKMTETAGS, child, mapping, &iov) == -1 && errno == EIO);
        CHECK(ptrace(PTRACE_POKEMTETAGS, child, mapping, &iov) == -1 && errno == EIO);
    }
    CHECK(ptrace(PTRACE_CONT, child, NULL, NULL) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(munmap(mapping, 3 * page) == 0);
    record("ptrace-allocation-tags", available);
}

static void check_core(int available)
{
    unsigned char *mapping = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE | PROT_MTE,
                                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct rlimit limit = {.rlim_cur = 16U << 20, .rlim_max = 16U << 20};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0);
        CHECK(madvise(mapping + 3 * page, page, MADV_DONTDUMP) == 0);
        if (available) {
            set_tag(mapping, 5);
            set_tag(mapping + 16, 10);
            set_tag(mapping + 256, 12);
            set_tag(mapping + page - 16, 3);
            set_tag(mapping + page, 8);
            set_tag(mapping + 3 * page, 7);
        } else *mapping = 1;
        CHECK(raise(SIGTRAP) == 0);
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr elf;
    CHECK(fd >= 0 && pread(fd, &elf, sizeof(elf), 0) == sizeof(elf) && elf.e_type == ET_CORE &&
          elf.e_machine == EM_AARCH64 && elf.e_phentsize == sizeof(Elf64_Phdr));
    unsigned found = 0;
    Elf64_Phdr load_segment = {0};
    for (unsigned i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr ph;
        CHECK(pread(fd, &ph, sizeof(ph), elf.e_phoff + i * sizeof(ph)) == sizeof(ph));
        if (ph.p_type == PT_LOAD && ph.p_vaddr == (uintptr_t)mapping) load_segment = ph;
        if (ph.p_type != PT_AARCH64_MEMTAG_MTE) continue;
        CHECK(available && ph.p_flags == 0 && ph.p_paddr == 0 && ph.p_align == 0);
        if (ph.p_vaddr == (uintptr_t)mapping) {
            unsigned char bytes[384];
            const unsigned char expected[384] = {[0] = 0xa5, [8] = 12, [127] = 0x30, [128] = 8};
            CHECK(ph.p_memsz == 3 * page && ph.p_filesz == sizeof(bytes) &&
                  load_segment.p_memsz == ph.p_memsz && load_segment.p_filesz == ph.p_filesz * 32 &&
                  ph.p_offset >= load_segment.p_offset + load_segment.p_filesz);
            CHECK(pread(fd, bytes, sizeof(bytes), ph.p_offset) == sizeof(bytes));
            CHECK(memcmp(bytes, expected, sizeof(bytes)) == 0);
            found |= 1;
        } else if (ph.p_vaddr == (uintptr_t)mapping + 3 * page) {
            CHECK(ph.p_memsz == page && ph.p_filesz == 0);
            found |= 2;
        } else CHECK(0);
    }
    CHECK(found == (available ? 3U : 0U));
    CHECK(close(fd) == 0 && unlink("/core") == 0 && munmap(mapping, 4 * page) == 0);
    record("core-allocation-tags", available);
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
        check_preferred_mode(available);
        check_native_copy(mapping);
        check_mapping(mapping);
        check_backings();
    } else {
        CHECK(mprotect(mapping, page, rw | PROT_MTE) == -1 && errno == EINVAL);
        CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, PR_MTE_TCF_SYNC, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        record("tag-generation-ignore", 0);
        record("sync-fault-and-override", 0);
        record("async-fault-and-combined-mode", 0);
        check_preferred_mode(available);
        record("sync-native-user-copy", 0);
        record("sticky-mapping-cow-and-refault", 0);
        record("backing-and-shared-tags", 0);
    }
    CHECK(munmap(mapping, page) == 0);
    check_ptrace(available);
    check_core(available);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
