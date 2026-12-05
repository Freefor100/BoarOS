#define _GNU_SOURCE
#include <errno.h>
#include <elf.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/io_uring.h>
#include <linux/userfaultfd.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/uio.h>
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

static void expect_child(pid_t child)
{
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static long control(unsigned option, uint64_t value)
{
    return prctl(option, value, 0UL, 0UL, 0UL);
}

static void *thread_policy(void *unused)
{
    (void)unused;
    CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == PR_TAGGED_ADDR_ENABLE);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, 0) == 0);
    struct stat data;
    CHECK(stat(tag("/init"), &data) == -1 && errno == EFAULT);
    return NULL;
}

static void opt_in(void)
{
    CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == 0);
    CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 1) == -1 && errno == EINVAL);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, UINT64_C(1) << 32) == -1 && errno == EINVAL);
    CHECK(prctl(PR_SET_TAGGED_ADDR_CTRL, 1UL, 0UL, 1UL, 0UL) == -1 && errno == EINVAL);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE) == 0);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, thread_policy, NULL) == 0 && pthread_join(thread, NULL) == 0);
    CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == PR_TAGGED_ADDR_ENABLE);

    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == PR_TAGGED_ADDR_ENABLE);
        execl(tag("/init"), "/init", "after-exec", NULL);
        _exit(1);
    }
    expect_child(child);
    record("opt-in-thread-fork-exec");
}

static void ptrace_control(void)
{
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(control(PR_SET_TAGGED_ADDR_CTRL, 0) == 0);
        CHECK(ptrace(PTRACE_TRACEME, 0, NULL, NULL) == 0 && raise(SIGSTOP) == 0);
        struct stat data;
        CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == PR_TAGGED_ADDR_ENABLE);
        CHECK(stat(tag("/init"), tag(&data)) == 0);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSTOPPED(status));
    uint64_t words[2] = {UINT64_MAX, UINT64_MAX};
    struct iovec iov = {tag(&words[0]), sizeof(words)};
    CHECK(ptrace(PTRACE_GETREGSET, child, NT_ARM_TAGGED_ADDR_CTRL, tag(&iov)) == 0);
    CHECK(iov.iov_len == sizeof(words[0]) && words[0] == 0 && words[1] == UINT64_MAX);
    words[0] = 2;
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_TAGGED_ADDR_CTRL, &iov) == -1 && errno == EINVAL);
    words[0] = PR_TAGGED_ADDR_ENABLE;
    CHECK(ptrace(PTRACE_SETREGSET, child, NT_ARM_TAGGED_ADDR_CTRL, &iov) == 0);
    CHECK(ptrace(PTRACE_CONT, child, NULL, NULL) == 0);
    expect_child(child);
    record("ptrace-thread-control");
}

static void global_policy(void)
{
    const char *name = "/proc/sys/abi/tagged_addr_disabled";
    CHECK(mkdir("/proc", 0755) == 0 || errno == EEXIST);
    CHECK(mount("proc", "/proc", "proc", 0, NULL) == 0);
    int fd = open(tag(name), O_RDWR);
    char state[2];
    CHECK(fd >= 0 && read(fd, state, sizeof(state)) == sizeof(state) && state[0] == '0');
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && write(fd, "2\n", 2) == -1 && errno == EINVAL);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && write(fd, "1\n", 2) == 2);
    CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == PR_TAGGED_ADDR_ENABLE);
    struct stat data;
    CHECK(stat(tag("/init"), tag(&data)) == 0);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, 0) == 0);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE) == -1 && errno == EINVAL);
    CHECK(stat(tag("/init"), &data) == -1 && errno == EFAULT);
    CHECK(lseek(fd, 0, SEEK_SET) == 0 && write(fd, "0\n", 2) == 2 && close(fd) == 0);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE) == 0);
    record("global-opt-in-gate");
}

static void buffer_operations(void)
{
    char *buffer = map_private(2 * page);
    char *cross_page = buffer + page - 1;
    int ends[2];
    CHECK(pipe(ends) == 0 && write(ends[1], tag("abc"), 3) == 3);
    CHECK(read(ends[0], tag(cross_page), 3) == 3 && !memcmp(cross_page, "abc", 3));
    struct iovec vector[2] = {{tag(cross_page), 1}, {tag(cross_page + 1), 2}};
    CHECK(writev(ends[1], tag(vector), 2) == 3);
    memset(cross_page, 0, 3);
    CHECK(readv(ends[0], tag(vector), 2) == 3 && !memcmp(cross_page, "abc", 3));
    CHECK(close(ends[0]) == 0 && close(ends[1]) == 0);
    int fd = open(tag("/tagged-data"), O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0 && pwrite(fd, tag(cross_page), 3, 0) == 3);
    memset(cross_page, 0, 3);
    CHECK(pread(fd, tag(cross_page), 3, 0) == 3 && !memcmp(cross_page, "abc", 3));
    CHECK(close(fd) == 0 && unlink(tag("/tagged-data")) == 0);
    CHECK(munmap(buffer, 2 * page) == 0);
    record("tagged-buffers-and-vectors");
}

static volatile uintptr_t handler_sp;

static void on_altstack(int signal)
{
    if (signal != SIGUSR1) _exit(1);
    uintptr_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    handler_sp = sp;
}

static void alternate_stack(void)
{
    size_t length = 16 * page;
    void *stack = map_private(length);
    stack_t alternate = {.ss_sp = tag(stack), .ss_size = length};
    struct sigaction action = {.sa_handler = on_altstack, .sa_flags = SA_ONSTACK};
    CHECK(sigaltstack(tag(&alternate), NULL) == 0 && sigemptyset(&action.sa_mask) == 0);
    CHECK(sigaction(SIGUSR1, tag(&action), NULL) == 0 && raise(SIGUSR1) == 0);
    CHECK(handler_sp >= (uintptr_t)tag(stack) && handler_sp - (uintptr_t)tag(stack) < length);
    alternate = (stack_t){.ss_flags = SS_DISABLE};
    CHECK(sigaltstack(tag(&alternate), NULL) == 0 && munmap(stack, length) == 0);
    record("tagged-alternate-stack-and-return");
}

static void remote_and_futex(void)
{
    unsigned *remote = map_private(page);
    *remote = 19;
    CHECK(syscall(SYS_futex, tag(remote), FUTEX_WAIT_PRIVATE, 18, NULL, NULL, 0) == -1 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, tag(remote), FUTEX_WAIT, 18, NULL, NULL, 0) == -1 && errno == EAGAIN);
    record("tagged-futex-value-access");

    int ends[2];
    CHECK(pipe(ends) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        char byte;
        CHECK(close(ends[1]) == 0 && read(ends[0], &byte, 1) == 1 && *remote == 22);
        _exit(0);
    }
    CHECK(close(ends[0]) == 0);
    unsigned value = 0;
    struct iovec local = {tag(&value), sizeof(value)}, target = {tag(remote), sizeof(*remote)};
    CHECK(process_vm_readv(child, tag(&local), 1, tag(&target), 1, 0) == sizeof(value) && value == 19);
    value = 22;
    CHECK(process_vm_writev(child, tag(&local), 1, tag(&target), 1, 0) == sizeof(value));
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, 0) == 0);
    CHECK(process_vm_readv(child, &local, 1, &target, 1, 0) == -1 && errno == EFAULT);
    local.iov_base = &value;
    CHECK(process_vm_readv(child, &local, 1, &target, 1, 0) == sizeof(value) && value == 22);
    CHECK(control(PR_SET_TAGGED_ADDR_CTRL, PR_TAGGED_ADDR_ENABLE) == 0);
    CHECK(write(ends[1], "x", 1) == 1 && close(ends[1]) == 0);
    expect_child(child);
    CHECK(*remote == 19 && munmap(remote, page) == 0);
    record("tagged-remote-vectors");
}

static void queued_buffers(void)
{
    struct io_uring_params params = {0};
    int ring = syscall(SYS_io_uring_setup, 2, tag(&params));
    CHECK(ring >= 0 && (params.features & IORING_FEAT_SINGLE_MMAP));
    size_t sq_size = params.sq_off.array + params.sq_entries * sizeof(unsigned);
    size_t cq_size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    size_t length = sq_size > cq_size ? sq_size : cq_size;
    char *queues = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQ_RING);
    size_t sqe_length = params.sq_entries * sizeof(struct io_uring_sqe);
    struct io_uring_sqe *sqes = mmap(NULL, sqe_length, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQES);
    CHECK(queues != MAP_FAILED && sqes != MAP_FAILED);
    unsigned *tail = (void *)(queues + params.sq_off.tail);
    unsigned *array = (void *)(queues + params.sq_off.array);
    struct io_uring_cqe *cqes = (void *)(queues + params.cq_off.cqes);
    unsigned *cq_tail = (void *)(queues + params.cq_off.tail);

    int fd = open("/init", O_RDONLY);
    char *buffer = map_private(page);
    struct iovec iov = {tag(buffer), page};
    CHECK(fd >= 0 && syscall(SYS_io_uring_register, ring, IORING_REGISTER_BUFFERS, tag(&iov), 1) == 0);
    sqes[0] = (struct io_uring_sqe){.opcode = IORING_OP_READ, .flags = IOSQE_ASYNC, .fd = fd,
        .addr = (uintptr_t)tag(buffer), .len = 4, .user_data = 1};
    sqes[1] = (struct io_uring_sqe){.opcode = IORING_OP_READ_FIXED, .flags = IOSQE_ASYNC, .fd = fd,
        .addr = (uintptr_t)tag(buffer + 16), .len = 4, .user_data = 2};
    array[0] = 0;
    array[1] = 1;
    __atomic_store_n(tail, 2, __ATOMIC_RELEASE);
    CHECK(syscall(SYS_io_uring_enter, ring, 2, 2, IORING_ENTER_GETEVENTS, NULL, 0) == 2);
    CHECK(__atomic_load_n(cq_tail, __ATOMIC_ACQUIRE) == 2 && cqes[0].res == 4 && cqes[1].res == 4);
    CHECK(!memcmp(buffer, ELFMAG, SELFMAG) && !memcmp(buffer + 16, ELFMAG, SELFMAG));
    CHECK(close(fd) == 0 && close(ring) == 0);
    CHECK(munmap(queues, length) == 0 && munmap(sqes, sqe_length) == 0 && munmap(buffer, page) == 0);
    record("async-and-registered-buffers");
}

static void fault_range_exceptions(void)
{
    void *source = map_private(page), *destination = map_private(page);
    store(source, 0x32);
    int fd = syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
    struct uffdio_api api = {.api = UFFD_API};
    CHECK(fd >= 0 && ioctl(fd, UFFDIO_API, tag(&api)) == 0);
    struct uffdio_register request = {.range = {(uintptr_t)tag(destination), page}, .mode = UFFDIO_REGISTER_MODE_MISSING};
    CHECK(ioctl(fd, UFFDIO_REGISTER, tag(&request)) == -1 && errno == EINVAL);
    request.range.start = (uintptr_t)destination;
    CHECK(ioctl(fd, UFFDIO_REGISTER, tag(&request)) == 0);
    struct uffdio_copy copy = {.dst = (uintptr_t)tag(destination), .src = (uintptr_t)tag(source), .len = page};
    CHECK(ioctl(fd, UFFDIO_COPY, tag(&copy)) == -1 && errno == EINVAL);
    copy.dst = (uintptr_t)destination;
    CHECK(ioctl(fd, UFFDIO_COPY, tag(&copy)) == -1 && errno == EINVAL);
    copy.src = (uintptr_t)source;
    CHECK(ioctl(fd, UFFDIO_COPY, tag(&copy)) == 0 && copy.copy == (long long)page && load(destination) == 0x32);
    CHECK(close(fd) == 0 && munmap(source, page) == 0 && munmap(destination, page) == 0);
    record("userfaultfd-address-exceptions");
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {
        struct stat data;
        CHECK(control(PR_GET_TAGGED_ADDR_CTRL, 0) == 0);
        CHECK(stat(tag("/init"), &data) == -1 && errno == EFAULT);
        return 0;
    }
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("ABI BEGIN 1");
    page = (size_t)sysconf(_SC_PAGESIZE);
    CHECK(page == 4096);
    void *mapping = map_private(2 * page);
    direct_access(mapping);
    address_space_operations(mapping);
    relocations_and_copy_default();
    opt_in();
    ptrace_control();
    global_policy();
    buffer_operations();
    alternate_stack();
    remote_and_futex();
    queued_buffers();
    fault_range_exceptions();
    sync();
    printf("ABI END %u\n", records);
    CHECK(reboot(RB_POWER_OFF) == 0);
    return 0;
}
