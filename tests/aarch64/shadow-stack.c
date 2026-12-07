#define _GNU_SOURCE
#include <errno.h>
#include <linux/reboot.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "map_shadow_stack line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

enum { PAGE_SIZE = 4096, SET_TOKEN = 1, SET_MARKER = 2, MAP_SHADOW_STACK = 453 };
static unsigned records;

static void record(const char *name)
{
    printf("ABI shadow-stack.%s 0 0 0 0 0 -\n", name);
    records++;
}

static volatile uint64_t *stack_map(const void *address, size_t size, unsigned flags)
{
    return (void *)syscall(MAP_SHADOW_STACK, address, size, flags);
}

static void invalid_arguments(void)
{
    CHECK(stack_map(0, PAGE_SIZE, 4) == MAP_FAILED && errno == EINVAL);
    CHECK(stack_map((void *)1, PAGE_SIZE, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(stack_map(0, 0, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(stack_map(0, 8, SET_TOKEN) == MAP_FAILED && errno == EINVAL);
    CHECK(stack_map(0, 17, 0) == MAP_FAILED && errno == EINVAL);
    CHECK(stack_map(0, SIZE_MAX & ~(size_t)7, SET_TOKEN) == MAP_FAILED && errno == EOVERFLOW);
    CHECK(stack_map(0, UINT64_C(1) << 48, SET_TOKEN) == MAP_FAILED && errno == ENOMEM);
    record("argument-errors");
}

static void mapping_placement(volatile uint64_t *stack)
{
    CHECK(stack[0] == 0 && stack[PAGE_SIZE / sizeof(*stack)] == 0);
    void *guard = (char *)stack - PAGE_SIZE;
    void *ordinary = mmap(guard, PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(ordinary != MAP_FAILED && ordinary != guard);
    CHECK(stack_map(ordinary, PAGE_SIZE, 0) == MAP_FAILED && errno == EEXIST);
    CHECK(munmap(ordinary, PAGE_SIZE) == 0);
    CHECK(stack_map(ordinary, PAGE_SIZE, 0) == ordinary);
    CHECK(stack_map(ordinary, PAGE_SIZE, SET_TOKEN) == MAP_FAILED && errno == EEXIST);
    CHECK(munmap(ordinary, PAGE_SIZE) == 0);
    record("zero-fill-fixed-placement-and-guard");
}

static uint64_t expected_token(const volatile uint64_t *token)
{
    return ((uintptr_t)token & ~(uint64_t)(PAGE_SIZE - 1)) | 1;
}

static volatile uint64_t *check_tokens(void)
{
    const size_t requested = PAGE_SIZE + sizeof(uint64_t);
    const size_t second_page = PAGE_SIZE / sizeof(uint64_t);
    for (unsigned flags = SET_TOKEN; flags <= (SET_TOKEN | SET_MARKER); flags++) {
        volatile uint64_t *stack = stack_map(0, requested, flags);
        CHECK(stack != MAP_FAILED && stack[0] == 0);
        CHECK(stack[second_page - 1] == ((flags & SET_TOKEN) && (flags & SET_MARKER) ?
            expected_token(stack + second_page - 1) : 0));
        CHECK(stack[second_page] == (flags == SET_TOKEN ? expected_token(stack + second_page) : 0));
        CHECK(stack[second_page + 1] == 0);
        if (flags != (SET_TOKEN | SET_MARKER)) CHECK(munmap((void *)stack, 2 * PAGE_SIZE) == 0);
        else {
            record("token-and-marker-at-requested-end");
            return stack;
        }
    }
    abort();
}

static void expect_user_fault(volatile uint64_t *at, int write)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (write) *at = 1;
        else (void)*at;
        _exit(42);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV);
}

static void ordinary_access(volatile uint64_t *stack)
{
    expect_user_fault(stack, 1);
    uint64_t value = 0;
    struct iovec local = {&value, sizeof(value)}, remote = {(void *)stack, sizeof(value)};
    CHECK(process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == sizeof(value) && value == 0);
    CHECK(process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == -1 && errno == EFAULT);
    CHECK(mprotect((void *)stack, PAGE_SIZE, PROT_EXEC) == -1 && errno == EINVAL);
    CHECK(mprotect((void *)stack, 2 * PAGE_SIZE, PROT_NONE) == 0);
    expect_user_fault(stack, 0);
    CHECK(mprotect((void *)stack, PAGE_SIZE, PROT_READ) == 0 && stack[0] == 0);
    CHECK(mprotect((void *)stack, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE) == 0);
    expect_user_fault(stack, 1);
    record("ordinary-write-and-execute-denied-after-protection-changes");
}

static void fork_copy_on_write(volatile uint64_t *stack)
{
    volatile uint64_t *token = stack + PAGE_SIZE / sizeof(*stack) - 1;
    uint64_t original = expected_token(token);
    const uint64_t changed = 0x512a;
    CHECK(*token == original);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(*token == original);
        CHECK(ptrace(PTRACE_TRACEME, 0, 0, 0) == 0 && raise(SIGSTOP) == 0);
        CHECK(*token == changed && munmap((void *)stack, 2 * PAGE_SIZE) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status) && WSTOPSIG(status) == SIGSTOP);
    CHECK(ptrace(PTRACE_POKEDATA, child, (void *)token, (void *)changed) == 0);
    CHECK(*token == original && ptrace(PTRACE_CONT, child, 0, 0) == 0);
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(*token == original);
    record("debugger-write-privatizes-a-forked-stack");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    volatile uint64_t *stack = stack_map(0, 2 * PAGE_SIZE, 0);
    if (stack == MAP_FAILED) {
        CHECK(errno == EOPNOTSUPP);
        CHECK(stack_map((void *)1, 8, 4) == MAP_FAILED && errno == EOPNOTSUPP);
        record("unavailable");
    } else {
        invalid_arguments();
        mapping_placement(stack);
        CHECK(munmap((void *)stack, 2 * PAGE_SIZE) == 0);
        stack = check_tokens();
        ordinary_access(stack);
        fork_copy_on_write(stack);
        CHECK(munmap((void *)stack, 2 * PAGE_SIZE) == 0);
    }
    printf("ABI END %u\n", records);
    sync();
    CHECK(syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2, LINUX_REBOOT_CMD_POWER_OFF, 0) == 0);
    return 0;
}
