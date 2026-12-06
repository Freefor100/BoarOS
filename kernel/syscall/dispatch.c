#include "private.h"
#if !defined(BOAROS_ARCH_LOONGARCH) && !defined(BOAROS_ARCH_AARCH64)
#include <arch/riscv/hwprobe.h>
#endif

#include <kernel/cost.h>
#include <kernel/process_acct.h>
#include <kernel/seccomp.h>
#include <kernel/task_state.h>
#include <kernel/secretmem.h>
#include <kernel/io_uring.h>
#include <kernel/errno.h>
#include <kernel/pidfd.h>
#include <kernel/kcmp.h>
#include <kernel/bpf.h>
#include <kernel/ioprio.h>
#include <kernel/futex.h>
#include <kernel/task.h>
#include <kernel/ptrace.h>
#include <kernel/mm.h>
#include <kernel/uaccess.h>
#include <kernel/scheduler.h>
#include <kernel/time.h>
#include <kernel/tty.h>
#include <arch/context.h>

#include <stddef.h>
#include <stdint.h>

#define LINUX_SYSCALL_STATFS 43U
#define LINUX_SYSCALL_FSTATFS 44U
#define LINUX_SYSCALL_UTIMENSAT 88U
#define LINUX_SYSCALL_ACCT 89U
#define LINUX_SYSCALL_FCHMOD 52U
#define LINUX_SYSCALL_FCHMODAT 53U
#define LINUX_SYSCALL_FCHOWNAT 54U
#define LINUX_SYSCALL_FCHOWN 55U
#define LINUX_SYSCALL_GETCWD 17U
#define LINUX_SYSCALL_RENAMEAT 38U
#define LINUX_SYSCALL_UMOUNT2 39U
#define LINUX_SYSCALL_MOUNT 40U
#define LINUX_SYSCALL_CHDIR 49U
#define LINUX_SYSCALL_FCHDIR 50U
#define LINUX_SYSCALL_CHROOT 51U
#define LINUX_SYSCALL_RENAMEAT2 276U
#define LINUX_SYSCALL_EVENTFD2 19U
#define LINUX_SYSCALL_EPOLL_CREATE1 20U
#define LINUX_SYSCALL_EPOLL_CTL 21U
#define LINUX_SYSCALL_EPOLL_PWAIT 22U
#define LINUX_SYSCALL_DUP 23U
#define LINUX_SYSCALL_DUP3 24U
#define LINUX_SYSCALL_FCNTL 25U
#define LINUX_SYSCALL_IOCTL 29U
#define LINUX_SYSCALL_MKNODAT 33U
#define LINUX_SYSCALL_MKDIRAT 34U
#define LINUX_SYSCALL_UNLINKAT 35U
#define LINUX_SYSCALL_SYMLINKAT 36U
#define LINUX_SYSCALL_LINKAT 37U
#define LINUX_SYSCALL_TRUNCATE 45U
#define LINUX_SYSCALL_FTRUNCATE 46U
#define LINUX_SYSCALL_FALLOCATE 47U
#define LINUX_SYSCALL_OPENAT 56U
#define LINUX_SYSCALL_OPENAT2 437U
#define LINUX_SYSCALL_MEMFD_CREATE 279U
#define LINUX_SYSCALL_CLOSE 57U
#define LINUX_SYSCALL_VHANGUP 58U
#define LINUX_SYSCALL_PIPE2 59U
#define LINUX_SYSCALL_GETDENTS64 61U
#define LINUX_SYSCALL_LSEEK 62U
#define LINUX_SYSCALL_READ 63U
#define LINUX_SYSCALL_WRITE 64U
#define LINUX_SYSCALL_READV 65U
#define LINUX_SYSCALL_WRITEV 66U
#define LINUX_SYSCALL_PREAD64 67U
#define LINUX_SYSCALL_PWRITE64 68U
#define LINUX_SYSCALL_PREADV 69U
#define LINUX_SYSCALL_PWRITEV 70U
#define LINUX_SYSCALL_SENDFILE 71U
#define LINUX_SYSCALL_PSELECT6 72U
#define LINUX_SYSCALL_PPOLL 73U
#define LINUX_SYSCALL_READLINKAT 78U
#define LINUX_SYSCALL_FSYNC 82U
#define LINUX_SYSCALL_SYNC 81U
#define LINUX_SYSCALL_SYNCFS 267U
#define LINUX_SYSCALL_FDATASYNC 83U
#define LINUX_SYSCALL_EXIT 93U
#define LINUX_SYSCALL_EXIT_GROUP 94U
#define LINUX_SYSCALL_WAITID 95U
#define LINUX_SYSCALL_SET_TID_ADDRESS 96U
#define LINUX_SYSCALL_UNSHARE 97U
#define LINUX_SYSCALL_SETNS 268U
#define LINUX_SYSCALL_SET_ROBUST_LIST 99U
#define LINUX_SYSCALL_GET_ROBUST_LIST 100U
#define LINUX_SYSCALL_UNAME 160U
#define LINUX_SYSCALL_GETPPID 173U
#define LINUX_SYSCALL_GETUID 174U
#define LINUX_SYSCALL_GETEUID 175U
#define LINUX_SYSCALL_GETGID 176U
#define LINUX_SYSCALL_GETEGID 177U
#define LINUX_SYSCALL_GETTID 178U
#define LINUX_SYSCALL_UMASK 166U
#define LINUX_SYSCALL_SHMGET 194U
#define LINUX_SYSCALL_SHMCTL 195U
#define LINUX_SYSCALL_SHMAT 196U
#define LINUX_SYSCALL_SHMDT 197U
#define LINUX_SYSCALL_SOCKET 198U
#define LINUX_SYSCALL_SOCKETPAIR 199U
#define LINUX_SYSCALL_BIND 200U
#define LINUX_SYSCALL_LISTEN 201U
#define LINUX_SYSCALL_ACCEPT 202U
#define LINUX_SYSCALL_ACCEPT4 242U
#define LINUX_SYSCALL_CONNECT 203U
#define LINUX_SYSCALL_GETSOCKNAME 204U
#define LINUX_SYSCALL_GETPEERNAME 205U
#define LINUX_SYSCALL_SENDTO 206U
#define LINUX_SYSCALL_RECVFROM 207U
#define LINUX_SYSCALL_SETSOCKOPT 208U
#define LINUX_SYSCALL_GETSOCKOPT 209U
#define LINUX_SYSCALL_SHUTDOWN 210U
#define LINUX_SYSCALL_SENDMSG 211U
#define LINUX_SYSCALL_RECVMSG 212U
#define LINUX_SYSCALL_BRK 214U
#define LINUX_SYSCALL_SYSLOG 116U
#define LINUX_SYSCALL_GETRANDOM 278U
#define LINUX_SYSCALL_SCHED_YIELD 124U
#define LINUX_SYSCALL_CLOCK_GETTIME 113U
#define LINUX_SYSCALL_CLOCK_GETRES 114U
#define LINUX_SYSCALL_NANOSLEEP 101U
#define LINUX_SYSCALL_GETITIMER 102U
#define LINUX_SYSCALL_SETITIMER 103U
#define LINUX_SYSCALL_CLOCK_NANOSLEEP 115U
#define LINUX_SYSCALL_GETTIMEOFDAY 169U
#define LINUX_SYSCALL_TIMES 153U
#define LINUX_CLOCK_REALTIME 0U
#define LINUX_SYSCALL_MUNMAP 215U
#define LINUX_SYSCALL_MREMAP 216U
#define LINUX_SYSCALL_CLONE 220U
#define LINUX_SYSCALL_EXECVE 221U
#define LINUX_SYSCALL_EXECVEAT 281U
#define LINUX_SYSCALL_MMAP 222U
#define LINUX_SYSCALL_MSYNC 227U
#define LINUX_SYSCALL_MPROTECT 226U
#define LINUX_SYSCALL_WAIT4 260U
#define LINUX_SYSCALL_PRLIMIT64 261U
#define LINUX_SYSCALL_CAPGET 90U
#define LINUX_SYSCALL_CAPSET 91U
#define LINUX_SYSCALL_SETREGID 143U
#define LINUX_SYSCALL_SETFSGID 152U
#define LINUX_SYSCALL_GETGROUPS 158U
#define LINUX_SYSCALL_SETGROUPS 159U
#define LINUX_SYSCALL_NEWFSTATAT 79U
#define LINUX_SYSCALL_NAME_TO_HANDLE_AT 264U
#define LINUX_SYSCALL_OPEN_BY_HANDLE_AT 265U
#define LINUX_SYSCALL_STATX 291U
#define LINUX_SYSCALL_FACCESSAT 48U
#define LINUX_SYSCALL_FACCESSAT2 439U
#define LINUX_SYSCALL_FSTAT 80U
#define LINUX_SYSCALL_KILL 129U
#define LINUX_SYSCALL_TKILL 130U
#define LINUX_SYSCALL_TGKILL 131U
#define LINUX_SYSCALL_SIGALTSTACK 132U
#define LINUX_SYSCALL_RT_SIGSUSPEND 133U
#define LINUX_SYSCALL_RT_SIGACTION 134U
#define LINUX_SYSCALL_RT_SIGPROCMASK 135U
#define LINUX_SYSCALL_RT_SIGPENDING 136U
#define LINUX_SYSCALL_RT_SIGTIMEDWAIT 137U
#define LINUX_SYSCALL_RT_SIGQUEUEINFO 138U
#define LINUX_SYSCALL_RT_TGSIGQUEUEINFO 240U
#define LINUX_SYSCALL_RT_SIGRETURN 139U
#define LINUX_SYSCALL_RESTART_SYSCALL 128U
#define LINUX_EXIT_STATUS_MASK UINT64_C(0xff)
struct linux_sysinfo {
    int64_t uptime;
    uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t alignment;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit, tail;
};
_Static_assert(sizeof(struct linux_sysinfo) == 112, "RV64 sysinfo layout");

static enum kernel_syscall_status syscall_handle_sysinfo(struct kernel_task *caller,
    uint64_t address, struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    struct linux_sysinfo info = {0};
    struct kernel_memory_statistics memory;
    uintptr_t irq = arch_interrupt_save();
    kernel_memory_snapshot(mm->allocator, &memory);
    kernel_scheduler_system_statistics(info.loads, &info.procs);
    uint64_t ns = kernel_time_monotonic_ns();
    info.uptime = ns / 1000000000 + (ns % 1000000000 != 0);
    arch_interrupt_restore(irq);
    info.totalram = memory.total;
    info.freeram = memory.free;
    info.sharedram = memory.shared;
    info.bufferram = memory.buffers;
    info.mem_unit = 1;
    size_t copied;
    enum kernel_uaccess_status access = kernel_copy_to_user(mm, address, &info, sizeof(info), &copied);
    if (access != KERNEL_UACCESS_STATUS_OK && access != KERNEL_UACCESS_STATUS_FAULT)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = access == KERNEL_UACCESS_STATUS_FAULT ? -KERNEL_EFAULT : 0;
    return KERNEL_SYSCALL_STATUS_OK;
}

static enum kernel_syscall_status __attribute__((noinline)) dispatch_operation(
    struct kernel_task *caller,
    struct kernel_syscall_request *request,
    struct kernel_syscall_result *result)
{
    struct kernel_syscall_result decoded;
    if (request->number == 277U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_seccomp_syscall(caller,(uint32_t)request->arguments[0],
            (uint32_t)request->arguments[1],request->arguments[2]);
    } else if (request->number == 280U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_bpf_syscall(caller,(uint32_t)request->arguments[0],request->arguments[1],(uint32_t)request->arguments[2]);
    } else if (request->number == 241U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_bpf_perf_open(caller,request->arguments[0],(int32_t)request->arguments[1],
            (int32_t)request->arguments[2],(int32_t)request->arguments[3],request->arguments[4]);
    } else if (request->number == 32U) {
        if(syscall_handle_flock(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 436U) {
        if(syscall_handle_close_range(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 285U) {
        if(syscall_handle_copy_range(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 243U || request->number == 269U) {
        if(syscall_handle_socket_mmessage(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#if !defined(BOAROS_ARCH_LOONGARCH) && !defined(BOAROS_ARCH_AARCH64)
    } else if(request->number == 259U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        if(request->arguments[2]&~UINT64_C(1)) decoded.value=-KERNEL_EINVAL;
        else {
            struct kernel_mm *mm;
            if(kernel_task_mm_borrow_mutable(caller,&mm) ||
                kernel_mm_flush_instructions(mm,!!request->arguments[2]))
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded.value=0;
        }
#endif
    } else if (request->number == 179U) {
        if (syscall_handle_sysinfo(caller, request->arguments[0], &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number==30U || request->number==31U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_ioprio_call(caller,request->number==30U,
            (int32_t)request->arguments[0],(int32_t)request->arguments[1],(int32_t)request->arguments[2]);
    } else if (request->number>=180U && request->number<=185U) {
        if (syscall_handle_mqueue(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number>=186U && request->number<=189U) {
        if (syscall_handle_msg(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number>=190U && request->number<=193U) {
        if (syscall_handle_sem(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_SHMGET) {
        if (syscall_handle_shmget(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SHMCTL) {
        if (syscall_handle_shmctl(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SHMAT) {
        if (syscall_handle_shmat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SHMDT) {
        if (syscall_handle_shmdt(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SOCKET) {
        if (syscall_handle_socket(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SOCKETPAIR) {
        if (syscall_handle_socketpair(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_BIND) {
        if (syscall_handle_bind(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SENDMSG ||
               request->number == LINUX_SYSCALL_RECVMSG) {
        if (syscall_handle_socket_message(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_LISTEN ||
               request->number == LINUX_SYSCALL_ACCEPT ||
               request->number == LINUX_SYSCALL_ACCEPT4 ||
               request->number == LINUX_SYSCALL_CONNECT ||
               request->number == LINUX_SYSCALL_GETSOCKNAME ||
               request->number == LINUX_SYSCALL_GETPEERNAME ||
               request->number == LINUX_SYSCALL_SENDTO ||
               request->number == LINUX_SYSCALL_RECVFROM ||
               request->number == LINUX_SYSCALL_SETSOCKOPT ||
               request->number == LINUX_SYSCALL_GETSOCKOPT ||
               request->number == LINUX_SYSCALL_SHUTDOWN) {
        if (syscall_handle_socket_operation(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 272U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_kcmp(caller,(int32_t)request->arguments[0],
            (int32_t)request->arguments[1],(int32_t)request->arguments[2],
            request->arguments[3],request->arguments[4]);
    } else if (request->number == 434U || request->number==438U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=request->number==434U?
            kernel_pidfd_open(caller,(int32_t)request->arguments[0],(uint32_t)request->arguments[1]):
            kernel_pidfd_getfd(caller,(int32_t)request->arguments[0],(int32_t)request->arguments[1],
                (uint32_t)request->arguments[2]);
    } else if(request->number==424U) {
        if(syscall_handle_pidfd_signal(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 74U) {
        if(syscall_handle_signalfd(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number>=5U && request->number<=16U) {
        if (syscall_handle_xattr(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number>=107U && request->number<=111U) {
        if(syscall_handle_posix_timer(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number >= 85U && request->number <= 87U) {
        if (syscall_handle_timerfd(caller,request,&decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number >= 26U && request->number <= 28U) {
        if (syscall_handle_inotify(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 262U || request->number == 263U) {
        if (syscall_handle_fanotify(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 282U) {
        if (syscall_handle_userfaultfd(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_EVENTFD2) {
        if (syscall_handle_eventfd(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_EPOLL_CREATE1) {
        if (syscall_handle_epoll_create1(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_EPOLL_CTL) {
        if (syscall_handle_epoll_ctl(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_EPOLL_PWAIT || request->number == 441U) {
        if (syscall_handle_epoll_pwait(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_DUP) {
        if (syscall_handle_dup(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_DUP3) {
        if (syscall_handle_dup3(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_FCNTL) {
        if (syscall_handle_fcntl(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_IOCTL) {
        if (syscall_handle_ioctl(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PIPE2) {
        if (syscall_handle_pipe2(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_UNSHARE) {
        if (syscall_handle_unshare(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_SETNS) {
        if (syscall_handle_setns(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_MOUNT || request->number==41 ||
               request->number==428 || request->number==429 || (request->number>=430 && request->number<=433) || request->number==442 ||
               request->number == LINUX_SYSCALL_UMOUNT2) {
        if (syscall_handle_mount(caller, request, &decoded,
                request->number == LINUX_SYSCALL_UMOUNT2) !=
            KERNEL_SYSCALL_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 457U) {
        if (syscall_handle_statmount(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 458U) {
        if (syscall_handle_listmount(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_UTIMENSAT) {
        if (syscall_handle_utimensat(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_ACCT) {
        decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value = kernel_process_acct_set(caller, request->arguments[0]);
    } else if (request->number == LINUX_SYSCALL_UMASK) {
        if (syscall_handle_umask(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_FCHOWNAT ||
               request->number == LINUX_SYSCALL_FCHOWN) {
        if (syscall_handle_chown(caller, request, &decoded,
                                request->number == LINUX_SYSCALL_FCHOWN) !=
            KERNEL_SYSCALL_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_FCHMOD ||
               request->number == LINUX_SYSCALL_FCHMODAT || request->number == 452U) {
        if (syscall_handle_chmod(caller, request, &decoded,
                request->number == LINUX_SYSCALL_FCHMOD) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 165U) {
        if (syscall_handle_getrusage(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_GETITIMER || request->number == LINUX_SYSCALL_SETITIMER) {
        if (syscall_handle_itimer(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_STATFS ||
               request->number == LINUX_SYSCALL_FSTATFS) {
        if (syscall_handle_statfs(caller, request, &decoded,
                request->number == LINUX_SYSCALL_FSTATFS) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_GETCWD) {
        if (syscall_handle_getcwd(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_CHDIR ||
               request->number == LINUX_SYSCALL_FCHDIR ||
               request->number == LINUX_SYSCALL_CHROOT) {
        if (syscall_handle_directory_change(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_LINKAT) {
        if (syscall_handle_linkat(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_RENAMEAT ||
               request->number == LINUX_SYSCALL_RENAMEAT2) {
        if (syscall_handle_renameat(caller, request, &decoded,
                request->number == LINUX_SYSCALL_RENAMEAT2) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_MKNODAT) {
        if (syscall_handle_mknodat(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_MKDIRAT) {
        if (syscall_handle_mkdirat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_UNLINKAT) {
        if (syscall_handle_unlinkat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SYMLINKAT) {
        if (syscall_handle_symlinkat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_TRUNCATE) {
        if (syscall_handle_truncate(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_FALLOCATE) {
        if (syscall_handle_fallocate(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_FTRUNCATE) {
        if (syscall_handle_ftruncate(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SYNC || request->number == LINUX_SYSCALL_SYNCFS) {
        if (syscall_handle_sync(caller, request, &decoded,
                                request->number == LINUX_SYSCALL_SYNCFS) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_FSYNC ||
               request->number == LINUX_SYSCALL_FDATASYNC) {
        if (syscall_handle_fsync(caller, request, &decoded,
                request->number == LINUX_SYSCALL_FDATASYNC) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_NAME_TO_HANDLE_AT ||
               request->number == LINUX_SYSCALL_OPEN_BY_HANDLE_AT) {
        if (syscall_handle_file_handle(caller, request, &decoded,
                request->number == LINUX_SYSCALL_OPEN_BY_HANDLE_AT) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_OPENAT ||
               request->number == LINUX_SYSCALL_OPENAT2) {
        if (syscall_handle_openat(caller, request, &decoded,
                request->number == LINUX_SYSCALL_OPENAT2) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_MEMFD_CREATE) {
        if (syscall_handle_memfd_create(caller,request,&decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 142U) {
        if(syscall_handle_reboot(caller,request,&decoded))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_VHANGUP) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_tty_vhangup(caller);
    } else if (request->number == LINUX_SYSCALL_CLOSE) {
        if (syscall_handle_close(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_READ) {
        if (syscall_handle_read(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_READV) {
        if (syscall_handle_readv(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PREAD64) {
        if (syscall_handle_pread64(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PWRITE64) {
        if (syscall_handle_pwrite64(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PREADV ||
               request->number == LINUX_SYSCALL_PWRITEV ||
               request->number == 286U || request->number == 287U) {
        if (syscall_handle_positioned_iov(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 75U || request->number == 76U || request->number == 77U) {
        if(syscall_handle_splice(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 213U || request->number == 223U) {
        if (syscall_handle_file_advice(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_SENDFILE) {
        if (syscall_handle_sendfile(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_WRITE) {
        if (syscall_handle_write(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_WRITEV) {
        if (syscall_handle_writev(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_GETDENTS64) {
        if (syscall_handle_getdents64(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_LSEEK) {
        if (syscall_handle_lseek(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_STATX) {
        if(syscall_handle_statx(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_NEWFSTATAT) {
        if (syscall_handle_newfstatat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_FACCESSAT ||
               request->number == LINUX_SYSCALL_FACCESSAT2) {
        if (syscall_handle_faccessat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_READLINKAT) {
        if (syscall_handle_readlinkat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_CAPGET) {
        if (syscall_handle_capget(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_CAPSET) {
        if (syscall_handle_capset(caller,request,&decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if ((request->number>=LINUX_SYSCALL_SETREGID && request->number<=LINUX_SYSCALL_SETFSGID) ||
               request->number==LINUX_SYSCALL_GETGROUPS || request->number==LINUX_SYSCALL_SETGROUPS) {
        if (syscall_handle_credentials(caller,request,&decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 92U) {
        if(syscall_handle_personality(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 117U) {
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_ptrace_request(caller,request->arguments[0],(int32_t)request->arguments[1],request->arguments[2],request->arguments[3]);
    } else if (request->number == 270U || request->number == 271U) {
        if(syscall_handle_process_vm(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#if !defined(BOAROS_ARCH_LOONGARCH)
    } else if (request->number == 163U || request->number == 164U) {
        if(syscall_handle_legacy_rlimit(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#endif
    } else if (request->number == LINUX_SYSCALL_PRLIMIT64) {
        if (syscall_handle_prlimit64(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_FSTAT) {
        if (syscall_handle_fstat(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PSELECT6) {
        if (syscall_handle_pselect6(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_PPOLL) {
        if (syscall_handle_ppoll(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_EXIT ||
               request->number == LINUX_SYSCALL_EXIT_GROUP) {
        /* exit_group requests termination of every live group member. */
        decoded.action = request->number == LINUX_SYSCALL_EXIT_GROUP
                             ? KERNEL_SYSCALL_ACTION_EXIT_GROUP
                             : KERNEL_SYSCALL_ACTION_EXIT;
        decoded.value = (int64_t)(request->arguments[0] &
                                  LINUX_EXIT_STATUS_MASK);
    } else if (request->number == 449U) {
        enum kernel_scheduler_status futex_status;
        decoded.action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value=kernel_futex_waitv(caller,request->arguments[0],
            (uint32_t)request->arguments[1],(uint32_t)request->arguments[2],
            request->arguments[3],(int32_t)request->arguments[4],&futex_status);
        if(futex_status)return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number >= LINUX_SYSCALL_FUTEX_WAKE &&
               request->number <= LINUX_SYSCALL_FUTEX_REQUEUE) {
        enum kernel_scheduler_status futex_status;
        decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value = kernel_futex2(caller, request, &futex_status);
        if (futex_status) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 98U) {
        enum kernel_scheduler_status futex_status;
        decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value = kernel_futex(caller, request->arguments[0],
                                      (uint32_t)request->arguments[1],
                                      (uint32_t)request->arguments[2],
                                      request->arguments[3],
                                      request->arguments[4],
                                      (uint32_t)request->arguments[5],
                                      &futex_status);
        if (futex_status != KERNEL_SCHEDULER_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_SET_TID_ADDRESS) {
        if (syscall_handle_set_tid_address(caller,
                                   request->arguments[0],
                                   &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SET_ROBUST_LIST) {
        if (syscall_handle_set_robust_list(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 168U || request->number == 274U || request->number == 275U || request->number == 140U || request->number == 141U ||
               (request->number >= 118U && request->number <= 123U) ||
               (request->number >= 125U && request->number <= 127U)) {
        if (syscall_handle_sched(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 154U) {
        if (syscall_handle_setpgid(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 155U) {
        if (syscall_handle_getpgid(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 156U) {
        if (syscall_handle_getsid(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 157U) {
        if (syscall_handle_setsid(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_GET_ROBUST_LIST) {
        if (syscall_handle_get_robust_list(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_KILL ||
               request->number == LINUX_SYSCALL_TKILL ||
               request->number == LINUX_SYSCALL_TGKILL) {
        if (syscall_handle_signal_send(caller,
                               (uint32_t)request->number,
                               request,
                               &decoded) != KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_SIGALTSTACK) {
        if (syscall_handle_sigaltstack(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_RT_SIGQUEUEINFO ||
               request->number == LINUX_SYSCALL_RT_TGSIGQUEUEINFO) {
        if(syscall_handle_sigqueueinfo(caller,request,&decoded)!=KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_RT_SIGACTION) {
        if (syscall_handle_rt_sigaction(caller,
                                request,
                                &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_RT_SIGPROCMASK) {
        if (syscall_handle_rt_sigprocmask(caller,
                                  request,
                                  &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_RT_SIGPENDING) {
        if (syscall_handle_rt_sigpending(caller,
                                 request,
                                 &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_RT_SIGTIMEDWAIT) {
        if (syscall_handle_rt_sigtimedwait(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_RT_SIGSUSPEND) {
        if (syscall_handle_rt_sigsuspend(caller,
                                 request,
                                 &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_RT_SIGRETURN) {
        decoded.action = KERNEL_SYSCALL_ACTION_SIGNAL_RETURN;
        decoded.value = 0;
    } else if (request->number == LINUX_SYSCALL_RESTART_SYSCALL) {
        if (syscall_handle_restart_syscall(caller,
                                   &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_UNAME || request->number == 161U || request->number == 162U) {
        if (syscall_handle_uts(caller, request,
                         &decoded) != KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_BRK) {
        if (syscall_handle_brk(caller,
                       request->arguments[0],
                       &decoded) != KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_MUNMAP) {
        if (syscall_handle_munmap(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_MREMAP) {
        if (syscall_handle_mremap(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_MMAP) {
        if (syscall_handle_mmap(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if ((request->number >= 228U && request->number <= 231U) || request->number == 284U) {
        if (syscall_handle_mlock(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 232U) {
        if (syscall_handle_mincore(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 233U) {
        if (syscall_handle_madvise(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_MSYNC) {
        if (syscall_handle_msync(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_MPROTECT) {
        if (syscall_handle_mprotect(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_EXECVE ||
               request->number == LINUX_SYSCALL_EXECVEAT) {
        if (syscall_handle_execve(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number >= 217U && request->number <= 219U) {
        if (syscall_handle_keys(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_CLONE) {
        /* The legacy syscall consumes only the low 32 flag bits; libc's
         * signed int CLONE_IO argument may be sign-extended in registers. */
        request->arguments[0]=(uint32_t)request->arguments[0];
        if ((request->arguments[0] & UINT64_C(0x101000)) == UINT64_C(0x101000)) {
            decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
            decoded.value = -KERNEL_EINVAL;
        } else {
            syscall_decode_clone(request, &decoded);
        }
    } else if (request->number == 435U) {
        /* The trap owns the frame. Import clone3 and consume its snapshot in
         * one slow-path call, after the usual seccomp and trace entry. */
        decoded.action = KERNEL_SYSCALL_ACTION_CLONE3;
        decoded.value = 0;
    } else if (request->number == LINUX_SYSCALL_WAIT4) {
        decoded.action = KERNEL_SYSCALL_ACTION_WAIT4;
        decoded.value = 0;
    } else if (request->number == LINUX_SYSCALL_WAITID) {
        decoded.action = KERNEL_SYSCALL_ACTION_WAITID;
        decoded.value = 0;
    } else if (request->number == LINUX_SYSCALL_SCHED_YIELD) {
        decoded.action = KERNEL_SYSCALL_ACTION_YIELD;
        decoded.value = 0;
    } else if (request->number == LINUX_SYSCALL_SYSLOG) {
        if (syscall_handle_syslog(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_GETRANDOM) {
        if (syscall_handle_getrandom(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 112U || request->number == 170U) {
        if (syscall_handle_settime(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == LINUX_SYSCALL_CLOCK_GETTIME) {
        if (syscall_handle_clock_gettime(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_CLOCK_GETRES) {
        if (syscall_handle_clock_getres(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_GETTIMEOFDAY) {
        if (syscall_handle_gettimeofday(caller, request, &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_TIMES) {
        if (syscall_handle_times(caller, request->arguments[0], &decoded) !=
            KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_NANOSLEEP) {
        if (syscall_handle_sleep_for(caller,
                             LINUX_CLOCK_REALTIME,
                             0U,
                             request->arguments[0],
                             request->arguments[1],
                             &decoded) != KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == LINUX_SYSCALL_CLOCK_NANOSLEEP) {
        if (syscall_handle_sleep_for(caller,
                             (uint32_t)request->arguments[0],
                             (uint32_t)request->arguments[1],
                             request->arguments[2],
                             request->arguments[3],
                             &decoded) != KERNEL_SYSCALL_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
    } else if (request->number == 84U) {
        if (syscall_handle_sync_file_range(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 283U) {
        if (syscall_handle_membarrier(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 293U) {
        if (syscall_handle_rseq(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 451U) {
        if (syscall_handle_cachestat(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 171U || request->number == 266U) {
        if (syscall_handle_adjtimex(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (request->number == 447U) {
        if (syscall_handle_memfd_secret(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#if defined(BOAROS_ARCH_AARCH64)
    } else if (request->number == 453U) {
        if (syscall_handle_map_shadow_stack(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#endif
    } else if (request->number <= 4U || request->number == 292U) {
        if (syscall_handle_native_aio(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#if !defined(BOAROS_ARCH_LOONGARCH) && !defined(BOAROS_ARCH_AARCH64)
    } else if (request->number == 258U) {
        if (riscv_syscall_hwprobe(caller, request, &decoded) != KERNEL_SYSCALL_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
#endif
    } else {
        decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded.value = -KERNEL_ENOSYS;
    }

    *result = decoded;
    return KERNEL_SYSCALL_STATUS_OK;
}

/* Keep scalar identity queries out of the large operation frame/jump table. */
enum kernel_syscall_status kernel_syscall_dispatch(
    struct kernel_task *caller,
    struct kernel_syscall_request *request,
    struct kernel_syscall_result *result)
{
    struct kernel_syscall_result decoded;
    kernel_pid_t id;
    enum kernel_task_status task_status;

    if (caller == 0 || request == 0 || result == 0) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }

#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_syscall(request->number, (int64_t)request->arguments[0]);
    COST_SCOPE(syscall_cost, OPERATION_TICKS);
    COST_ADD(OPERATIONS, 1);
#endif
    if (__atomic_load_n(&caller->seccomp_mode,__ATOMIC_RELAXED) && kernel_seccomp_check(caller,request,result))
        return KERNEL_SYSCALL_STATUS_OK;
    kernel_bpf_trace_enter(caller,(int32_t)request->number,request->arguments);
    if (request->number == LINUX_SYSCALL_READ)
        return syscall_handle_read(caller, request, result);
    if (request->number == LINUX_SYSCALL_WRITE)
        return syscall_handle_write(caller, request, result);
    if (request->number == LINUX_SYSCALL_LSEEK)
        return syscall_handle_lseek(caller, request, result);
    /* 身份查询只读取调用线程的现有身份，直接完成这组标量调用，
     * 避免经过业务分发表后再次分发。权限/身份读取仍由原操作负责。 */
    if (request->number >= LINUX_SYSCALL_GETPID &&
        request->number <= LINUX_SYSCALL_GETTID) {
        decoded.action = KERNEL_SYSCALL_ACTION_RETURN;
        switch (request->number) {
        case LINUX_SYSCALL_GETPID:
            task_status = kernel_task_user_tgid(caller, &id);
            if (task_status != KERNEL_TASK_STATUS_OK)
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded.value = id;
            break;
        case LINUX_SYSCALL_GETPPID:
            task_status = kernel_task_ppid(caller, &id);
            if (task_status != KERNEL_TASK_STATUS_OK)
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded.value = id;
            break;
        case LINUX_SYSCALL_GETTID:
            task_status = kernel_task_user_tid(caller, &id);
            if (task_status != KERNEL_TASK_STATUS_OK)
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded.value = id;
            break;
        default:
            if (syscall_handle_credentials(caller,request,&decoded) != KERNEL_SYSCALL_STATUS_OK)
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            break;
        }
        *result = decoded;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (request->number == LINUX_SYSCALL_PRCTL)
        return syscall_handle_prctl(caller, request, result);
    if (request->number - 425U <= 2U)
        return syscall_handle_io_uring(caller, request, result);
    return dispatch_operation(caller,request,result);
}
