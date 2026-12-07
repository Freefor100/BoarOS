#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/hw_breakpoint.h>
#include <linux/perf_event.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "perf breakpoint line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

extern unsigned long breakpoint_work(unsigned long);
extern char breakpoint_after_work[], breakpoint_exit[];
extern void breakpoint_store(volatile uint64_t *, uint64_t);
extern uint64_t breakpoint_load(const volatile uint64_t *);
__asm__(".text\n.p2align 2\n.globl breakpoint_work\n.type breakpoint_work, %function\n"
        "breakpoint_work:\n add x0, x0, #1\n"
        ".globl breakpoint_after_work\nbreakpoint_after_work:\n ret\n"
        ".globl breakpoint_exit\nbreakpoint_exit:\n mov x0, #0\n mov x8, #94\n svc #0\n brk #1\n"
        ".globl breakpoint_store\n.type breakpoint_store, %function\n"
        "breakpoint_store:\n str x1, [x0]\n ret\n"
        ".globl breakpoint_load\n.type breakpoint_load, %function\n"
        "breakpoint_load:\n ldr x0, [x0]\n ret\n");

static unsigned records;

static void record(const char *name)
{
    printf("ABI perf-breakpoint.%s 0 0 0 0 0 -\n", name);
    records++;
}

static int open_breakpoint(int tid, unsigned type, uintptr_t address, unsigned length, unsigned period)
{
    struct perf_event_attr attr = {
        .type = PERF_TYPE_BREAKPOINT, .size = sizeof(attr), .bp_addr = address,
        .bp_type = type, .bp_len = length, .disabled = 1, .exclude_kernel = type != HW_BREAKPOINT_X, .exclude_hv = 1,
    };
    if (period) {
        attr.sample_period = period;
        attr.sample_type = PERF_SAMPLE_IP | PERF_SAMPLE_TID | PERF_SAMPLE_ADDR | PERF_SAMPLE_CPU;
        if (type == HW_BREAKPOINT_X) attr.sample_type |= PERF_SAMPLE_PERIOD;
        attr.wakeup_events = 1;
    }
    return syscall(SYS_perf_event_open, &attr, tid, -1, -1, PERF_FLAG_FD_CLOEXEC);
}

static void control(int fd, unsigned command)
{
    CHECK(ioctl(fd, command, 0) == 0);
}

static uint64_t count(int fd)
{
    uint64_t value;
    CHECK(read(fd, &value, sizeof(value)) == sizeof(value));
    return value;
}

static void work(unsigned iterations)
{
    unsigned long value = 0;
    for (unsigned i = 0; i < iterations; ++i) value = breakpoint_work(value);
    CHECK(value == iterations);
}

static void discover(void)
{
    CHECK(mkdir("/sys", 0755) == 0 || errno == EEXIST);
    CHECK(mount("sysfs", "/sys", "sysfs", 0, NULL) == 0);
    int fd = open("/sys/bus/event_source/devices/breakpoint/type", O_RDONLY);
    char type[2];
    CHECK(fd >= 0 && read(fd, type, sizeof(type)) == sizeof(type) && type[0] == '5' && type[1] == '\n');
    CHECK(close(fd) == 0 && umount("/sys") == 0);
    record("sysfs-event-type");
}

static void count_execution(void)
{
    CHECK(open_breakpoint(0, HW_BREAKPOINT_RW | HW_BREAKPOINT_X, (uintptr_t)breakpoint_work, 4, 0) == -1 &&
          errno == EINVAL);
    int fd = open_breakpoint(0, HW_BREAKPOINT_X, (uintptr_t)breakpoint_work, 8, 0);
    CHECK(fd >= 0);
    work(3);
    CHECK(count(fd) == 0);
    control(fd, PERF_EVENT_IOC_ENABLE);
    work(7);
    CHECK(count(fd) == 7);
    control(fd, PERF_EVENT_IOC_DISABLE);
    work(3);
    CHECK(count(fd) == 7);
    control(fd, PERF_EVENT_IOC_RESET);
    CHECK(count(fd) == 0);
    control(fd, PERF_EVENT_IOC_ENABLE);
    work(5);
    CHECK(count(fd) == 5);
    CHECK(close(fd) == 0);
    work(3);
    record("count-execution-and-controls");
}

enum { PAGE = 4096, MAPPING = PAGE * 2 };
struct sample {
    struct perf_event_header header;
    uint64_t ip;
    uint32_t pid, tid;
    uint64_t address;
    uint32_t cpu, pad;
    uint64_t period;
};

static struct perf_event_mmap_page *map_samples(int fd)
{
    struct perf_event_mmap_page *ring = mmap(NULL, MAPPING, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(ring != MAP_FAILED && ring->data_offset == PAGE && ring->data_size == PAGE);
    return ring;
}

static void samples(struct perf_event_mmap_page *ring, unsigned wanted, int tid, int cpu,
                    uintptr_t ip, uintptr_t address, uint64_t period)
{
    uint64_t head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE), offset = ring->data_tail;
    size_t size = sizeof(struct sample) - (period ? 0 : sizeof(uint64_t));
    if (head - offset != wanted * size)
        fprintf(stderr, "ring head=%lu tail=%lu expected records=%u\n", head, offset, wanted);
    CHECK(head - offset == wanted * size && head < PAGE);
    const char *data = (const char *)ring + ring->data_offset;
    for (; offset < head; offset += size) {
        const struct sample *s = (const void *)(data + offset);
        if (s->ip != ip || s->address != address || s->cpu != (unsigned)cpu || s->pid != (unsigned)getpid() || s->tid != (unsigned)tid)
            fprintf(stderr, "sample ip=%#lx/%#lx address=%#lx/%#lx cpu=%u/%d pid=%u/%d tid=%u/%d\n",
                    s->ip, ip, s->address, address, s->cpu, cpu, s->pid, getpid(), s->tid, tid);
        CHECK(s->header.type == PERF_RECORD_SAMPLE && s->header.size == size &&
              (s->header.misc & PERF_RECORD_MISC_CPUMODE_MASK) == PERF_RECORD_MISC_USER);
        CHECK(s->ip == ip && s->pid == (unsigned)getpid() && s->tid == (unsigned)tid &&
              s->address == address && s->cpu == (unsigned)cpu && !s->pad && (!period || s->period == period));
    }
    __atomic_store_n(&ring->data_tail, head, __ATOMIC_RELEASE);
}

static void watch_memory(void)
{
    static volatile uint64_t word;
    uintptr_t address = (uintptr_t)&word;
    int writer = open_breakpoint(0, HW_BREAKPOINT_W, address, sizeof(word), 2);
    int reader = open_breakpoint(0, HW_BREAKPOINT_R, address, sizeof(word), 0);
    CHECK(writer >= 0 && reader >= 0);
    struct perf_event_mmap_page *ring = map_samples(writer);
    cpu_set_t previous, affinity;
    CHECK(sched_getaffinity(0, sizeof(previous), &previous) == 0);
    CPU_ZERO(&affinity);
    CPU_SET(0, &affinity);
    CHECK(sched_setaffinity(0, sizeof(affinity), &affinity) == 0);
    control(writer, PERF_EVENT_IOC_ENABLE);
    control(reader, PERF_EVENT_IOC_ENABLE);
    for (unsigned i = 1; i <= 6; ++i) {
        breakpoint_store(&word, i);
        CHECK(breakpoint_load(&word) == i);
    }
    CHECK(breakpoint_load(&word) == 6);
    control(writer, PERF_EVENT_IOC_DISABLE);
    control(reader, PERF_EVENT_IOC_DISABLE);
    CHECK(count(writer) == 6 && count(reader) == 7);
    samples(ring, 3, (int)syscall(SYS_gettid), 0, (uintptr_t)breakpoint_store, address, 0);
    CHECK(munmap(ring, MAPPING) == 0 && close(writer) == 0 && close(reader) == 0);
    CHECK(sched_setaffinity(0, sizeof(previous), &previous) == 0);
    record("watch-read-write-and-sample-address");
}

struct worker_pipes { int report, start; };

static void *worker(void *arg)
{
    const struct worker_pipes *pipes = arg;
    int tid = (int)syscall(SYS_gettid);
    CHECK(write(pipes->report, &tid, sizeof(tid)) == sizeof(tid));
    char round;
    while (read(pipes->start, &round, 1) == 1) {
        work(4);
        int cpu = sched_getcpu();
        CHECK(write(pipes->report, &cpu, sizeof(cpu)) == sizeof(cpu));
    }
    return NULL;
}

static void thread_event(void)
{
    int report[2], start[2];
    CHECK(pipe(report) == 0 && pipe(start) == 0);
    pthread_t thread;
    struct worker_pipes pipes = {report[1], start[0]};
    CHECK(pthread_create(&thread, NULL, worker, &pipes) == 0);
    int tid;
    CHECK(read(report[0], &tid, sizeof(tid)) == sizeof(tid));
    uintptr_t address = (uintptr_t)breakpoint_work;
    int fd = open_breakpoint(tid, HW_BREAKPOINT_X, address, 4, 2);
    CHECK(fd >= 0);
    struct perf_event_mmap_page *ring = map_samples(fd);
    control(fd, PERF_EVENT_IOC_ENABLE);
    cpu_set_t online;
    CHECK(sched_getaffinity(0, sizeof(online), &online) == 0);
    unsigned cpus = CPU_ISSET(1, &online) ? 2 : 1;
    for (unsigned cpu = 0; cpu < cpus; ++cpu) {
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(cpu, &affinity);
        CHECK(sched_setaffinity(tid, sizeof(affinity), &affinity) == 0);
        work(3); /* A different thread executes exactly the same address. */
        CHECK(write(start[1], "x", 1) == 1);
        int actual;
        CHECK(read(report[0], &actual, sizeof(actual)) == sizeof(actual) && actual == (int)cpu);
        samples(ring, 4, tid, actual, address, address, 1);
    }
    CHECK(close(start[1]) == 0 && pthread_join(thread, NULL) == 0);
    CHECK(count(fd) == 4 * cpus);
    CHECK(munmap(ring, MAPPING) == 0 && close(fd) == 0);
    CHECK(close(start[0]) == 0 && close(report[0]) == 0 && close(report[1]) == 0);
    record("thread-isolation-migration-and-exit");
}

static void share_capacity(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
    const unsigned note = 0x402;
    struct {
        uint32_t info, pad;
        struct { uint64_t address; uint32_t control, pad; } slots[2];
    } regs = {0};
    struct iovec iov = {&regs, sizeof(regs)};
    CHECK(ptrace(PTRACE_GETREGSET, child, note, &iov) == 0);
    unsigned capacity = regs.info & 255U;
    CHECK(capacity >= 2 && capacity <= 16);
    iov.iov_len = 24;
    CHECK(ptrace(PTRACE_SETREGSET, child, note, &iov) == 0);
    int fds[15];
    for (unsigned i = 0; i < capacity - 1; ++i) {
        fds[i] = open_breakpoint(child, HW_BREAKPOINT_X, (uintptr_t)breakpoint_work, 4, 0);
        CHECK(fds[i] >= 0);
    }
    CHECK(open_breakpoint(child, HW_BREAKPOINT_X, (uintptr_t)breakpoint_work, 4, 0) == -1 && errno == ENOSPC);
    iov.iov_len = sizeof(regs);
    CHECK(ptrace(PTRACE_SETREGSET, child, note, &iov) == -1 && errno == ENOSPC);
    CHECK(close(fds[0]) == 0 && ptrace(PTRACE_SETREGSET, child, note, &iov) == 0);
    for (unsigned i = 1; i < capacity - 1; ++i) CHECK(close(fds[i]) == 0);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    record("share-slots-with-ptrace-and-release");
}

static void rearm_ptrace(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
        _exit(99);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
    struct { uint64_t header, address; uint32_t control, pad; } bp = {
        .address = (uintptr_t)breakpoint_after_work, .control = (15U << 5) | 1,
    };
    struct iovec iov = {&bp, sizeof(bp)};
    CHECK(ptrace(PTRACE_SETREGSET, child, 0x402, &iov) == 0);
    uintptr_t address = (uintptr_t)breakpoint_work;
    int fd = open_breakpoint(child, HW_BREAKPOINT_X, address, 4, 0);
    CHECK(fd >= 0);
    control(fd, PERF_EVENT_IOC_ENABLE);

    struct { uint64_t x[31], sp, pc, pstate; } regs;
    iov = (struct iovec){&regs, sizeof(regs)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_PRSTATUS, &iov) == 0);
    regs.pc = address;
    regs.x[0] = 0;
    regs.x[30] = (uintptr_t)breakpoint_exit;
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_PRSTATUS, &iov) == 0);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP);
    siginfo_t hit;
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &hit) == 0 && hit.si_code == TRAP_HWBKPT &&
          hit.si_addr == breakpoint_after_work);
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_PRSTATUS, &iov) == 0 && regs.x[0] == 1 && count(fd) == 1);
    bp.control = 0;
    iov = (struct iovec){&bp, sizeof(bp)};
    CHECK(ptrace(PTRACE_SETREGSET, child, 0x402, &iov) == 0);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(count(fd) == 1 && close(fd) == 0);
    record("rearm-ptrace-after-transparent-step");
}

int main(void)
{
    puts("ABI BEGIN 1");
    discover();
    count_execution();
    watch_memory();
    thread_event();
    share_capacity();
    rearm_ptrace();
    printf("ABI END %u\n", records);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 42;
}
