#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <ucontext.h>
#include <unistd.h>

#ifndef SA_EXPOSE_TAGBITS
#define SA_EXPOSE_TAGBITS 0x800
#endif
#ifndef SA_UNSUPPORTED
#define SA_UNSUPPORTED 0x400
#endif

#define CHECK(test) do { \
    if (!(test)) { \
        fprintf(stderr, "AArch64 tagged address line %d: %s, errno=%d\n", __LINE__, #test, errno); \
        exit(1); \
    } \
} while (0)

static unsigned records;
static size_t page;
static sigjmp_buf fault_return;
static volatile sig_atomic_t fault_code;
static volatile uintptr_t signal_address, context_address;

static void record(const char *name)
{
    printf("ABI tagged.%s 0 0 0 0 0 -\n", name);
    ++records;
}

static void *tag(const void *address)
{
    return (void *)((uintptr_t)address | (UINT64_C(0xab) << 56));
}

static unsigned load(const void *address)
{
    unsigned value;
    __asm__ volatile("ldrb %w0, [%1]" : "=r"(value) : "r"(address) : "memory");
    return value;
}

static void store(void *address, unsigned value)
{
    __asm__ volatile("strb %w0, [%1]" :: "r"(value), "r"(address) : "memory");
}

static void *map_private(size_t size)
{
    void *mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(mapping != MAP_FAILED);
    return mapping;
}

static void direct_access(unsigned char *mapping)
{
    store(tag(mapping + 17), 0x5a);
    CHECK(load(mapping + 17) == 0x5a);
    CHECK(load(tag(mapping + page + 1)) == 0);
    store(mapping + page + 1, 0x81);
    CHECK(load(tag(mapping + page + 1)) == 0x81);
    record("load-store-and-demand-fault");

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(load(tag(mapping + 17)) == 0x5a);
        store(tag(mapping + 17), 0x34);
        _exit(load(mapping + 17) == 0x34 ? 0 : 1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(load(tag(mapping + 17)) == 0x5a);
    record("copy-on-write-fault");
}

static void on_fault(int signal, siginfo_t *info, void *context)
{
    if (signal != SIGSEGV) _exit(1);
    fault_code = info->si_code;
    signal_address = (uintptr_t)info->si_addr;
    context_address = ((ucontext_t *)context)->uc_mcontext.fault_address;
    siglongjmp(fault_return, 1);
}

static void expect_fault(void *address, int code, int expose)
{
    struct sigaction action = {.sa_sigaction = on_fault,
        .sa_flags = SA_SIGINFO | (expose ? SA_EXPOSE_TAGBITS | SA_UNSUPPORTED : 0)};
    CHECK(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGSEGV, &action, NULL) == 0);
    CHECK(sigaction(SIGSEGV, NULL, &action) == 0 && !(action.sa_flags & SA_UNSUPPORTED));
    CHECK(!!(action.sa_flags & SA_EXPOSE_TAGBITS) == expose);
    if (!sigsetjmp(fault_return, 1)) {
        (void)load(tag(address));
        CHECK(0);
    }
    CHECK(fault_code == code && context_address == (uintptr_t)address);
    CHECK(signal_address == (uintptr_t)(expose ? tag(address) : address));
}

static void address_space_operations(unsigned char *mapping)
{
    unsigned char residency[2];
    CHECK(mincore(tag(mapping), 2 * page, residency) == 0 && (residency[0] & residency[1] & 1));
    CHECK(mlock(tag(mapping), page) == 0 && munlock(tag(mapping), page) == 0);
    CHECK(syscall(SYS_mlock2, tag(mapping), page, MLOCK_ONFAULT) == 0 && munlock(tag(mapping), page) == 0);
    CHECK(msync(tag(mapping), page, MS_SYNC) == 0);
    CHECK(madvise(tag(mapping + page), page, MADV_DONTNEED) == 0 && load(tag(mapping + page + 1)) == 0);
    void *invalid = (void *)((uintptr_t)mapping | (UINT64_C(1) << 55));
    CHECK(mprotect(invalid, page, PROT_NONE) == -1 && load(mapping + 17) == 0x5a);
    record("existing-address-space-ranges");

    CHECK(mprotect(tag(mapping), page, PROT_NONE) == 0);
    expect_fault(mapping + 17, SEGV_ACCERR, 0);
    expect_fault(mapping + 17, SEGV_ACCERR, 1);
    CHECK(mprotect(tag(mapping), page, PROT_READ | PROT_WRITE) == 0 && load(tag(mapping + 17)) == 0x5a);
    record("permission-fault-and-tag-visibility");

    CHECK(munmap(tag(mapping), 2 * page) == 0);
    expect_fault(mapping + 17, SEGV_MAPERR, 1);
    record("unmapped-fault-and-tag-visibility");
}

static void relocations_and_copy_default(void)
{
    void *source = map_private(page);
    void *target = map_private(page);
    store(tag(source), 0x6b);
    store(target, 0x28);
    CHECK(mremap(tag(source), page, page, MREMAP_MAYMOVE | MREMAP_FIXED, tag(target)) == MAP_FAILED);
    CHECK(load(source) == 0x6b && load(target) == 0x28);
    CHECK(mmap(tag(target), page, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED);
    CHECK(load(target) == 0x28);
    CHECK(mremap(tag(source), page, page, MREMAP_MAYMOVE | MREMAP_FIXED, target) == target);
    CHECK(load(tag(target)) == 0x6b);
    void *current_break = (void *)syscall(SYS_brk, 0);
    CHECK((void *)syscall(SYS_brk, tag(current_break)) == current_break);
    record("relocation-source-and-untagged-destinations");

    int pipe_fds[2];
    CHECK(pipe(pipe_fds) == 0);
    CHECK(write(pipe_fds[1], tag(target), 1) == -1 && errno == EFAULT);
    CHECK(write(pipe_fds[1], target, 1) == 1);
    CHECK(read(pipe_fds[0], tag(target), 1) == -1 && errno == EFAULT);
    char byte;
    CHECK(read(pipe_fds[0], &byte, 1) == 1 && byte == 0x6b);
    CHECK(close(pipe_fds[0]) == 0 && close(pipe_fds[1]) == 0 && munmap(target, page) == 0);
    record("default-user-copy-policy");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    page = (size_t)sysconf(_SC_PAGESIZE);
    CHECK(page == 4096);
    void *mapping = map_private(2 * page);
    direct_access(mapping);
    address_space_operations(mapping);
    relocations_and_copy_default();
    sync();
    printf("ABI END %u\n", records);
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
