#ifndef DIFF_ABI_H
#define DIFF_ABI_H
#if defined(__loongarch__)
#define ABI_PAGE_SIZE 16384
#define ABI_TWO_PAGES_STRING "32768"
#define ABI_FOUR_PAGES_STRING "65536"
#else
#define ABI_PAGE_SIZE 4096
#define ABI_TWO_PAGES_STRING "8192"
#define ABI_FOUR_PAGES_STRING "16384"
#endif
#define ABI_STRING_(x) #x
#define ABI_STRING(x) ABI_STRING_(x)

#if defined(__aarch64__)
#define ABI_O_DIRECTORY 0x4000
#define ABI_O_NOFOLLOW 0x8000
#else
#define ABI_O_DIRECTORY 0x10000
#define ABI_O_NOFOLLOW 0x20000
#endif

struct abi_signal_action {
    unsigned long handler, flags;
#if defined(__aarch64__)
    unsigned long restorer;
#endif
    unsigned long mask;
};

#if defined(__aarch64__)
/* Linux arm64 ucontext_t and the reserved signal-context records. */
struct abi_arm64_ucontext {
    unsigned long flags, link;
    struct { unsigned long sp; int flags; unsigned long size; } stack;
    unsigned char signal_mask[128];
    _Alignas(16) unsigned long fault_address;
    unsigned long registers[31], sp, pc, pstate;
    _Alignas(16) unsigned char records[4096];
};
_Static_assert(__builtin_offsetof(struct abi_arm64_ucontext, pc) == 440, "arm64 signal PC");
_Static_assert(sizeof(struct abi_arm64_ucontext) == 4560, "arm64 ucontext size");
#endif

typedef unsigned long usize;
struct abi_iovec { void *base; usize length; };
struct abi_stat {
    unsigned long dev, ino;
    unsigned int mode, nlink, uid, gid;
    unsigned long rdev, pad;
    long size;
    int blksize, pad2;
    long blocks, atime;
    unsigned long atime_nsec;
    long mtime;
    unsigned long mtime_nsec;
    long ctime;
    unsigned long ctime_nsec;
    unsigned int unused[2];
};
long abi_call(long nr, long a, long b, long c, long d, long e, long f);
#define CALL(n,a,b,c,d,e,f) abi_call(n,(long)(a),(long)(b),(long)(c),(long)(d),(long)(e),(long)(f))
#define SC0(n) CALL(n,0,0,0,0,0,0)
#define SC1(n,a) CALL(n,a,0,0,0,0,0)
#define SC2(n,a,b) CALL(n,a,b,0,0,0,0)
#define SC3(n,a,b,c) CALL(n,a,b,c,0,0,0)
#define SC4(n,a,b,c,d) CALL(n,a,b,c,d,0,0)
#define SC5(n,a,b,c,d,e) CALL(n,a,b,c,d,e,0)
#define SC6(n,a,b,c,d,e,f) CALL(n,a,b,c,d,e,f)
long abi_open(const char *path, long flags);
long abi_size(long fd);
long abi_offset(long fd);
void abi_record(const char *id, long ret, long size, long offset, long signal,
                const void *data, usize length);
void abi_require_at(int condition, const char *file, unsigned line);
#define abi_require(condition) abi_require_at((condition), __FILE__, __LINE__)
void abi_exit(long code) __attribute__((noreturn));
void abi_selected_cases(void);
void abi_fault_count_cases(void);
void abi_sigreturn_cases(void);
void abi_boundary_cases(void);
void abi_exec_boundary_cases(void);
void abi_stack_boundary_cases(void);
void abi_mknod_cases(void);
void abi_proc_cases(void);
void abi_mremap_cases(void);
void abi_tmpfs_cases(void);
void abi_tmpfs_options_cases(void);
void abi_proc_exec_probe(void) __attribute__((noreturn));
void abi_script_probe(const unsigned long *sp);
void abi_script_cases(void);
void abi_child_tid_cases(void);
void abi_statx_cases(void);
void abi_truncate_cases(void);
void abi_timestamp_cases(void);
void abi_readv_cases(void);
void abi_link_cases(void);
void abi_hardlink_cases(void);
void abi_signal_wait_cases(void);
void abi_limit_cases(void);
void abi_capability_cases(void);
void abi_credentials_cases(void);
void abi_credential_consumer_cases(void);
void abi_fsize_cases(void);
void abi_fsize_exec_probe(void) __attribute__((noreturn));
void abi_core_limit_cases(void);
void abi_core_limit_exec_probe(void) __attribute__((noreturn));
void abi_device_cases(void);
void abi_sync_cases(void);
void abi_sync_anonymous_cases(void);
void abi_namespace_cases(void);
void abi_metadata_cases(void);
void abi_path_only_cases(void);
void abi_path_truncate_cases(void);
void abi_ownership_cases(void);
void abi_robust_cases(void);
void abi_shared_mapping_cases(void);
void abi_shared_file_mapping_cases(void);
void abi_shared_file_truncate_cases(void);
void abi_futex_shared_cases(void);
void abi_futex_bitset_cases(void);
void abi_futex2_cases(void);
void abi_file_lock_cases(void);
void abi_access_cases(void);
void abi_faccessat2_cases(void);
void abi_mode_cases(void);
void abi_socket_cases(void);
void abi_file_lock_exec_probe(unsigned mode) __attribute__((noreturn));
void abi_limit_exec_probe(void) __attribute__((noreturn));
void abi_coarse_cases(void);
void abi_random_cases(void);
void abi_session_cases(void);
void abi_session_exec_probe(const unsigned long *initial_stack);
void abi_sched_policy_cases(void);
void abi_sched_handoff_cases(void);
void abi_rt_controls_cases(void);
void abi_sched_stat_cases(void);
void abi_shm_cases(void);
void abi_environment_cases(void);
void abi_waitid_cases(void);
void abi_usage_cases(void);
void abi_cpu_clock_cases(void);
void abi_itimer_cases(void);
void abi_itimer_exec_probe(void) __attribute__((noreturn));
void abi_usage_exec_probe(const char *) __attribute__((noreturn));
#endif
