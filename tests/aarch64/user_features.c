#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { fprintf(stderr, "AArch64 user features line %d: %s\n", __LINE__, #test); exit(1); } \
} while (0)

#define CHECKED_HWCAP (HWCAP_FP | HWCAP_ASIMD | HWCAP_AES | HWCAP_PMULL | \
                       HWCAP_SHA1 | HWCAP_SHA2 | HWCAP_CRC32 | HWCAP_ATOMICS | HWCAP_CPUID | HWCAP_SVE | \
                       HWCAP_PACA | HWCAP_PACG)

static unsigned records;
static unsigned long caps, caps2;
static cpu_set_t allowed;

uint64_t probe_sve2(void);
uint64_t probe_sve2p1(void);
uint64_t probe_sve_aes(void);
uint64_t probe_sve_pmull(void);
uint64_t probe_sve_bitperm(void);
uint64_t probe_sve_sha3(void);
uint64_t probe_sve_sm4(void);
uint64_t probe_sve_i8mm(void);
uint64_t probe_sve_f32mm(void);
uint64_t probe_sve_f64mm(void);
uint64_t probe_sve_bf16(void);
uint64_t probe_sve_ebf16(void);
uint64_t probe_sve_b16b16(void);

static const struct sve_feature {
    unsigned long bit;
    unsigned shift, level;
    const char *name;
    uint64_t (*probe)(void);
    uint64_t expected;
} sve_features[] = {
    {HWCAP2_SVE2, 0, 1, "sve2", probe_sve2, 7},
    {HWCAP2_SVE2P1, 0, 2, "sve2p1", probe_sve2p1, 1},
    {HWCAP2_SVEAES, 4, 1, "sveaes", probe_sve_aes, UINT64_C(0x6363636363636363)},
    {HWCAP2_SVEPMULL, 4, 2, "svepmull", probe_sve_pmull, 15},
    {HWCAP2_SVEBITPERM, 16, 1, "svebitperm", probe_sve_bitperm, 3},
    {HWCAP2_SVEBF16, 20, 1, "svebf16", probe_sve_bf16, 0x40000000},
    {HWCAP2_SVE_EBF16, 20, 2, "sveebf16", probe_sve_ebf16, UINT64_C(0x200040000000)},
    {HWCAP2_SVE_B16B16, 24, 1, "sveb16b16", probe_sve_b16b16, 0x4000},
    {HWCAP2_SVESHA3, 32, 1, "svesha3", probe_sve_sha3, 5},
    {HWCAP2_SVESM4, 40, 1, "svesm4", probe_sve_sm4, 0x5b5b5b5b},
    {HWCAP2_SVEI8MM, 44, 1, "svei8mm", probe_sve_i8mm, 16},
    {HWCAP2_SVEF32MM, 52, 1, "svef32mm", probe_sve_f32mm, 0x40800000},
    {HWCAP2_SVEF64MM, 56, 1, "svef64mm", probe_sve_f64mm, UINT64_C(0x4010000000000000)},
};

static void sve2_instruction(void)
{ CHECK(probe_sve2() == 7); }

static void sve_optional_instructions(void)
{
    for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i) {
        const struct sve_feature *feature = &sve_features[i];
        if (!(caps2 & feature->bit)) continue;
        uint64_t value = feature->probe();
        if (value != feature->expected)
            fprintf(stderr, "%s result %#lx expected %#lx\n", feature->name, value, feature->expected);
        CHECK(value == feature->expected);
    }
}

static void record(const char *name, unsigned long value)
{
    printf("ABI features.%s 0 0 %lu 0 0 -\n", name, value);
    ++records;
}

static void execute(const char *name, void (*operation)(void), int expected_signal)
{
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed)) continue;
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            cpu_set_t single;
            CPU_ZERO(&single);
            CPU_SET(cpu, &single);
            CHECK(sched_setaffinity(0, sizeof(single), &single) == 0);
            CHECK(sched_getcpu() == cpu);
            operation();
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child);
        if (expected_signal ? (!WIFSIGNALED(status) || WTERMSIG(status) != expected_signal) :
                              (!WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
            fprintf(stderr, "AArch64 %s CPU %d wait status %#x\n", name, cpu, status);
            exit(1);
        }
    }
    record(name, expected_signal);
}

static void cache_type(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(value));
    CHECK((value & 15) >= 2);
}

static uint64_t virtual_counter(void)
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}

static void counter_progress(void)
{
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    CHECK(frequency >= 1000);
    uint64_t first = virtual_counter();
    const struct timespec delay = {.tv_nsec = 3000000};
    CHECK(nanosleep(&delay, NULL) == 0);
    CHECK(virtual_counter() - first >= frequency * 3 / 1000);
}

static void physical_counter(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
}

static uint32_t *writable_page(int flags)
{
    uint32_t *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE | flags,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(page != MAP_FAILED);
    page[0] = 0x52800540U; /* mov w0, #42 */
    page[1] = 0xd65f03c0U; /* ret */
    return page;
}

static void zero_cache_block(void)
{
    uint32_t *page = writable_page(0);
    __asm__ volatile("dc zva, %0\n\tdsb ish" :: "r"(page) : "memory");
    CHECK(page[0] == 0);
}

static void clean_data_cache(void)
{
    uint32_t *page = writable_page(0);
    __asm__ volatile("dc cvau, %0\n\tdsb ish" :: "r"(page) : "memory");
}

static void invalidate_instruction_cache(void)
{
    uint32_t *page = writable_page(PROT_EXEC);
    __asm__ volatile("ic ivau, %0\n\tdsb ish\n\tisb" :: "r"(page) : "memory");
}

static void generated_code(void)
{
    uint32_t *page = writable_page(PROT_EXEC);
    int (*code)(void) = (void *)page;
    __builtin___clear_cache((char *)page, (char *)(page + 2));
    CHECK(code() == 42);
    page[0] = 0x52800920U; /* mov w0, #73 */
    __builtin___clear_cache((char *)page, (char *)(page + 2));
    CHECK(code() == 73);
}

static int (*clock_symbol(void))(clockid_t, struct timespec *)
{
    uintptr_t base = getauxval(AT_SYSINFO_EHDR);
    CHECK(base);
    const Elf64_Ehdr *image = (const void *)base;
    const Elf64_Phdr *ph = (const void *)(base + image->e_phoff);
    const Elf64_Dyn *dyn = NULL;
    const Elf64_Sym *symbols = NULL;
    const char *names = NULL;
    const uint32_t *hash = NULL;
    for (unsigned i = 0; i < image->e_phnum; ++i)
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const void *)(base + ph[i].p_vaddr);
    CHECK(dyn);
    for (; dyn->d_tag != DT_NULL; ++dyn) {
        if (dyn->d_tag == DT_SYMTAB) symbols = (const void *)(base + dyn->d_un.d_ptr);
        if (dyn->d_tag == DT_STRTAB) names = (const void *)(base + dyn->d_un.d_ptr);
        if (dyn->d_tag == DT_HASH) hash = (const void *)(base + dyn->d_un.d_ptr);
    }
    CHECK(symbols && names && hash);
    for (uint32_t i = 1; i < hash[1]; ++i)
        if (!strcmp(names + symbols[i].st_name, "__kernel_clock_gettime"))
            return (void *)(base + symbols[i].st_value);
    CHECK(!"missing AArch64 vDSO clock function");
    return NULL;
}

static int64_t ns(struct timespec time)
{
    return time.tv_sec * INT64_C(1000000000) + time.tv_nsec;
}

static void vdso_clock(void)
{
    int (*get)(clockid_t, struct timespec *) = clock_symbol();
    const clockid_t clocks[] = {CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_REALTIME};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); ++i) {
        struct timespec before, between, after;
        CHECK(syscall(SYS_clock_gettime, clocks[i], &before) == 0);
        CHECK(get(clocks[i], &between) == 0);
        CHECK(syscall(SYS_clock_gettime, clocks[i], &after) == 0);
        CHECK(ns(before) <= ns(between) && ns(between) <= ns(after));
    }
}

static void optional_instructions(void)
{
    if (caps & HWCAP_AES) {
        uint64_t result;
        __asm__ volatile(".arch_extension aes\n\tmovi v0.16b, #0\n\taese v0.16b, v0.16b\n\tfmov %0, d0"
                         : "=r"(result) :: "v0");
        CHECK(result == UINT64_C(0x6363636363636363));
    }
    if (caps & HWCAP_PMULL) {
        uint64_t result;
        __asm__ volatile(".arch_extension aes\n\tfmov d0, %1\n\tfmov d1, %2\n\t"
                         "pmull v0.1q, v0.1d, v1.1d\n\tfmov %0, d0"
                         : "=r"(result) : "r"(UINT64_C(2)), "r"(UINT64_C(3)) : "v0", "v1");
        CHECK(result == 6);
    }
    if (caps & HWCAP_SHA1) {
        uint32_t result;
        __asm__ volatile(".arch_extension sha2\n\tmovi v0.16b, #0\n\tsha1h s0, s0\n\tfmov %w0, s0"
                         : "=r"(result) :: "v0");
        CHECK(result == 0);
    }
    if (caps & HWCAP_SHA2) {
        uint64_t result;
        __asm__ volatile(".arch_extension sha2\n\tmovi v0.16b, #0\n\tsha256h q0, q0, v0.4s\n\tfmov %0, d0"
                         : "=r"(result) :: "v0");
        CHECK(result == 0);
    }
    if (caps & HWCAP_CRC32) {
        uint32_t result;
        __asm__ volatile(".arch_extension crc\n\tcrc32x %w0, wzr, xzr" : "=r"(result));
        CHECK(result == 0);
    }
    if (caps & HWCAP_ATOMICS) {
        uint64_t counter = 4, previous;
        __asm__ volatile(".arch_extension lse\n\tldaddal %2, %0, [%3]"
                         : "=&r"(previous), "+m"(counter) : "r"(UINT64_C(3)), "r"(&counter) : "memory");
        CHECK(previous == 4 && counter == 7);
    }
}

static volatile sig_atomic_t cpu_id_faults, cpu_id_branch_types;

static void skip_illegal_cpu_id(int signal, siginfo_t *info, void *state)
{
    ucontext_t *context = state;
    if (signal != SIGILL || info->si_code != ILL_ILLOPC ||
        (uintptr_t)info->si_addr != context->uc_mcontext.pc) _exit(117);
    ++cpu_id_faults;
    cpu_id_branch_types |= (context->uc_mcontext.pstate >> 10) & 3U;
    context->uc_mcontext.pc += sizeof(uint32_t);
}

static void cpu_id_registers(void)
{
    /* Test the entire S3_0_C0_Cm_op2 window and reject accesses outside it.
     * Each callable has its own RET. */
    static const uint32_t forbidden[] = {
        0xd5180600U, /* msr ID_AA64ISAR0_EL1, x0 */
        0xd5382000U, /* mrs x0, TTBR0_EL1 */
        0xd5382100U, /* mrs x0, APIAKeyLo_EL1 */
        0xd5390000U, /* mrs x0, S3_1_C0_C0_0 */
        0xd5380800U, /* mrs x0, S3_0_C0_C8_0 */
    };
    enum { REG_COUNT = 64, INSN_COUNT = REG_COUNT + sizeof(forbidden) / sizeof(forbidden[0]) };
    struct sigaction action = {.sa_sigaction = skip_illegal_cpu_id, .sa_flags = SA_SIGINFO};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGILL, &action, NULL) == 0);
    uint32_t *instructions = writable_page(0);
    for (unsigned i = 0; i < INSN_COUNT; ++i) {
        instructions[2 * i] = i < REG_COUNT ? (0xd5380000U | (i << 5)) : forbidden[i - REG_COUNT];
        instructions[2 * i + 1] = 0xd65f03c0U;
    }
    __builtin___clear_cache((char *)instructions, (char *)(instructions + 2 * INSN_COUNT));
    CHECK(mprotect(instructions, 4096, PROT_READ | PROT_EXEC) == 0);

    uint64_t values[INSN_COUNT];
    for (unsigned i = 0; i < INSN_COUNT; ++i) {
        uint64_t (*read_register)(void) = (void *)(instructions + 2 * i);
        sig_atomic_t before = cpu_id_faults;
        values[i] = read_register();
        int allowed_register = (i >= 16 && i < REG_COUNT) || i == 0 || i == 5 || i == 6;
        CHECK(cpu_id_faults - before == !allowed_register);
    }
    CHECK(values[0] != 0 && (values[0] >> 32) == 0);
    CHECK(values[5] == UINT64_C(0x80000000) && values[6] == 0);
    CHECK(values[63] == 0);

    uint64_t isar0 = values[6 * 8];
    unsigned aes = (isar0 >> 4) & 15;
    CHECK((aes >= 1) == !!(caps & HWCAP_AES) && (aes >= 2) == !!(caps & HWCAP_PMULL));
    CHECK(!!((isar0 >> 8) & 15) == !!(caps & HWCAP_SHA1));
    CHECK(!!((isar0 >> 12) & 15) == !!(caps & HWCAP_SHA2));
    CHECK((((isar0 >> 12) & 15) >= 2) == !!(getauxval(AT_HWCAP) & HWCAP_SHA512));
    CHECK(!!((isar0 >> 16) & 15) == !!(caps & HWCAP_CRC32));
    CHECK((((isar0 >> 20) & 15) >= 2) == !!(caps & HWCAP_ATOMICS));
    CHECK(((isar0 >> 56) & 15) == 0); /* Privileged TLB instructions stay masked. */
    uint64_t isar1 = values[6 * 8 + 1], isar2 = values[6 * 8 + 2];
    CHECK(!!((isar1 & 0xff0) | (isar2 & 0xf000)) == !!(caps & HWCAP_PACA));
    CHECK(!!((isar1 & 0xff000000) | (isar2 & 0x0f00)) == !!(caps & HWCAP_PACG));
    uint64_t pfr0 = values[4 * 8];
    uint64_t visible_pfr0 = (UINT64_C(15) << 48) | (UINT64_C(15) << 32) | (UINT64_C(255) << 16);
    CHECK((pfr0 & ~visible_pfr0) == 0x11);
    CHECK(((pfr0 >> 16) & 15) != 15 && ((pfr0 >> 20) & 15) != 15);
    CHECK(!!((pfr0 >> 32) & 15) == !!(getauxval(AT_HWCAP) & HWCAP_SVE));
    CHECK(!!(values[4 * 8 + 1] & 15) == !!(caps2 & HWCAP2_BTI));
    uint64_t zfr0 = values[4 * 8 + 4];
    for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i) {
        const struct sve_feature *feature = &sve_features[i];
        CHECK((((zfr0 >> feature->shift) & 15U) >= feature->level) == !!(caps2 & feature->bit));
    }
    CHECK(values[5 * 8] == 6);
    CHECK((values[7 * 8] & ~(UINT64_C(15) << 60)) == UINT64_C(0x111ff000000));

    uint64_t before, after;
    __asm__ volatile("mov %0, sp\n\tmrs xzr, midr_el1\n\tmov %1, sp" : "=&r"(before), "=r"(after));
    CHECK(before == after);
    printf("AArch64 CPUID MIDR=%#lx PFR0=%#lx ISAR0=%#lx signal BTYPE=%u\n",
           values[0], pfr0, isar0, (unsigned)cpu_id_branch_types);
    CHECK(munmap(instructions, 4096) == 0);
}

static void cpuinfo(void)
{
    static const struct { unsigned long bit; const char *name; } features[] = {
        {HWCAP_FP, "fp"}, {HWCAP_ASIMD, "asimd"}, {HWCAP_AES, "aes"}, {HWCAP_PMULL, "pmull"},
        {HWCAP_SHA1, "sha1"}, {HWCAP_SHA2, "sha2"}, {HWCAP_CRC32, "crc32"}, {HWCAP_ATOMICS, "atomics"},
        {HWCAP_CPUID, "cpuid"},
        {HWCAP_SVE, "sve"}, {HWCAP_PACA, "paca"}, {HWCAP_PACG, "pacg"},
    };
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    FILE *file = fopen("/proc/cpuinfo", "r");
    CHECK(file);
    unsigned count = 0;
    char *line = NULL;
    size_t size = 0;
    while (getline(&line, &size, file) > 0) {
        if (strncmp(line, "Features", 8)) continue;
        char *values = strchr(line, ':');
        CHECK(values);
        unsigned long bits = 0, bits2 = 0;
        char *cursor;
        for (char *word = strtok_r(values + 1, " \t\n", &cursor); word;
             word = strtok_r(NULL, " \t\n", &cursor)) {
            if (!strcmp(word, "bti")) bits2 |= HWCAP2_BTI;
            for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
                if (!strcmp(word, features[i].name)) bits |= features[i].bit;
            for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i)
                if (!strcmp(word, sve_features[i].name)) bits2 |= sve_features[i].bit;
        }
        CHECK(bits == caps && bits2 == caps2);
        ++count;
    }
    free(line);
    CHECK(!ferror(file) && fclose(file) == 0 && umount("/proc") == 0);
    CHECK(count == (unsigned)CPU_COUNT(&allowed));
    record("cpuinfo", 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_COUNT(&allowed) > 0);
    unsigned long reported = getauxval(AT_HWCAP);
    caps = reported & CHECKED_HWCAP;
    CHECK((caps & (HWCAP_FP | HWCAP_ASIMD | HWCAP_CPUID)) == (HWCAP_FP | HWCAP_ASIMD | HWCAP_CPUID));
    errno = 0;
    unsigned long reported2 = getauxval(AT_HWCAP2);
    CHECK(errno == 0);
    for (unsigned i = 0; i < sizeof(sve_features) / sizeof(sve_features[0]); ++i)
        caps2 |= reported2 & sve_features[i].bit;
    CHECK(!caps2 || (caps & HWCAP_SVE));
    caps2 |= reported2 & HWCAP2_BTI;
    printf("AArch64 AT_HWCAP=%#lx AT_HWCAP2=%#lx\n", reported, reported2);
    puts("ABI BEGIN 1");
    record("hwcap", caps);
    record("sve-hwcap2", caps2 & ~HWCAP2_BTI);
    cpuinfo();
    execute("cpuid-registers", cpu_id_registers, 0);
    execute("ctr", cache_type, 0);
    execute("virtual-counter", counter_progress, 0);
    execute("physical-counter", physical_counter, SIGILL);
    execute("zero-block", zero_cache_block, 0);
    execute("clean-data", clean_data_cache, 0);
    execute("invalidate-instructions", invalidate_instruction_cache, 0);
    execute("generated-code", generated_code, 0);
    execute("vdso-clock", vdso_clock, 0);
    execute("optional-instructions", optional_instructions, 0);
    execute("sve2-instruction", sve2_instruction, caps2 & HWCAP2_SVE2 ? 0 : SIGILL);
    execute("sve-optional-instructions", sve_optional_instructions, 0);
    sync();
    printf("ABI END %u\n", records);
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
