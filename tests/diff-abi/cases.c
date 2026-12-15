#include "abi.h"
#include "../common/raw_syscall.h"

static unsigned records;
static char line[2048];
static usize used;
long abi_call(long nr, long a, long b, long c, long d, long e, long f)
{
#if defined(__loongarch__)
    /* Linux LA clone是parent/child/TLS；公共案例接口采用RV parent/TLS/child。 */
    if(nr==220)return test_syscall6(nr,a,b,c,e,d,f);
#endif
    return test_syscall6(nr,a,b,c,d,e,f);
}
void abi_exit(long code) { SC1(93, code); for (;;) {} }
void *memset(void *dst, int val, usize n)
{
    unsigned char *d = dst;
    for (usize i = 0; i < n; i++) d[i] = (unsigned char)val;
    return dst;
}
void abi_require_at(int condition, const char *file, unsigned source_line)
{
    if (!condition) {
        char error[160];
        usize n = 0;
        const char *prefix = "ABI ERROR setup ";
        while (*prefix) error[n++] = *prefix++;
        while (*file && n < 120) error[n++] = *file++;
        error[n++] = ':';
        char digits[12]; unsigned used_digits = 0;
        do { digits[used_digits++] = '0' + source_line % 10; source_line /= 10; } while (source_line);
        while (used_digits) error[n++] = digits[--used_digits];
        error[n++] = '\n';
        SC3(64, 1, error, n);
        abi_exit(99);
    }
}
static void text(const char *s) { while (*s) line[used++] = *s++; }
static void number(long value)
{
    char digits[24]; unsigned n = 0;
    unsigned long magnitude = (unsigned long)value;
    if (value < 0) { line[used++] = '-'; magnitude = 0 - magnitude; }
    do { digits[n++] = '0' + magnitude % 10; magnitude /= 10; } while (magnitude);
    while (n) line[used++] = digits[--n];
}
static void flush(void)
{
    line[used++] = '\n';
    abi_require(SC3(64, 1, line, used) == (long)used);
    used = 0;
}
void abi_record(const char *id, long ret, long size, long offset, long signal,
                const void *data, usize length)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *bytes = data;
    abi_require(length <= 512);
    text("ABI "); text(id); text(" "); number(ret); text(" ");
    number(ret < 0 && ret >= -4095 ? -ret : 0);
    text(" "); number(size); text(" "); number(offset);
    text(" "); number(signal); text(" ");
    if (!length) text("-");
    for (usize i = 0; i < length; ++i) {
        line[used++] = hex[bytes[i] >> 4]; line[used++] = hex[bytes[i] & 15];
    }
    flush(); ++records;
}
long abi_open(const char *path, long flags) { return SC4(56, -100, path, flags, 0600); }
long abi_size(long fd)
{
    struct abi_stat st;
    long result = SC2(80, fd, &st);
    abi_require(result == 0);
    return st.size;
}
long abi_offset(long fd) { return SC3(62, fd, 0, 1); }
static void close_fd(long fd) { abi_require(SC1(57, fd) == 0); }
static void mode_cases(void)
{
    const char *names[3][4] = {
        {"rd.open", "rd.read", "rd.pread", "rd.mmap"},
        {"wr.open", "wr.read", "wr.pread", "wr.mmap"},
        {"rw.open", "rw.read", "rw.pread", "rw.mmap"}
    };
    for (long mode = 0; mode < 3; ++mode) {
        long fd = abi_open("/data", mode); unsigned char data[8];
        abi_record(names[mode][0], fd < 0 ? fd : 0, -1, -1, 0, 0, 0);
        abi_require(fd >= 0);
        long ret = SC3(63, fd, data, sizeof(data));
        abi_record(names[mode][1], ret, abi_size(fd), abi_offset(fd), 0, data, ret > 0 ? ret : 0);
        ret = SC4(67, fd, data, sizeof(data), 11);
        abi_record(names[mode][2], ret, abi_size(fd), abi_offset(fd), 0, data, ret > 0 ? ret : 0);
        long map = CALL(222, 0, ABI_PAGE_SIZE, 1, 2, fd, 0);
        abi_record(names[mode][3], map < 0 ? map : 0, abi_size(fd), abi_offset(fd), 0,
                   (void *)map, map >= 0 ? 8 : 0);
        if (map >= 0) abi_require(SC2(215, map, ABI_PAGE_SIZE) == 0);
        close_fd(fd);
    }
}
static void sparse_cases(void)
{
    long fd = abi_open("/sparse", 2 | 64 | 512); unsigned char data[80];
    abi_require(fd >= 0);
    abi_require(SC3(62, fd, 8195, 0) == 8195);
    long ret = SC3(64, fd, "end", 3);
    abi_record("sparse.write", ret, abi_size(fd), abi_offset(fd), 0, 0, 0);
    ret = SC4(67, fd, data, sizeof(data), 8150);
    abi_record("sparse.pread", ret, abi_size(fd), abi_offset(fd), 0, data, ret > 0 ? ret : 0);
    long map = CALL(222, 0, 4 * ABI_PAGE_SIZE, 1, 2, fd, 0);
    abi_require(map >= 0);
    abi_record("sparse.mmap", 0, abi_size(fd), abi_offset(fd), 0, (void *)(map + 8150), 80);
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (!child) { volatile unsigned char byte = *(volatile unsigned char *)(map + 3 * ABI_PAGE_SIZE); (void)byte; abi_exit(0); }
    int status = 0; abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("sparse.sigbus", 0, abi_size(fd), abi_offset(fd), status, 0, 0);
    abi_require(SC2(215, map, 4 * ABI_PAGE_SIZE) == 0); close_fd(fd);
}
static void partial_cases(void)
{
    static const int prefixes[] = {0, 1, 32, 63, 64, 65};
    static const char *names[4][6] = {
        {"write.0","write.1","write.32","write.63","write.64","write.65"},
        {"writev.0","writev.1","writev.32","writev.63","writev.64","writev.65"},
        {"append.0","append.1","append.32","append.63","append.64","append.65"},
        {"appendv.0","appendv.1","appendv.32","appendv.63","appendv.64","appendv.65"}
    };
    long map = CALL(222, 0, 2 * ABI_PAGE_SIZE, 3, 0x22, -1, 0);
    abi_require(map >= 0);
    abi_require(SC3(226, map + ABI_PAGE_SIZE, ABI_PAGE_SIZE, 0) == 0);
    for (int mode = 0; mode < 4; ++mode) for (int index = 0; index < 6; ++index) {
        int prefix = prefixes[index]; unsigned char *buf = (void *)(map + ABI_PAGE_SIZE - prefix);
        for (int j = 0; j < prefix; ++j) buf[j] = 'a' + (j % 26);
        long fd = abi_open("/partial", 2 | 64 | 512);
        abi_require(fd >= 0);
        abi_require(SC3(64, fd, "seed", 4) == 4);
        close_fd(fd);
        fd = abi_open("/partial", 2 | (mode >= 2 ? 1024 : 0));
        abi_require(fd >= 0);
        abi_require(SC3(62, fd, 1, 0) == 1);
        struct abi_iovec vector = {buf, (usize)prefix + 1};
        long ret = mode & 1 ? SC3(66, fd, &vector, 1) : SC3(64, fd, buf, prefix + 1);
        long offset = abi_offset(fd), size = abi_size(fd);
        unsigned char content[256]; long count = SC4(67, fd, content, sizeof(content), 0);
        abi_require(count >= 0);
        abi_record(names[mode][index], ret, size, offset, 0, content, count);
        close_fd(fd);
    }
    abi_require(SC2(215, map, 2 * ABI_PAGE_SIZE) == 0);
}
static int root_identity(void)
{
    return SC0(174) == 0 && SC0(175) == 0 &&
           SC0(176) == 0 && SC0(177) == 0;
}

static void identity_cases(void)
{
    static const char *names[] = {
        "identity.uid", "identity.euid", "identity.gid", "identity.egid"
    };
    for (long i = 0; i < 4; ++i) {
        long ret = CALL(174 + i, -1, -1, -1, -1, -1, -1);
        abi_record(names[i], ret, -1, -1, 0, 0, 0);
    }
    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (child == 0) {
        if (!root_identity()) abi_exit(90);
        const char *argv[] = {"/init", "identity-exec-probe", 0};
        const char *envp[] = {0};
        SC3(221, argv[0], argv, envp);
        abi_exit(91);
    }
    int status = 0;
    abi_require(SC4(260, child, &status, 0, 0) == child);
    abi_record("identity.fork-exec", 0, -1, -1, status, 0, 0);
}

void abi_main(const unsigned long *initial_stack)
{
#if defined(__aarch64__) && (defined(ABI_FUTEX2_ONLY) || defined(ABI_SELECTED_ONLY) || defined(ABI_BOUNDARY_ONLY))
    (void)initial_stack;
#else
    abi_session_exec_probe(initial_stack);
    abi_script_probe(initial_stack);
    if (initial_stack[0] >= 2) {
        const char *argument = (const char *)initial_stack[2];
        static const char marker[] = "limit-exec-probe";
        usize index = 0;
        while (marker[index] && argument[index] == marker[index]) ++index;
        if (!marker[index] && !argument[index]) abi_limit_exec_probe();
        static const char fsize_marker[]="fsize-exec";
        index=0;
        while (fsize_marker[index] && argument[index]==fsize_marker[index]) ++index;
        if (!fsize_marker[index] && !argument[index]) abi_fsize_exec_probe();
        static const char core_marker[] = "core-limit-exec";
        index=0;
        while (core_marker[index] && argument[index]==core_marker[index]) ++index;
        if (!core_marker[index] && !argument[index]) abi_core_limit_exec_probe();
        static const char identity_marker[] = "identity-exec-probe";
        index = 0;
        while (identity_marker[index] &&
               argument[index] == identity_marker[index]) ++index;
        if (!identity_marker[index] && !argument[index])
            abi_exit(root_identity() ? 0 : 92);
        static const char proc_marker[] = "proc-exec-probe";
        index = 0;
        while (proc_marker[index] &&
               argument[index] == proc_marker[index]) ++index;
        if (!proc_marker[index] && !argument[index])
            abi_proc_exec_probe();
        static const char usage_marker[]="usage-exec";
        index=0;while(usage_marker[index] && argument[index]==usage_marker[index])++index;
        if(!usage_marker[index] && !argument[index] && initial_stack[0]>2)
            abi_usage_exec_probe((const char *)initial_stack[3]);
        static const char itimer_marker[] = "itimer-exec";
        index = 0;
        while (itimer_marker[index] && argument[index] == itimer_marker[index]) ++index;
        if (!itimer_marker[index] && !argument[index]) abi_itimer_exec_probe();
        static const char lock_marker[] = "lock-exec-";
        index = 0;
        while (lock_marker[index] &&
               argument[index] == lock_marker[index]) ++index;
        if (!lock_marker[index] && argument[index] >= '0' &&
            argument[index] <= '3' && !argument[index + 1])
            abi_file_lock_exec_probe((unsigned)(argument[index] - '0'));
    }
#endif
#ifdef ABI_QUIET_CONSOLE
    /* Keep kernel warnings in the log ring, out of the serial ABI stream. */
    abi_require(SC3(116, 8, 0, 4) == 0);
#endif
    text("ABI BEGIN 1"); flush();
#if defined(ABI_FACCESSAT2_ONLY)
    abi_faccessat2_cases();
#elif defined(ABI_CREDENTIAL_CONSUMERS_ONLY)
    abi_credential_consumer_cases();
#elif defined(ABI_CREDENTIALS_ONLY)
    abi_credentials_cases();
#elif defined(ABI_MREMAP_ONLY)
    abi_mremap_cases();
#elif defined(ABI_PROC_ONLY)
    abi_proc_cases();
#elif defined(ABI_COMMON_IO_ONLY)
    abi_access_cases();
    abi_proc_cases();
    abi_selected_cases();
    abi_sync_anonymous_cases();
#elif defined(ABI_RESOURCE_LIMITS_ONLY)
    abi_core_limit_cases();
    abi_capability_cases();
    abi_fsize_cases();
    abi_itimer_cases();
#elif defined(ABI_FSIZE_ONLY)
    abi_fsize_cases();
#elif defined(ABI_CAPABILITY_ONLY)
    abi_capability_cases();
#elif defined(ABI_CORE_LIMIT_ONLY)
    abi_core_limit_cases();
#elif defined(ABI_ITIMER_ONLY)
    abi_itimer_cases();
#elif defined(ABI_USAGE_ONLY)
    abi_usage_cases();
#elif defined(ABI_SIGNAL_WAIT_ONLY)
    abi_signal_wait_cases();
#elif defined(ABI_WAITID_ONLY)
    abi_waitid_cases();
#elif defined(ABI_SELECTED_ONLY)
    abi_selected_cases();
#elif defined(ABI_SIGRETURN_ONLY)
    abi_sigreturn_cases();
#elif defined(ABI_FAULT_COUNT_ONLY)
    abi_fault_count_cases();
#elif defined(ABI_STACK_ONLY)
    abi_stack_boundary_cases();
#elif defined(ABI_EXEC_BOUNDARY_ONLY)
    abi_exec_boundary_cases();
#elif defined(ABI_BOUNDARY_ONLY)
    abi_boundary_cases();
#elif defined(ABI_SCHED_HANDOFF_ONLY)
    abi_sched_handoff_cases();
#elif defined(ABI_FUTEX2_ONLY)
    abi_futex2_cases();
#else
#ifndef ABI_PATH_ONLY
    abi_itimer_cases();
    abi_usage_cases();
    abi_sigreturn_cases();
    abi_exec_boundary_cases();
    abi_fault_count_cases();
#endif
    abi_path_only_cases();
    abi_path_truncate_cases();
#ifndef ABI_PATH_ONLY
    mode_cases(); sparse_cases(); abi_shared_mapping_cases();
    abi_shared_file_mapping_cases();
    abi_shared_file_truncate_cases();
    abi_access_cases();
    abi_mode_cases();
    abi_socket_cases();
    abi_futex_shared_cases();
    abi_futex_bitset_cases();
    abi_file_lock_cases();
    partial_cases(); abi_truncate_cases();
    abi_timestamp_cases(); abi_readv_cases();
    abi_link_cases();
    abi_hardlink_cases();
    abi_signal_wait_cases();
    abi_robust_cases();
    abi_limit_cases();
    abi_core_limit_cases();
    abi_capability_cases();
    abi_fsize_cases();
    identity_cases();
    abi_device_cases();
    abi_sync_cases();
    abi_namespace_cases();
    abi_metadata_cases();
    abi_ownership_cases();
    abi_child_tid_cases();
    abi_statx_cases();
    abi_script_cases();
    abi_mknod_cases();
    abi_session_cases();
    abi_proc_cases();
    abi_tmpfs_cases();
    abi_tmpfs_options_cases();
    abi_coarse_cases();
    abi_random_cases();
    abi_rt_controls_cases();
    abi_sched_policy_cases();
    abi_sched_stat_cases();
    abi_shm_cases();
    abi_environment_cases();
    abi_boundary_cases();
    abi_waitid_cases();
#endif
#endif
    text("ABI END "); number(records); flush();
    SC0(81);
    CALL(142, 0xfee1dead, 672274793, 0x4321fedc, 0, 0, 0);
    abi_exit(42);
}
