#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "hwdebug line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum {
    BREAK_NOTE = 0x402, WATCH_NOTE = 0x403, ENABLE = 1, EL0 = 4,
    READ = 1U << 3, WRITE = 2U << 3, BAS_WORD = 15U << 5, BAS_BYTE4 = 16U << 5,
};
struct registers { uint64_t x[31], sp, pc, pstate; };
struct debug_slot { uint64_t address; uint32_t control, pad; };
struct debug_state { uint32_t info, pad; struct debug_slot slots[16]; };
extern char hwdebug_getcpu[], hwdebug_break[], hwdebug_break_next[], hwdebug_exit[];
extern char hwdebug_load[], hwdebug_store[], hwdebug_after_store[];
static unsigned records;

static void record(const char *name)
{
    printf("ABI hwdebug.%s 0 0 0 0 0 -\n", name);
    records++;
}

static struct registers get_registers(pid_t child)
{
    struct registers regs;
    struct iovec iov = {&regs, sizeof(regs)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_PRSTATUS, &iov) == 0 && iov.iov_len == sizeof(regs));
    return regs;
}

static void set_registers(pid_t child, struct registers *regs)
{
    struct iovec iov = {regs, sizeof(*regs)};
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_PRSTATUS, &iov) == 0);
}

static struct debug_state get_debug(pid_t child, unsigned note)
{
    struct { struct debug_state value; uint64_t tail; } output = {.tail = 0xb6};
    struct iovec iov = {&output, sizeof(output)};
    CHECK(ptrace(PTRACE_GETREGSET, child, note, &iov) == 0 &&
          iov.iov_len == sizeof(output.value) && output.tail == 0xb6);
    return output.value;
}

static void set_slot(pid_t child, unsigned note, const void *address, uint32_t control)
{
    struct debug_state state = {.slots[0] = {(uintptr_t)address, control, 0}};
    struct iovec iov = {&state, 8 + sizeof(state.slots[0])};
    CHECK(ptrace(PTRACE_SETREGSET, child, note, &iov) == 0);
}

static pid_t start(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
        _exit(99);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_EXITKILL | PTRACE_O_TRACEEXEC) == 0);
    return child;
}

static void wait_exit(pid_t child, int tracee_parent)
{
    int status;
    for (;;) {
        CHECK(waitpid(child, &status, 0) == child);
        if (!tracee_parent || !WIFSTOPPED(status) || WSTOPSIG(status) != SIGCHLD) break;
        CHECK(ptrace(PTRACE_CONT, child, 0, SIGCHLD) == 0);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status)) fprintf(stderr, "unexpected exit %#x\n", status);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void exit_tracee(pid_t child, int tracee_parent)
{
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)hwdebug_exit;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    wait_exit(child, tracee_parent);
}

static void exit_child(pid_t child)
{
    exit_tracee(child, 0);
}

static struct registers trap(pid_t child, const void *pc, const void *address, int code)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != SIGTRAP) fprintf(stderr, "unexpected stop %#x\n", status);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP && !(status >> 16));
    siginfo_t info;
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &info) == 0);
    struct registers regs = get_registers(child);
    if (regs.pc != (uintptr_t)pc || info.si_addr != address || info.si_code != code)
        fprintf(stderr, "debug stop pc %#lx/%p address %p/%p code %d/%d\n",
                regs.pc, pc, info.si_addr, address, info.si_code, code);
    CHECK(regs.pc == (uintptr_t)pc && info.si_addr == address && info.si_code == code && !info.si_errno);
    return regs;
}

static void resources(void)
{
    pid_t child = start();
    struct debug_state bp = get_debug(child, BREAK_NOTE), wp = get_debug(child, WATCH_NOTE);
    const unsigned break_count = bp.info & 255U, watch_count = wp.info & 255U;
    CHECK(break_count > 0 && break_count <= 16 && watch_count > 0 && watch_count <= 16);
    CHECK(!bp.pad && !wp.pad && !bp.slots[0].address && !bp.slots[0].control && !wp.slots[0].control);
    struct iovec iov = {&bp, 4};
    CHECK(ptrace(PTRACE_GETREGSET, child, BREAK_NOTE, &iov) == 0 && iov.iov_len == 4);
    iov.iov_len = 5;
    CHECK(ptrace(PTRACE_GETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == EINVAL);
    iov.iov_len = 12;
    CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == EINVAL);
    iov = (struct iovec){(void *)(UINTPTR_MAX - 3), 16};
    CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == EFAULT);
    printf("ABI hwdebug.resources 0 0 264 %u %u -\n", bp.info, wp.info);
    records++;

    struct debug_state update = {.slots[0] = {(uintptr_t)hwdebug_break, ENABLE | READ | BAS_WORD, 0}};
    iov = (struct iovec){&update, 20};
    CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == EINVAL);
    bp = get_debug(child, BREAK_NOTE);
    CHECK(bp.slots[0].address == (uintptr_t)hwdebug_break && bp.slots[0].control == (EL0 | BAS_WORD));
    update.slots[0].address = UINT64_MAX & ~3ULL;
    iov.iov_len = 16;
    CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == EINVAL);
    bp = get_debug(child, BREAK_NOTE);
    CHECK(bp.slots[0].address == (uintptr_t)hwdebug_break);
    record("invalid-control-preserves-address-update");

    memset(&update, 0, sizeof(update));
    iov.iov_len = 8 + break_count * sizeof(update.slots[0]);
    CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == 0);
    if (break_count < 16) {
        iov.iov_len += sizeof(update.slots[0]);
        CHECK(ptrace(PTRACE_SETREGSET, child, BREAK_NOTE, &iov) == -1 && errno == ENOSPC);
    }
    exit_child(child);
    record("slot-capacity");
}

static void execute(void)
{
    cpu_set_t online;
    CHECK(sched_getaffinity(0, sizeof(online), &online) == 0);
    volatile unsigned *cpu = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(cpu != MAP_FAILED);
    pid_t child = start();
    set_slot(child, BREAK_NOTE, hwdebug_break, ENABLE | BAS_WORD);
    /* getcpu writes this address from EL1; the observer only stops EL0 stores. */
    set_slot(child, WATCH_NOTE, (const void *)cpu, ENABLE | WRITE | BAS_WORD);
    struct registers regs = get_registers(child);
    regs.x[19] = 0;
    for (unsigned target = 0; target <= (unsigned)CPU_ISSET(1, &online); ++target) {
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(target, &affinity);
        CHECK(sched_setaffinity(child, sizeof(affinity), &affinity) == 0);
        *cpu = UINT32_MAX;
        regs.pc = (uintptr_t)hwdebug_getcpu;
        regs.x[0] = (uintptr_t)cpu;
        regs.x[1] = regs.x[2] = 0;
        regs.x[8] = SYS_getcpu;
        set_registers(child, &regs);
        CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
        regs = trap(child, hwdebug_break, hwdebug_break, TRAP_HWBKPT);
        CHECK(*cpu == target && !regs.x[19]);
    }
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(!trap(child, hwdebug_break, hwdebug_break, TRAP_HWBKPT).x[19]);
    record("execute-trigger-and-migration");

    set_slot(child, BREAK_NOTE, hwdebug_break, 0);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    CHECK(trap(child, hwdebug_break_next, hwdebug_break_next, TRAP_TRACE).x[19] == 1);
    set_slot(child, BREAK_NOTE, hwdebug_break_next, ENABLE | BAS_WORD);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(trap(child, hwdebug_break_next, hwdebug_break_next, TRAP_HWBKPT).x[19] == 1);
    set_slot(child, BREAK_NOTE, hwdebug_break_next, 0);
    exit_child(child);
    CHECK(munmap((void *)cpu, 4096) == 0);
    record("disable-step-and-rearm");
}

static void watch(void)
{
    volatile unsigned char *data = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(data != MAP_FAILED);
    data[4] = 17;
    pid_t child = start();
    set_slot(child, WATCH_NOTE, (const void *)data, ENABLE | WRITE | BAS_BYTE4);
    struct debug_state state = get_debug(child, WATCH_NOTE);
    CHECK(state.slots[0].address == (uintptr_t)data && state.slots[0].control == (ENABLE | EL0 | WRITE | BAS_BYTE4));
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)hwdebug_load;
    regs.x[20] = (uintptr_t)data;
    regs.x[21] = 42;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    regs = trap(child, hwdebug_store, (const void *)(data + 4), TRAP_HWBKPT);
    CHECK(regs.x[22] == 17 && data[4] == 17);
    set_slot(child, WATCH_NOTE, (const void *)data, 0);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, hwdebug_after_store, hwdebug_after_store, TRAP_TRACE);
    CHECK(data[4] == 42);
    record("watch-store-byte-selection");

    set_slot(child, WATCH_NOTE, (const void *)data, ENABLE | READ | BAS_BYTE4);
    regs.pc = (uintptr_t)hwdebug_load;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    (void)trap(child, hwdebug_load, (const void *)(data + 4), TRAP_HWBKPT);
    set_slot(child, WATCH_NOTE, (const void *)data, 0);
    exit_child(child);
    CHECK(munmap((void *)data, 4096) == 0);
    record("watch-load");
}

static void isolate(void)
{
    cpu_set_t affinity;
    CPU_ZERO(&affinity);
    CPU_SET(0, &affinity);
    pid_t a = start(), b = start();
    CHECK(sched_setaffinity(a, sizeof(affinity), &affinity) == 0 &&
          sched_setaffinity(b, sizeof(affinity), &affinity) == 0);
    set_slot(a, BREAK_NOTE, hwdebug_break, ENABLE | BAS_WORD);
    set_slot(b, BREAK_NOTE, hwdebug_break_next, ENABLE | BAS_WORD);
    struct registers regs = get_registers(a);
    regs.pc = (uintptr_t)hwdebug_break;
    regs.x[19] = 0;
    set_registers(a, &regs);
    CHECK(ptrace(PTRACE_CONT, a, 0, 0) == 0);
    CHECK(!trap(a, hwdebug_break, hwdebug_break, TRAP_HWBKPT).x[19]);
    regs = get_registers(b);
    regs.pc = (uintptr_t)hwdebug_break;
    regs.x[19] = 0;
    set_registers(b, &regs);
    CHECK(ptrace(PTRACE_CONT, b, 0, 0) == 0);
    CHECK(trap(b, hwdebug_break_next, hwdebug_break_next, TRAP_HWBKPT).x[19] == 1);
    CHECK(ptrace(PTRACE_CONT, a, 0, 0) == 0);
    CHECK(!trap(a, hwdebug_break, hwdebug_break, TRAP_HWBKPT).x[19]);
    exit_child(a);
    exit_child(b);
    record("replace-debug-owner-on-same-cpu");
}

static void exec_reset(void)
{
    char *const args[] = {"/init", "--exec-child", NULL};
    char *const env[] = {NULL};
    pid_t child = start();
    set_slot(child, BREAK_NOTE, (void *)getauxval(AT_ENTRY), ENABLE | BAS_WORD);
    set_slot(child, WATCH_NOTE, (const void *)args, ENABLE | WRITE | BAS_WORD);
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)hwdebug_getcpu;
    regs.x[8] = SYS_execve;
    regs.x[0] = (uintptr_t)args[0];
    regs.x[1] = (uintptr_t)args;
    regs.x[2] = (uintptr_t)env;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
          (status >> 16) == PTRACE_EVENT_EXEC);
    CHECK(!get_debug(child, BREAK_NOTE).slots[0].control && !get_debug(child, WATCH_NOTE).slots[0].control);
    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    record("exec-clears-debug-registers");
}

static void clone_clear(void)
{
    pid_t parent = start();
    set_slot(parent, BREAK_NOTE, hwdebug_break, ENABLE | BAS_WORD);
    struct registers regs = get_registers(parent);
    regs.pc = (uintptr_t)hwdebug_getcpu;
    regs.x[8] = SYS_clone;
    regs.x[0] = SIGCHLD;
    for (unsigned i = 1; i <= 4; ++i) regs.x[i] = 0;
    set_registers(parent, &regs);
    CHECK(ptrace(PTRACE_CONT, parent, 0, 0) == 0);
    regs = trap(parent, hwdebug_break, hwdebug_break, TRAP_HWBKPT);
    CHECK((int64_t)regs.x[0] > 0);
    pid_t child = (pid_t)regs.x[0];
    exit_tracee(parent, 1);
    wait_exit(child, 0);
    record("clone-starts-without-breakpoints");
}

static void core_notes(void)
{
    pid_t child = start();
    const struct rlimit core = {16U << 20, 16U << 20};
    CHECK(prlimit(child, RLIMIT_CORE, &core, NULL) == 0);
    set_slot(child, BREAK_NOTE, hwdebug_break, ENABLE | BAS_WORD);
    static uint64_t watched;
    set_slot(child, WATCH_NOTE, &watched, ENABLE | WRITE | BAS_WORD);
    struct debug_state expected[] = {get_debug(child, BREAK_NOTE), get_debug(child, WATCH_NOTE)};
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)hwdebug_break;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGTRAP && WCOREDUMP(status));
    int fd = open("/core", O_RDONLY);
    Elf64_Ehdr file;
    CHECK(fd >= 0 && pread(fd, &file, sizeof(file), 0) == sizeof(file) &&
          file.e_type == ET_CORE && file.e_phentsize == sizeof(Elf64_Phdr));
    unsigned found = 0;
    for (unsigned segment = 0; segment < file.e_phnum; ++segment) {
        Elf64_Phdr header;
        CHECK(pread(fd, &header, sizeof(header), file.e_phoff + segment * sizeof(header)) == sizeof(header));
        if (header.p_type != PT_NOTE) continue;
        uint64_t end = header.p_offset + header.p_filesz;
        for (uint64_t next = header.p_offset; next + sizeof(Elf64_Nhdr) <= end;) {
            Elf64_Nhdr note;
            CHECK(pread(fd, &note, sizeof(note), next) == sizeof(note));
            uint64_t name = next + sizeof(note), desc = name + ((note.n_namesz + 3U) & ~3U);
            next = desc + ((note.n_descsz + 3U) & ~3U);
            CHECK(next <= end);
            if (note.n_type != BREAK_NOTE && note.n_type != WATCH_NOTE) continue;
            unsigned index = note.n_type == WATCH_NOTE;
            char owner[6];
            struct debug_state actual;
            CHECK(!(found & (1U << index)) && note.n_namesz == sizeof(owner) && note.n_descsz == sizeof(actual));
            CHECK(pread(fd, owner, sizeof(owner), name) == sizeof(owner) && !memcmp(owner, "LINUX", sizeof(owner)));
            CHECK(pread(fd, &actual, sizeof(actual), desc) == sizeof(actual) &&
                  !memcmp(&actual, &expected[index], sizeof(actual)));
            found |= 1U << index;
        }
    }
    CHECK(found == 3 && close(fd) == 0 && unlink("/core") == 0);
    record("detached-breakpoint-and-core-notes");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--exec-child")) return 0;
    puts("ABI BEGIN 1");
    resources();
    execute();
    watch();
    isolate();
    exec_reset();
    clone_clear();
    core_notes();
    printf("ABI END %u\n", records);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 42;
}
