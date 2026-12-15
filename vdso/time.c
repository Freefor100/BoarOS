#include <kernel/vdso.h>
#include <stddef.h>

#if defined(__aarch64__)
#define __vdso_clock_gettime __kernel_clock_gettime
#define __vdso_clock_getres __kernel_clock_getres
#define __vdso_gettimeofday __kernel_gettimeofday
#endif

struct vdso_timespec { int64_t seconds, nanoseconds; };
struct vdso_timeval { int64_t seconds, microseconds; };
struct vdso_timezone { int32_t minuteswest, dsttime; };

extern const struct kernel_vdso_data __boaros_vvar
    __attribute__((visibility("hidden")));

static inline uint64_t counter(void)
{
    uint64_t result;
#ifdef __riscv
    __asm__ volatile("fence rw,i\n\trdtime %0\n\tfence i,r" : "=r"(result) : : "memory");
#elif defined(__aarch64__)
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(result) :: "memory");
#else
    __asm__ volatile("dbar 0\n\trdtime.d %0, $zero\n\tdbar 0" : "=r"(result) : : "memory");
#endif
    return result;
}

static inline int syscall2(long number, long a, long b)
{
#if defined(__aarch64__)
    register long arg0 __asm__("x0") = a;
    register long arg1 __asm__("x1") = b;
    register long nr __asm__("x8") = number;
    __asm__ volatile("svc #0" : "+r"(arg0) : "r"(arg1), "r"(nr) : "memory", "cc");
#else
    register long arg0 __asm__("a0") = a;
    register long arg1 __asm__("a1") = b;
    register long nr __asm__("a7") = number;
#ifdef __riscv
    __asm__ volatile("ecall" : "+r"(arg0) : "r"(arg1), "r"(nr) : "memory");
#else
    __asm__ volatile("syscall 0" : "+r"(arg0) : "r"(arg1), "r"(nr) :
        "$t0", "$t1", "$t2", "$t3", "$t4", "$t5", "$t6", "$t7", "$t8", "memory");
#endif
#endif
    return (int)arg0;
}

/* Keep the original read path leaf-sized until clock control actually
 * installs an adjustment. A changing sequence retries the whole sample. */
static __attribute__((noinline)) uint64_t read_calibrated(const uint64_t *offset)
{
    for (;;) {
        uint32_t seq=__atomic_load_n(&__boaros_vvar.sequence,__ATOMIC_ACQUIRE);
        if (seq&1) continue;
        struct kernel_clock_epoch epoch;
        kernel_clock_load_epoch(&epoch,&__boaros_vvar.epoch);
        uint64_t mult=__atomic_load_n(&__boaros_vvar.multiplier,__ATOMIC_RELAXED);
        uint64_t wall=offset ? __atomic_load_n(offset,__ATOMIC_RELAXED) : 0;
        uint64_t sample=kernel_clock_mul_q32(counter(),mult);
        if (seq!=__atomic_load_n(&__boaros_vvar.sequence,__ATOMIC_RELAXED)) continue;
        return kernel_clock_apply(&epoch,sample)+wall;
    }
}

enum {
    REALTIME = 0, MONOTONIC = 1, RAW = 4, REALTIME_COARSE = 5,
    MONOTONIC_COARSE = 6, BOOTTIME = 7, TAI = 11,
};

static inline int supported(unsigned clock)
{
    const unsigned clocks = (1U << REALTIME) | (1U << MONOTONIC) | (1U << RAW) |
        (1U << REALTIME_COARSE) | (1U << MONOTONIC_COARSE) | (1U << BOOTTIME) | (1U << TAI);
    return clock <= TAI && ((clocks >> clock) & 1U);
}

/* Keep a single page base live across the sequence check. */
static inline const struct kernel_vdso_data *time_page(void)
{
    const struct kernel_vdso_data *v = &__boaros_vvar;
    __asm__("" : "+r"(v));
    return v;
}

static inline __attribute__((always_inline)) int read_fast(
    const struct kernel_vdso_data *v, const uint64_t *offset, uint64_t *ns)
{
    for (;;) {
        uint32_t seq = __atomic_load_n(&v->sequence, __ATOMIC_ACQUIRE);
        if (seq & 1) continue;
        uint64_t mult = __atomic_load_n(&v->fast_multiplier, __ATOMIC_RELAXED);
        if (__builtin_expect(!mult, 0)) return 0;
        uint64_t wall = offset ? __atomic_load_n(offset, __ATOMIC_RELAXED) : 0;
        uint64_t sample = counter();
        if (seq != __atomic_load_n(&v->sequence, __ATOMIC_RELAXED)) continue;
        *ns = kernel_clock_mul_q32(sample, mult) + wall;
        return 1;
    }
}

static inline int put_time(struct vdso_timespec *ts, uint64_t ns)
{
    ts->seconds = ns / UINT64_C(1000000000);
    ts->nanoseconds = ns % UINT64_C(1000000000);
    return 0;
}

static __attribute__((noinline)) int calibrated_time(int clock, struct vdso_timespec *ts,
                                                      const uint64_t *offset)
{
    if (!__atomic_load_n(&__boaros_vvar.multiplier, __ATOMIC_ACQUIRE))
        return syscall2(113, clock, (long)ts);
    return put_time(ts, read_calibrated(offset));
}

int __vdso_clock_gettime(int clock, struct vdso_timespec *ts)
{
    const struct kernel_vdso_data *v = time_page();
    const uint64_t *offset = NULL;
    if (!ts) return syscall2(113, clock, (long)ts);
    /* Coarse samples are published as complete scalar values. The raw
     * counter ratio is fixed at boot, even during a clock adjustment. */
    if (clock == REALTIME) offset = &v->boot_realtime_ns;
    else if (clock != MONOTONIC && clock != BOOTTIME) {
        if (clock == RAW) {
            uint64_t mult = __atomic_load_n(&v->multiplier, __ATOMIC_ACQUIRE);
            if (!mult) return syscall2(113, clock, (long)ts);
            return put_time(ts, kernel_clock_mul_q32(counter(), mult));
        }
        if (clock == MONOTONIC_COARSE)
            return put_time(ts, __atomic_load_n(&v->coarse_monotonic_ns, __ATOMIC_RELAXED));
        if (clock == REALTIME_COARSE)
            return put_time(ts, __atomic_load_n(&v->coarse_realtime_ns, __ATOMIC_RELAXED));
        if (clock == TAI) offset = &v->boot_tai_ns;
        else return syscall2(113, clock, (long)ts);
    }
    uint64_t ns;
    if (!read_fast(v, offset, &ns)) return calibrated_time(clock, ts, offset);
    return put_time(ts, ns);
}

int __vdso_clock_getres(int clock, struct vdso_timespec *ts)
{
    if (!supported(clock))
        return syscall2(114, clock, (long)ts);
    if (ts) {
        if (!__atomic_load_n(&__boaros_vvar.multiplier, __ATOMIC_ACQUIRE))
            return syscall2(114, clock, (long)ts);
        ts->seconds = 0;
        ts->nanoseconds = clock == REALTIME_COARSE || clock == MONOTONIC_COARSE ?
            __boaros_vvar.coarse_resolution_ns : 1;
    }
    return 0;
}

int __vdso_gettimeofday(struct vdso_timeval *tv, struct vdso_timezone *tz)
{
    uint64_t ns;
    if (tv) {
        const struct kernel_vdso_data *v = time_page();
        if (!read_fast(v, &v->boot_realtime_ns, &ns)) {
            if (!__atomic_load_n(&v->multiplier, __ATOMIC_ACQUIRE))
                return syscall2(169, (long)tv, (long)tz);
            ns = read_calibrated(&v->boot_realtime_ns);
        }
        tv->seconds = ns / UINT64_C(1000000000);
        tv->microseconds = ns % UINT64_C(1000000000) / 1000U;
    }
    if (tz) for (;;) {
        uint32_t seq=__atomic_load_n(&__boaros_vvar.sequence,__ATOMIC_ACQUIRE);
        if (seq&1) continue;
        struct vdso_timezone value={
            __atomic_load_n(&__boaros_vvar.minuteswest,__ATOMIC_RELAXED),
            __atomic_load_n(&__boaros_vvar.dsttime,__ATOMIC_RELAXED)};
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (seq!=__atomic_load_n(&__boaros_vvar.sequence,__ATOMIC_RELAXED)) continue;
        *tz=value;break;
    }
    return 0;
}
