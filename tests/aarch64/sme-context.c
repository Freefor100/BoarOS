#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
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

#ifndef PR_SME_SET_VL
#define PR_SME_SET_VL 63
#define PR_SME_GET_VL 64
#define PR_SME_VL_LEN_MASK 0xffff
#define PR_SME_VL_INHERIT (1U << 17)
#define PR_SME_SET_VL_ONEXEC (1U << 18)
#endif

#ifndef HWCAP2_SME_LUTV2
#define HWCAP2_SME_LUTV2 (1UL << 57)
#endif

#ifndef NT_ARM_SSVE
#define NT_ARM_SSVE 0x40b
#define NT_ARM_ZA 0x40c
#define NT_ARM_ZT 0x40d
#endif

enum { SM = 1, ZA = 2, MAX_VL = 256 };
#define SME ".arch_extension sme2\n\t"
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 SME line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

static unsigned records, vl;
static unsigned long capabilities;
static _Alignas(16) unsigned char expected[MAX_VL * MAX_VL], observed[MAX_VL * MAX_VL];
static _Alignas(16) unsigned char expected_zt[64], observed_zt[64];
/* Valid inactive AAPCS64 lazy-save descriptors for TPIDR2. */
static _Alignas(16) uint64_t lazy_blocks[3][2];

enum {
    FP_RECORD = 0x46508001, SVE_RECORD = 0x53564501, EXTRA_RECORD = 0x45585401,
    TP_RECORD = 0x54504902, ZA_RECORD = 0x54366345, ZT_RECORD = 0x5a544e01,
};
struct context_header { uint32_t magic, size; };
struct vector_record { struct context_header head; uint16_t vl, flags, reserved[2]; };
struct fp_record { struct context_header head; uint32_t fpsr, fpcr; unsigned char vector[32][16]; };
struct tp_record { struct context_header head; uint64_t value; };
struct extra_record { struct context_header head; uint64_t data; uint32_t size, reserved[3]; };
struct signal_records {
    struct fp_record *fp;
    struct vector_record *sve, *za, *zt;
    struct tp_record *tp;
    int extended;
};
static volatile sig_atomic_t signal_depth, signal_count, invalid_signal;
static uintptr_t alt_begin, alt_end;
static int fault_fd = -1;
static uintptr_t fault_address;
static _Alignas(4096) unsigned char fault_page[4096];

extern long clone_shared(unsigned flags, void *stack, int (*entry)(void *));

static void report(const char *name, unsigned value)
{
    printf("ABI sme.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static unsigned mode(void)
{
    uint64_t value;
    __asm__ volatile(SME "mrs %0, svcr" : "=r"(value));
    return (unsigned)value;
}

static unsigned streaming_length(void)
{
    uint64_t value;
    __asm__ volatile(SME "rdsvl %0, #1" : "=r"(value));
    return (unsigned)value;
}

static uint64_t tpidr2(void)
{
    uint64_t value;
    __asm__ volatile(SME "mrs %0, tpidr2_el0" : "=r"(value));
    return value;
}

static void set_tpidr2(uint64_t value)
{
    __asm__ volatile(SME "msr tpidr2_el0, %0" :: "r"(value) : "memory");
}

static void set_matrix(unsigned seed)
{
    for (unsigned i = 0; i < vl * vl; ++i)
        expected[i] = (unsigned char)(seed + i + 19 * (i / vl));
    for (unsigned i = 0; i < sizeof(expected_zt); ++i)
        expected_zt[i] = (unsigned char)(seed ^ (i * 7));
    __asm__ volatile(SME "smstart za" ::: "memory");
    for (register unsigned row __asm__("w12") = 0; row < vl; ++row) {
        const void *data = expected + row * vl;
        __asm__ volatile(SME "ldr za[%w0, #0], [%1]" :: "r"(row), "r"(data) : "memory");
    }
    __asm__ volatile(SME "ldr zt0, [%0]" :: "r"(expected_zt) : "memory");
}

static void check_matrix(void)
{
    CHECK(mode() & ZA);
    for (register unsigned row __asm__("w12") = 0; row < vl; ++row) {
        void *data = observed + row * vl;
        __asm__ volatile(SME "str za[%w0, #0], [%1]" :: "r"(row), "r"(data) : "memory");
    }
    __asm__ volatile(SME "str zt0, [%0]" :: "r"(observed_zt) : "memory");
    CHECK(memcmp(expected, observed, vl * vl) == 0 &&
          memcmp(expected_zt, observed_zt, sizeof(expected_zt)) == 0);
}

static struct signal_records signal_records(ucontext_t *uc)
{
    struct signal_records records = {0};
    unsigned char *area = uc->uc_mcontext.__reserved;
    size_t limit = sizeof(uc->uc_mcontext.__reserved);
    for (size_t offset = 0; offset + 16 <= limit;) {
        struct context_header *head = (void *)(area + offset);
        if (!head->magic && !head->size) return records;
        CHECK(head->size >= 16 && !(head->size & 15) && head->size <= limit - offset);
        if (head->magic == EXTRA_RECORD) {
            struct extra_record *extra = (void *)head;
            struct context_header *end = (void *)(area + offset + head->size);
            CHECK(!records.extended && head->size == sizeof(*extra) && offset + head->size + 16 <= limit);
            CHECK(!end->magic && !end->size && extra->data == (uintptr_t)end + 16);
            CHECK(extra->data <= alt_end && extra->size <= alt_end - extra->data);
            records.extended = 1;
            area = (void *)(uintptr_t)extra->data;
            limit = extra->size;
            offset = 0;
            continue;
        }
        if (head->magic == FP_RECORD) records.fp = (void *)head;
        if (head->magic == SVE_RECORD) records.sve = (void *)head;
        if (head->magic == ZA_RECORD) records.za = (void *)head;
        if (head->magic == ZT_RECORD) records.zt = (void *)head;
        if (head->magic == TP_RECORD) records.tp = (void *)head;
        offset += head->size;
    }
    CHECK(0);
    return records;
}

static void matrix_signal_handler(int signo, siginfo_t *info, void *state)
{
    ucontext_t *uc = state;
    CHECK(signo == SIGTRAP && (uintptr_t)info->si_addr == uc->uc_mcontext.pc);
    CHECK((uintptr_t)uc >= alt_begin && (uintptr_t)uc < alt_end);
    CHECK(mode() == 0 && tpidr2() == 0);
    struct signal_records records = signal_records(uc);
    CHECK(records.fp && records.sve && records.za && records.zt && records.tp);
    CHECK(records.za->vl == vl && records.za->head.size == sizeof(*records.za) + vl * vl);
    CHECK(records.zt->vl == 1 && records.zt->head.size == sizeof(*records.zt) + 64);
    CHECK(records.extended == (vl > 32));
    unsigned char *matrix = (void *)(records.za + 1);
    unsigned char *zt = (void *)(records.zt + 1);
    uc->uc_mcontext.pc += 4;
    if (invalid_signal) {
        records.za->vl += 16;
        return;
    }
    ++signal_count;
    if (signal_depth) {
        CHECK(records.sve->flags == 0 && records.sve->head.size == sizeof(*records.sve));
        CHECK(records.tp->value == (uintptr_t)lazy_blocks[1] && matrix[0] == 0xc1);
        matrix[0] = 0xc2;
        return;
    }
    CHECK(records.sve->flags == 1 && records.sve->vl == vl && records.sve->head.size > sizeof(*records.sve));
    unsigned char *stream = (void *)(records.sve + 1);
    CHECK(records.fp->vector[17][0] == 0x39 && stream[17 * vl + vl - 1] == 0x39);
    CHECK(records.tp->value == (uintptr_t)lazy_blocks[0]);
    CHECK(matrix[0] == expected[0] && matrix[vl * vl - 1] == expected[vl * vl - 1]);
    CHECK(zt[0] == expected_zt[0] && zt[63] == expected_zt[63]);

    _Alignas(16) unsigned char row[MAX_VL] = {0};
    row[0] = 0xc1;
    __asm__ volatile(SME "smstart za\n\tmov w12, wzr\n\tldr za[w12, #0], [%0]"
                     :: "r"(row) : "w12", "memory");
    set_tpidr2((uintptr_t)lazy_blocks[1]);
    signal_depth = 1;
    __asm__ volatile("brk #0" ::: "memory");
    signal_depth = 0;
    CHECK(mode() == ZA && tpidr2() == (uintptr_t)lazy_blocks[1]);
    __asm__ volatile(SME "mov w12, wzr\n\tstr za[w12, #0], [%0]" :: "r"(row) : "w12", "memory");
    CHECK(row[0] == 0xc2);

    records.fp->vector[17][0] = 0x31;
    stream[17 * vl + vl - 1] = 0x3f;
    matrix[vl * vl - 1] ^= 0xff;
    zt[63] ^= 0xff;
    records.tp->value = (uintptr_t)lazy_blocks[2];
    if (fault_fd >= 0) {
        /* Remove an interior ZA payload page after signal delivery. The
         * restoring thread must sleep until the other task supplies it. */
        uintptr_t page = ((uintptr_t)matrix + 8191) & ~(uintptr_t)4095;
        CHECK(page > (uintptr_t)matrix && page + sizeof(fault_page) < (uintptr_t)matrix + vl * vl);
        fault_address = page;
        memcpy(fault_page, (void *)page, sizeof(fault_page));
        struct uffdio_register request = {.range = {page, sizeof(fault_page)}, .mode = UFFDIO_REGISTER_MODE_MISSING};
        CHECK(ioctl(fault_fd, UFFDIO_REGISTER, &request) == 0);
        CHECK(madvise((void *)page, sizeof(fault_page), MADV_DONTNEED) == 0);
    }
}

static void signal_round_trip(void)
{
    _Alignas(16) unsigned char vector[MAX_VL], predicate[MAX_VL / 8];
    set_matrix(83);
    set_tpidr2((uintptr_t)lazy_blocks[0]);
    __asm__ volatile(SME "smstart sm\n\tdup z17.b, #0x39\n\tptrue p5.b\n\tbrk #0\n\t"
                     "str z17, [%0]\n\tstr p5, [%1]" :: "r"(vector), "r"(predicate) : "memory");
    unsigned before = mode();
    __asm__ volatile(SME "smstop sm" ::: "memory");
    CHECK(before == (SM | ZA) && tpidr2() == (uintptr_t)lazy_blocks[2]);
    CHECK(vector[0] == 0x31 && vector[vl - 1] == 0x3f);
    for (unsigned i = 1; i < vl - 1; ++i) CHECK(vector[i] == 0x39);
    for (unsigned i = 0; i < vl / 8; ++i) CHECK(predicate[i] == 0xff);
    expected[vl * vl - 1] ^= 0xff;
    expected_zt[63] ^= 0xff;
    check_matrix();
    __asm__ volatile(SME "smstop" ::: "memory");
    set_tpidr2(0);
}

static int resolve_signal_page(void *unused)
{
    (void)unused;
    struct uffd_msg event;
    CHECK(read(fault_fd, &event, sizeof(event)) == sizeof(event) && event.event == UFFD_EVENT_PAGEFAULT);
    CHECK((event.arg.pagefault.address & ~(uintptr_t)4095) == fault_address);
    CHECK(!(event.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE));
    struct uffdio_copy copy = {.dst = fault_address, .src = (uintptr_t)fault_page, .len = sizeof(fault_page)};
    CHECK(ioctl(fault_fd, UFFDIO_COPY, &copy) == 0 && copy.copy == sizeof(fault_page));
    return 0;
}

static void test_signals(void)
{
    unsigned maximum = vl;
    size_t stack_size = 4 * (getauxval(AT_MINSIGSTKSZ) + MAX_VL * MAX_VL + 16384U);
    void *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack != MAP_FAILED);
    alt_begin = (uintptr_t)stack;
    alt_end = alt_begin + stack_size;
    stack_t ss = {.ss_sp = stack, .ss_size = stack_size};
    CHECK(sigaltstack(&ss, NULL) == 0);
    struct sigaction sa = {.sa_sigaction = matrix_signal_handler,
                          .sa_flags = SA_ONSTACK | SA_NODEFER | SA_SIGINFO};
    CHECK(sigemptyset(&sa.sa_mask) == 0 && sigaction(SIGTRAP, &sa, NULL) == 0);
    CHECK(prctl(PR_SME_SET_VL, 32UL, 0UL, 0UL, 0UL) == 32);
    vl = 32;
    signal_round_trip();
    CHECK(prctl(PR_SME_SET_VL, (unsigned long)maximum, 0UL, 0UL, 0UL) == (int)maximum);
    vl = maximum;
    signal_round_trip();
    CHECK(signal_count == 4);
    report("signal-round-trip", 1);

    fault_fd = syscall(SYS_userfaultfd, O_CLOEXEC);
    struct uffdio_api api = {.api = UFFD_API};
    CHECK(fault_fd >= 0 && ioctl(fault_fd, UFFDIO_API, &api) == 0);
    char *worker_stack = mmap(NULL, 32768, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(worker_stack != MAP_FAILED);
    pid_t child = (pid_t)clone_shared(CLONE_VM | SIGCHLD, worker_stack + 32768, resolve_signal_page);
    CHECK(child > 0);
    signal_round_trip();
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(signal_count == 6 && close(fault_fd) == 0 && munmap(worker_stack, 32768) == 0);
    fault_fd = -1;
    report("signal-fault-resume", 1);

    child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct rlimit no_core = {0};
        CHECK(setrlimit(RLIMIT_CORE, &no_core) == 0 && sigaltstack(&ss, NULL) == 0);
        invalid_signal = 1;
        set_matrix(23);
        __asm__ volatile("brk #0" ::: "memory");
        _exit(98);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    report("signal-invalid-vl", 1);
    ss.ss_flags = SS_DISABLE;
    CHECK(sigaltstack(&ss, NULL) == 0 && munmap(stack, stack_size) == 0);
}

static void pin_cpu(unsigned cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_getcpu() == (int)cpu);
}

static const struct sme_capability {
    unsigned long bit;
    const char *name;
    unsigned shift, mask, value;
} sme_capabilities[] = {
    {HWCAP2_SME, "sme", 0, 0, 0}, {HWCAP2_SME2, "sme2", 56, 15, 1},
    {HWCAP2_SME2P1, "sme2p1", 56, 15, 2}, {HWCAP2_SME_FA64, "smefa64", 63, 1, 1},
    {HWCAP2_SME_I16I64, "smei16i64", 52, 15, 15}, {HWCAP2_SME_F64F64, "smef64f64", 48, 1, 1},
    {HWCAP2_SME_I8I32, "smei8i32", 36, 15, 15}, {HWCAP2_SME_F16F32, "smef16f32", 35, 1, 1},
    {HWCAP2_SME_B16F32, "smeb16f32", 34, 1, 1}, {HWCAP2_SME_F32F32, "smef32f32", 32, 1, 1},
    {HWCAP2_SME_I16I32, "smei16i32", 44, 15, 5}, {HWCAP2_SME_BI32I32, "smebi32i32", 33, 1, 1},
    {HWCAP2_SME_B16B16, "smeb16b16", 43, 1, 1}, {HWCAP2_SME_F16F16, "smef16f16", 42, 1, 1},
    {HWCAP2_SME_LUTV2, "smelutv2", 60, 1, 1},
};

static void test_capabilities(int supported, const cpu_set_t *affinity)
{
    CHECK(((capabilities & HWCAP2_SME) != 0) == supported);
    CHECK(getauxval(AT_HWCAP) & HWCAP_CPUID);
    unsigned long mask = 0;
    for (unsigned i = 0; i < sizeof(sme_capabilities) / sizeof(sme_capabilities[0]); ++i)
        mask |= sme_capabilities[i].bit;
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, affinity)) continue;
        pin_cpu(cpu);
        uint64_t pfr1, smfr0;
        __asm__ volatile("mrs %0, ID_AA64PFR1_EL1\n\tmrs %1, S3_0_C0_C4_5" : "=r"(pfr1), "=r"(smfr0));
        CHECK((((pfr1 >> 24) & 15U) != 0) == supported);
        if (!supported) CHECK(smfr0 == 0);
        for (unsigned i = 1; i < sizeof(sme_capabilities) / sizeof(sme_capabilities[0]); ++i) {
            const struct sme_capability *feature = &sme_capabilities[i];
            CHECK(((capabilities & feature->bit) != 0) ==
                  (((smfr0 >> feature->shift) & feature->mask) >= feature->value));
        }
    }
    CHECK(sched_setaffinity(0, sizeof(*affinity), affinity) == 0);

    FILE *cpuinfo = fopen("/proc/cpuinfo", "r");
    CHECK(cpuinfo);
    char *line = NULL;
    size_t capacity = 0;
    int count = 0;
    while (getline(&line, &capacity, cpuinfo) >= 0) {
        if (strncmp(line, "Features", 8)) continue;
        char *fields = strchr(line, ':'), *save = NULL;
        CHECK(fields);
        unsigned long found = 0;
        for (char *token = strtok_r(fields + 1, " \t\n", &save); token; token = strtok_r(NULL, " \t\n", &save))
            for (unsigned i = 0; i < sizeof(sme_capabilities) / sizeof(sme_capabilities[0]); ++i)
                if (!strcmp(token, sme_capabilities[i].name)) found |= sme_capabilities[i].bit;
        CHECK(found == (capabilities & mask));
        ++count;
    }
    free(line);
    CHECK(count == CPU_COUNT(affinity) && !ferror(cpuinfo) && fclose(cpuinfo) == 0);
    report("capabilities", ((capabilities & mask) >> 23) & 0xffffffffU);
    report("capabilities-high", (capabilities & mask) >> 55);
}

static const char sme_default_path[] = "/proc/sys/abi/sme_default_vector_length";

static unsigned read_default_length(void)
{
    unsigned value;
    FILE *input = fopen(sme_default_path, "r");
    CHECK(input && fscanf(input, "%u", &value) == 1 && fclose(input) == 0);
    return value;
}

static void write_default_length(const char *value, int valid)
{
    int fd = open(sme_default_path, O_WRONLY);
    size_t bytes = strlen(value);
    CHECK(fd >= 0);
    ssize_t result = write(fd, value, bytes);
    CHECK(valid ? result == (ssize_t)bytes : result == -1 && errno == EINVAL);
    CHECK(close(fd) == 0);
}

static void test_default_length(int supported)
{
    DIR *dir = opendir("/proc/sys/abi");
    CHECK(dir);
    int found = 0;
    struct dirent *entry;
    while ((entry = readdir(dir)))
        if (!strcmp(entry->d_name, "sme_default_vector_length")) ++found;
    CHECK(closedir(dir) == 0 && found == supported);
    if (!supported) {
        CHECK(open(sme_default_path, O_RDONLY) == -1 && errno == ENOENT);
        report("default-length", 0);
        return;
    }
    struct stat status;
    CHECK(stat(sme_default_path, &status) == 0 && (status.st_mode & 0777) == 0644);
    CHECK(read_default_length() == 32);
    write_default_length("24\n", 0);
    CHECK(read_default_length() == 32);
    write_default_length("48\n", 1);
    CHECK(read_default_length() == 32);
    write_default_length("-1\n", 1);
    CHECK(read_default_length() == vl);
    write_default_length("16\n", 1);
    CHECK(read_default_length() == 16 && prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == (int)vl);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == (int)vl);
        execl("/init", "/init", "after-default", NULL);
        _exit(1);
    }
    int wait_status;
    CHECK(waitpid(child, &wait_status, 0) == child && WIFEXITED(wait_status) && WEXITSTATUS(wait_status) == 0);
    write_default_length("32\n", 1);
    report("default-length", 1);
}

static void test_matrix_instruction(void)
{
    if (!(capabilities & HWCAP2_SME_I8I32)) {
        report("matrix-instruction", 0);
        return;
    }
    _Alignas(16) uint32_t row[MAX_VL / 4];
    __asm__ volatile(SME "smstart\n\tzero {za}\n\tptrue p0.b\n\tdup z0.b, #1\n\tdup z1.b, #2\n\t"
                     "smopa za0.s, p0/m, p0/m, z0.b, z1.b\n\tmov w12, wzr\n\tstr za[w12, #0], [%0]\n\tsmstop"
                     :: "r"(row) : "w12", "memory");
    for (unsigned i = 0; i < vl / 4; ++i) CHECK(row[i] == 8);
    _Alignas(16) unsigned char table[64], result[MAX_VL];
    if (capabilities & HWCAP2_SME_LUTV2) {
        __asm__ volatile(".arch_extension sme-lutv2\n\t"
                         "smstart\n\tdup z2.b, #0x5a\n\tmovt zt0[0, mul vl], z2\n\tstr zt0, [%0]\n\tsmstop"
                         :: "r"(table) : "memory");
        for (unsigned i = 0; i < vl && i < sizeof(table); ++i) CHECK(table[i] == 0x5a);
    }
    if (capabilities & HWCAP2_SME2P1) {
        memset(table, 0x31, sizeof(table));
        __asm__ volatile(".arch_extension sme2p1\n\t"
                         "smstart\n\tldr zt0, [%0]\n\tdup z4.b, #0\n\tluti2 {z0.b,z8.b}, zt0, z4[0]\n\t"
                         "str z8, [%1]\n\tsmstop" :: "r"(table), "r"(result) : "memory");
        for (unsigned i = 0; i < vl; ++i) CHECK(result[i] == 0x31);
    }
    report("matrix-instruction", 1);
}

static void check_stream_turn(atomic_uint *phase, int child)
{
    _Alignas(16) unsigned char vector[MAX_VL], predicate[MAX_VL / 8], ffr[MAX_VL / 8];
    /* All operations while SM is set use integer code or streaming instructions. */
    __asm__ volatile(SME "smstart sm\n\t"
                     "dup z17.b, %w0\n\tptrue p5.b" :: "r"(child ? 0xa7U : 0x39U) : "memory");
    if (capabilities & HWCAP2_SME_FA64) {
        if (child) __asm__ volatile(SME "pfalse p6.b\n\twrffr p6.b" ::: "memory");
        else __asm__ volatile(SME "setffr" ::: "memory");
    }
    atomic_store_explicit(phase, child ? 2U : 1U, memory_order_release);
    unsigned target = child ? 3U : 2U;
    while (atomic_load_explicit(phase, memory_order_acquire) < target)
        __asm__ volatile("yield");
    unsigned before = mode(), length = streaming_length();
    if (capabilities & HWCAP2_SME_FA64)
        __asm__ volatile(SME "rdffr p6.b\n\tstr p6, [%0]" :: "r"(ffr) : "memory");
    __asm__ volatile(SME "str z17, [%0]\n\tstr p5, [%1]\n\tsmstop sm"
                     :: "r"(vector), "r"(predicate) : "memory");
    CHECK(before == (SM | ZA) && length == vl && mode() == ZA);
    for (unsigned i = 0; i < vl; ++i) CHECK(vector[i] == (child ? 0xa7U : 0x39U));
    for (unsigned i = 0; i < vl / 8; ++i) CHECK(predicate[i] == 0xff);
    if (capabilities & HWCAP2_SME_FA64)
        for (unsigned i = 0; i < vl / 8; ++i) CHECK(ffr[i] == (child ? 0 : 0xff));
    check_matrix();
}

static void preemption(void)
{
    /* Both processes are restricted to CPU0, so only preemption can
     * satisfy the handshakes inside the streaming region. */
    pin_cpu(0);
    atomic_uint *phase = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(phase != MAP_FAILED);
    atomic_init(phase, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        while (!atomic_load_explicit(phase, memory_order_acquire)) __asm__ volatile("yield");
        set_matrix(191);
        set_tpidr2((uintptr_t)lazy_blocks[1]);
        check_stream_turn(phase, 1);
        CHECK(tpidr2() == (uintptr_t)lazy_blocks[1]);
        _exit(0);
    }
    set_matrix(73);
    set_tpidr2((uintptr_t)lazy_blocks[0]);
    check_stream_turn(phase, 0);
    CHECK(tpidr2() == (uintptr_t)lazy_blocks[0]);
    atomic_store_explicit(phase, 3, memory_order_release);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(munmap(phase, 4096) == 0);
    report("streaming-preemption", 1);
}

static int check_shared_clone(void *ignored)
{
    (void)ignored;
    CHECK(mode() == 0 && tpidr2() == 0 && streaming_length() == vl);
    return 0;
}

/* The C library clone wrapper deliberately commits dormant ZA before the
 * syscall. Use the syscall itself to exercise the kernel's CLONE_VM rule. */
__asm__(
    ".text\n"
    ".global clone_shared\n"
    ".type clone_shared, %function\n"
    "clone_shared:\n"
    "mov x9, x2\n"
    "mov x8, #220\n"
    "svc #0\n"
    "cbz x0, 1f\n"
    "ret\n"
    "1: blr x9\n"
    "mov x8, #93\n"
    "svc #0\n"
    "brk #0\n"
    ".size clone_shared, . - clone_shared\n");

static void lifetime(int dual)
{
    const uintptr_t tpidr2_value = (uintptr_t)lazy_blocks[2];
    set_matrix(113);
    set_tpidr2(tpidr2_value);
    __asm__ volatile(SME "smstart sm" ::: "memory");
    CHECK(mode() == (SM | ZA) && streaming_length() == vl);
    register long result __asm__("x0");
    register long number __asm__("x8") = SYS_getpid;
    __asm__ volatile("svc #0" : "=r"(result) : "r"(number) : "memory");
    CHECK(result > 0 && mode() == ZA);
    if (dual) pin_cpu(1);
    CHECK(tpidr2() == tpidr2_value);
    check_matrix();
    report("syscall-and-migration", 1);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(mode() == ZA && tpidr2() == tpidr2_value);
        check_matrix();
        set_matrix(211);
        check_matrix();
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    check_matrix();
    char *stack = mmap(NULL, 32768, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(stack != MAP_FAILED);
    child = (pid_t)clone_shared(CLONE_VM | SIGCHLD, stack + 32768, check_shared_clone);
    CHECK(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    check_matrix();
    CHECK(munmap(stack, 32768) == 0);
    report("clone-ownership", 1);

    CHECK(prctl(PR_SME_SET_VL, 16UL, 0UL, 0UL, 0UL) == 16);
    CHECK(mode() == 0 && streaming_length() == 16);
    CHECK(tpidr2() == tpidr2_value);
    CHECK(prctl(PR_SME_SET_VL, 32UL | PR_SME_SET_VL_ONEXEC | PR_SME_VL_INHERIT,
                0UL, 0UL, 0UL) == (32 | PR_SME_VL_INHERIT));
    CHECK(prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == (16 | PR_SME_VL_INHERIT));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl("/init", "/init", "after-exec", NULL);
        _exit(1);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    report("length-change-and-exec", 1);
}

struct regset_header { uint32_t size, max_size; uint16_t vl, max_vl, flags, reserved; };
static _Alignas(16) unsigned char regset_data[sizeof(struct regset_header) + MAX_VL * MAX_VL];

static void transfer_regset(pid_t child, unsigned request, unsigned note, void *data, size_t size)
{
    struct iovec iov = {data, size};
    CHECK(ptrace(request, child, note, &iov) == 0 && iov.iov_len == size);
}

static struct regset_header get_regset_header(pid_t child, unsigned note)
{
    struct regset_header header;
    transfer_regset(child, PTRACE_GETREGSET, note, &header, sizeof(header));
    return header;
}

static void wait_trap(pid_t child, int signal)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == signal);
}

static void tracee_registers(void)
{
    _Alignas(16) unsigned char vector[MAX_VL];
    CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
    CHECK(mode() == 0 && tpidr2() == 0);
    set_matrix(91);
    set_tpidr2((uintptr_t)lazy_blocks[0]);
    __asm__ volatile(SME "smstart sm\n\tdup z17.b, #0x39\n\tbrk #0\n\tstr z17, [%0]"
                     :: "r"(vector) : "memory");
    unsigned before = mode();
    __asm__ volatile(SME "smstop sm" ::: "memory");
    CHECK(before == (SM | ZA) && tpidr2() == (uintptr_t)lazy_blocks[2]);
    CHECK(vector[0] == 0x31 && vector[vl - 1] == 0x3f);
    expected[0] ^= 0xff;
    expected_zt[63] ^= 0xff;
    check_matrix();
    _exit(0);
}

static void test_regsets(void)
{
    int normal_vl = prctl(PR_SVE_GET_VL, 0UL, 0UL, 0UL, 0UL);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) tracee_registers();
    wait_trap(child, SIGSTOP);
    struct regset_header sv = get_regset_header(child, NT_ARM_SSVE);
    struct regset_header za = get_regset_header(child, NT_ARM_ZA);
    CHECK(sv.size == sizeof(sv) && sv.vl == vl && sv.max_vl == vl && sv.flags == 0);
    CHECK(za.size == sizeof(za) && za.vl == vl && za.max_size == sizeof(za) + vl * vl);
    za.vl = 32;
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZA, &za, sizeof(za));
    za = get_regset_header(child, NT_ARM_ZA);
    CHECK(za.size == sizeof(za) && za.vl == 32 && za.max_vl == vl && za.max_size == sizeof(za) + 32 * 32);
    za.vl = vl;
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZA, &za, sizeof(za));
    unsigned char zt[64];
    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_ZT, zt, sizeof(zt));
    for (unsigned i = 0; i < sizeof(zt); ++i) CHECK(zt[i] == 0);
    zt[0] = 0xa5;
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZT, zt, sizeof(zt));
    za = get_regset_header(child, NT_ARM_ZA);
    CHECK(za.size == sizeof(za) + vl * vl);
    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_ZA, regset_data, za.size);
    for (unsigned i = sizeof(za); i < za.size; ++i) CHECK(regset_data[i] == 0);
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZA, &za, sizeof(za));
    CHECK(get_regset_header(child, NT_ARM_ZA).size == sizeof(za));
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_trap(child, SIGTRAP);

    memset(regset_data, 0xcc, 32);
    if (normal_vl > 0) {
        transfer_regset(child, PTRACE_GETREGSET, NT_ARM_SVE, regset_data, 32);
        struct regset_header normal;
        memcpy(&normal, regset_data, sizeof(normal));
        CHECK(normal.size == sizeof(normal) && !(normal.flags & 1) && regset_data[16] == 0xcc);
    } else {
        struct iovec iov = {regset_data, 32};
        CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_SVE, &iov) == -1 && errno == EINVAL);
    }
    sv = get_regset_header(child, NT_ARM_SSVE);
    CHECK(sv.vl == vl && sv.flags == 1 && sv.size == sv.max_size);
    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_SSVE, regset_data, sv.size);
    CHECK(regset_data[sizeof(sv) + 17 * vl] == 0x39);
    regset_data[sizeof(sv) + 17 * vl] = 0x31;
    regset_data[sizeof(sv) + 18 * vl - 1] = 0x3f;
    struct regset_header scalar = {.vl = normal_vl > 0 ? normal_vl & 0xffff : 0};
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_SVE, &scalar, sizeof(scalar));
    CHECK(get_regset_header(child, NT_ARM_SSVE).size == sizeof(sv));
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_SSVE, regset_data, sv.size);

    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_ZA, regset_data, sizeof(za) + vl * vl);
    CHECK(regset_data[sizeof(za)] == 91 && regset_data[sizeof(za) + vl * vl - 1] ==
          (unsigned char)(91 + vl * vl - 1 + 19 * (vl - 1)));
    regset_data[sizeof(za)] ^= 0xff;
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZA, regset_data, sizeof(za) + 16);
    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_ZT, zt, sizeof(zt));
    CHECK(zt[63] == (unsigned char)(91 ^ (63 * 7)));
    zt[63] ^= 0xff;
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_ZT, zt, sizeof(zt));

    uint64_t tls[2];
    transfer_regset(child, PTRACE_GETREGSET, NT_ARM_TLS, tls, sizeof(tls));
    CHECK(tls[0] != 0 && tls[1] == (uintptr_t)lazy_blocks[0]);
    tls[1] = (uintptr_t)lazy_blocks[2];
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_TLS, tls, sizeof(tls));
    transfer_regset(child, PTRACE_SETREGSET, NT_ARM_TLS, tls, sizeof(tls[0]));

    uint64_t registers[34];
    transfer_regset(child, PTRACE_GETREGSET, NT_PRSTATUS, registers, sizeof(registers));
    registers[32] += 4;
    transfer_regset(child, PTRACE_SETREGSET, NT_PRSTATUS, registers, sizeof(registers));
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    report("debugger-regsets", 1);
}

static unsigned core_sme_notes(int fd, const Elf64_Phdr *segment)
{
    unsigned found = 0;
    uint64_t end = segment->p_offset + segment->p_filesz;
    for (uint64_t at = segment->p_offset; at + sizeof(Elf64_Nhdr) <= end;) {
        Elf64_Nhdr note;
        CHECK(pread(fd, &note, sizeof(note), at) == sizeof(note));
        at += sizeof(note);
        size_t names = (note.n_namesz + 3U) & ~3U;
        size_t desc = (note.n_descsz + 3U) & ~3U;
        CHECK(names <= end - at && desc <= end - at - names);
        if (note.n_type == NT_ARM_SVE || note.n_type == NT_ARM_SSVE || note.n_type == NT_ARM_ZA) {
            struct regset_header header;
            CHECK(pread(fd, &header, sizeof(header), at + names) == sizeof(header) && header.size == note.n_descsz);
            if (note.n_type == NT_ARM_SVE) {
                CHECK(header.size == sizeof(header) && !(header.flags & 1));
                found |= 1;
            } else {
                CHECK(header.vl == vl && header.size > sizeof(header));
                size_t offset = note.n_type == NT_ARM_SSVE ? 17 * vl : vl * vl - 1;
                unsigned char byte;
                CHECK(pread(fd, &byte, 1, at + names + sizeof(header) + offset) == 1);
                if (note.n_type == NT_ARM_SSVE) {
                    CHECK(header.flags == 1 && byte == 0x69);
                    found |= 2;
                } else {
                    CHECK(header.size == sizeof(header) + vl * vl);
                    CHECK(byte == (unsigned char)(143 + offset + 19 * (vl - 1)));
                    found |= 4;
                }
            }
        } else if (note.n_type == NT_ARM_ZT) {
            unsigned char zt[64];
            CHECK(note.n_descsz == sizeof(zt) && pread(fd, zt, sizeof(zt), at + names) == sizeof(zt));
            for (unsigned i = 0; i < sizeof(zt); ++i) CHECK(zt[i] == (unsigned char)(143 ^ (i * 7)));
            found |= 8;
        } else if (note.n_type == NT_ARM_TLS) {
            uint64_t tls[2];
            CHECK(note.n_descsz == sizeof(tls) && pread(fd, tls, sizeof(tls), at + names) == sizeof(tls));
            CHECK(tls[0] && tls[1] == (uintptr_t)lazy_blocks[1]);
            found |= 16;
        }
        at += names + desc;
    }
    return found;
}

static void test_core_regsets(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct rlimit limit = {.rlim_cur = 16U << 20, .rlim_max = 16U << 20};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0 && signal(SIGTRAP, SIG_DFL) != SIG_ERR);
        set_matrix(143);
        set_tpidr2((uintptr_t)lazy_blocks[1]);
        __asm__ volatile(SME "smstart sm\n\tdup z17.b, #0x69\n\tbrk #0" ::: "memory");
        _exit(98);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr elf;
    CHECK(fd >= 0 && pread(fd, &elf, sizeof(elf), 0) == sizeof(elf) &&
          elf.e_type == ET_CORE && elf.e_phentsize == sizeof(Elf64_Phdr));
    unsigned found = 0;
    for (unsigned i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr segment;
        CHECK(pread(fd, &segment, sizeof(segment), elf.e_phoff + i * sizeof(segment)) == sizeof(segment));
        if (segment.p_type == PT_NOTE) found |= core_sme_notes(fd, &segment);
    }
    int has_sve = prctl(PR_SVE_GET_VL, 0UL, 0UL, 0UL, 0UL) > 0;
    CHECK(found == (30U | has_sve) && close(fd) == 0 && unlink("/core") == 0);
    report("core-regsets", 1);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "after-default")) {
        CHECK(prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == 16 && streaming_length() == 16);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {
        CHECK(prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == (32 | PR_SME_VL_INHERIT));
        CHECK(tpidr2() == 0 && mode() == 0 && streaming_length() == 32);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    int initial = prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL);
    if (initial < 0) CHECK(errno == EINVAL);
    capabilities = getauxval(AT_HWCAP2);
    cpu_set_t affinity;
    CHECK(sched_getaffinity(0, sizeof(affinity), &affinity) == 0);
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    test_capabilities(initial >= 0, &affinity);
    if (initial < 0) {
        report("length", 0);
        report("matrix-instruction", 0);
        report("streaming-preemption", 0);
        report("syscall-and-migration", 0);
        report("clone-ownership", 0);
        report("length-change-and-exec", 0);
        report("signal-round-trip", 0);
        report("signal-fault-resume", 0);
        report("signal-invalid-vl", 0);
        report("debugger-regsets", 0);
        report("core-regsets", 0);
    } else {
        CHECK(initial == 32 && tpidr2() == 0 && mode() == 0);
        CHECK(prctl(PR_SME_SET_VL, 15UL, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        int largest = prctl(PR_SME_SET_VL, (unsigned long)MAX_VL, 0UL, 0UL, 0UL);
        CHECK(largest >= 32 && largest <= MAX_VL);
        vl = (unsigned)largest;
        CHECK(streaming_length() == vl);
        report("length", vl);
        test_matrix_instruction();
        preemption();
        lifetime(CPU_ISSET(1, &affinity));
        __asm__ volatile(SME "smstop" ::: "memory");
        test_signals();
        test_regsets();
        test_core_regsets();
    }
    test_default_length(initial >= 0);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
