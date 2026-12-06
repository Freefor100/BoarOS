#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PR_SME_SET_VL
#define PR_SME_SET_VL 63
#define PR_SME_GET_VL 64
#define PR_SME_VL_LEN_MASK 0xffff
#define PR_SME_VL_INHERIT (1U << 17)
#define PR_SME_SET_VL_ONEXEC (1U << 18)
#endif

enum { SM = 1, ZA = 2, MAX_VL = 256 };
#define SME ".arch_extension sme2\n\t"
#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 SME line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

static unsigned records, vl;
static _Alignas(16) unsigned char expected[MAX_VL * MAX_VL], observed[MAX_VL * MAX_VL];
static _Alignas(16) unsigned char expected_zt[64], observed_zt[64];
/* Valid inactive AAPCS64 lazy-save descriptors for TPIDR2. */
static _Alignas(16) uint64_t lazy_blocks[3][2];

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

static void pin_cpu(unsigned cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_getcpu() == (int)cpu);
}

static void check_stream_turn(atomic_uint *phase, int child)
{
    _Alignas(16) unsigned char vector[MAX_VL], predicate[MAX_VL / 8];
    /* All operations while SM is set use integer code or streaming instructions. */
    __asm__ volatile(SME "smstart sm\n\t"
                     "dup z17.b, %w0\n\tptrue p5.b" :: "r"(child ? 0xa7U : 0x39U) : "memory");
    atomic_store_explicit(phase, child ? 2U : 1U, memory_order_release);
    unsigned target = child ? 3U : 2U;
    while (atomic_load_explicit(phase, memory_order_acquire) < target)
        __asm__ volatile("yield");
    unsigned before = mode(), length = streaming_length();
    __asm__ volatile(SME "str z17, [%0]\n\tstr p5, [%1]\n\tsmstop sm"
                     :: "r"(vector), "r"(predicate) : "memory");
    CHECK(before == (SM | ZA) && length == vl && mode() == ZA);
    for (unsigned i = 0; i < vl; ++i) CHECK(vector[i] == (child ? 0xa7U : 0x39U));
    for (unsigned i = 0; i < vl / 8; ++i) CHECK(predicate[i] == 0xff);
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
extern long clone_shared(unsigned flags, void *stack, int (*entry)(void *));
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

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {
        CHECK(prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL) == (32 | PR_SME_VL_INHERIT));
        CHECK(tpidr2() == 0 && mode() == 0 && streaming_length() == 32);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    int initial = prctl(PR_SME_GET_VL, 0UL, 0UL, 0UL, 0UL);
    if (initial < 0) {
        CHECK(errno == EINVAL);
        report("length", 0);
        report("streaming-preemption", 0);
        report("syscall-and-migration", 0);
        report("clone-ownership", 0);
        report("length-change-and-exec", 0);
    } else {
        CHECK(initial == 32 && tpidr2() == 0 && mode() == 0);
        CHECK(prctl(PR_SME_SET_VL, 15UL, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        int largest = prctl(PR_SME_SET_VL, (unsigned long)MAX_VL, 0UL, 0UL, 0UL);
        CHECK(largest >= 32 && largest <= MAX_VL);
        vl = (unsigned)largest;
        CHECK(streaming_length() == vl);
        report("length", vl);
        cpu_set_t affinity;
        CHECK(sched_getaffinity(0, sizeof(affinity), &affinity) == 0);
        preemption();
        lifetime(CPU_ISSET(1, &affinity));
        __asm__ volatile(SME "smstop" ::: "memory");
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
