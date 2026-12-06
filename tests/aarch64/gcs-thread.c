#define _GNU_SOURCE
#include <errno.h>
#include <linux/reboot.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "GCS thread line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum {
    GET_STATUS = 74, SET_STATUS = 75, LOCK_STATUS = 76,
    ENABLE = 1, WRITE = 2, PUSH = 4, MAP_SHADOW_STACK = 453, PAGE_SIZE = 4096,
    GCS_RECORD_MAGIC = 0x47435300,
};
static const unsigned long hwcap_gcs = 1UL << 32;
static unsigned records;
static volatile sig_atomic_t signals;
static volatile sig_atomic_t corrupt_signal_cap;
extern char **environ;
long aarch64_test_gcs_run(uint64_t, void (*)(void *), void *);

static void record(const char *name)
{
    printf("ABI gcs-thread.%s 0 0 0 0 0 -\n", name);
    records++;
}

static inline uint64_t pointer(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, S3_3_C2_C5_1" : "=r"(value));
    return value;
}

static unsigned long mode(void)
{
    unsigned long value = ~0UL;
    CHECK(prctl(GET_STATUS, (unsigned long)&value, 0UL, 0UL, 0UL) == 0);
    return value;
}

static inline void sync_gcs(void)
{
    __asm__ volatile(".inst 0xd503227f" ::: "memory");
}

static void guarded_store(volatile uint64_t *target, uint64_t value)
{
    __asm__ volatile(".arch_extension gcs\n\tgcsstr %1, [%0]" :: "r"(target), "r"(value) : "memory");
    sync_gcs();
}

static inline uint64_t switch_stack(uint64_t target_cap)
{
    uint64_t old_cap;
    __asm__ volatile(".arch_extension gcs\n\tgcsss1 %1\n\tgcsss2 %0"
                     : "=r"(old_cap) : "r"(target_cap) : "memory");
    return old_cap;
}

static void wait_child(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_push(void *unused)
{
    (void)unused;
    uint64_t result, value = 0xc540;
    __asm__ volatile(".arch_extension gcs\n\tgcspushm %1\n\tgcspopm %0"
                     : "=r"(result) : "r"(value) : "memory");
    CHECK(result == value);
}

static void check_fork(void)
{
    volatile uint64_t *mapping = (void *)syscall(MAP_SHADOW_STACK, 0UL, PAGE_SIZE, 0U);
    CHECK(mapping != MAP_FAILED);
    const uint64_t old = 0x5172, child_value = 0xc512, parent_value = 0xc713;
    guarded_store(mapping, old);
    CHECK(*mapping == old);
    uint64_t before = pointer();
    pid_t child = fork();
    CHECK(child >= 0);
    CHECK(pointer() == before && mode() == (ENABLE | WRITE));
    if (!child) {
        CHECK(*mapping == old);
        guarded_store(mapping, child_value);
        CHECK(*mapping == child_value);
        _exit(0);
    }
    wait_child(child);
    CHECK(*mapping == old);
    guarded_store(mapping, parent_value);
    CHECK(*mapping == parent_value && munmap((void *)mapping, PAGE_SIZE) == 0);
    record("hardware-access-cow-after-fork");
}

static void pin_to(int cpu)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0 && sched_getcpu() == cpu);
}

struct worker_result { uint64_t gcs_pointer; int cpu; };

static void *worker(void *context)
{
    struct worker_result *result = context;
    CHECK(mode() == (ENABLE | WRITE));
    result->gcs_pointer = pointer();
    pin_to(result->cpu);
    CHECK(pointer() == result->gcs_pointer && sched_yield() == 0);
    CHECK(pointer() == result->gcs_pointer);
    CHECK(prctl(SET_STATUS, ENABLE | WRITE | PUSH, 0UL, 0UL, 0UL) == -1 && errno == EBUSY);
    return NULL;
}

static void check_thread(void)
{
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
    int other = CPU_ISSET(1, &allowed) ? 1 : 0;
    uint64_t before = pointer();
    pin_to(other);
    CHECK(pointer() == before);
    pin_to(0);
    CHECK(pointer() == before);
    void *temporary = (void *)syscall(MAP_SHADOW_STACK, 0UL, PAGE_SIZE, 1U);
    CHECK(temporary != MAP_FAILED);
    const uint64_t end = (uintptr_t)temporary + PAGE_SIZE;
    const uint64_t old_cap = switch_stack(end - sizeof(uint64_t));
    CHECK(pointer() == end && old_cap == before - sizeof(uint64_t));
    pin_to(other);
    CHECK(pointer() == end);
    CHECK(switch_stack(old_cap) == end - sizeof(uint64_t) && pointer() == before);
    pin_to(0);
    CHECK(munmap(temporary, PAGE_SIZE) == 0);
    CHECK(sched_setaffinity(0, sizeof(allowed), &allowed) == 0);

    pthread_t thread;
    struct worker_result result = {.cpu = other};
    CHECK(pthread_create(&thread, NULL, worker, &result) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(result.gcs_pointer && result.gcs_pointer != before && pointer() == before);
    unsigned char resident = 0;
    CHECK(mincore((void *)(result.gcs_pointer & ~(uint64_t)(PAGE_SIZE - 1)), PAGE_SIZE, &resident) == -1 &&
          errno == ENOMEM);
    record("thread-stack-isolation-migration-and-release");
}

struct gcs_record { uint32_t magic, size; uint64_t pointer, mode, reserved; };

static void signal_handler(int signo, siginfo_t *info, void *context)
{
    ucontext_t *uc = context;
    CHECK(info->si_signo == signo);
    const unsigned char *bytes = uc->uc_mcontext.__reserved;
    const struct gcs_record *gcs = NULL;
    for (size_t offset = 0; offset + 16 <= sizeof(uc->uc_mcontext.__reserved);) {
        const struct gcs_record *record = (const void *)(bytes + offset);
        if (!record->magic && !record->size) break;
        CHECK(record->size && !(record->size & 15) &&
            record->size <= sizeof(uc->uc_mcontext.__reserved) - offset);
        if (record->magic == GCS_RECORD_MAGIC) {
            CHECK(record->size == sizeof(*gcs));
            gcs = record;
            break;
        }
        offset += record->size;
    }
    CHECK(gcs && gcs->mode == (ENABLE | WRITE) && !gcs->reserved);
    CHECK(pointer() == gcs->pointer - sizeof(uint64_t));
    sync_gcs();
    CHECK(*(const volatile uint64_t *)gcs->pointer == (gcs->pointer & ~(uint64_t)(PAGE_SIZE - 1)));
    if (corrupt_signal_cap) {
        guarded_store((volatile uint64_t *)gcs->pointer, 0x1234);
        return;
    }
    signals++;
    if (signo == SIGUSR1) CHECK(raise(SIGUSR2) == 0);
}

static void check_signals(void)
{
    struct sigaction action = {.sa_sigaction = signal_handler, .sa_flags = SA_SIGINFO};
    CHECK(sigaction(SIGUSR1, &action, NULL) == 0 && sigaction(SIGUSR2, &action, NULL) == 0);
    uint64_t before = pointer();
    CHECK(raise(SIGUSR1) == 0 && signals == 2 && pointer() == before);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        corrupt_signal_cap = 1;
        (void)raise(SIGUSR1);
        _exit(42);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
    record("nested-signals-and-cap-validation");
}

static void check_exec(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char *const args[] = {"init", "--after-exec", NULL};
        execve("/init", args, environ);
        _exit(41);
    }
    wait_child(child);
    record("exec-clears-pointer-mode-and-locks");
}

static void active(void *unused)
{
    (void)unused;
    CHECK(mode() == (ENABLE | WRITE) && pointer());
    CHECK(prctl(LOCK_STATUS, (unsigned long)PUSH, 0UL, 0UL, 0UL) == 0);
    CHECK(prctl(SET_STATUS, ENABLE | WRITE | PUSH, 0UL, 0UL, 0UL) == -1 && errno == EBUSY);
    check_fork();
    check_thread();
    check_signals();
    check_exec();
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--after-exec")) {
        CHECK(pointer() == 0 && mode() == 0);
        CHECK(prctl(SET_STATUS, (unsigned long)PUSH, 0UL, 0UL, 0UL) == 0);
        CHECK(mode() == PUSH);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    uint64_t pfr1;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    int supported = (getauxval(AT_HWCAP) & hwcap_gcs) != 0;
    CHECK(supported == (((pfr1 >> 44) & 15U) != 0));
    if (!supported) {
        unsigned long value;
        CHECK(prctl(GET_STATUS, (unsigned long)&value, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        CHECK(prctl(SET_STATUS, (unsigned long)ENABLE, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        CHECK(prctl(LOCK_STATUS, (unsigned long)ENABLE, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        record("unavailable");
    } else {
        CHECK(pointer() == 0 && mode() == 0);
        CHECK(prctl(GET_STATUS, 0UL, 0UL, 0UL, 0UL) == -1 && errno == EFAULT);
        CHECK(prctl(SET_STATUS, 8UL, 0UL, 0UL, 0UL) == -1 && errno == EINVAL);
        CHECK(prctl(LOCK_STATUS, 1UL << 40, 0UL, 0UL, 0UL) == 0);
        CHECK(prctl(SET_STATUS, 0UL, 1UL, 0UL, 0UL) == -1 && errno == EINVAL);
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) _exit(aarch64_test_gcs_run(ENABLE | PUSH, check_push, NULL) == 0 ? 0 : 1);
        wait_child(child);
        record("prctl-arguments-and-explicit-push");
        CHECK(aarch64_test_gcs_run(ENABLE | WRITE, active, NULL) == 0);
        CHECK(mode() == 0 && pointer());
        CHECK(aarch64_test_gcs_run(ENABLE, active, NULL) == -EINVAL);
        record("disabled-stack-retained-and-cannot-reenable");
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF, 0) == 0);
    return 0;
}
