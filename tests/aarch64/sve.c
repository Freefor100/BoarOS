#define _GNU_SOURCE
#include <asm/hwcap.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/rseq.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { \
    fprintf(stderr, "SVE line %d: %s (errno=%d)\n", __LINE__, #test, errno); exit(1); \
} } while (0)

enum { SVE_RECORD = 0x53564501, EXTRA_RECORD = 0x45585401 };
struct context_header { uint32_t magic, size; };
struct extra_record { struct context_header head; uint64_t data; uint32_t size, reserved[3]; };
struct sve_record { struct context_header head; uint16_t vl, flags, reserved[2]; };
struct regset_header { uint32_t size, max_size; uint16_t vl, max_vl, flags, reserved; };

unsigned long probe_sve_vl(void);
int probe_sve_switch(atomic_uint *, unsigned value, unsigned bit, unsigned features);
int probe_sve_migrate(const uint32_t *, atomic_uint *, unsigned cpu, unsigned features);
void probe_sve_syscall(void *, unsigned features);
unsigned probe_sve_signal(unsigned features);
void probe_sve_clobber(void);

static unsigned records, vector_features;
static int default_vl, max_vl;
static volatile sig_atomic_t signal_vl, signal_extended, signal_saved;

static int get_vl(void) { return prctl(PR_SVE_GET_VL, 0UL, 0UL, 0UL, 0UL); }
static int set_vl(unsigned long value) { return prctl(PR_SVE_SET_VL, value, 0UL, 0UL, 0UL); }

static void record(const char *name, int value)
{
    printf("ABI sve.%s 0 0 %d 0 0 -\n", name, value);
    ++records;
}

static void wait_success(pid_t child)
{
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        fprintf(stderr, "SVE child status %#x\n", status);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void sigtrap_handler(int signo, siginfo_t *info, void *state)
{
    ucontext_t *uc = state;
    if (signo != SIGTRAP || (uintptr_t)info->si_addr != uc->uc_mcontext.pc) _exit(93);
    const unsigned char *area = uc->uc_mcontext.__reserved;
    size_t limit = sizeof(uc->uc_mcontext.__reserved);
    for (size_t offset = 0; offset + 16 <= limit;) {
        const struct context_header *head = (const void *)(area + offset);
        if (head->size < 16 || (head->size & 15) || head->size > limit - offset) break;
        if (head->magic == SVE_RECORD) {
            const struct sve_record *sve = (const void *)head;
            const unsigned char *z = (const void *)(sve + 1);
            signal_vl = sve->vl;
            unsigned last = 32U * sve->vl - 1;
            signal_saved = sve->vl && head->size > sizeof(*sve) + last && z[0] == 0x35 && z[last] == 0x7a;
            break;
        }
        if (head->magic == EXTRA_RECORD && !signal_extended && head->size == sizeof(struct extra_record)) {
            const struct extra_record *extra = (const void *)head;
            if (extra->data != (uintptr_t)head + sizeof(*extra) + 16) _exit(94);
            signal_extended = 1;
            area = (const void *)(uintptr_t)extra->data;
            limit = extra->size;
            offset = 0;
        } else offset += head->size;
    }
    probe_sve_clobber();
    uc->uc_mcontext.pc += 4;
}

static void run_signal(void)
{
    struct sigaction sa = {.sa_sigaction = sigtrap_handler, .sa_flags = SA_SIGINFO};
    CHECK(sigemptyset(&sa.sa_mask) == 0 && sigaction(SIGTRAP, &sa, NULL) == 0);
    CHECK(set_vl(max_vl) == max_vl);
    CHECK(probe_sve_signal(vector_features) == 0x7a35 && signal_vl == max_vl && signal_saved);
    CHECK(signal_extended == (max_vl >= 112));
    record("signal", signal_extended);
}

static void run_syscall(void)
{
    CHECK(set_vl(32) == 32);
    unsigned char data[76];
    memset(data, 0xff, sizeof(data));
    probe_sve_syscall(data, vector_features);
    for (unsigned i = 0; i < sizeof(data); ++i) {
        unsigned expected = i < 16 ? 0x35 : i >= 32 && i < 48 ? 0x7a : 0;
        CHECK(data[i] == expected);
    }
    record("syscall", 0);
}

static void *switch_worker(void *arg)
{
    CHECK(get_vl() == 32);
    CHECK(set_vl(16) == 16 && probe_sve_vl() == 16);
    CHECK(probe_sve_switch(arg, 0x51, 2, vector_features) == 0);
    return NULL;
}

static void run_switch(void)
{
    atomic_uint stages = 0;
    pthread_t worker;
    cpu_set_t mask, previous;
    CHECK(sched_getaffinity(0, sizeof(previous), &previous) == 0);
    CPU_ZERO(&mask);
    CPU_SET(0, &mask);
    CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0);
    CHECK(set_vl(32) == 32 && pthread_create(&worker, NULL, switch_worker, &stages) == 0);
    CHECK(probe_sve_switch(&stages, 0x37, 1, vector_features) == 0 && probe_sve_vl() == 32);
    CHECK(pthread_join(worker, NULL) == 0);
    CHECK(sched_setaffinity(0, sizeof(previous), &previous) == 0);
    record("switch", 0);
}

struct migration_probe { atomic_uint ready; pid_t tid; unsigned cpu; };

static void *migration_worker(void *arg)
{
    struct migration_probe *probe = arg;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(0, &mask);
    CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0);
    CHECK(__rseq_size >= offsetof(struct rseq, cpu_id) + sizeof(uint32_t));
    struct rseq *rseq = (void *)((char *)__builtin_thread_pointer() + __rseq_offset);
    CHECK(rseq->cpu_id == 0);
    probe->tid = syscall(SYS_gettid);
    CHECK(probe->tid > 0 && set_vl(max_vl) == max_vl);
    CHECK(probe_sve_migrate(&rseq->cpu_id, &probe->ready, probe->cpu, vector_features) == 0);
    return NULL;
}

static void run_migration(void)
{
    cpu_set_t previous, mask;
    CHECK(sched_getaffinity(0, sizeof(previous), &previous) == 0);
    if (CPU_COUNT(&previous) < 2) {
        record("migration", 0);
        return;
    }
    unsigned target = 1;
    while (!CPU_ISSET(target, &previous)) ++target;
    CPU_ZERO(&mask);
    CPU_SET(target, &mask);
    struct migration_probe probe = {.cpu = target};
    pthread_t worker;
    CHECK(sched_setaffinity(0, sizeof(mask), &mask) == 0);
    CHECK(pthread_create(&worker, NULL, migration_worker, &probe) == 0);
    while (!atomic_load_explicit(&probe.ready, memory_order_acquire)) CHECK(sched_yield() == 0);
    CHECK(sched_setaffinity(probe.tid, sizeof(mask), &mask) == 0);
    CHECK(pthread_join(worker, NULL) == 0 && sched_setaffinity(0, sizeof(previous), &previous) == 0);
    record("migration", 1);
}

static void run_exec(void)
{
    CHECK(set_vl(32 | PR_SVE_VL_INHERIT) == (32 | PR_SVE_VL_INHERIT));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(get_vl() == (32 | PR_SVE_VL_INHERIT));
        execl("/init", "/init", "exec-inherit", NULL);
        _exit(92);
    }
    wait_success(child);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(set_vl(16 | PR_SVE_SET_VL_ONEXEC) == 16 && get_vl() == 32);
        execl("/init", "/init", "exec-once", NULL);
        _exit(92);
    }
    wait_success(child);
    CHECK(set_vl(32) == 32);
    record("exec", 0);
}

static void write_default_vl(const char *value)
{
    int fd = open("/proc/sys/abi/sve_default_vector_length", O_WRONLY);
    size_t length = strlen(value);
    CHECK(fd >= 0 && write(fd, value, length) == (ssize_t)length && close(fd) == 0);
}

static void run_default(void)
{
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    int fd = open("/proc/sys/abi/sve_default_vector_length", O_RDONLY);
    char value[8] = {0};
    CHECK(fd >= 0 && read(fd, value, sizeof(value)) == 3 && !strcmp(value, "64\n") && close(fd) == 0);
    write_default_vl("16\n");
    CHECK(get_vl() == 32);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(get_vl() == 32);
        execl("/init", "/init", "exec-default", NULL);
        _exit(92);
    }
    wait_success(child);
    write_default_vl("64\n");
    CHECK(umount("/proc") == 0);
    record("default-vl", 16);
}

static void run_ptrace(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
        _exit(probe_sve_signal(vector_features) == 0x7b35 ? 0 : 95);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    struct regset_header header;
    struct iovec iov = {.iov_base = &header, .iov_len = sizeof(header)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_SVE, &iov) == 0 && iov.iov_len == sizeof(header));
    CHECK(header.vl == 32 && header.max_vl == max_vl && !(header.flags & 1) && header.size == 544);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP);

    _Alignas(16) unsigned char buffer[1200];
    iov = (struct iovec){.iov_base = buffer, .iov_len = sizeof(buffer)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_SVE, &iov) == 0);
    memcpy(&header, buffer, sizeof(header));
    CHECK(header.vl == 32 && header.flags == 1 && header.size == 1136 && iov.iov_len == sizeof(buffer));
    size_t last = sizeof(header) + 32 * header.vl - 1;
    CHECK(buffer[sizeof(header)] == 0x35 && buffer[last] == 0x7a);
    buffer[last] = 0x7b;
    iov.iov_len = header.size;
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_SVE, &iov) == 0);
    uint64_t regs[34];
    iov = (struct iovec){.iov_base = regs, .iov_len = sizeof(regs)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_PRSTATUS, &iov) == 0 && iov.iov_len == sizeof(regs));
    regs[32] += 4;
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_PRSTATUS, &iov) == 0);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_success(child);
    record("ptrace", 0);
}

enum {
    CORE_SVE = 1, CORE_PAC_MASK = 2, CORE_PAC_ENABLED = 4, CORE_PACA_KEYS = 8, CORE_PACG_KEYS = 16,
    CORE_TAGGED_ADDR_CTRL = 32,
};

struct core_keys { uint64_t address[8], generic[2]; };

static unsigned core_features(int fd, const Elf64_Phdr *segment, const struct core_keys *keys)
{
    unsigned found = 0;
    uint64_t end = segment->p_offset + segment->p_filesz;
    for (uint64_t offset = segment->p_offset; offset + sizeof(Elf64_Nhdr) <= end;) {
        Elf64_Nhdr note;
        CHECK(pread(fd, &note, sizeof(note), offset) == sizeof(note));
        offset += sizeof(note);
        size_t name_size = (note.n_namesz + 3U) & ~3U;
        size_t desc_size = (note.n_descsz + 3U) & ~3U;
        CHECK(name_size <= end - offset && desc_size <= end - offset - name_size);
        if (note.n_type == NT_ARM_SVE) {
            struct regset_header header;
            unsigned char low, high;
            CHECK(pread(fd, &header, sizeof(header), offset + name_size) == sizeof(header));
            CHECK(header.flags == 1 && header.vl == 32 && header.size == note.n_descsz);
            off_t payload = offset + name_size + sizeof(header);
            CHECK(pread(fd, &low, 1, payload) == 1 && low == 0x35);
            CHECK(pread(fd, &high, 1, payload + 32 * header.vl - 1) == 1 && high == 0x7a);
            found |= CORE_SVE;
        } else if (note.n_type == NT_ARM_PAC_MASK) {
            uint64_t masks[2];
            CHECK(note.n_descsz == sizeof(masks));
            CHECK(pread(fd, masks, sizeof(masks), offset + name_size) == sizeof(masks));
            CHECK(masks[0] == masks[1] && (masks[0] & UINT64_C(0x007fff8000000000)) == UINT64_C(0x007fff8000000000));
            found |= CORE_PAC_MASK;
        } else if (note.n_type == NT_ARM_PAC_ENABLED_KEYS) {
            uint64_t enabled;
            CHECK(note.n_descsz == sizeof(enabled));
            CHECK(pread(fd, &enabled, sizeof(enabled), offset + name_size) == sizeof(enabled));
            CHECK(enabled == (15U & ~PR_PAC_APDBKEY));
            found |= CORE_PAC_ENABLED;
        } else if (note.n_type == NT_ARM_PACA_KEYS || note.n_type == NT_ARM_PACG_KEYS) {
            int address = note.n_type == NT_ARM_PACA_KEYS;
            size_t size = address ? sizeof(keys->address) : sizeof(keys->generic);
            uint64_t words[8];
            CHECK(note.n_descsz == size && pread(fd, words, size, offset + name_size) == (ssize_t)size);
            CHECK(!memcmp(words, address ? keys->address : keys->generic, size));
            found |= address ? CORE_PACA_KEYS : CORE_PACG_KEYS;
        } else if (note.n_type == NT_ARM_TAGGED_ADDR_CTRL) {
            uint64_t control;
            CHECK(note.n_descsz == sizeof(control));
            CHECK(pread(fd, &control, sizeof(control), offset + name_size) == sizeof(control));
            CHECK(control == PR_TAGGED_ADDR_ENABLE);
            found |= CORE_TAGGED_ADDR_CTRL;
        }
        offset += name_size + desc_size;
    }
    return found;
}

static void run_core(void)
{
    unsigned long pauth = getauxval(AT_HWCAP) & (HWCAP_PACA | HWCAP_PACG);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE, 0UL, 0UL, 0UL) == 0);
        if (pauth) CHECK(ptrace(PTRACE_TRACEME, 0, NULL, NULL) == 0 && raise(SIGSTOP) == 0);
        const struct rlimit limit = {.rlim_cur = 16U << 20, .rlim_max = 16U << 20};
        CHECK(setrlimit(RLIMIT_CORE, &limit) == 0 && signal(SIGTRAP, SIG_DFL) != SIG_ERR);
        CHECK(set_vl(32) == 32);
        if (pauth & HWCAP_PACA)
            CHECK(prctl(PR_PAC_SET_ENABLED_KEYS, PR_PAC_APDBKEY, 0UL, 0UL, 0UL) == 0);
        (void)probe_sve_signal(vector_features);
        _exit(97);
    }
    int status;
    struct core_keys keys = {0};
    unsigned expected = CORE_SVE | CORE_TAGGED_ADDR_CTRL;
    if (pauth) {
        CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
        if (pauth & HWCAP_PACA) {
            struct iovec iov = {keys.address, sizeof(keys.address)};
            CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_PACA_KEYS, &iov) == 0 && iov.iov_len == sizeof(keys.address));
            expected |= CORE_PAC_MASK | CORE_PAC_ENABLED | CORE_PACA_KEYS;
        }
        if (pauth & HWCAP_PACG) {
            struct iovec iov = {keys.generic, sizeof(keys.generic)};
            CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_PACG_KEYS, &iov) == 0 && iov.iov_len == sizeof(keys.generic));
            expected |= CORE_PACG_KEYS;
        }
        CHECK(ptrace(PTRACE_DETACH, child, NULL, NULL) == 0);
    }
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr elf;
    CHECK(fd >= 0 && pread(fd, &elf, sizeof(elf), 0) == sizeof(elf) &&
          elf.e_type == ET_CORE && elf.e_phentsize == sizeof(Elf64_Phdr));
    unsigned found = 0;
    for (unsigned i = 0; i < elf.e_phnum; ++i) {
        Elf64_Phdr segment;
        CHECK(pread(fd, &segment, sizeof(segment), elf.e_phoff + i * sizeof(segment)) == sizeof(segment));
        if (segment.p_type == PT_NOTE) found |= core_features(fd, &segment, &keys);
    }
    CHECK(found == expected);
    CHECK(close(fd) == 0 && unlink("/core") == 0);
    record("core", 0);
}

int main(int argc, char **argv)
{
    if (argc == 2) {
        if (!strcmp(argv[1], "exec-inherit")) { CHECK(get_vl() == (32 | PR_SVE_VL_INHERIT)); return 0; }
        if (!strcmp(argv[1], "exec-reset")) { CHECK(get_vl() == 64); return 0; }
        if (!strcmp(argv[1], "exec-default")) { CHECK(get_vl() == 16); return 0; }
        CHECK(!strcmp(argv[1], "exec-once") && get_vl() == 16);
        execl("/init", "/init", "exec-reset", NULL);
        return 1;
    }

    setvbuf(stdout, NULL, _IONBF, 0);
    CHECK(getauxval(AT_HWCAP) & HWCAP_SVE);
    unsigned long caps2 = getauxval(AT_HWCAP2);
    vector_features = ((caps2 & HWCAP2_SVE2) ? 1U : 0U) |
                      ((caps2 & HWCAP2_SVE2P1) ? 2U : 0U);
    default_vl = get_vl();
    CHECK(default_vl == 64);
    errno = 0;
    CHECK(set_vl(17) == -1 && errno == EINVAL);
    max_vl = set_vl(8192);
    CHECK((max_vl == 64 || max_vl == 256) && probe_sve_vl() == (unsigned)max_vl);
    puts("ABI BEGIN 1");
    record("isa-mode", vector_features);
    record("max-vl", max_vl);
    run_syscall();
    run_switch();
    run_migration();
    run_signal();
    run_exec();
    run_default();
    run_ptrace();
    run_core();
    sync();
    printf("ABI END %u\n", records);
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
