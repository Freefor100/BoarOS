#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 PMU line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

struct count {
    uint64_t value, enabled, running, id;
};

static unsigned records;

static void record(const char *name, unsigned value)
{
    printf("ABI pmu.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static int open_count(unsigned type, uint64_t config, int pid, int cpu, int user, int kernel)
{
    struct perf_event_attr attr = {
        .size = sizeof(attr), .type = type, .config = config, .disabled = 1,
        .exclude_user = !user, .exclude_kernel = !kernel, .exclude_hv = 1,
        .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING | PERF_FORMAT_ID,
    };
    return syscall(SYS_perf_event_open, &attr, pid, cpu, -1, PERF_FLAG_FD_CLOEXEC);
}

static struct count read_count(int fd)
{
    struct count result;
    CHECK(read(fd, &result, sizeof(result)) == sizeof(result));
    CHECK(result.running == result.enabled && result.id);
    return result;
}

static void work(unsigned iterations)
{
    __asm__ volatile("1: subs %w0, %w0, #1\n\tb.ne 1b" : "+r"(iterations) :: "cc");
}

static void control(int fd, unsigned long request)
{
    CHECK(ioctl(fd, request, 0UL) == 0);
}

static void control_tests(int cycles)
{
    struct count initial = read_count(cycles);
    CHECK(!initial.value && !initial.enabled);
    uint64_t id = 0;
    CHECK(ioctl(cycles, PERF_EVENT_IOC_ID, &id) == 0 && id == initial.id);
    int second = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, 0, -1, 1, 0);
    CHECK(second >= 0);
    control(cycles, PERF_EVENT_IOC_ENABLE);
    work(32768);
    CHECK(read_count(cycles).value > 0 && read_count(second).value == 0);
    control(second, PERF_EVENT_IOC_ENABLE);
    control(cycles, PERF_EVENT_IOC_DISABLE);
    struct count stopped = read_count(cycles);
    work(65536);
    CHECK(stopped.value > 0 && stopped.enabled > 0 && read_count(cycles).value == stopped.value);
    control(second, PERF_EVENT_IOC_DISABLE);
    CHECK(read_count(second).value > 0 && close(second) == 0);
    control(cycles, PERF_EVENT_IOC_RESET);
    struct count reset = read_count(cycles);
    CHECK(reset.value == 0 && reset.enabled == stopped.enabled);
    CHECK(close(cycles) == 0);

    int kernel = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, 0, -1, 0, 1);
    CHECK(kernel >= 0);
    control(kernel, PERF_EVENT_IOC_ENABLE);
    for (unsigned i = 0; i < 128; ++i) CHECK(syscall(SYS_getpid) == 1);
    control(kernel, PERF_EVENT_IOC_DISABLE);
    CHECK(read_count(kernel).value > 0 && close(kernel) == 0);

    int both = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, 0, -1, 1, 1);
    CHECK(both >= 0);
    control(both, PERF_EVENT_IOC_ENABLE);
    work(32768);
    CHECK(read_count(both).value > 0 && close(both) == 0);
}

static unsigned instructions(void)
{
    int fd = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS, 0, -1, 1, 0);
    if (fd < 0) {
        CHECK(errno == ENOENT || errno == ENODEV || errno == EOPNOTSUPP);
        return 0;
    }
    control(fd, PERF_EVENT_IOC_ENABLE);
    work(1024);
    control(fd, PERF_EVENT_IOC_DISABLE);
    uint64_t short_count = read_count(fd).value;
    control(fd, PERF_EVENT_IOC_RESET);
    control(fd, PERF_EVENT_IOC_ENABLE);
    work(32768);
    control(fd, PERF_EVENT_IOC_DISABLE);
    uint64_t long_count = read_count(fd).value;
    CHECK(short_count >= 2048 && short_count < 6000 && long_count >= 65536 && long_count < 70000);
    printf("AArch64 PMU retired instructions short=%llu long=%llu\n",
           (unsigned long long)short_count, (unsigned long long)long_count);
    CHECK(close(fd) == 0);

    int raw = open_count(PERF_TYPE_RAW, 0x08, 0, -1, 0, 1); /* INST_RETIRED in EL1. */
    CHECK(raw >= 0);
    control(raw, PERF_EVENT_IOC_ENABLE);
    for (unsigned i = 0; i < 32; ++i) CHECK(syscall(SYS_getpid) == 1);
    control(raw, PERF_EVENT_IOC_DISABLE);
    CHECK(read_count(raw).value > 0 && close(raw) == 0);
    return 1;
}

static void pin(unsigned cpu)
{
    cpu_set_t choice;
    CPU_ZERO(&choice);
    CPU_SET(cpu, &choice);
    CHECK(sched_setaffinity(0, sizeof(choice), &choice) == 0);
    CHECK(sched_getcpu() == (int)cpu);
}

static void wait_for(atomic_uint *phase, unsigned expected, int yield)
{
    while (atomic_load_explicit(phase, memory_order_acquire) != expected)
        if (yield) CHECK(sched_yield() == 0);
}

static void task_and_cpu_tests(void)
{
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
    unsigned target_cpu = CPU_ISSET(1, &allowed) ? 1U : 0U;
    pin(0);
    atomic_uint *phase = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(phase != MAP_FAILED);
    atomic_init(phase, 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pin(target_cpu);
        atomic_store_explicit(phase, 1, memory_order_release);
        wait_for(phase, 2, !target_cpu);
        work(32768);
        atomic_store_explicit(phase, 3, memory_order_release);
        wait_for(phase, 4, !target_cpu);
        CHECK(raise(SIGSTOP) == 0);
        pin(0);
        work(32768);
        _exit(0);
    }
    wait_for(phase, 1, 1);
    int per_task = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, child, -1, 1, 0);
    int per_cpu = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, -1, target_cpu, 1, 0);
    CHECK(per_task >= 0 && per_cpu >= 0);
    control(per_task, PERF_EVENT_IOC_ENABLE);
    control(per_cpu, PERF_EVENT_IOC_ENABLE);
    atomic_store_explicit(phase, 2, memory_order_release);
    wait_for(phase, 3, 1);
    struct count during = read_count(per_task);
    CHECK(during.value > 0 && read_count(per_cpu).value > 0);
    control(per_cpu, PERF_EVENT_IOC_DISABLE);
    uint64_t stopped = read_count(per_cpu).value;
    atomic_store_explicit(phase, 4, memory_order_release);
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    uint64_t inactive = read_count(per_task).value;
    work(65536);
    CHECK(read_count(per_task).value == inactive && kill(child, SIGCONT) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    struct count after = read_count(per_task);
    CHECK(after.value > inactive && after.enabled >= during.enabled);
    control(per_task, PERF_EVENT_IOC_ENABLE);
    work(32768);
    CHECK(read_count(per_task).value == after.value && read_count(per_cpu).value == stopped);
    CHECK(close(per_task) == 0 && close(per_cpu) == 0 && munmap(phase, 4096) == 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int cycles = open_count(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES, 0, -1, 1, 0);
    puts("ABI BEGIN 1");
    record("cycles", cycles >= 0);
    if (cycles >= 0) {
        control_tests(cycles);
        record("controls", 1);
        record("instructions", instructions());
        task_and_cpu_tests();
        record("targets", 1);
    } else {
        CHECK(errno == ENOENT || errno == ENODEV || errno == EOPNOTSUPP);
        record("controls", 0);
        record("instructions", instructions());
        record("targets", 0);
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
