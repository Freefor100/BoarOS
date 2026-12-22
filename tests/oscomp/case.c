/* 单项监督器管理直接子进程和本次测例的进程组。 */
#ifdef CASE_HOST
#define _GNU_SOURCE
#include <errno.h>
#include <sys/syscall.h>
#include <unistd.h>
#define NR_WRITE SYS_write
#define NR_READ SYS_read
#define NR_CLOSE SYS_close
#define NR_PIPE SYS_pipe2
#define NR_PID SYS_getpid
#define NR_PGID SYS_getpgid
#define NR_SETPGID SYS_setpgid
#define NR_TIME SYS_clock_gettime
#define NR_SLEEP SYS_nanosleep
#define NR_FORK SYS_fork
#define NR_EXEC SYS_execve
#define NR_WAIT SYS_wait4
#define NR_PIDFD_OPEN 434
#define NR_PPOLL SYS_ppoll
#define NR_PRCTL SYS_prctl
#define NR_OPENAT SYS_openat
#define NR_GETDENTS SYS_getdents64
#define NR_PIDFD_SIGNAL 424
#define NR_KILL SYS_kill
#define NR_EXIT SYS_exit_group
#define NR_SOCKET SYS_socket
#define NR_SENDTO SYS_sendto
#else
#include "../common/raw_syscall.h"
#define NR_WRITE 64
#define NR_READ 63
#define NR_CLOSE 57
#define NR_PIPE 59
#define NR_PID 172
#define NR_PGID 155
#define NR_SETPGID 154
#define NR_TIME 113
#define NR_SLEEP 101
#define NR_CLONE 220
#define CLONE_NEWNS 0x00020000
#define SIGCHLD 17
#define NR_EXEC 221
#define NR_WAIT 260
#define NR_PIDFD_OPEN 434
#define NR_PPOLL 73
#define NR_PRCTL 167
#define NR_OPENAT 56
#define NR_GETDENTS 61
#define NR_PIDFD_SIGNAL 424
#define NR_KILL 129
#define NR_EXIT 94
#define NR_SOCKET 198
#define NR_SENDTO 206
#endif

static long call(long number, long x, long y, long z, long u, long v, long w)
{
#ifdef CASE_HOST
    long result = syscall(number, x, y, z, u, v, w);
    return result < 0 ? -errno : result;
#else
    return test_syscall6(number, x, y, z, u, v, w);
#endif
}

static void message(const char *text)
{
    long length = 0;
    while (text[length]) length++;
    while (length) {
        long done = call(NR_WRITE, 2, (long)text, length, 0, 0, 0);
        if (done == -4) continue;
        if (done <= 0) return;
        text += done;
        length -= done;
    }
}

static void number(long value)
{
    char buffer[24];
    unsigned long n = value < 0 ? (unsigned long)(-(value + 1)) + 1 : (unsigned long)value;
    int pos = 23;
    buffer[pos] = 0;
    do { buffer[--pos] = (char)('0' + n % 10); n /= 10; } while (n);
    if (value < 0) buffer[--pos] = '-';
    message(buffer + pos);
}

static long now(void)
{
    long time[2];
    long status = call(NR_TIME, 1, (long)time, 0, 0, 0, 0);
    return status < 0 ? status : time[0] * 1000 + time[1] / 1000000;
}

static int setup_error(const char *stage, long value)
{
    message("BOAROS-CASE SETUP-ERROR stage="); message(stage);
    message(" value="); number(value); message("\n");
    return 125;
}

static void stop_group(long group, long child, int signal)
{
    /* group 是仍存活的监督者 PID；直接 child 只在 wait 回收前使用。 */
    call(NR_KILL, -group, signal, 0, 0, 0, 0);
    if (child > 0) call(NR_KILL, child, signal, 0, 0, 0, 0);
}

static long proc_parent(long proc, const char *name)
{
    char path[32], stat[512];
    unsigned length = 0;
    while (length < 20 && name[length] >= '0' && name[length] <= '9') {
        path[length] = name[length];
        length++;
    }
    if (!length || name[length]) return 0;
    const char suffix[] = "/stat";
    for (unsigned i = 0; i < sizeof(suffix); i++) path[length + i] = suffix[i];
    long fd = call(NR_OPENAT, proc, (long)path, 0, 0, 0, 0);
    if (fd < 0) return 0;
    long count = call(NR_READ, fd, (long)stat, sizeof(stat), 0, 0, 0);
    call(NR_CLOSE, fd, 0, 0, 0, 0, 0);
    long end = count;
    while (end > 0 && stat[end - 1] != ')') end--;
    if (end <= 0 || end + 3 >= count) return 0;
    /* stat 的 comm 可包含空格和右括号。最后一个右括号后依次为状态、父进程号。 */
    long parent = 0;
    for (long pos = end + 3; pos < count && stat[pos] >= '0' && stat[pos] <= '9'; pos++)
        parent = parent * 10 + stat[pos] - '0';
    return parent;
}

static void kill_adopted_children(long owner)
{
    long proc = call(NR_OPENAT, -100, (long)"/proc", 0, 0, 0, 0);
    if (proc < 0) return;
    struct proc_dirent {
        unsigned long ino, offset;
        unsigned short size;
        unsigned char kind;
        char name[];
    };
    union { unsigned long alignment; char bytes[4096]; } records;
    for (;;) {
        long size = call(NR_GETDENTS, proc, (long)records.bytes, sizeof(records), 0, 0, 0);
        if (size <= 0) break;
        for (long pos = 0; pos < size;) {
            const struct proc_dirent *entry = (const void *)(records.bytes + pos);
            pos += entry->size;
            if (proc_parent(proc, entry->name) != owner) continue;
            long pid = 0;
            for (const char *c = entry->name; *c; c++) pid = pid * 10 + *c - '0';
            long pidfd = call(NR_PIDFD_OPEN, pid, 0, 0, 0, 0, 0);
            if (pidfd < 0) continue;
            if (proc_parent(proc, entry->name) == owner)
                call(NR_PIDFD_SIGNAL, pidfd, 9, 0, 0, 0, 0);
            call(NR_CLOSE, pidfd, 0, 0, 0, 0, 0);
        }
    }
    call(NR_CLOSE, proc, 0, 0, 0, 0, 0);
}

static void reap_adopted_children(long owner)
{
    /* 普通测例只走一次返回 ECHILD 的 wait4。只有存活的后代才需要查询 /proc。 */
    long deadline = 0;
    for (;;) {
        long reaped = call(NR_WAIT, -1, 0, 1, 0, 0, 0);
        if (reaped > 0 || reaped == -4) continue;
        if (reaped < 0) return;
        long time = now();
        if (!deadline && time >= 0) deadline = time + 2000;
        if (time < 0 || time >= deadline) {
            message("BOAROS-CASE CLEANUP-ERROR adopted child did not exit\n");
            return;
        }
        kill_adopted_children(owner);
        long delay[2] = {0, 1000000};
        call(NR_SLEEP, (long)delay, 0, 0, 0, 0, 0);
    }
}

static int run(int argc, char **argv, char **envp, int interpret, int reap_descendants)
{
    if (argc < 4 || argc > 27) return setup_error("arguments", argc);
    long limit = 0;
    for (const char *s = argv[1]; *s; s++) {
        if (*s < '0' || *s > '9' || limit > 86400) return setup_error("arguments", *s);
        limit = limit * 10 + *s - '0';
    }
    if (!argv[1][0] || limit > 86400) return setup_error("arguments", limit);
    long start = now();
    if (start < 0) return setup_error("clock", start);
    long group = call(NR_PID, 0, 0, 0, 0, 0, 0);
    long original_group = call(NR_PGID, 0, 0, 0, 0, 0, 0);
    int ready[2];
    if (group <= 0 || original_group <= 0) return setup_error("identity", original_group);
    if (reap_descendants) {
        long subreaper = call(NR_PRCTL, 36, 1, 0, 0, 0, 0);
        if (subreaper < 0) return setup_error("subreaper", subreaper);
    }
    long pipe_result = call(NR_PIPE, (long)ready, 0, 0, 0, 0, 0);
    if (pipe_result < 0) return setup_error("pipe", pipe_result);
    long group_result = call(NR_SETPGID, 0, group, 0, 0, 0, 0);
    if (group_result < 0) {
        call(NR_CLOSE, ready[0], 0, 0, 0, 0, 0);
        call(NR_CLOSE, ready[1], 0, 0, 0, 0, 0);
        return setup_error("process-group", group_result);
    }
    /* A test may exit or hit its own watchdog before unmounting the
     * scratch partition. Its mount tree ends with the last descendant. */
#ifdef CASE_HOST
    long child = call(NR_FORK, 0, 0, 0, 0, 0, 0);
#else
    long child = call(NR_CLONE, CLONE_NEWNS | SIGCHLD, 0, 0, 0, 0, 0);
#endif
    if (child < 0) {
        call(NR_SETPGID, 0, original_group, 0, 0, 0, 0);
        call(NR_CLOSE, ready[0], 0, 0, 0, 0, 0);
        call(NR_CLOSE, ready[1], 0, 0, 0, 0, 0);
        return setup_error("clone", child);
    }
    if (!child) {
        call(NR_CLOSE, ready[1], 0, 0, 0, 0, 0);
        char token;
        long received;
        do { received = call(NR_READ, ready[0], (long)&token, 1, 0, 0, 0); }
        while (received == -4);
        call(NR_CLOSE, ready[0], 0, 0, 0, 0, 0);
        if (received != 1) {
            call(NR_EXIT, 125, 0, 0, 0, 0, 0);
            for (;;) {}
        }
        /* 原生程序直接执行。脚本兼容和执行失败的提示由原来的 Shell 路径处理。 */
        if (!interpret) call(NR_EXEC, (long)argv[3], (long)(argv + 3), (long)envp, 0, 0, 0);
        char *arguments[32];
        arguments[0] = argv[2];
        unsigned base = 1;
        if (!interpret) {
#ifndef CASE_HOST
            arguments[base++] = "sh";
#endif
            arguments[base++] = "-c";
            arguments[base++] = "exec \"$@\"";
            arguments[base++] = "boaros-case";
        }
        for (int i = 3; i < argc; i++) arguments[base++] = argv[i];
        arguments[base] = 0;
        long error = call(NR_EXEC, (long)argv[2], (long)arguments, (long)envp, 0, 0, 0);
        message("BOAROS-CASE EXEC-ERROR errno="); number(-error); message("\n");
        call(NR_EXIT, 127, 0, 0, 0, 0, 0);
        for (;;) {}
    }
    call(NR_CLOSE, ready[0], 0, 0, 0, 0, 0);
    /* 子进程是隔离组的普通成员，可以调用 setsid。监督者先回到原进程组。 */
    int setup_failed = call(NR_SETPGID, 0, original_group, 0, 0, 0, 0) < 0;
    if (!setup_failed) {
        char token = 1;
        long sent;
        do { sent = call(NR_WRITE, ready[1], (long)&token, 1, 0, 0, 0); }
        while (sent == -4);
        setup_failed = sent != 1;
    }
    call(NR_CLOSE, ready[1], 0, 0, 0, 0, 0);
    int status = 0, expired = 0, killed = 0, clock_failed = 0;
    long deadline = limit ? start + limit * 1000 : 0;
    long grace = 0, deadline_elapsed = -1;
    long pidfd = deadline && !setup_failed ? call(NR_PIDFD_OPEN, child, 0, 0, 0, 0, 0) : -1;
    struct { int fd; short events, revents; } exit_poll = {(int)pidfd, 1, 0};
    for (;;) {
        long waited = call(NR_WAIT, child, (long)&status, deadline && !killed ? 1 : 0, 0, 0, 0);
        if (waited == child) break;
        if (waited == -4) continue;
        if (waited < 0) {
            if (pidfd >= 0) call(NR_CLOSE, pidfd, 0, 0, 0, 0, 0);
            message("BOAROS-CASE WAIT-ERROR errno="); number(-waited); message("\n");
            return 125;
        }
        long time = now();
        if (!expired && (time < 0 || time >= deadline)) {
            expired = 1;
            clock_failed = time < 0;
            if (time >= start) deadline_elapsed = time - start;
            message("BOAROS-CASE TIMEOUT seconds="); number(limit);
            message(" command="); message(argv[3]); message("\n");
            /* wait4 回收前，直接子进程的 PID 仍指向本次测例。 */
            stop_group(group, child, clock_failed ? 9 : 15);
            grace = time + 2000;
        }
        if (expired && (time < 0 || time >= grace)) {
            stop_group(group, child, 9);
            killed = 1;
            continue;
        }
        if (pidfd >= 0) {
            long remaining = (expired ? grace : deadline) - time;
            long timeout[2] = {remaining / 1000, (remaining % 1000) * 1000000};
            long ready = call(NR_PPOLL, (long)&exit_poll, 1, (long)timeout, 0, 0, 0);
            if (ready >= 0 || ready == -4) continue;
            call(NR_CLOSE, pidfd, 0, 0, 0, 0, 0);
            pidfd = -1;
        }
        long delay[2] = {0, 20000000};
        call(NR_SLEEP, (long)delay, 0, 0, 0, 0, 0);
    }
    if (pidfd >= 0) call(NR_CLOSE, pidfd, 0, 0, 0, 0, 0);
    /* 直接子进程已回收，此处向测试进程组发送清理信号。 */
    if (!setup_failed) stop_group(group, 0, 9);
    if (reap_descendants) reap_adopted_children(group);
    if (setup_failed) return 125;
    if (expired) {
        message("BOAROS-CASE TIMEOUT-END wait_status="); number(status);
        message(" child_pid="); number(child);
        message(" test_pgid="); number(group);
        message(" deadline_elapsed_ms=");
        if (deadline_elapsed >= 0) number(deadline_elapsed); else message("unavailable");
        message(" total_elapsed_ms=");
        long end = now();
        if (end >= start) number(end - start); else message("unavailable");
        message("\n");
        return clock_failed ? 125 : 124;
    }
    return status & 127 ? 128 + (status & 127) : (status >> 8) & 255;
}

/* RTM_NEWLINK with LINKINFO/INFO_DATA/VETH_INFO_PEER and both interface names. */
static unsigned name_size(const char *name)
{
    unsigned length=0;
    while (length<16 && name[length]) length++;
    return length && length<16 ? length+1 : 0;
}

static unsigned append_route_attribute(unsigned char *request,unsigned at,unsigned type,
    const char *value,unsigned length)
{
    unsigned size=4+length;
    request[at]=(unsigned char)size;
    request[at+1]=(unsigned char)(size>>8);
    request[at+2]=(unsigned char)type;
    request[at+3]=(unsigned char)(type>>8);
    if (value) for (unsigned i=0;i<length;i++) request[at+4+i]=(unsigned char)value[i];
    return at+((size+3)&~3U);
}

static int create_veth(const char *left,const char *right)
{
    unsigned left_length=name_size(left),right_length=name_size(right);
    if (!left_length || !right_length) return 2;
    unsigned char request[128];
    volatile unsigned char *zero=request;
    for (unsigned i=0;i<sizeof(request);i++) zero[i]=0;
    request[4]=16; /* RTM_NEWLINK */
    request[6]=5; request[7]=6; /* REQUEST | ACK | CREATE | EXCL */
    request[8]=1; /* Sequence number */
    unsigned link=append_route_attribute(request,32,3,left,left_length);
    unsigned data=append_route_attribute(request,link+4,1,"veth",5);
    unsigned peer=data+4;
    unsigned end=append_route_attribute(request,peer+20,3,right,right_length);
    append_route_attribute(request,peer,1,0,end-peer-4);
    append_route_attribute(request,data,2,0,end-data-4);
    append_route_attribute(request,link,18,0,end-link-4);
    request[0]=(unsigned char)end;

    long fd=call(NR_SOCKET,16,2,0,0,0,0); /* AF_NETLINK, SOCK_DGRAM, NETLINK_ROUTE */
    if (fd<0) return setup_error("veth-socket",fd);
    long result=call(NR_SENDTO,fd,(long)request,end,0,0,0);
    if (result>=0) {
        struct { unsigned length; unsigned short type,flags; unsigned sequence,port; int error; } ack;
        do { result=call(NR_READ,fd,(long)&ack,sizeof(ack),0,0,0); } while (result==-4);
        if (result>=0) result=result==(long)sizeof(ack) && ack.type==2 && ack.sequence==1 ? ack.error : -71;
    }
    call(NR_CLOSE,fd,0,0,0,0,0);
    return result ? setup_error("veth-create",result) : 0;
}

static int timed_run(int argc, char **argv, char **envp)
{
    if (argc==4 && argv[1][0]=='-' && argv[1][1]=='v' && !argv[1][2])
        return create_veth(argv[2],argv[3]);
    int interpret = 0, reap_descendants = 0;
    while (argc > 1 && argv[1][0] == '-' && argv[1][1] && !argv[1][2]) {
        if (argv[1][1] == 'i') interpret = 1;
        else if (argv[1][1] == 'r') reap_descendants = 1;
        else break;
        argc--;
        argv++;
    }
    const char *program = argc > 3 ? argv[3] : "invalid-arguments";
    long start = now();
    message("BOAROS-CASE START command="); message(program);
    message(" monotonic_ms="); number(start); message("\n");
    int result = run(argc, argv, envp, interpret, reap_descendants);
    long end = now();
    message("BOAROS-CASE END command="); message(program);
    message(" status="); number(result);
    message(" elapsed_ms=");
    if (start >= 0 && end >= start) number(end - start); else message("unavailable");
    message("\n");
    return result;
}

#ifdef CASE_HOST
int main(int argc, char **argv, char **envp) { return timed_run(argc, argv, envp); }
#else
#if defined(__loongarch__)
__asm__(".section .text.start,\"ax\"\n.global _start\n_start:\n"
        "move $a0,$sp\nli.d $t0,-16\nand $sp,$sp,$t0\nbl entry\n"
        "li.d $a7,94\nsyscall 0\n1: b 1b\n");
#else
__asm__(".section .text.start,\"ax\"\n.global _start\n_start:\n"
        "mv a0,sp\nandi sp,sp,-16\ncall entry\nli a7,94\necall\n1: j 1b\n");
#endif
int entry(const unsigned long *sp)
{
    char **argv = (void *)(sp + 1);
    return timed_run((int)sp[0], argv, argv + sp[0] + 1);
}
#endif
