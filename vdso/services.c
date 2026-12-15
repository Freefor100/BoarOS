#include <kernel/vdso.h>
#include <stddef.h>

extern const struct kernel_vdso_data __boaros_vvar
    __attribute__((visibility("hidden")));

#ifdef __riscv
struct hwprobe_pair { int64_t key; uint64_t value; };

int __vdso_riscv_hwprobe(struct hwprobe_pair *pairs, size_t count, size_t bytes,
                         unsigned long *cpus, unsigned flags)
{
    if (flags || bytes || cpus || !__boaros_vvar.hwprobe_ready || (!pairs && count) ||
        ((uintptr_t)pairs & 7) || count > (UINTPTR_MAX - (uintptr_t)pairs) / sizeof(*pairs)) {
        register long a0 __asm__("a0") = (long)pairs;
        register long a1 __asm__("a1") = count;
        register long a2 __asm__("a2") = bytes;
        register long a3 __asm__("a3") = (long)cpus;
        register long a4 __asm__("a4") = flags;
        register long a7 __asm__("a7") = 258;
        __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a3), "r"(a4), "r"(a7) : "memory");
        return a0;
    }
    for (; count; --count, ++pairs) {
        uint64_t key = pairs->key;
        if (key < sizeof(__boaros_vvar.hwprobe) / sizeof(uint64_t))
            pairs->value = __boaros_vvar.hwprobe[key];
        else { pairs->key = -1; pairs->value = 0; }
    }
    return 0;
}

int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused)
{
    (void)unused;
    if (__boaros_vvar.online_cpus == 1) {
        if (cpu) *cpu = 0;
        if (node) *node = 0;
        return 0;
    }
    register long a0 __asm__("a0") = (long)cpu;
    register long a1 __asm__("a1") = (long)node;
    register long a7 __asm__("a7") = 168;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a7) : "memory");
    return a0;
}

int __vdso_flush_icache(void *start, void *end, unsigned long flags)
{
    /* A single online hart cannot migrate. Multiple harts need the
     * kernel's instruction generation even for a local flush. */
    if (__boaros_vvar.online_cpus == 1 && flags <= 1) {
        __asm__ volatile(".word 0x0000100f" ::: "memory"); /* fence.i */
        return 0;
    }
    register long a0 __asm__("a0") = (long)start;
    register long a1 __asm__("a1") = (long)end;
    register long a2 __asm__("a2") = flags;
    register long a7 __asm__("a7") = 259;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(a7) : "memory");
    return a0;
}
#elif defined(__loongarch__)
int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused)
{
    (void)unused;
    unsigned id;
    __asm__ volatile("rdtime.d $zero, %0" : "=r"(id) :: "memory");
    if (cpu) *cpu = id;
    if (node) *node = 0;
    return 0;
}
#endif

static inline long random_syscall(void *dst, size_t length, unsigned flags)
{
#if defined(__aarch64__)
    register long a0 __asm__("x0") = (long)dst;
    register long a1 __asm__("x1") = length;
    register long a2 __asm__("x2") = flags;
    register long nr __asm__("x8") = 278;
    __asm__ volatile("svc #0" : "+r"(a0) : "r"(a1), "r"(a2), "r"(nr) : "memory", "cc");
#else
    register long a0 __asm__("a0") = (long)dst;
    register long a1 __asm__("a1") = length;
    register long a2 __asm__("a2") = flags;
    register long nr __asm__("a7") = 278;
#ifdef __riscv
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a1), "r"(a2), "r"(nr) : "memory");
#else
    __asm__ volatile("syscall 0" : "+r"(a0) : "r"(a1), "r"(a2), "r"(nr) :
        "$t0", "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7", "$t8", "memory");
#endif
#endif
    return a0;
}

/* Linux lib/vdso/getrandom.c uses two ChaCha20 blocks to replace the key
 * and supply the following short calls. Only the block counter may be
 * spilled. Key material lives in the caller's private, droppable page. */
struct random_state {
    unsigned char bytes[96];
    uint32_t key[8];
    uint64_t generation;
    unsigned char pos, busy;
};

void vdso_chacha_blocks(void *, const uint32_t *, uint64_t *, size_t)
    __attribute__((visibility("hidden")));

#ifdef __aarch64__
#define __vdso_getrandom __kernel_getrandom
#endif
long __vdso_getrandom(void *dst, size_t length, unsigned flags, void *opaque, size_t size)
{
    struct random_state *state = opaque;
    if (!dst && !length && !flags && size == SIZE_MAX) {
        uint32_t *params = opaque;
        params[0] = sizeof(*state);
        params[1] = 3; /* PROT_READ | PROT_WRITE */
        params[2] = 0x28; /* MAP_ANONYMOUS | MAP_DROPPABLE */
        for (unsigned i = 3; i < 16; ++i) params[i] = 0;
        return 0;
    }
    const unsigned page = 1U << BOAROS_PAGE_SHIFT;
    if (((uintptr_t)opaque & (page - 1)) > page - sizeof(*state)) return -14;
    if (!opaque || ((uintptr_t)opaque & 7) || size != sizeof(*state) || !dst ||
        !length || length > (0x7fffffffU & ~(page-1U)) || (flags & ~3U))
        return random_syscall(dst, length, flags);
    uint64_t generation = __atomic_load_n(&__boaros_vvar.random_generation, __ATOMIC_ACQUIRE);
    if (!generation || generation == UINT64_MAX || __atomic_load_n(&state->busy, __ATOMIC_RELAXED))
        return random_syscall(dst, length, flags);
    __atomic_store_n(&state->busy, 1, __ATOMIC_RELAXED);
    if (__atomic_load_n(&state->generation, __ATOMIC_RELAXED) != generation) {
        /* Discard can clear both the page and its signal reentrancy guard.
         * Publish the key only if the pending marker survived the seed copy.
         * A handler observing that marker must not use a half-filled key. */
        uint64_t pending = UINT64_MAX;
        __atomic_store_n(&state->generation, pending, __ATOMIC_RELAXED);
        if (random_syscall(state->key, sizeof(state->key), 0) != sizeof(state->key) ||
            !__atomic_load_n(&state->busy, __ATOMIC_RELAXED) ||
            !__atomic_compare_exchange_n(&state->generation, &pending, generation, 0,
                                         __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            goto retry;
        state->pos = sizeof(state->bytes);
    }
    uint64_t counter = 0;
    size_t left = length;
    unsigned char *out = dst;
    for (;;) {
        unsigned pos = state->pos;
        if (pos > sizeof(state->bytes)) goto retry;
        size_t n = sizeof(state->bytes) - pos;
        if (left < n) n = left;
        if (!(((uintptr_t)out | pos | n) & 7U)) {
            typedef uint64_t word __attribute__((may_alias));
            volatile word *source = (volatile word *)&state->bytes[pos];
            for (unsigned i = 0; i < n / sizeof(word); ++i) {
                ((word *)out)[i] = source[i];
                source[i] = 0;
            }
        } else {
            volatile unsigned char *source = state->bytes + pos;
            for (unsigned i = 0; i < n; ++i) {
                out[i] = source[i];
                source[i] = 0;
            }
        }
        state->pos = pos + n;
        if (!(left -= n)) break;
        out += n;
        /* Word stores on RV and LA require alignment. Unaligned callers
         * can always consume the next buffer through the byte loop. */
        size_t blocks = left / 64;
        if (blocks && !((uintptr_t)out & 3U)) {
            vdso_chacha_blocks(out, state->key, &counter, blocks);
            out += blocks * 64;
            left -= blocks * 64;
        }
        vdso_chacha_blocks(state, state->key, &counter, 2);
        state->pos = 0;
        if (!left) break;
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&state->busy, __ATOMIC_RELAXED) &&
        __atomic_load_n(&state->generation, __ATOMIC_RELAXED) == generation &&
        __atomic_load_n(&__boaros_vvar.random_generation, __ATOMIC_ACQUIRE) == generation) {
        __atomic_store_n(&state->busy, 0, __ATOMIC_RELEASE);
        return length;
    }
retry:
    __atomic_store_n(&state->generation, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&state->busy, 0, __ATOMIC_RELEASE);
    return random_syscall(dst, length, flags);
}
