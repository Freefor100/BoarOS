#define _GNU_SOURCE
#include <errno.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

enum { SAMPLE_PERIOD = 65536, SAMPLE_RING_SIZE = 65536, SAMPLE_MAPPING_SIZE = SAMPLE_RING_SIZE + 4096 };
extern char pmu_work_begin[], pmu_work_end[];

static __attribute__((noinline, noclone)) void sample_work(unsigned iterations)
{
    __asm__ volatile("pmu_work_begin:\n\tsubs %w0, %w0, #1\n\tb.ne pmu_work_begin\n\tpmu_work_end:"
        : "+r"(iterations) :: "cc");
}

static struct perf_event_attr sample_attributes(unsigned config)
{
    return (struct perf_event_attr){
        .size = sizeof(struct perf_event_attr), .type = PERF_TYPE_HARDWARE, .config = config, .disabled = 1,
        .exclude_kernel = 1, .exclude_hv = 1, .sample_period = SAMPLE_PERIOD, .wakeup_events = 1,
        .sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_CPU | PERF_SAMPLE_PERIOD,
        .read_format = PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING |
            PERF_FORMAT_ID | PERF_FORMAT_LOST,
    };
}

static int open_sample(unsigned config, int pid, int cpu)
{
    struct perf_event_attr attr = sample_attributes(config);
    return syscall(SYS_perf_event_open, &attr, pid, cpu, -1, 0UL);
}

static void read_ring(const char *data, uint64_t offset, void *value, size_t size)
{
    offset &= SAMPLE_RING_SIZE - 1;
    size_t first = SAMPLE_RING_SIZE - offset;
    if (first > size) first = size;
    memcpy(value, data + offset, first);
    memcpy((char *)value + first, data, size - first);
}

static unsigned read_samples(struct perf_event_mmap_page *ring, unsigned cpu, int migrated)
{
    CHECK(ring->data_offset == 4096 && ring->data_size == SAMPLE_RING_SIZE);
    const char *data = (const char *)ring + ring->data_offset;
    uint64_t head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE);
    uint64_t offset = ring->data_tail;
    CHECK(head >= offset && head - offset <= SAMPLE_RING_SIZE);
    unsigned found = 0;
    unsigned kernel = 0, user = 0;
    while (offset < head) {
        struct perf_event_header header;
        read_ring(data, offset, &header, sizeof(header));
        CHECK(header.size >= sizeof(header) && header.size <= head - offset);
        if (header.type == PERF_RECORD_SAMPLE) {
            struct sample_fields { uint64_t ip; uint32_t pid, tid, cpu, reserved; uint64_t period; } sample;
            CHECK(header.size == sizeof(header) + sizeof(sample));
            read_ring(data, offset + sizeof(header), &sample, sizeof(sample));
            CHECK(sample.pid == 1 && sample.tid == 1 && (sample.cpu == cpu || (migrated && !sample.cpu)) &&
                  sample.period == SAMPLE_PERIOD);
            unsigned mode = header.misc & PERF_RECORD_MISC_CPUMODE_MASK;
            if (mode == PERF_RECORD_MISC_USER) {
                ++user;
                if (sample.cpu == cpu && sample.ip >= (uintptr_t)pmu_work_begin &&
                    sample.ip < (uintptr_t)pmu_work_end) ++found;
            } else {
                CHECK(mode == PERF_RECORD_MISC_KERNEL);
                ++kernel;
            }
        }
        offset += header.size;
    }
    __atomic_store_n(&ring->data_tail, offset, __ATOMIC_RELEASE);
    printf("AArch64 PMU CPU %u samples user=%u kernel=%u in-loop=%u\n", cpu, user, kernel, found);
    return found;
}

static struct perf_event_mmap_page *map_samples(int fd)
{
    void *mapping = mmap(NULL, SAMPLE_MAPPING_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(mapping != MAP_FAILED);
    return mapping;
}

extern void pmu_chain_probe(unsigned iterations, uintptr_t override_fp, void *alternate_sp);
extern char pmu_chain_begin[], pmu_chain_end[], pmu_chain_parent_return[], pmu_chain_outer_return[];

/* PACIASP/AUTIASP are hints on processors without pointer authentication. */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl pmu_chain_probe\n"
    ".type pmu_chain_probe, %function\n"
    "pmu_chain_probe:\n"
    "mov x3, sp\n"
    "mov sp, x2\n"
    "stp x3, x30, [sp, #-16]!\n"
    "bl .Lpmu_chain_outer\n"
    "ldp x3, x30, [sp], #16\n"
    "mov sp, x3\n"
    "ret\n"
    ".Lpmu_chain_outer:\n"
    "hint #25\n"
    "stp x29, x30, [sp, #-16]!\n"
    "mov x29, sp\n"
    "bl .Lpmu_chain_parent\n"
    "pmu_chain_outer_return:\n"
    "ldp x29, x30, [sp], #16\n"
    "hint #29\n"
    "ret\n"
    ".Lpmu_chain_parent:\n"
    "hint #25\n"
    "stp x29, x30, [sp, #-16]!\n"
    "mov x29, sp\n"
    "bl .Lpmu_chain_leaf\n"
    "pmu_chain_parent_return:\n"
    "ldp x29, x30, [sp], #16\n"
    "hint #29\n"
    "ret\n"
    ".Lpmu_chain_leaf:\n"
    "hint #25\n"
    "stp x29, x30, [sp, #-16]!\n"
    "mov x29, sp\n"
    "cbz x1, pmu_chain_begin\n"
    "mov x29, x1\n"
    "pmu_chain_begin:\n"
    "subs w0, w0, #1\n"
    "b.ne pmu_chain_begin\n"
    "pmu_chain_end:\n"
    "ldp x29, x30, [sp], #16\n"
    "hint #29\n"
    "ret\n"
    ".size pmu_chain_probe, .-pmu_chain_probe\n");

static unsigned check_callchains(struct perf_event_mmap_page *ring, unsigned expected_nr)
{
    const char *data = (const char *)ring + ring->data_offset;
    uint64_t head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE), offset = ring->data_tail;
    CHECK(ring->data_offset == 4096 && ring->data_size == SAMPLE_RING_SIZE &&
          head >= offset && head - offset <= SAMPLE_RING_SIZE);
    unsigned matched = 0;
    while (offset < head) {
        struct perf_event_header header;
        read_ring(data, offset, &header, sizeof(header));
        CHECK(header.size >= sizeof(header) && header.size <= head - offset);
        if (header.type == PERF_RECORD_SAMPLE) {
            struct { uint64_t ip, nr; } sample;
            CHECK(header.size >= sizeof(header) + sizeof(sample));
            read_ring(data, offset + sizeof(header), &sample, sizeof(sample));
            size_t bytes = header.size - sizeof(header) - sizeof(sample);
            CHECK(bytes % sizeof(uint64_t) == 0 && sample.nr == bytes / sizeof(uint64_t));
            if ((header.misc & PERF_RECORD_MISC_CPUMODE_MASK) == PERF_RECORD_MISC_USER &&
                sample.ip >= (uintptr_t)pmu_chain_begin && sample.ip < (uintptr_t)pmu_chain_end) {
                CHECK(sample.nr == expected_nr);
                uint64_t chain[4];
                CHECK(bytes <= sizeof(chain));
                read_ring(data, offset + sizeof(header) + sizeof(sample), chain, bytes);
                if (expected_nr) CHECK(chain[0] == PERF_CONTEXT_USER && chain[1] == sample.ip);
                if (expected_nr >= 3) CHECK(chain[2] == (uintptr_t)pmu_chain_parent_return);
                if (expected_nr == 4) CHECK(chain[3] == (uintptr_t)pmu_chain_outer_return);
                ++matched;
            }
        }
        offset += header.size;
    }
    __atomic_store_n(&ring->data_tail, offset, __ATOMIC_RELEASE);
    return matched;
}

static void callchain_tests(void)
{
    struct perf_event_attr attr = sample_attributes(PERF_COUNT_HW_CPU_CYCLES);
    attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_CALLCHAIN;
    attr.exclude_callchain_kernel = 1;
    attr.sample_max_stack = 128;
    CHECK(syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0UL) == -1 && errno == EOVERFLOW);
    attr.sample_max_stack = 3;
    unsigned char *pages = mmap(NULL, 4 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED);
    void *stack_top = pages + 2 * 4096;
    CHECK(mprotect(stack_top, 4096, PROT_NONE) == 0);
    uintptr_t *cycle = (void *)(pages + 3 * 4096);
    cycle[0] = (uintptr_t)cycle;
    cycle[1] = (uintptr_t)pmu_chain_parent_return;
    const struct { uintptr_t fp; unsigned depth; } cases[] = {
        {0, 4}, {(uintptr_t)stack_top, 2}, {(uintptr_t)cycle, 3}, {0, 0},
    };
    for (unsigned variant = 0; variant < sizeof(cases) / sizeof(cases[0]); ++variant) {
        attr.exclude_callchain_user = !cases[variant].depth;
        int fd = syscall(SYS_perf_event_open, &attr, 0, -1, -1, 0UL);
        CHECK(fd >= 0);
        struct perf_event_mmap_page *ring = map_samples(fd);
        control(fd, PERF_EVENT_IOC_ENABLE);
        pmu_chain_probe(20000000U, cases[variant].fp, stack_top);
        control(fd, PERF_EVENT_IOC_DISABLE);
        CHECK(check_callchains(ring, cases[variant].depth) > 1);
        CHECK(munmap(ring, SAMPLE_MAPPING_SIZE) == 0 && close(fd) == 0);
    }
    CHECK(munmap(pages, 4 * 4096) == 0);
}

static uint64_t read_sample_count(int fd)
{
    struct { struct count count; uint64_t lost; } result;
    CHECK(read(fd, &result, sizeof(result)) == sizeof(result));
    CHECK(result.count.running == result.count.enabled && result.count.id);
    printf("AArch64 PMU sampled event value=%llu lost=%llu\n",
           (unsigned long long)result.count.value, (unsigned long long)result.lost);
    return result.count.value;
}

static void sample_tests(unsigned config, int per_cpu)
{
    cpu_set_t allowed;
    CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
    pin(0);
    int fd = open_sample(config, 0, -1);
    CHECK(fd >= 0);
    struct perf_event_mmap_page *task = map_samples(fd), *cpu = NULL;
    int cpu_fd = -1;
    if (per_cpu) {
        cpu_fd = open_sample(config, -1, 0);
        CHECK(cpu_fd >= 0);
        cpu = map_samples(cpu_fd);
        control(cpu_fd, PERF_EVENT_IOC_ENABLE);
    }
    control(fd, PERF_EVENT_IOC_ENABLE);
    const unsigned iterations = 20000000U;
    sample_work(iterations);
    struct pollfd ready = {fd, POLLIN, 0};
    CHECK(poll(&ready, 1, 0) == 1 && (ready.revents & POLLIN));
    CHECK(read_samples(task, 0, 0) > 1);
    if (cpu) {
        control(cpu_fd, PERF_EVENT_IOC_DISABLE);
        CHECK(read_samples(cpu, 0, 0) > 1);
        CHECK(read_sample_count(cpu_fd) >= SAMPLE_PERIOD);
    }
    if (CPU_ISSET(1, &allowed)) {
        /* Keep the event enabled over the handoff. A few late records from
         * CPU0 can share the batch with samples from the migrated thread. */
        pin(1);
        sample_work(iterations);
        CHECK(read_samples(task, 1, 1) > 1);
    }
    control(fd, PERF_EVENT_IOC_DISABLE);
    uint64_t head = __atomic_load_n(&task->data_head, __ATOMIC_ACQUIRE);
    uint64_t stopped = read_sample_count(fd);
    sample_work(200000);
    CHECK(stopped >= SAMPLE_PERIOD && read_sample_count(fd) == stopped);
    CHECK(__atomic_load_n(&task->data_head, __ATOMIC_ACQUIRE) == head);
    control(fd, PERF_EVENT_IOC_RESET);
    CHECK(read_sample_count(fd) == 0);
    if (config == PERF_COUNT_HW_CPU_CYCLES) {
        int current_cpu = sched_getcpu();
        CHECK(current_cpu >= 0);
        (void)read_samples(task, (unsigned)current_cpu, 1);
        int count = open_count(PERF_TYPE_HARDWARE, config, 0, -1, 1, 0);
        CHECK(count >= 0);
        control(fd, PERF_EVENT_IOC_ENABLE);
        control(count, PERF_EVENT_IOC_ENABLE);
        sample_work(iterations);
        CHECK(read_samples(task, (unsigned)current_cpu, 0) > 1);
        control(count, PERF_EVENT_IOC_DISABLE);
        CHECK(read_count(count).value >= SAMPLE_PERIOD && close(count) == 0);
        sample_work(iterations);
        CHECK(read_samples(task, (unsigned)current_cpu, 0) > 1);
        control(fd, PERF_EVENT_IOC_DISABLE);
    }
    if (cpu) CHECK(munmap(cpu, SAMPLE_MAPPING_SIZE) == 0 && close(cpu_fd) == 0);
    CHECK(munmap(task, SAMPLE_MAPPING_SIZE) == 0 && close(fd) == 0);
    CHECK(sched_setaffinity(0, sizeof(allowed), &allowed) == 0);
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
    CHECK(sched_setaffinity(0, sizeof(allowed), &allowed) == 0);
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
        unsigned retired = instructions();
        record("instructions", retired);
        task_and_cpu_tests();
        record("targets", 1);
        sample_tests(PERF_COUNT_HW_CPU_CYCLES, 1);
        record("cycles-overflow", 1);
        if (retired) sample_tests(PERF_COUNT_HW_INSTRUCTIONS, 0);
        record("instructions-overflow", retired);
        callchain_tests();
        record("user-callchain", 1);
    } else {
        CHECK(errno == ENOENT || errno == ENODEV || errno == EOPNOTSUPP);
        record("controls", 0);
        record("instructions", instructions());
        record("targets", 0);
        record("cycles-overflow", 0);
        record("instructions-overflow", 0);
        record("user-callchain", 0);
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
