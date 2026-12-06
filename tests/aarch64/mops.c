#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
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
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 MOPS line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

enum { PAGE = 4096, DATA = 4 * PAGE, LENGTH = 2 * PAGE + 73 };
static unsigned records;
static unsigned char source[DATA], target[DATA], expected[DATA];

extern void mops_forward(void *, const void *, size_t);
extern void mops_move(void *, const void *, size_t);
extern void mops_fill(void *, size_t, unsigned);
extern void mops_tagged_fill(void *, size_t, unsigned);
extern void mops_probe(uintptr_t, uintptr_t, uint64_t);
extern const char mops_move_middle[], mops_move_end[], mops_zero_end[];

__asm__(
    ".text\n.arch_extension mops\n"
    ".global mops_forward\nmops_forward:\n"
    "cpyfp [x0]!, [x1]!, x2!\n"
    "cpyfm [x0]!, [x1]!, x2!\n"
    "cpyfe [x0]!, [x1]!, x2!\nret\n"
    ".global mops_move\nmops_move:\n"
    "cpyp [x0]!, [x1]!, x2!\n"
    ".global mops_move_middle\nmops_move_middle:\n"
    "cpym [x0]!, [x1]!, x2!\n"
    ".global mops_move_end\nmops_move_end:\n"
    "cpye [x0]!, [x1]!, x2!\nret\n"
    ".global mops_fill\nmops_fill:\n"
    "setp [x0]!, x1!, x2\nsetm [x0]!, x1!, x2\nsete [x0]!, x1!, x2\nret\n"
    "setp [x0]!, x1!, xzr\nsetm [x0]!, x1!, xzr\n"
    ".global mops_zero_end\nmops_zero_end:\n"
    "sete [x0]!, x1!, xzr\nret\n"
    ".arch_extension memtag\n"
    ".global mops_tagged_fill\nmops_tagged_fill:\n"
    "setgp [x0]!, x1!, x2\nsetgm [x0]!, x1!, x2\nsetge [x0]!, x1!, x2\nret\n"
    ".global mops_probe\nmops_probe:\nbrk #0\nret\n");

static void report(const char *name, unsigned value)
{
    printf("ABI mops.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static cpu_set_t cpu_mask(unsigned cpu)
{
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    return mask;
}

static int check_capability(const cpu_set_t *affinity)
{
    int enabled = (getauxval(AT_HWCAP2) & HWCAP2_MOPS) != 0;
    CHECK(getauxval(AT_HWCAP) & HWCAP_CPUID);
    for (unsigned cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, affinity)) continue;
        cpu_set_t mask = cpu_mask(cpu);
        CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0 && sched_getcpu() == (int)cpu);
        uint64_t isar2;
        __asm__ volatile("mrs %0, S3_0_C0_C6_2" : "=r"(isar2));
        CHECK(((isar2 >> 16) & 15U) == (unsigned)enabled);
    }
    CHECK(sched_setaffinity(0, sizeof(*affinity), affinity) == 0);

    FILE *info = fopen("/proc/cpuinfo", "r");
    CHECK(info);
    char *line = NULL;
    size_t capacity = 0;
    int seen = 0;
    while (getline(&line, &capacity, info) >= 0) {
        if (strncmp(line, "Features", 8)) continue;
        char *fields = strchr(line, ':'), *save = NULL;
        CHECK(fields);
        int found = 0;
        for (char *token = strtok_r(fields + 1, " \t\n", &save); token; token = strtok_r(NULL, " \t\n", &save))
            if (!strcmp(token, "mops")) ++found;
        CHECK(found == enabled);
        ++seen;
    }
    free(line);
    CHECK(seen == CPU_COUNT(affinity) && !ferror(info) && fclose(info) == 0);
    report("capability", enabled);
    return enabled;
}

static void init_data(void)
{
    for (unsigned i = 0; i < DATA; ++i) {
        source[i] = (unsigned char)(17 * i + i / 191);
        target[i] = expected[i] = 0xa5;
    }
}

static void test_data(void)
{
    init_data();
    mops_forward(target + 13, source + 27, LENGTH);
    for (unsigned i = 0; i < LENGTH; ++i) expected[i + 13] = source[i + 27];
    CHECK(!memcmp(target, expected, DATA));
    mops_fill(target + 41, LENGTH, 0xf3);
    for (unsigned i = 0; i < LENGTH; ++i) expected[i + 41] = 0xf3;
    CHECK(!memcmp(target, expected, DATA));
    mops_forward(NULL, NULL, 0);
    mops_fill(NULL, 0, 8);
    report("copy-fill", 1);
}

enum restart_case { COPY_FORWARD_B, COPY_BACKWARD_B, COPY_FORWARD_A, SET_ZERO_B, SET_ZERO_A };
static volatile sig_atomic_t restart_case, signals;

static void restart_context(int sig, siginfo_t *info, void *state)
{
    ucontext_t *uc = state;
    CHECK(sig == SIGTRAP && (uintptr_t)info->si_addr == uc->uc_mcontext.pc);
    /* Model the incoming register state of an interrupted MOPS sequence.
     * QEMU implements option A and traps here on option B or an oversized epilogue. */
    const uint64_t n = UINT64_C(1) << 31, c = UINT64_C(1) << 29;
    uc->uc_mcontext.pstate &= ~(n | c);
    if (restart_case == COPY_FORWARD_B || restart_case == COPY_BACKWARD_B) {
        uint64_t size = uc->uc_mcontext.regs[2];
        uc->uc_mcontext.pstate |= c;
        if (restart_case == COPY_BACKWARD_B) {
            uc->uc_mcontext.pstate |= n;
            uc->uc_mcontext.regs[0] += size;
            uc->uc_mcontext.regs[1] += size;
        }
        uc->uc_mcontext.pc = (uintptr_t)mops_move_middle;
    } else if (restart_case == COPY_FORWARD_A) {
        uint64_t size = uc->uc_mcontext.regs[2];
        uc->uc_mcontext.regs[0] += size;
        uc->uc_mcontext.regs[1] += size;
        uc->uc_mcontext.regs[2] = -size;
        uc->uc_mcontext.pc = (uintptr_t)mops_move_end;
    } else {
        if (restart_case == SET_ZERO_B) uc->uc_mcontext.pstate |= c;
        else {
            uint64_t size = uc->uc_mcontext.regs[1];
            uc->uc_mcontext.regs[0] += size;
            uc->uc_mcontext.regs[1] = -size;
        }
        uc->uc_mcontext.pc = (uintptr_t)mops_zero_end;
    }
    ++signals;
}

static void test_restarts(void)
{
    struct sigaction action = {.sa_sigaction = restart_context, .sa_flags = SA_SIGINFO};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGTRAP, &action, NULL) == 0);
    for (restart_case = COPY_FORWARD_B; restart_case <= SET_ZERO_A; ++restart_case) {
        init_data();
        if (restart_case == COPY_BACKWARD_B) {
            for (unsigned i = 0; i < DATA; ++i) target[i] = expected[i] = source[i];
            for (unsigned i = 0; i < LENGTH; ++i) expected[i + 107] = source[i + 13];
            mops_probe((uintptr_t)target + 107, (uintptr_t)target + 13, LENGTH);
        } else if (restart_case == SET_ZERO_B || restart_case == SET_ZERO_A) {
            for (unsigned i = 0; i < LENGTH; ++i) expected[i + 13] = 0;
            mops_probe((uintptr_t)target + 13, LENGTH, 0);
        } else {
            for (unsigned i = 0; i < LENGTH; ++i) expected[i + 13] = source[i + 27];
            mops_probe((uintptr_t)target + 13, (uintptr_t)source + 27, LENGTH);
        }
        CHECK(!memcmp(target, expected, DATA));
    }
    CHECK(signals == 5);
    report("restart", signals);
}

struct fault_probe { unsigned char *dest; atomic_int tid; int completed_cpu; };

static void *copy_worker(void *arg)
{
    struct fault_probe *probe = arg;
    cpu_set_t mask = cpu_mask(0);
    CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0 && sched_getcpu() == 0);
    atomic_store_explicit(&probe->tid, syscall(SYS_gettid), memory_order_release);
    mops_forward(probe->dest + 13, source + 27, LENGTH);
    probe->completed_cpu = sched_getcpu();
    return NULL;
}

static void test_fault_resume(const cpu_set_t *affinity)
{
    int fd = syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
    struct uffdio_api api = {.api = UFFD_API};
    CHECK(fd >= 0 && ioctl(fd, UFFDIO_API, &api) == 0);
    unsigned char *dest = mmap(NULL, DATA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(dest != MAP_FAILED);
    struct uffdio_register request = {.range = {(uintptr_t)dest + PAGE, PAGE}, .mode = UFFDIO_REGISTER_MODE_MISSING};
    CHECK(ioctl(fd, UFFDIO_REGISTER, &request) == 0);
    struct fault_probe probe = {.dest = dest, .completed_cpu = -1};
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, copy_worker, &probe) == 0);
    struct uffd_msg event;
    CHECK(read(fd, &event, sizeof(event)) == sizeof(event) && event.event == UFFD_EVENT_PAGEFAULT);
    CHECK((event.arg.pagefault.address & ~(uint64_t)(PAGE - 1)) == request.range.start &&
          (event.arg.pagefault.flags & UFFD_PAGEFAULT_FLAG_WRITE));
    CHECK(!memcmp(dest + 13, source + 27, PAGE - 13));
    unsigned next = CPU_ISSET(1, affinity) ? 1 : 0;
    int tid = atomic_load_explicit(&probe.tid, memory_order_acquire);
    cpu_set_t mask = cpu_mask(next);
    CHECK(tid > 0 && sched_setaffinity(tid, sizeof(mask), &mask) == 0);
    static _Alignas(PAGE) unsigned char zero[PAGE];
    struct uffdio_copy copy = {.dst = request.range.start, .src = (uintptr_t)zero, .len = PAGE};
    CHECK(ioctl(fd, UFFDIO_COPY, &copy) == 0 && copy.copy == PAGE);
    CHECK(pthread_join(worker, NULL) == 0 && probe.completed_cpu == (int)next);
    CHECK(!memcmp(dest + 13, source + 27, LENGTH) && dest[12] == 0 && dest[13 + LENGTH] == 0);
    CHECK(close(fd) == 0 && munmap(dest, DATA) == 0);
    report("fault-resume", next + 1);
}

static unsigned read_tag(const void *address)
{
    uintptr_t tagged;
    __asm__ volatile(".arch_extension memtag\n\tldg %0, [%1]" : "=r"(tagged) : "r"(address));
    return (tagged >> 56) & 15U;
}

static void test_tags(void)
{
    if (!(getauxval(AT_HWCAP2) & HWCAP2_MTE)) {
        report("tagged-fill", 0);
        return;
    }
    CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE | PR_MTE_TCF_SYNC, 0UL, 0UL, 0UL) == 0);
    unsigned char *map = mmap(NULL, 2 * PAGE, PROT_READ | PROT_WRITE | PROT_MTE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED);
    volatile unsigned char *dst = (void *)((uintptr_t)(map + PAGE - 32) | UINT64_C(5) << 56);
    mops_tagged_fill((void *)dst, 96, 0x8d);
    for (unsigned i = 0; i < 96; ++i) CHECK(dst[i] == 0x8d);
    for (unsigned i = 0; i < 96; i += 16) CHECK(read_tag(map + PAGE - 32 + i) == 5);
    CHECK(read_tag(map + PAGE - 48) == 0 && read_tag(map + PAGE + 64) == 0);
    CHECK(munmap(map, 2 * PAGE) == 0);
    report("tagged-fill", 1);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    cpu_set_t affinity;
    CHECK(sched_getaffinity(0, sizeof(affinity), &affinity) == 0);
    if (check_capability(&affinity)) {
        test_data();
        test_restarts();
        test_fault_resume(&affinity);
        test_tags();
    } else {
        report("copy-fill", 0);
        report("restart", 0);
        report("fault-resume", 0);
        report("tagged-fill", 0);
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
