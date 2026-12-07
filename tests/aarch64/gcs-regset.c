#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/reboot.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "GCS regset line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum {
    GET_STATUS = 74, SET_STATUS = 75, LOCK_STATUS = 76,
    ENABLE = 1, WRITE = 2, PUSH = 4, MAP_SHADOW_STACK = 453,
    GCS_NOTE = 0x410, PAGE_SIZE = 4096,
};
struct gcs_regset { uint64_t mode, locked, pointer; };
static const uint64_t test_stack = UINT64_C(0x20000000);
static unsigned records;
long aarch64_test_gcs_run(uint64_t, void (*)(void *), void *);

static void record(const char *name)
{
    printf("ABI gcs-regset.%s 0 0 0 0 0 -\n", name);
    records++;
}

static void check_state(struct gcs_regset actual, struct gcs_regset expected)
{
    if (!memcmp(&actual, &expected, sizeof(actual))) return;
    fprintf(stderr, "GCS (mode, lock, pointer) expected [%#lx %#lx %#lx], read [%#lx %#lx %#lx]\n",
            expected.mode, expected.locked, expected.pointer, actual.mode, actual.locked, actual.pointer);
    exit(1);
}

/* These operations keep the user control stack at the caller's depth. */
static inline __attribute__((always_inline)) long raw_call(long nr, long a0, uint64_t a1, long a2)
{
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register long x2 __asm__("x2") = a2;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory", "cc");
    return x0;
}

static inline __attribute__((always_inline)) uint64_t pointer(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, S3_3_C2_C5_1" : "=r"(value));
    return value;
}

static void wait_stopped(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
}

static void wait_exited(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void tracee(int supported)
{
    pid_t pid = getpid();
    const uint64_t top = test_stack + PAGE_SIZE - sizeof(uint64_t);
    if (supported) {
        CHECK(syscall(MAP_SHADOW_STACK, test_stack, PAGE_SIZE, 0) == (long)test_stack);
        CHECK(prctl(LOCK_STATUS, (unsigned long)ENABLE | (1UL << 40), 0UL, 0UL, 0UL) == 0);
    }
    CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
    CHECK(raw_call(SYS_kill, pid, SIGSTOP, 0) == 0);
    if (!supported) _exit(0);

    unsigned long mode;
    CHECK(prctl(GET_STATUS, (unsigned long)&mode, 0UL, 0UL, 0UL) == 0 &&
          mode == (ENABLE | WRITE) && pointer() == top);
    uint64_t value = 0x8753;
    __asm__ volatile(".arch_extension gcs\n\tgcsstr %1, [%0]\n\t.inst 0xd503227f"
                     :: "r"(test_stack), "r"(value) : "memory");
    CHECK(*(const volatile uint64_t *)test_stack == value);
    CHECK(raw_call(SYS_kill, pid, SIGSTOP, 0) == 0);
    CHECK(prctl(GET_STATUS, (unsigned long)&mode, 0UL, 0UL, 0UL) == 0 && !mode && pointer() == top);
    CHECK(prctl(SET_STATUS, (unsigned long)ENABLE, 0UL, 0UL, 0UL) == -1 && errno == EBUSY);
    CHECK(munmap((void *)test_stack, PAGE_SIZE) == 0);
    _exit(0);
}

static struct gcs_regset read_regset(pid_t child)
{
    struct { struct gcs_regset value; uint64_t tail; } buffer = {.tail = 0x9999};
    struct iovec iov = {&buffer, sizeof(buffer)};
    CHECK(ptrace(PTRACE_GETREGSET, child, GCS_NOTE, &iov) == 0 &&
          iov.iov_len == sizeof(buffer.value) && buffer.tail == 0x9999);
    return buffer.value;
}

static void check_ptrace(int supported)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) tracee(supported);
    wait_stopped(child);
    struct gcs_regset state = {0};
    struct iovec iov = {&state, sizeof(state)};
    if (!supported) {
        CHECK(ptrace(PTRACE_GETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EINVAL);
        CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EINVAL);
        CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
        wait_exited(child);
        return;
    }

    state = read_regset(child);
    CHECK(!state.mode && state.locked == ENABLE && !state.pointer);
    iov.iov_len = 7;
    CHECK(ptrace(PTRACE_GETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EINVAL);
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EINVAL);
    iov = (struct iovec){NULL, 0};
    CHECK(ptrace(PTRACE_GETREGSET, child, GCS_NOTE, &iov) == 0 && !iov.iov_len);
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == 0 && !iov.iov_len);
    iov = (struct iovec){&state, 2 * sizeof(uint64_t)};
    state.pointer = 0x8888;
    CHECK(ptrace(PTRACE_GETREGSET, child, GCS_NOTE, &iov) == 0 && iov.iov_len == 16 &&
          !state.mode && state.locked == ENABLE && state.pointer == 0x8888);
    record("record-size-and-partial-read");

    const uint64_t top = test_stack + PAGE_SIZE - sizeof(uint64_t);
    const uint64_t locked = ENABLE | (UINT64_C(1) << 31);
    struct gcs_regset enabled = {ENABLE | WRITE, locked | (UINT64_C(1) << 40), top | 3};
    iov = (struct iovec){&enabled, sizeof(enabled)};
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == 0 && iov.iov_len == sizeof(enabled));
    enabled.locked = locked;
    state = read_regset(child);
    check_state(state, enabled);
    struct gcs_regset invalid = {1U << 7, 0, 0};
    iov = (struct iovec){&invalid, sizeof(invalid)};
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EINVAL);
    char *two_pages = mmap(NULL, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(two_pages != MAP_FAILED && mprotect(two_pages + PAGE_SIZE, PAGE_SIZE, PROT_NONE) == 0);
    uint64_t *prefix = (void *)(two_pages + PAGE_SIZE - sizeof(*prefix));
    *prefix = 0;
    iov = (struct iovec){prefix, sizeof(state)};
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == -1 && errno == EFAULT);
    CHECK(munmap(two_pages, 2 * PAGE_SIZE) == 0);
    state = read_regset(child);
    check_state(state, enabled);
    record("validate-mode-and-copy-all-before-commit");

    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_stopped(child);
    state = read_regset(child);
    CHECK(state.mode == enabled.mode && state.locked == locked && state.pointer == top);
    uint64_t disabled = 0;
    iov = (struct iovec){&disabled, sizeof(disabled)};
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == 0 && iov.iov_len == sizeof(disabled));
    state = read_regset(child);
    CHECK(!state.mode && state.locked == locked && state.pointer == top);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_exited(child);
    record("resume-applies-pointer-and-debugger-overrides-lock");
}

static void check_enable_without_mapping(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        pid_t pid = getpid();
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
        (void)raw_call(SYS_kill, pid, SIGSTOP, 0);
        /* No call or return after a debugger enables GCS with a zero pointer. */
        (void)raw_call(SYS_exit, pointer() != 0, 0, 0);
        __builtin_unreachable();
    }
    wait_stopped(child);
    uint64_t enabled = ENABLE;
    struct iovec iov = {&enabled, sizeof(enabled)};
    CHECK(ptrace(PTRACE_SETREGSET, child, GCS_NOTE, &iov) == 0);
    struct gcs_regset state = read_regset(child);
    CHECK(state.mode == ENABLE && !state.pointer && !state.locked);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_exited(child);
    record("debugger-enable-leaves-null-stack-unallocated");
}

struct expected_note { long tid; struct gcs_regset gcs; };
struct core_pipes { int report, trigger, park; };

static void *core_worker(void *arg)
{
    struct core_pipes *pipes = arg;
    CHECK(prctl(LOCK_STATUS, (unsigned long)PUSH, 0UL, 0UL, 0UL) == 0);
    struct expected_note note = { .tid = syscall(SYS_gettid), .gcs = {ENABLE | WRITE, ENABLE | PUSH, 0} };
    note.gcs.pointer = pointer();
    CHECK(raw_call(SYS_write, pipes->report, (uintptr_t)&note, sizeof(note)) == sizeof(note));
    char ignored;
    (void)raw_call(SYS_read, pipes->park, (uintptr_t)&ignored, 1);
    _exit(93);
}

static __attribute__((noinline, noreturn)) void report_owner_and_crash(int fd)
{
    struct expected_note note = { .tid = syscall(SYS_gettid), .gcs = {ENABLE | WRITE, ENABLE, 0} };
    note.gcs.pointer = pointer();
    CHECK(raw_call(SYS_write, fd, (uintptr_t)&note, sizeof(note)) == sizeof(note));
    __asm__ volatile("brk #0" ::: "memory");
    _exit(94);
}

static void start_core(void *arg)
{
    struct core_pipes *pipes = arg;
    pthread_attr_t attributes;
    pthread_t worker;
    CHECK(prctl(LOCK_STATUS, (unsigned long)ENABLE, 0UL, 0UL, 0UL) == 0);
    CHECK(pthread_attr_init(&attributes) == 0 && pthread_attr_setstacksize(&attributes, 256 * 1024) == 0);
    CHECK(pthread_create(&worker, &attributes, core_worker, pipes) == 0);
    char trigger;
    CHECK(read(pipes->trigger, &trigger, 1) == 1);
    report_owner_and_crash(pipes->report);
}

static void check_core_file(const struct expected_note expected[2], int supported)
{
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr file;
    CHECK(fd >= 0 && pread(fd, &file, sizeof(file), 0) == sizeof(file) &&
          file.e_type == ET_CORE && file.e_phentsize == sizeof(Elf64_Phdr));
    unsigned notes = 0, found = 0;
    for (unsigned segment = 0; segment < file.e_phnum; segment++) {
        Elf64_Phdr header;
        CHECK(pread(fd, &header, sizeof(header), file.e_phoff + segment * sizeof(header)) == sizeof(header));
        if (header.p_type != PT_NOTE) continue;
        uint64_t end = header.p_offset + header.p_filesz;
        int32_t tid = 0;
        for (uint64_t next = header.p_offset; next + sizeof(Elf64_Nhdr) <= end;) {
            Elf64_Nhdr note;
            CHECK(pread(fd, &note, sizeof(note), next) == sizeof(note));
            uint64_t name = next + sizeof(note), desc = name + ((note.n_namesz + 3U) & ~3U);
            next = desc + ((note.n_descsz + 3U) & ~3U);
            CHECK(next <= end);
            if (note.n_type == NT_PRSTATUS) {
                CHECK(note.n_descsz >= 36 && pread(fd, &tid, sizeof(tid), desc + 32) == sizeof(tid));
            } else if (note.n_type == GCS_NOTE) {
                struct gcs_regset state;
                char ident[6];
                CHECK(supported && note.n_descsz == sizeof(state) && note.n_namesz == sizeof(ident) &&
                      pread(fd, ident, sizeof(ident), name) == sizeof(ident) && !memcmp(ident, "LINUX", sizeof(ident)));
                CHECK(pread(fd, &state, sizeof(state), desc) == sizeof(state));
                for (unsigned i = 0; i < 2; i++) {
                    if (expected[i].tid != tid) continue;
                    CHECK(!(found & (1U << i)));
                    check_state(state, expected[i].gcs);
                    found |= 1U << i;
                }
                notes++;
            }
        }
    }
    CHECK(notes == (supported ? 2U : 0U) && found == (supported ? 3U : 0U));
    CHECK(close(fd) == 0 && unlink("/core") == 0);
}

static void check_core(int supported)
{
    int report[2], trigger[2], park[2];
    CHECK(pipe(report) == 0 && pipe(trigger) == 0 && pipe(park) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct rlimit core = {16U << 20, 16U << 20}, stack = {128U << 10, 128U << 10};
        CHECK(setrlimit(RLIMIT_CORE, &core) == 0 && setrlimit(RLIMIT_STACK, &stack) == 0);
        if (supported) {
            struct core_pipes pipes = {report[1], trigger[0], park[0]};
            (void)aarch64_test_gcs_run(ENABLE | WRITE, start_core, &pipes);
        } else __asm__ volatile("brk #0" ::: "memory");
        _exit(95);
    }
    CHECK(close(report[1]) == 0 && close(trigger[0]) == 0 && close(park[0]) == 0);
    struct expected_note expected[2] = {0};
    if (supported) {
        CHECK(read(report[0], &expected[0], sizeof(expected[0])) == sizeof(expected[0]));
        CHECK(write(trigger[1], "x", 1) == 1);
        CHECK(read(report[0], &expected[1], sizeof(expected[1])) == sizeof(expected[1]));
        CHECK(expected[0].tid != expected[1].tid && expected[0].gcs.pointer &&
              expected[1].gcs.pointer && expected[0].gcs.pointer != expected[1].gcs.pointer);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    CHECK(close(park[1]) == 0 && close(report[0]) == 0 && close(trigger[1]) == 0);
    check_core_file(expected, supported);
    record(supported ? "core-records-match-each-live-thread" : "unavailable-regset-and-no-core-note");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    int supported = (getauxval(AT_HWCAP) & (1UL << 32)) != 0;
    check_ptrace(supported);
    if (supported) check_enable_without_mapping();
    check_core(supported);
    printf("ABI END %u\n", records);
    sync();
    CHECK(syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF, 0) == 0);
    return 0;
}
