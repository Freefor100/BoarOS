#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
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
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "single-step line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum { PSR_SS = 1U << 21 };
struct registers { uint64_t x[31], sp, pc, pstate; };
extern char step_begin[], step_branch[], step_syscall[], step_idreg[], step_breakpoint[];
extern char step_load[], step_load_done[], step_exit[], step_signal_return[], step_rt_sigreturn[];
extern void step_signal_handler(int);
static unsigned records;

static void record(const char *name)
{
    printf("ABI single-step.%s 0 0 0 0 0 -\n", name);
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

static void wait_stop(pid_t child, int signal)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFSTOPPED(status) || WSTOPSIG(status) != signal)
        fprintf(stderr, "wait status %#x, expected stop signal %d\n", status, signal);
    CHECK(WIFSTOPPED(status) && WSTOPSIG(status) == signal && (status >> 16) == 0);
}

static struct registers trap(pid_t child, const void *pc, int code)
{
    wait_stop(child, SIGTRAP);
    siginfo_t info;
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &info) == 0);
    struct registers regs = get_registers(child);
    if (info.si_code != code || regs.pc != (uintptr_t)pc)
        fprintf(stderr, "SIGTRAP code %d, expected %d, pc %#lx, expected %p, pstate %#lx\n",
                info.si_code, code, regs.pc, pc, regs.pstate);
    CHECK(info.si_signo == SIGTRAP && info.si_code == code && regs.pc == (uintptr_t)pc);
    if (code == TRAP_TRACE || code == TRAP_BRKPT) CHECK(info.si_addr == pc);
    if (code == SI_USER) CHECK(info.si_pid == 0 && info.si_uid == 0);
    return regs;
}

static pid_t start(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        const struct sigaction action = {.sa_handler = step_signal_handler};
        CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0);
        CHECK(raise(SIGSTOP) == 0);
        _exit(99);
    }
    wait_stop(child, SIGSTOP);
    CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL) == 0);
    return child;
}

static void wait_exit(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        fprintf(stderr, "pid %d wait status %#x, expected normal exit\n", child, status);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void instructions(void)
{
    pid_t child = start();
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)step_begin;
    regs.x[19] = 1;
    regs.x[8] = SYS_getpid;
    regs.pstate |= PSR_SS;
    set_registers(child, &regs);
    CHECK(!(get_registers(child).pstate & PSR_SS));
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 65) == -1 && errno == EIO);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_branch, TRAP_TRACE);
    CHECK(regs.x[19] == 3 && (regs.pstate & PSR_SS));
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_syscall, TRAP_TRACE);
    CHECK(regs.x[19] == 3);
    record("instruction-and-taken-branch");

    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_idreg, SI_USER);
    CHECK(regs.x[0] == (uint64_t)child);
    record("syscall-completes-once");

    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    (void)trap(child, step_idreg, TRAP_TRACE);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_breakpoint, TRAP_TRACE);
    CHECK(regs.x[20] != 0);
    record("emulated-id-register");

    CHECK(ptrace(PTRACE_CONT, child, 0, 0) == 0);
    regs = trap(child, step_breakpoint, TRAP_BRKPT);
    regs.pc = (uintptr_t)step_exit;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    wait_exit(child);
    record("continue-and-detach");
}

static void memory(void)
{
    const size_t page = 4096;
    char *mapping = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED && mprotect(mapping + page, page, PROT_NONE) == 0);
    pid_t child = start();
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)step_load;
    regs.x[20] = (uintptr_t)(mapping + page);
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    wait_stop(child, SIGSEGV);
    siginfo_t fault;
    CHECK(ptrace(PTRACE_GETSIGINFO, child, 0, &fault) == 0);
    CHECK(fault.si_code == SEGV_ACCERR && fault.si_addr == mapping + page);
    regs = get_registers(child);
    CHECK(regs.pc == (uintptr_t)step_load);
    regs.x[20] = (uintptr_t)mapping;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_load_done, TRAP_TRACE);
    CHECK(!regs.x[21]);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    wait_exit(child);
    CHECK(munmap(mapping, 2 * page) == 0);
    record("fault-and-demand-retry");
}

static void signals(void)
{
    pid_t child = start();
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)step_exit;
    regs.x[15] = 0x41;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, SIGUSR1) == 0);
    regs = trap(child, step_signal_handler, SIGTRAP);
    CHECK(regs.x[0] == SIGUSR1 && regs.x[15] == 0x41);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_signal_return, TRAP_TRACE);
    CHECK(regs.x[15] == 0x80);
    record("signal-handler-entry");

    regs.pc = (uintptr_t)step_rt_sigreturn;
    regs.x[8] = SYS_rt_sigreturn;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    regs = trap(child, step_exit, SI_USER);
    CHECK(regs.x[15] == 0x41);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    wait_exit(child);
    record("step-signal-return");
}

static void migrate(void)
{
    cpu_set_t online;
    CHECK(sched_getaffinity(0, sizeof(online), &online) == 0);
    unsigned *cpu = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(cpu != MAP_FAILED);
    pid_t child = start();
    for (unsigned target = 0; target <= (unsigned)CPU_ISSET(1, &online); ++target) {
        cpu_set_t affinity;
        CPU_ZERO(&affinity);
        CPU_SET(target, &affinity);
        CHECK(sched_setaffinity(child, sizeof(affinity), &affinity) == 0);
        *cpu = UINT32_MAX;
        struct registers regs = get_registers(child);
        regs.pc = (uintptr_t)step_syscall;
        regs.x[0] = (uintptr_t)cpu;
        regs.x[1] = regs.x[2] = 0;
        regs.x[8] = SYS_getcpu;
        set_registers(child, &regs);
        CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
        regs = trap(child, step_idreg, SI_USER);
        CHECK(regs.x[0] == 0 && *cpu == target);
    }
    record("step-after-migration");

    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)step_syscall;
    regs.x[8] = SYS_getpid;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SYSCALL, child, 0, 0) == 0);
    wait_stop(child, SIGTRAP | 0x80);
    CHECK(ptrace(PTRACE_SYSCALL, child, 0, 0) == 0);
    wait_stop(child, SIGTRAP | 0x80);
    regs = get_registers(child);
    CHECK(regs.pc == (uintptr_t)step_idreg && regs.x[0] == (uint64_t)child);
    regs.pc = (uintptr_t)step_exit;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    wait_exit(child);
    CHECK(munmap(cpu, 4096) == 0);
    record("switch-to-syscall-tracing");
}

static void exec_image(void)
{
    char *const args[] = {"/init", "--exec-child", NULL};
    char *const env[] = {NULL};
    pid_t child = start();
    CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_EXITKILL | PTRACE_O_TRACEEXEC) == 0);
    struct registers regs = get_registers(child);
    regs.pc = (uintptr_t)step_syscall;
    regs.x[0] = (uintptr_t)args[0];
    regs.x[1] = (uintptr_t)args;
    regs.x[2] = (uintptr_t)env;
    regs.x[8] = SYS_execve;
    set_registers(child, &regs);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGTRAP &&
          (status >> 16) == PTRACE_EVENT_EXEC);
    const void *entry = (const void *)getauxval(AT_ENTRY);
    regs = get_registers(child);
    CHECK(regs.pc == (uintptr_t)entry && !(regs.pstate & PSR_SS));
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    (void)trap(child, entry, SI_USER);
    CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
    (void)trap(child, entry, TRAP_TRACE);
    CHECK(ptrace(PTRACE_DETACH, child, 0, 0) == 0);
    wait_exit(child);
    record("exec-event-and-new-image");
}

static void tracer_exit(void)
{
    volatile pid_t *tracee = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
                                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(tracee != MAP_FAILED);
    pid_t tracer = fork();
    CHECK(tracer >= 0);
    if (!tracer) {
        pid_t child = start();
        *tracee = child;
        CHECK(ptrace(PTRACE_SETOPTIONS, child, 0, 0) == 0);
        struct registers regs = get_registers(child);
        regs.pc = (uintptr_t)step_begin;
        set_registers(child, &regs);
        CHECK(ptrace(PTRACE_SINGLESTEP, child, 0, 0) == 0);
        regs = trap(child, step_branch, TRAP_TRACE);
        regs.pc = (uintptr_t)step_exit;
        set_registers(child, &regs);
        _exit(0);
    }
    wait_exit(tracer);
    CHECK(*tracee > 0);
    int status;
    CHECK(waitpid(*tracee, &status, 0) == *tracee && WIFSIGNALED(status) && WTERMSIG(status) == SIGTRAP);
    CHECK(munmap((void *)tracee, 4096) == 0);
    record("tracer-exit-delivers-trap");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--exec-child")) return 0;
    puts("ABI BEGIN 1");
    instructions();
    memory();
    signals();
    migrate();
    exec_image();
    tracer_exit();
    printf("ABI END %u\n", records);
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 42;
}
