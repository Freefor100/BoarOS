#ifndef BOAROS_KERNEL_SYSCALL_PRIVATE_H
#define BOAROS_KERNEL_SYSCALL_PRIVATE_H
#include <kernel/syscall.h>
struct kernel_mm;
int syscall_copy_open_how(struct kernel_mm *, uint64_t user, uint64_t size, uint64_t how[3]);
struct uring_sqe;
enum {
    URING_ACCEPT_MULTISHOT = 1U, URING_ACCEPT_DONTWAIT = 2U, URING_ACCEPT_POLL_FIRST = 4U,
    URING_RECV_POLL_FIRST = 1U, URING_RECV_MULTISHOT = 2U, URING_BUFFER_SELECT = 32U,
};
struct kernel_files;
struct kernel_open_file_description;
struct kernel_uaccess_iov_snapshot;
struct kernel_socket_address;
struct kernel_socket_message;
int kernel_io_uring_import_datagram(struct kernel_files *,struct kernel_mm *,
    const struct uring_sqe *,struct kernel_open_file_description *,
    struct kernel_uaccess_iov_snapshot *,struct kernel_socket_address *,unsigned char [108],
    struct kernel_socket_message *);
int kernel_io_uring_socket_supported(unsigned);
int kernel_io_uring_socket_needs_file(unsigned);
int kernel_io_uring_socket_validate(const struct uring_sqe *);
int64_t kernel_io_uring_socket_execute(struct kernel_files *, struct kernel_mm *,
    const struct uring_sqe *, struct kernel_open_file_description **);
enum kernel_syscall_status syscall_handle_keys(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_personality(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_legacy_rlimit(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_process_vm(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_reboot(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_uts(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_settime(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_mqueue(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_pidfd_signal(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_msg(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_credentials(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_capset(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_prctl_credentials(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_prctl(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_capget(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_fallocate(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_posix_timer(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_itimer(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_mount(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int unmount);
enum kernel_syscall_status syscall_handle_statmount(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_listmount(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_unshare(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_setns(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_socket(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_bind(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_socket_message(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_socket_operation(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_socketpair(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_utimensat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_statfs(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd);


enum kernel_syscall_status syscall_handle_directory_change(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_getcwd(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_linkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_renameat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int with_flags);


enum kernel_syscall_status syscall_handle_memfd_create(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_file_handle(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *, int open);
enum kernel_syscall_status syscall_handle_openat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int strict);

enum kernel_syscall_status syscall_handle_umask(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_chown(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd);
enum kernel_syscall_status syscall_handle_chmod(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd);

enum kernel_syscall_status syscall_handle_mkdirat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_mknodat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_unlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_symlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_readlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_truncate(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_ftruncate(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sync_file_range(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_fsync(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int datasync);
enum kernel_syscall_status syscall_handle_sync(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int filesystem_only);

enum kernel_syscall_status syscall_handle_pipe2(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_read(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_splice(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_file_advice(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_positioned_iov(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_pread64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_pwrite64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_write(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sendfile(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_lseek(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_fstat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_statx(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_newfstatat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_faccessat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_dup(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_dup3(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_fcntl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_ioctl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_getdents64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_ppoll(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_pselect6(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_writev(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_readv(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_close(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_brk(
    struct kernel_task *caller,
    uint64_t requested,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_mmap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_mlock(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_madvise(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_process_madvise(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_mincore(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_msync(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_munmap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_mremap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_mprotect(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_set_tid_address(
    struct kernel_task *caller,
    uint64_t address,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_set_robust_list(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_get_robust_list(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_execve(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

void syscall_decode_clone(const struct kernel_syscall_request *request,
                         struct kernel_syscall_result *decoded);


enum kernel_syscall_status syscall_handle_rt_sigaction(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sigaltstack(
    struct kernel_task *, const struct kernel_syscall_request *,
    struct kernel_syscall_result *);
#if defined(BOAROS_ARCH_AARCH64)
enum kernel_syscall_status syscall_handle_map_shadow_stack(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
#endif

enum kernel_syscall_status syscall_handle_sigqueueinfo(
    struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_rt_sigprocmask(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_rt_sigpending(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_rt_sigtimedwait(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_prlimit64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_rt_sigsuspend(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_signal_send(
    struct kernel_task *caller,
    uint32_t kind,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_gettimeofday(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_membarrier(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_rseq(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_cachestat(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_adjtimex(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_native_aio(
    struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_times(
    struct kernel_task *caller,
    uint64_t tms_address,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_restart_syscall(
    struct kernel_task *caller,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sleep_for(
    struct kernel_task *caller,
    uint32_t clock_id,
    uint32_t flags,
    uint64_t request_address,
    uint64_t remaining_address,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_signalfd(struct kernel_task *,const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_timerfd(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_inotify(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_userfaultfd(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_fanotify(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_eventfd(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_epoll_create1(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_epoll_ctl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_epoll_pwait(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_getrandom(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_setpgid(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_getpgid(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_getsid(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_setsid(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sched(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_sem(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_shmget(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_shmat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_shmdt(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);
enum kernel_syscall_status syscall_handle_shmctl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_syslog(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

enum kernel_syscall_status syscall_handle_getrusage(struct kernel_task *,
    const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_xattr(struct kernel_task *,
    const struct kernel_syscall_request *,struct kernel_syscall_result *);

enum kernel_syscall_status syscall_handle_flock(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_close_range(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_copy_range(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
enum kernel_syscall_status syscall_handle_socket_mmessage(struct kernel_task *, const struct kernel_syscall_request *, struct kernel_syscall_result *);
#endif
