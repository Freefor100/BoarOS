#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PROT_BTI
#define PROT_BTI 0x10
#endif

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "AArch64 BTI line %d: %s, errno=%d\n", __LINE__, #test, errno); \
    exit(1); \
} } while (0)

extern const unsigned char guarded_executable[], guarded_executable_end[];
extern const unsigned char guarded_main[], guarded_main_end[];
extern const unsigned char unguarded_interp[], unguarded_interp_end[];
extern const unsigned char unguarded_main[], unguarded_main_end[];
extern const unsigned char guarded_interp[], guarded_interp_end[];

enum { PAGE = 4096, CODE_PAGES = 17 };
static unsigned records;
static void *fault_pc;

static void record(const char *name, unsigned value)
{
    printf("ABI bti.%s 0 0 %u 0 0 -\n", name, value);
    ++records;
}

static void target_exception(int signal_number, siginfo_t *info, void *context)
{
    (void)context;
    _exit(signal_number == SIGILL && info->si_code == ILL_ILLOPC && info->si_addr == fault_pc ? 0 : 1);
}

static void expect_target_exception(void *target)
{
    struct sigaction action = {.sa_sigaction = target_exception, .sa_flags = SA_SIGINFO};
    fault_pc = target;
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGILL, &action, NULL) == 0);
}

static void expect_exit(pid_t child, int expected)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == expected);
}

static void pin(int cpu)
{
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(cpu, &affinity);
    unsigned current;
    CHECK(sched_setaffinity(0, sizeof(affinity), &affinity) == 0);
    CHECK(syscall(SYS_getcpu, &current, NULL, NULL) == 0 && current == (unsigned)cpu);
}

struct remote_probe { atomic_uint stage; int cpu; int (*target)(void); };

static int remote_branch(void *argument)
{
    struct remote_probe *probe = argument;
    pin(probe->cpu);
    expect_target_exception((void *)probe->target);
    CHECK(probe->target() == 42);
    atomic_store_explicit(&probe->stage, 1, memory_order_release);
    while (atomic_load_explicit(&probe->stage, memory_order_acquire) == 1)
        if (!probe->cpu) CHECK(sched_yield() == 0);
    probe->target();
    return 2;
}

static void mapping_tests(int bti)
{
    if (!bti) {
        void *plain = mmap(NULL, PAGE, PROT_READ | PROT_BTI, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(plain != MAP_FAILED && munmap(plain, PAGE) == 0);
    }
    uint32_t *code = mmap(NULL, CODE_PAGES * PAGE, PROT_READ | PROT_WRITE | PROT_EXEC | (bti ? PROT_BTI : 0),
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(code != MAP_FAILED);
    int (*good)(void) = (void *)code;
    code[0] = 0xd503245fU; /* BTI c */
    code[1] = 0x52800540U; /* mov w0, #42 */
    code[2] = 0xd65f03c0U; /* ret */
    int (*bad)(void) = (void *)(code + 1);
    __builtin___clear_cache((char *)code, (char *)(code + 3));
    CHECK(good() == 42);

    if (bti) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            expect_target_exception((void *)bad);
            bad();
            _exit(2);
        }
        expect_exit(child, 0);
        CHECK(mprotect(code, CODE_PAGES * PAGE, PROT_READ | PROT_EXEC) == 0 && bad() == 42);
        CHECK(mprotect(code, CODE_PAGES * PAGE, PROT_BTI) == 0);
        CHECK(mprotect(code, CODE_PAGES * PAGE, PROT_READ | PROT_EXEC) == 0 && bad() == 42);

        cpu_set_t allowed;
        CHECK(sched_getaffinity(0, sizeof(allowed), &allowed) == 0 && CPU_ISSET(0, &allowed));
        pin(0);
        struct remote_probe probe = {.cpu = CPU_ISSET(1, &allowed) ? 1 : 0, .target = bad};
        const size_t stack_size = 64 * 1024;
        unsigned char *stack = mmap(NULL, stack_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(stack != MAP_FAILED);
        child = clone(remote_branch, stack + stack_size, CLONE_VM | SIGCHLD, &probe);
        CHECK(child >= 0);
        int status;
        while (!atomic_load_explicit(&probe.stage, memory_order_acquire)) {
            CHECK(waitpid(child, &status, WNOHANG) == 0);
            CHECK(sched_yield() == 0);
        }
        CHECK(mprotect(code, CODE_PAGES * PAGE, PROT_READ | PROT_EXEC | PROT_BTI) == 0);
        atomic_store_explicit(&probe.stage, 2, memory_order_release);
        expect_exit(child, 0);
        CHECK(munmap(stack, stack_size) == 0);

        struct sigaction handler = {.sa_handler = (void (*)(int))(uintptr_t)good};
        CHECK(sigemptyset(&handler.sa_mask) == 0 && sigaction(SIGUSR1, &handler, NULL) == 0);
        CHECK(raise(SIGUSR1) == 0);
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            expect_target_exception((void *)bad);
            handler.sa_handler = (void (*)(int))(uintptr_t)bad;
            CHECK(sigaction(SIGUSR1, &handler, NULL) == 0);
            CHECK(raise(SIGUSR1) == 0);
            _exit(2);
        }
        expect_exit(child, 0);
    } else {
        CHECK(mprotect(code, CODE_PAGES * PAGE, PROT_READ | PROT_EXEC | PROT_BTI) == -1 && errno == EINVAL);
        CHECK(bad() == 42);
    }
    CHECK(munmap(code, CODE_PAGES * PAGE) == 0);
    record("mappings", bti);
}

static void huge_mapping(int bti)
{
    if (bti) {
        CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
        CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
        int pool = open("/proc/sys/vm/nr_hugepages", O_WRONLY);
        CHECK(pool >= 0 && write(pool, "2\n", 2) == 2 && close(pool) == 0);
        const size_t huge_size = 2 * 1024 * 1024;
        uint32_t *code = mmap(NULL, huge_size, PROT_READ | PROT_WRITE | PROT_EXEC | PROT_BTI,
                              MAP_HUGETLB | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        CHECK(code != MAP_FAILED && !((uintptr_t)code & (huge_size - 1)));
        code[0] = 0x52800540U;
        code[1] = 0xd65f03c0U;
        __builtin___clear_cache((char *)code, (char *)(code + 2));
        int (*target)(void) = (void *)code;
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            expect_target_exception(code);
            target();
            _exit(2);
        }
        expect_exit(child, 0);
        CHECK(mprotect(code, huge_size, PROT_READ | PROT_EXEC) == 0 && target() == 42);
        CHECK(munmap(code, huge_size) == 0);
        pool = open("/proc/sys/vm/nr_hugepages", O_WRONLY);
        CHECK(pool >= 0 && write(pool, "0\n", 2) == 2 && close(pool) == 0);
        CHECK(umount("/proc") == 0);
    }
    record("huge", bti);
}

static void install(const char *name, const unsigned char *data, const unsigned char *end)
{
    size_t size = (uintptr_t)end - (uintptr_t)data;
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    CHECK(fd >= 0 && write(fd, data, size) == (ssize_t)size && close(fd) == 0);
}

static void execute(const char *path, int signalled, int exit_code)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl(path, path, NULL);
        _exit(errno == ENOEXEC ? 44 : 45);
    }
    if (!signalled) {
        expect_exit(child, exit_code);
        return;
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
}

static void elf_tests(int bti)
{
    install("/guarded", guarded_executable, guarded_executable_end);
    install("/guarded-main", guarded_main, guarded_main_end);
    install("/bti-ld-plain", unguarded_interp, unguarded_interp_end);
    install("/plain-main", unguarded_main, unguarded_main_end);
    install("/bti-ld-guarded", guarded_interp, guarded_interp_end);
    execute("/guarded", bti, 42);
    execute("/guarded-main", 0, 42);
    execute("/plain-main", bti, 42);
    record("elf", bti);

    /* Corrupt the property size, leaving the executable's load segments valid. */
    int fd = open("/guarded", O_RDWR);
    Elf64_Ehdr header;
    CHECK(fd >= 0 && pread(fd, &header, sizeof(header), 0) == sizeof(header));
    int changed = 0;
    for (unsigned i = 0; i < header.e_phnum; ++i) {
        Elf64_Phdr segment;
        CHECK(pread(fd, &segment, sizeof(segment), header.e_phoff + i * sizeof(segment)) == sizeof(segment));
        if (segment.p_type != PT_GNU_PROPERTY) continue;
        uint32_t bad_size = 3;
        CHECK(pwrite(fd, &bad_size, sizeof(bad_size), segment.p_offset + 20) == sizeof(bad_size));
        changed = 1;
    }
    CHECK(changed && close(fd) == 0);
    execute("/guarded", 0, 44);
    record("malformed", 0);
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    int bti = (getauxval(AT_HWCAP2) & HWCAP2_BTI) != 0;
    puts("ABI BEGIN 1");
    record("capability", bti);
    mapping_tests(bti);
    huge_mapping(bti);
    elf_tests(bti);
    printf("ABI END %u\n", records);
    sync();
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
