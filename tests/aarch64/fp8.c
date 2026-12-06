#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 FP8 line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

enum { FPMR_RECORD = 0x46504d52, EXTRA_RECORD = 0x45585401, FPMR_PARENT = 1, FPMR_CHILD = 8 };
#define FPMR_REG "S3_3_C4_C4_2"
#define SME ".arch_extension sme\n\t"

static unsigned records;
static unsigned long caps[2];
static sig_atomic_t expected_in_handler, expected_record, signal_seen;

static void report(const char *name, unsigned value)
{
    printf("ABI fp8.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static uint64_t read_fpmr(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, " FPMR_REG : "=r"(value));
    return value;
}

static void write_fpmr(uint64_t value)
{
    __asm__ volatile("msr " FPMR_REG ", %0" :: "r"(value) : "memory");
}

static void pin_cpu(unsigned cpu)
{
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0 && sched_getcpu() == (int)cpu);
}

static void test_capabilities(const cpu_set_t *affinity)
{
    static const struct capability {
        unsigned long bit;
        const char *name;
        unsigned word, reg, shift;
    } features[] = {
        {HWCAP2_FPMR, "fpmr", 1, 0, 32},
        {HWCAP2_F8CVT, "f8cvt", 1, 1, 31}, {HWCAP2_F8FMA, "f8fma", 1, 1, 30},
        {HWCAP2_F8DP4, "f8dp4", 1, 1, 29}, {HWCAP2_F8DP2, "f8dp2", 1, 1, 28},
        {HWCAP_F8MM8, "f8mm8", 0, 1, 27}, {HWCAP_F8MM4, "f8mm4", 0, 1, 26},
        {HWCAP2_F8E4M3, "f8e4m3", 1, 1, 1}, {HWCAP2_F8E5M2, "f8e5m2", 1, 1, 0},
        {HWCAP2_SME_F8F16, "smef8f16", 1, 2, 41}, {HWCAP2_SME_F8F32, "smef8f32", 1, 2, 40},
        {HWCAP2_SME_SF8FMA, "smesf8fma", 1, 2, 30}, {HWCAP2_SME_SF8DP4, "smesf8dp4", 1, 2, 29},
        {HWCAP2_SME_SF8DP2, "smesf8dp2", 1, 2, 28},
    };
    CHECK(caps[0] & HWCAP_CPUID);
    unsigned published = 0;
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
        if (caps[features[i].word] & features[i].bit) published |= 1U << i;
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, affinity)) continue;
        pin_cpu(cpu);
        uint64_t regs[3];
        __asm__ volatile("mrs %0, S3_0_C0_C4_2\n\tmrs %1, S3_0_C0_C4_7\n\tmrs %2, S3_0_C0_C4_5"
                         : "=r"(regs[0]), "=r"(regs[1]), "=r"(regs[2]));
        unsigned identified = 0;
        for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
            if (regs[features[i].reg] & (UINT64_C(1) << features[i].shift)) identified |= 1U << i;
        CHECK(identified == published);
    }
    CHECK(sched_setaffinity(0, sizeof(*affinity), affinity) == 0);
    FILE *cpuinfo = fopen("/proc/cpuinfo", "r");
    CHECK(cpuinfo);
    char *line = NULL;
    size_t capacity = 0;
    int seen = 0;
    while (getline(&line, &capacity, cpuinfo) >= 0) {
        if (strncmp(line, "Features", 8)) continue;
        char *fields = strchr(line, ':'), *save = NULL;
        CHECK(fields);
        unsigned found = 0;
        for (char *token = strtok_r(fields + 1, " \t\n", &save); token; token = strtok_r(NULL, " \t\n", &save))
            for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
                if (!strcmp(token, features[i].name)) found |= 1U << i;
        CHECK(found == published);
        ++seen;
    }
    free(line);
    CHECK(seen == CPU_COUNT(affinity) && !ferror(cpuinfo) && fclose(cpuinfo) == 0);
    report("capabilities", published);
}

static void test_instructions(void)
{
    unsigned result = 0;
    if (caps[1] & HWCAP2_F8CVT) {
        _Alignas(16) uint16_t halves[8];
        __asm__ volatile(".arch_extension fp8\n\t"
                         "msr " FPMR_REG ", xzr\n\tmovi v1.8b, #0x3c\n\tf1cvtl v0.8h, v1.8b\n\tstr q0, [%0]"
                         :: "r"(halves) : "memory");
        for (unsigned i = 0; i < 8; ++i) CHECK(halves[i] == 0x3c00);
        write_fpmr(FPMR_PARENT);
        __asm__ volatile(".arch_extension fp8\n\t"
                         "movi v1.8b, #0x3c\n\tf1cvtl v0.8h, v1.8b\n\tstr q0, [%0]"
                         :: "r"(halves) : "memory");
        for (unsigned i = 0; i < 8; ++i) CHECK(halves[i] == 0x3e00);
        result |= 1;
    }
    if (caps[1] & HWCAP2_SME_F8F32) {
        _Alignas(16) uint32_t row[256 / sizeof(uint32_t)];
        uint64_t vl;
        __asm__ volatile(SME ".arch_extension sme-f8f32\n\t"
                         "smstart\n\tmsr " FPMR_REG ", xzr\n\tzero {za}\n\tptrue p0.b\n\t"
                         "dup z0.b, #0x3c\n\tdup z1.b, #0x40\n\tfmopa za0.s, p0/m, p0/m, z0.b, z1.b\n\t"
                         "rdsvl %0, #1\n\tmov w12, wzr\n\tstr za[w12, #0], [%1]\n\tsmstop"
                         : "=&r"(vl) : "r"(row) : "w12", "memory");
        CHECK(vl > 0 && vl <= sizeof(row));
        for (unsigned i = 0; i < vl / sizeof(row[0]); ++i) CHECK(row[i] == 0x41000000);
        result |= 2;
    }
    report("instructions", result);
}

static void wait_success(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void test_owners(const cpu_set_t *affinity)
{
    pin_cpu(0);
    atomic_uint *phase = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    CHECK(phase != MAP_FAILED);
    atomic_init(phase, 0);
    write_fpmr(FPMR_PARENT);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(read_fpmr() == FPMR_PARENT);
        while (!atomic_load_explicit(phase, memory_order_acquire)) __asm__ volatile("yield");
        write_fpmr(FPMR_CHILD);
        atomic_store_explicit(phase, 2, memory_order_release);
        while (atomic_load_explicit(phase, memory_order_acquire) != 3) __asm__ volatile("yield");
        CHECK(read_fpmr() == FPMR_CHILD);
        execl("/init", "/init", "after-exec", NULL);
        _exit(1);
    }
    atomic_store_explicit(phase, 1, memory_order_release);
    while (atomic_load_explicit(phase, memory_order_acquire) != 2) __asm__ volatile("yield");
    CHECK(read_fpmr() == FPMR_PARENT);
    atomic_store_explicit(phase, 3, memory_order_release);
    wait_success(child);
    CHECK(munmap(phase, 4096) == 0);
    if (CPU_ISSET(1, affinity)) pin_cpu(1);
    CHECK(read_fpmr() == FPMR_PARENT);
    CHECK(syscall(SYS_getpid) > 0 && read_fpmr() == FPMR_PARENT);
    if (caps[1] & HWCAP2_SME) {
        register long number __asm__("x8") = SYS_getpid;
        __asm__ volatile(SME "smstart sm\n\tmsr " FPMR_REG ", %0\n\tsvc #0"
                         :: "r"((uint64_t)FPMR_CHILD), "r"(number) : "x0", "memory");
        CHECK(read_fpmr() == 0);
    }
    report("ownership", CPU_ISSET(1, affinity) ? 2 : 1);
}

struct signal_header { uint32_t magic, size; };
struct scalar_record { struct signal_header head; uint64_t value; };
struct extra_record { struct signal_header head; uint64_t data; uint32_t size, reserved[3]; };

static void signal_handler(int signo, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    CHECK(signo == SIGTRAP && (uintptr_t)info->si_addr == uc->uc_mcontext.pc);
    int has_fpmr = (caps[1] & HWCAP2_FPMR) != 0;
    if (has_fpmr) CHECK(read_fpmr() == (uint64_t)expected_in_handler);
    unsigned char *area = uc->uc_mcontext.__reserved;
    size_t limit = sizeof(uc->uc_mcontext.__reserved);
    int found = 0, extended = 0;
    for (size_t offset = 0; offset + 16 <= limit;) {
        struct signal_header *head = (void *)(area + offset);
        if (!head->magic && !head->size) break;
        CHECK(head->size >= 16 && !(head->size & 15) && head->size <= limit - offset);
        if (head->magic == EXTRA_RECORD) {
            struct extra_record *extra = (void *)head;
            CHECK(!extended && head->size == sizeof(*extra));
            area = (void *)(uintptr_t)extra->data;
            limit = extra->size;
            extended = 1;
            offset = 0;
            continue;
        }
        if (head->magic == FPMR_RECORD) {
            struct scalar_record *record = (void *)head;
            CHECK(!found && head->size == sizeof(*record) && record->value == (uint64_t)expected_record);
            record->value = FPMR_CHILD;
            write_fpmr(0);
            found = 1;
        }
        offset += head->size;
    }
    CHECK(found == has_fpmr);
    uc->uc_mcontext.pc += 4;
    ++signal_seen;
}

static void test_signals(int has_fpmr)
{
    struct sigaction sa = {.sa_sigaction = signal_handler, .sa_flags = SA_SIGINFO};
    CHECK(sigemptyset(&sa.sa_mask) == 0 && sigaction(SIGTRAP, &sa, NULL) == 0);
    if (has_fpmr) {
        expected_in_handler = expected_record = FPMR_PARENT;
        write_fpmr(FPMR_PARENT);
    }
    __asm__ volatile("brk #0" ::: "memory");
    if (has_fpmr) CHECK(read_fpmr() == FPMR_CHILD);
    unsigned count = 1;
    if (has_fpmr && (caps[1] & HWCAP2_SME)) {
        expected_in_handler = 0;
        expected_record = FPMR_PARENT;
        uint64_t saved;
        __asm__ volatile(SME "smstart sm\n\tmsr " FPMR_REG ", %1\n\tbrk #0\n\t"
                         "mrs %0, " FPMR_REG "\n\tsmstop sm"
                         : "=&r"(saved) : "r"((uint64_t)FPMR_PARENT) : "memory");
        CHECK(saved == FPMR_CHILD);
        ++count;
    }
    CHECK(signal_seen == (sig_atomic_t)count);
    report("signals", count);
}

static void test_debugger(int has_fpmr)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
        if (has_fpmr) write_fpmr(FPMR_PARENT);
        CHECK(raise(SIGSTOP) == 0);
        if (has_fpmr) CHECK(read_fpmr() == FPMR_CHILD);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    uint64_t value;
    struct iovec iov = {&value, sizeof(value)};
    long result = ptrace(PTRACE_GETREGSET, child, NT_ARM_FPMR, &iov);
    if (has_fpmr) {
        CHECK(result == 0 && iov.iov_len == sizeof(value) && value == FPMR_PARENT);
        value = FPMR_CHILD;
        CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_FPMR, &iov) == 0 && iov.iov_len == sizeof(value));
    } else CHECK(result == -1 && errno == EINVAL);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_success(child);
    report("debugger", has_fpmr);
}

static void test_core(int has_fpmr)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct rlimit limit = {.rlim_cur = 16U << 20, .rlim_max = 16U << 20};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0 && signal(SIGTRAP, SIG_DFL) != SIG_ERR);
        if (has_fpmr) write_fpmr(FPMR_CHILD);
        __asm__ volatile("brk #0" ::: "memory");
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr elf;
    CHECK(fd >= 0 && pread(fd, &elf, sizeof(elf), 0) == sizeof(elf) && elf.e_type == ET_CORE);
    int found = 0;
    for (unsigned i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr ph;
        CHECK(pread(fd, &ph, sizeof(ph), elf.e_phoff + i * elf.e_phentsize) == sizeof(ph));
        if (ph.p_type != PT_NOTE) continue;
        uint64_t end = ph.p_offset + ph.p_filesz;
        for (uint64_t at = ph.p_offset; at + sizeof(Elf64_Nhdr) <= end;) {
            Elf64_Nhdr note;
            CHECK(pread(fd, &note, sizeof(note), at) == sizeof(note));
            at += sizeof(note);
            size_t names = (note.n_namesz + 3U) & ~3U, desc = (note.n_descsz + 3U) & ~3U;
            CHECK(names <= end - at && desc <= end - at - names);
            if (note.n_type == NT_ARM_FPMR) {
                uint64_t value;
                CHECK(!found && note.n_descsz == sizeof(value) &&
                      pread(fd, &value, sizeof(value), at + names) == sizeof(value) && value == FPMR_CHILD);
                found = 1;
            }
            at += names + desc;
        }
    }
    CHECK(found == has_fpmr && close(fd) == 0 && unlink("/core") == 0);
    report("core", found);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {
        CHECK(read_fpmr() == 0);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    caps[0] = getauxval(AT_HWCAP);
    caps[1] = getauxval(AT_HWCAP2);
    int has_fpmr = (caps[1] & HWCAP2_FPMR) != 0;
    cpu_set_t affinity;
    CHECK(sched_getaffinity(0, sizeof(affinity), &affinity) == 0);
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    test_capabilities(&affinity);
    test_instructions();
    if (has_fpmr) test_owners(&affinity);
    else report("ownership", 0);
    test_signals(has_fpmr);
    test_debugger(has_fpmr);
    test_core(has_fpmr);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
