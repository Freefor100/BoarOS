#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 pointer authentication line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

enum { ADDRESS_KEYS = 15, GENERIC_KEY = 16 };
static unsigned keys;
static unsigned records;
static uint64_t signal_digest;
static volatile sig_atomic_t signal_checked;

static long control(int option, unsigned long mask, unsigned long enabled)
{
    return prctl(option, mask, enabled, 0UL, 0UL);
}

static void invalid(int option, unsigned long mask, unsigned long enabled)
{
    errno = 0;
    CHECK(control(option, mask, enabled) == -1 && errno == EINVAL);
}

static void record(const char *name, unsigned value)
{
    printf("ABI pauth.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static uint64_t pointer_code(unsigned key, uint64_t value, uint64_t modifier, int verify)
{
#define APPLY_SIGN(sign, auth) do { \
    if (verify) __asm__ volatile(".arch_extension pauth\n\t" auth " %0, %1" : "+r"(value) : "r"(modifier)); \
    else __asm__ volatile(".arch_extension pauth\n\t" sign " %0, %1" : "+r"(value) : "r"(modifier)); \
} while (0)
    switch (key) {
    case 0: APPLY_SIGN("pacia", "autia"); break;
    case 1: APPLY_SIGN("pacib", "autib"); break;
    case 2: APPLY_SIGN("pacda", "autda"); break;
    case 3: APPLY_SIGN("pacdb", "autdb"); break;
    case 4:
        __asm__ volatile(".arch_extension pauth\n\tpacga %0, %0, %1" : "+r"(value) : "r"(modifier));
        break;
    }
#undef APPLY_SIGN
    return value;
}

static uint64_t digest(unsigned mask)
{
    uint64_t value = UINT64_C(0x123456789abcdef);
    for (unsigned key = 0; key < 5; ++key) {
        if (!(mask & (1U << key))) continue;
        for (unsigned i = 0; i < 8; ++i)
            value = (value ^ pointer_code(key, 0x1234 + i, 37 * i + key, 0)) * UINT64_C(0x100000001b3);
    }
    return value;
}

static void on_signal(int signo)
{
    signal_checked = signo == SIGUSR1 && digest(keys) == signal_digest;
}

static void check_signing(void)
{
    for (unsigned key = 0; key < 5; ++key) {
        if (!(keys & (1U << key))) continue;
        int differs = 0;
        for (unsigned i = 0; i < 8; ++i) {
            uint64_t pointer = 0x1200 + 4 * i;
            uint64_t signed_pointer = pointer_code(key, pointer, 29 + i, 0);
            differs |= signed_pointer != pointer;
            if (key == 4) CHECK((signed_pointer & 0xffffffffU) == 0);
            else CHECK(pointer_code(key, signed_pointer, 29 + i, 1) == pointer);
        }
        CHECK(differs);
    }
}

static void expect_exit(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

__attribute__((noinline, target("branch-protection=pac-ret")))
static unsigned signed_stack(unsigned depth)
{
    if (!depth) return sched_yield() == 0;
    unsigned result = signed_stack(depth - 1U);
    __asm__ volatile("" : "+r"(result));
    return result + 1U;
}

static void auth_fault(int signo, siginfo_t *info, void *context)
{
    (void)context;
    _exit(signo == SIGILL && info->si_code == ILL_ILLOPN ? 0 : 1);
}

static unsigned check_auth_fault(void)
{
    uint64_t isar1, isar2;
    __asm__ volatile("mrs %0, id_aa64isar1_el1\n\tmrs %1, S3_0_C0_C6_2" : "=r"(isar1), "=r"(isar2));
    if (((isar1 >> 4) & 15U) < 4 && ((isar1 >> 8) & 15U) < 4 && ((isar2 >> 12) & 15U) < 4)
        return 0;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct sigaction action = {.sa_sigaction = auth_fault, .sa_flags = SA_SIGINFO};
        CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGILL, &action, NULL) == 0);
        uint64_t signed_pointer = pointer_code(0, 0x4000, 7, 0);
        (void)pointer_code(0, signed_pointer ^ (UINT64_C(1) << 48), 7, 1);
        _exit(2);
    }
    expect_exit(child);
    return 1;
}

struct thread_test { uint64_t inherited; int target_cpu; };

static void pin(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_getcpu() == cpu);
}

static void *thread_test(void *argument)
{
    const struct thread_test *test = argument;
    pin(test->target_cpu);
    CHECK(digest(keys) == test->inherited);
    unsigned reset = keys & ADDRESS_KEYS ? PR_PAC_APDBKEY : GENERIC_KEY;
    CHECK(control(PR_PAC_RESET_KEYS, reset, 0) == 0);
    uint64_t changed = digest(keys);
    CHECK(changed != test->inherited);
    for (unsigned i = 0; i < 16; ++i) CHECK(sched_yield() == 0 && digest(keys) == changed);
    pin(0);
    CHECK(digest(keys) == changed && signed_stack(4) == 5);
    return NULL;
}

static void check_ptrace(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, NULL, NULL) == 0 && raise(SIGSTOP) == 0);
        if (keys & ADDRESS_KEYS) CHECK(control(PR_PAC_GET_ENABLED_KEYS, 0, 0) == PR_PAC_APIBKEY);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
    uint64_t masks[2] = {0};
    struct iovec iov = {masks, sizeof(masks)};
    if (keys & ADDRESS_KEYS) {
        CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_PAC_MASK, &iov) == 0 && iov.iov_len == 16);
        CHECK(masks[0] == masks[1] && (masks[0] & UINT64_C(0x007fff8000000000)) == UINT64_C(0x007fff8000000000));
        uint64_t sample = 0x4000, signed_pointer = pointer_code(0, sample, 7, 0);
        CHECK(((signed_pointer ^ sample) & ~masks[1]) == 0);
        CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_PAC_MASK, &iov) == -1 && errno == EOPNOTSUPP);
        uint64_t enabled = UINT64_MAX;
        iov = (struct iovec){&enabled, sizeof(enabled)};
        CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_PAC_ENABLED_KEYS, &iov) == 0 && enabled == ADDRESS_KEYS);
        enabled = PR_PAC_APIBKEY;
        CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_PAC_ENABLED_KEYS, &iov) == 0);
    } else {
        CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_PAC_MASK, &iov) == -1 && errno == EINVAL);
    }
    CHECK(ptrace(PTRACE_CONT, child, NULL, NULL) == 0);
    expect_exit(child);
}

int main(int argc, char **argv)
{
    unsigned long caps = getauxval(AT_HWCAP);
    keys = ((caps & HWCAP_PACA) ? ADDRESS_KEYS : 0) | ((caps & HWCAP_PACG) ? GENERIC_KEY : 0);
    if (argc == 2) {
        CHECK(keys && digest(keys) != strtoull(argv[1], NULL, 16));
        if (keys & ADDRESS_KEYS) CHECK(control(PR_PAC_GET_ENABLED_KEYS, 0, 0) == ADDRESS_KEYS);
        return 0;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    record("capabilities", keys);
    CHECK(signed_stack(3) == 4);
    if (keys) {
        check_signing();
        invalid(PR_PAC_RESET_KEYS, 0x100, 0);
        invalid(PR_PAC_RESET_KEYS, 0, 1);
        unsigned reset = keys & ADDRESS_KEYS ? PR_PAC_APIAKEY : GENERIC_KEY;
        uint64_t target = digest(reset), others = digest(keys & ~reset);
        CHECK(control(PR_PAC_RESET_KEYS, reset, 0) == 0);
        CHECK(digest(reset) != target && digest(keys & ~reset) == others);
        if (keys & ADDRESS_KEYS) {
            CHECK(control(PR_PAC_GET_ENABLED_KEYS, 0, 0) == ADDRESS_KEYS);
            invalid(PR_PAC_SET_ENABLED_KEYS, GENERIC_KEY, 0);
            invalid(PR_PAC_SET_ENABLED_KEYS, PR_PAC_APIAKEY, PR_PAC_APIBKEY);
            CHECK(control(PR_PAC_SET_ENABLED_KEYS, reset, 0) == 0);
            CHECK(control(PR_PAC_GET_ENABLED_KEYS, 0, 0) == (ADDRESS_KEYS & ~reset));
            CHECK(pointer_code(0, 0x4000, 9, 0) == 0x4000);
            CHECK(control(PR_PAC_SET_ENABLED_KEYS, reset, reset) == 0);
        }
        target = digest(keys);
        CHECK(control(PR_PAC_RESET_KEYS, 0, 0) == 0 && digest(keys) != target);
        record("controls", 1);

        signal_digest = digest(keys);
        CHECK(signal(SIGUSR1, on_signal) != SIG_ERR && raise(SIGUSR1) == 0 && signal_checked);
        CHECK(digest(keys) == signal_digest);
        cpu_set_t allowed;
        CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
        pin(0);
        struct thread_test test = {signal_digest, CPU_ISSET(1, &allowed) ? 1 : 0};
        pthread_t thread;
        CHECK(pthread_create(&thread, NULL, thread_test, &test) == 0);
        CHECK(pthread_join(thread, NULL) == 0 && digest(keys) == signal_digest);

        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            CHECK(digest(keys) == signal_digest);
            if (keys & ADDRESS_KEYS) CHECK(control(PR_PAC_SET_ENABLED_KEYS, PR_PAC_APIBKEY, 0) == 0);
            char old[17];
            CHECK(snprintf(old, sizeof(old), "%" PRIx64, digest(keys)) > 0);
            execl("/init", "/init", old, NULL);
            _exit(1);
        }
        expect_exit(child);
        CHECK(digest(keys) == signal_digest);
        record("lifetime", 1);
    } else {
        invalid(PR_PAC_RESET_KEYS, 0, 0);
        invalid(PR_PAC_GET_ENABLED_KEYS, 0, 0);
        invalid(PR_PAC_SET_ENABLED_KEYS, PR_PAC_APIAKEY, PR_PAC_APIAKEY);
        record("controls", 0);
        record("lifetime", 0);
    }
    check_ptrace();
    record("ptrace", !!(keys & ADDRESS_KEYS));
    record("fault", (keys & ADDRESS_KEYS) ? check_auth_fault() : 0);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
