#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <stdint.h>
#include <signal.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "VDSO TIME FAIL %d: %s\n", __LINE__, #condition); exit(1); \
} } while (0)

#if defined(__aarch64__)
#define ENTRY(name) "__kernel_" #name
#define VERSION "LINUX_2.6.39"
#else
#define ENTRY(name) "__vdso_" #name
#ifdef __riscv
#define VERSION "LINUX_4.15"
#else
#define VERSION "LINUX_5.10"
#endif
#endif

static const Elf64_Ehdr *image;
static void *symbol(const char *name)
{
    uintptr_t base = (uintptr_t)image;
    const Elf64_Phdr *ph = (const void *)(base + image->e_phoff);
    const Elf64_Dyn *dyn = NULL;
    const Elf64_Sym *syms = NULL;
    const char *names = NULL;
    const uint32_t *hash = NULL;
    const Elf64_Half *versions = NULL;
    const Elf64_Verdef *def = NULL;
    for (unsigned i = 0; i < image->e_phnum; i++)
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const void *)(base + ph[i].p_vaddr);
    CHECK(dyn);
    for (; dyn->d_tag != DT_NULL; dyn++) switch (dyn->d_tag) {
    case DT_SYMTAB: syms = (const void *)(base + dyn->d_un.d_ptr); break;
    case DT_STRTAB: names = (const void *)(base + dyn->d_un.d_ptr); break;
    case DT_HASH: hash = (const void *)(base + dyn->d_un.d_ptr); break;
    case DT_VERSYM: versions = (const void *)(base + dyn->d_un.d_ptr); break;
    case DT_VERDEF: def = (const void *)(base + dyn->d_un.d_ptr); break;
    }
    CHECK(syms && names && hash && versions && def);
    for (uint32_t i = 1; i < hash[1]; i++) {
        if (strcmp(names + syms[i].st_name, name)) continue;
        while (def->vd_ndx != (versions[i] & 0x7fff) && def->vd_next)
            def = (const void *)((uintptr_t)def + def->vd_next);
        CHECK(def->vd_ndx == (versions[i] & 0x7fff));
        const Elf64_Verdaux *aux = (const void *)((uintptr_t)def + def->vd_aux);
        CHECK(!strcmp(names + aux->vda_name, VERSION));
        return (void *)(base + syms[i].st_value);
    }
    CHECK(!"missing symbol");
    return NULL;
}

static int64_t ns(struct timespec value)
{ return value.tv_sec * INT64_C(1000000000) + value.tv_nsec; }

static volatile sig_atomic_t handled;
static void on_signal(int sig) { handled = sig; }

static void processor_checks(void)
{
#if defined(__riscv) || defined(__loongarch__)
    int (*getcpu)(unsigned *, unsigned *, void *) = symbol(ENTRY(getcpu));
    cpu_set_t saved, mask;
    CHECK(!sched_getaffinity(0, sizeof(saved), &saved));
    for (unsigned i = 0; i < CPU_SETSIZE; i++) {
        if (!CPU_ISSET(i, &saved)) continue;
        CPU_ZERO(&mask);
        CPU_SET(i, &mask);
        CHECK(!sched_setaffinity(0, sizeof(mask), &mask));
        unsigned cpu = ~0U, node = ~0U;
        CHECK(!getcpu(&cpu, &node, NULL) && cpu == i && !node);
    }
    CHECK(!sched_setaffinity(0, sizeof(saved), &saved));
#endif
#ifdef __riscv
    struct pair { int64_t key; uint64_t value; } user[13], kernel[13];
    int (*probe)(struct pair *, size_t, size_t, unsigned long *, unsigned) =
        symbol(ENTRY(riscv_hwprobe));
    for (int i = 0; i < 13; ++i)
        kernel[i] = user[i] = (struct pair){i > 10 ? 1000 + i : i, 42};
    CHECK(!syscall(258, kernel, 13, 0, NULL, 0));
    CHECK(!probe(user, 13, 0, NULL, 0) && !memcmp(user, kernel, sizeof(user)));
    unsigned long a = 0, b = 0;
    CHECK(!syscall(258, &kernel[3], 1, sizeof(a), &a, 1));
    CHECK(!probe(&user[3], 1, sizeof(b), &b, 1) && a && b == a);
    CHECK(probe(user, 1, 0, NULL, 1) == -EINVAL);
    int (*flush)(void *, void *, unsigned long) = symbol(ENTRY(flush_icache));
    CHECK(!flush(NULL, NULL, 0) && !flush(NULL, NULL, 1));
    CHECK(flush(NULL, NULL, 2) == -EINVAL);
#endif
}

static void random_checks(size_t page)
{
    long (*get)(void *, size_t, unsigned, void *, size_t) = symbol(ENTRY(getrandom));
    uint32_t params[16];
    memset(params, 0xa5, sizeof(params));
    CHECK(!get(NULL, 0, 0, params, SIZE_MAX));
    CHECK(params[0] && params[0] <= page && params[1] == 3 && params[2] == 0x28);
    for (unsigned i = 3; i < 16; i++) CHECK(!params[i]);
    unsigned char *state = mmap(NULL, page, params[1], params[2], -1, 0);
    CHECK(state != MAP_FAILED);
    CHECK(madvise(state, page, MADV_KEEPONFORK) == -1 && errno == EINVAL);
    CHECK(madvise(state, page, MADV_DODUMP) == -1 && errno == EINVAL);
    unsigned char bytes[32];
    CHECK(get(bytes, 8, 1, state + page - 8, params[0]) == -EFAULT);
    CHECK(get(bytes, 8, ~0U, state, params[0]) == -EINVAL);
    long n = get(bytes, sizeof(bytes), 1, state, params[0]);
    CHECK(n == (long)sizeof(bytes) || (n == -EAGAIN &&
        syscall(SYS_getrandom, bytes, sizeof(bytes), 1) == -1 && errno == EAGAIN));
    if (n > 0) {
        /* Exercise both block generation and a partial batch on this private
         * test page. Keep its current seed generation, substitute a known
         * key and consume the zero-key, zero-counter ChaCha20 vector. */
        struct layout {
            unsigned char batch[96], key[32];
            uint64_t generation;
            unsigned char pos, busy;
        } *local = (void *)state;
        static const unsigned char expected[] = {
            0x76,0xb8,0xe0,0xad,0xa0,0xf1,0x3d,0x90,0x40,0x5d,0x6a,0xe5,0x53,0x86,0xbd,0x28,
            0xbd,0xd2,0x19,0xb8,0xa0,0x8d,0xed,0x1a,0xa8,0x36,0xef,0xcc,0x8b,0x77,0x0d,0xc7,
            0xda,0x41,0x59,0x7c,0x51,0x57,0x48,0x8d,0x77,0x24,0xe0,0x3f,0xb8,0xd8,0x4a,0x37,
            0x6a,0x43,0xb8,0xf4,0x15,0x18,0xa1,0x1c,0xc3,0x87,0xb6,0x69,0xb2,0xee,0x65,0x86
        };
        _Alignas(8) unsigned char output[128];
        CHECK(params[0] == sizeof(*local) && local->generation);
        memset(local->key, 0, sizeof(local->key));
        local->pos = sizeof(local->batch);
        CHECK(get(output, sizeof(output), 1, state, params[0]) == 128);
        CHECK(!memcmp(output, expected, 64) && output[64] == 0x9f && output[65] == 0x07);
        memset(local->key, 0, sizeof(local->key));
        local->pos = sizeof(local->batch);
        CHECK(get(output + 1, 37, 1, state, params[0]) == 37);
        CHECK(get(output + 38, 27, 1, state, params[0]) == 27);
        CHECK(!memcmp(output + 1, expected, 64));
        for (unsigned i = 0; i < 64; ++i) CHECK(!local->batch[i]);
    }
    state[page-1] = 0xa5;
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (size_t i = 0; i < page; i++) if (state[i]) _exit(2);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && !status && state[page-1] == 0xa5);
    CHECK(!madvise(state, page, MADV_DONTNEED) && !state[page-1]);
    CHECK(!munmap(state, page));
}

static void crossing_result(size_t page)
{
    unsigned char *p = mmap(NULL, page * 2, PROT_READ | PROT_WRITE,
                            MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    struct timespec *result = (void *)(p + page - 8);
    CHECK(!syscall(SYS_clock_getres, CLOCK_MONOTONIC, result) && result->tv_nsec == 1);
    CHECK(!madvise(p + page, page, MADV_DONTNEED));
    CHECK(!syscall(SYS_clock_getres, CLOCK_THREAD_CPUTIME_ID, result) && result->tv_nsec == 1);
    CHECK(!mprotect(p + page, page, PROT_NONE));
    result->tv_sec = 123;
    CHECK(syscall(SYS_clock_getres, CLOCK_MONOTONIC, result) == -1 &&
          errno == EFAULT && !result->tv_sec);
    CHECK(!munmap(p, page * 2));
}

int main(void)
{
    image = (const void *)getauxval(AT_SYSINFO_EHDR);
    CHECK(image && !memcmp(image->e_ident, ELFMAG, SELFMAG) && image->e_type == ET_DYN);
    int (*get)(clockid_t, struct timespec *) = symbol(ENTRY(clock_gettime));
    int (*res)(clockid_t, struct timespec *) = symbol(ENTRY(clock_getres));
    int (*wall)(struct timeval *, struct timezone *) = symbol(ENTRY(gettimeofday));
    CHECK(symbol(ENTRY(rt_sigreturn)));
    const clockid_t clocks[] = {CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW,
        CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_BOOTTIME, CLOCK_TAI};
    for (unsigned i = 0; i < sizeof(clocks) / sizeof(clocks[0]); i++) {
        struct timespec first, sample, last, expected;
        CHECK(syscall(SYS_clock_gettime, clocks[i], &first) == 0);
        CHECK(get(clocks[i], &sample) == 0);
        CHECK(syscall(SYS_clock_gettime, clocks[i], &last) == 0);
        CHECK(ns(first) <= ns(sample) && ns(sample) <= ns(last));
        CHECK(syscall(SYS_clock_getres, clocks[i], &expected) == 0);
        CHECK(res(clocks[i], &sample) == 0 && ns(sample) == ns(expected));
        CHECK(res(clocks[i], NULL) == 0);
    }
    CHECK(get(-1, &(struct timespec){0}) < 0);
    struct timespec before_self, encoded_self, after_self;
    CHECK(!syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &before_self));
    CHECK(!syscall(SYS_clock_gettime, -2, &encoded_self));
    CHECK(!syscall(SYS_clock_gettime, CLOCK_THREAD_CPUTIME_ID, &after_self));
    CHECK(ns(before_self) <= ns(encoded_self) && ns(encoded_self) <= ns(after_self));
    /* BoarOS has no suspend: BOOTTIME and MONOTONIC share the same origin.
     * Bracket reads rather than assuming successive queries have equal values. */
    struct timespec before_boot, boot, after_boot, resolution;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &before_boot));
    CHECK(!clock_gettime(CLOCK_BOOTTIME, &boot));
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &after_boot));
    CHECK(ns(before_boot) <= ns(boot) && ns(boot) <= ns(after_boot));
    CHECK(!clock_getres(CLOCK_BOOTTIME, &resolution));
    CHECK(resolution.tv_sec == 0 && resolution.tv_nsec == 1);
    CHECK(!syscall(SYS_clock_getres, CLOCK_BOOTTIME, NULL));
    CHECK(syscall(SYS_clock_gettime, CLOCK_BOOTTIME, (void *)1) == -1 && errno == EFAULT);
    CHECK(syscall(SYS_clock_getres, CLOCK_BOOTTIME, (void *)1) == -1 && errno == EFAULT);
    struct timeval now;
    struct timezone zone = {1, 1};
    CHECK(wall(&now, &zone) == 0 && now.tv_usec >= 0 && now.tv_usec < 1000000);
    CHECK(!zone.tz_minuteswest && !zone.tz_dsttime);

    size_t page = getauxval(AT_PAGESZ);
    processor_checks();
    random_checks(page);
    crossing_result(page);
    void *data = (void *)((uintptr_t)image + page);
    CHECK(mprotect(data, page, PROT_READ | PROT_WRITE) == -1);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        struct timespec before, after, delay = {.tv_nsec = 40000000};
        CHECK(!get(CLOCK_MONOTONIC_COARSE, &before));
        CHECK(madvise((void *)image, page, MADV_DONTNEED) == 0);
        CHECK(madvise(data, page, MADV_DONTNEED) == 0);
        CHECK(nanosleep(&delay, NULL) == 0);
        CHECK(!get(CLOCK_MONOTONIC_COARSE, &after) && ns(after) > ns(before));
        struct sigaction action = {.sa_handler = on_signal};
        CHECK(sigaction(SIGUSR1, &action, NULL) == 0);
        CHECK(raise(SIGUSR1) == 0 && handled == SIGUSR1);
        _exit(0);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("VDSO TIME PASS");
    return 0;
}
