#define _GNU_SOURCE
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
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/syscall.h>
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
        report("signal-round-trip", 0);
        report("signal-fault-resume", 0);
        report("signal-invalid-vl", 0);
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
        test_signals();
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
