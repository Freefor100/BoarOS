#include "abi.h"

struct wait_timespec { long seconds, nanoseconds; };
struct wait_siginfo {
    int signo, error, code, padding;
    int pid;
    unsigned uid;
    unsigned char extra[104];
};
static volatile int handled_signal;
static void signal_fault_cases(void);
static void signal_child_cases(void);

static void wait_handler(int signal)
{
    handled_signal = signal;
}

static void record_wait(const char *name, long result,
                        const struct wait_siginfo *info, long expected_pid)
{
    abi_record(name, result,
               result > 0 ? info->signo : -1,
               result > 0 ? info->code : -1,
               result > 0 && info->pid == expected_pid,
               result > 0 ? &info->uid : 0,
               result > 0 ? sizeof(info->uid) : 0);
}

static void wait_parent_sleeping(long pid)
{
    char path[40] = "/proc/", digits[20];
    unsigned n = 6, count = 0;
    do { digits[count++] = '0' + pid % 10; pid /= 10; } while (pid);
    while (count) path[n++] = digits[--count];
    const char *tail = "/stat";
    while (*tail) path[n++] = *tail++;
    path[n] = 0;
    for (unsigned attempt = 0; attempt < 100000; ++attempt) {
        long fd = abi_open(path, 0); abi_require(fd >= 0);
        char text[256]; long size = SC3(63, fd, text, sizeof(text));
        abi_require(size > 0 && !SC1(57, fd));
        for (long i = size - 3; i >= 0; --i)
            if (text[i] == ')') { if (text[i + 2] == 'S') return; break; }
        abi_require(!SC0(124));
    }
    abi_require(0);
}

void abi_signal_wait_cases(void)
{
    const unsigned long mask = 1UL << (10 - 1);
    const struct wait_timespec zero = {0, 0};
    const struct wait_timespec brief = {0, 1000000};
    const struct wait_timespec invalid = {0, 1000000000L};
    const struct wait_timespec second = {1, 0};
    struct wait_siginfo info;
    unsigned long old_mask = 0;
    long pid = SC0(172), tid = SC0(178), result;

    result = SC4(137, &mask, &info, &zero, 16);
    abi_record("signal.wait-size", result, -1, -1, 0, 0, 0);
    result = SC4(137, (void *)-1, &info, &zero, 8);
    abi_record("signal.wait-mask-fault", result, -1, -1, 0, 0, 0);
    result = SC4(137, &mask, &info, &invalid, 8);
    abi_record("signal.wait-timeout-invalid", result, -1, -1, 0, 0, 0);
    result = SC4(137, &mask, &info, &zero, 8);
    abi_record("signal.wait-empty", result, -1, -1, 0, 0, 0);
    result = SC4(137, &mask, &info, &brief, 8);
    abi_record("signal.wait-timed-out", result, -1, -1, 0, 0, 0);

    abi_require(SC4(135, 0, &mask, &old_mask, 8) == 0);
    abi_require(SC2(130, tid, 10) == 0);
    result = SC4(137, &mask, &info, &zero, 8);
    record_wait("signal.wait-thread-pending", result, &info, pid);
    abi_require(SC2(129, pid, 10) == 0);
    result = SC4(137, &mask, &info, &zero, 8);
    record_wait("signal.wait-group-pending", result, &info, pid);

    long child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (!child) {
        long parent = SC0(173);
        abi_exit(SC2(129, parent, 10) == 0 ? 0 : 91);
    }
    result = SC4(137, &mask, &info, &second, 8);
    record_wait("signal.wait-child-delivery", result, &info, child);
    int status = 0;
    abi_require(SC4(260, child, &status, 0, 0) == child && status == 0);

    abi_require(SC2(129, pid, 10) == 0);
    result = SC4(137, &mask, (void *)-1, &zero, 8);
    abi_record("signal.wait-info-fault", result, -1, -1, 0, 0, 0);
    result = SC4(137, &mask, &info, &zero, 8);
    abi_record("signal.wait-info-consumed", result, -1, -1, 0, 0, 0);

    struct abi_signal_action action = {.handler = (unsigned long)wait_handler};
    abi_require(SC4(134, 12, &action, 0, 8) == 0);
    child = CALL(220, 17, 0, 0, 0, 0, 0);
    abi_require(child >= 0);
    if (!child) {
        const struct wait_timespec delay = {0, 50000000};
        abi_require(SC2(101, &delay, 0) == 0);
        abi_exit(SC2(129, SC0(173), 12) == 0 ? 0 : 92);
    }
    result = SC4(137, &mask, &info, &second, 8);
    abi_record("signal.wait-interrupted", result, -1, -1,
               handled_signal, 0, 0);
    abi_require(SC4(260, child, &status, 0, 0) == child && status == 0);
    /* 原LTP空集合要求EINTR；直接验证syscall，含SA_RESTART，绕开libc重试策略。
     * 子进程观察父进程已真正睡眠后发信号，避免依赖随机延时。 */
    action.flags = 0x10000000UL;
    abi_require(!SC4(134, 12, &action, 0, 8));
    handled_signal = 0;
    const unsigned long empty = 0;
    unsigned long fs[16];
    int mounted_proc = SC2(43, "/proc", fs) != 0 || fs[0] != 0x9fa0;
    int made_proc = 0;
    if (mounted_proc) {
        long r = SC3(34, -100, "/proc", 0755);
        abi_require(r == 0 || r == -17);
        made_proc = r == 0;
        abi_require(!CALL(40, "proc", "/proc", "proc", 0, 0, 0));
    }
    child = CALL(220, 17, 0, 0, 0, 0, 0); abi_require(child >= 0);
    if (!child) {
        long parent = SC0(173);
        wait_parent_sleeping(parent);
        abi_exit(!SC2(129, parent, 12) ? 0 : 93);
    }
    result = SC4(137, &empty, &info, 0, 8);
    abi_record("signal.wait-empty-restart", result, -1, -1, handled_signal, 0, 0);
    abi_require(result == -4 && handled_signal == 12);
    abi_require(SC4(260, child, &status, 0, 0) == child && status == 0);
    if (mounted_proc) abi_require(!SC2(39, "/proc", 0));
    if (made_proc) abi_require(!SC3(35, -100, "/proc", 0x200));
    abi_require(SC4(134, 12, 0, 0, 8) == 0);
    abi_require(SC4(135, 2, &old_mask, 0, 8) == 0);
    signal_child_cases();
    signal_fault_cases();
}

static volatile int child_handler_seen, child_handler_pid, child_handler_code, child_handler_status;
static void child_info_handler(int signal, struct wait_siginfo *info, void *context)
{
    (void)context;
    if (signal != 17) abi_exit(93);
    child_handler_pid=info->pid;child_handler_code=info->code;
    child_handler_status=*(int *)info->extra;child_handler_seen++;
}
static void record_child(const char *name, long result, const struct wait_siginfo *info, long child)
{
    abi_record(name,result,result==17?*(const int *)info->extra:-1,
        result==17?info->code:-1,result==17 && info->pid==child,
        result==17?&info->uid:0,result==17?sizeof(info->uid):0);
}
static long child_wait_info(const unsigned long *mask, struct wait_siginfo *info, int immediate)
{
    const struct wait_timespec timeout={immediate?0:2,0};
    return SC4(137,mask,info,&timeout,8);
}
static long child_held(int pipefd[2])
{
    abi_require(SC2(59,pipefd,0)==0);
    long child=CALL(220,17,0,0,0,0,0);abi_require(child>=0);
    if(!child) {
        char byte;abi_require(SC1(57,pipefd[1])==0);
        long n;do { n=SC3(63,pipefd[0],&byte,1); } while(n==-4);
        abi_require(n==1);abi_exit(37);
    }
    abi_require(SC1(57,pipefd[0])==0);return child;
}
static void child_release(int pipefd[2])
{ char byte=1;abi_require(SC3(64,pipefd[1],&byte,1)==1 && SC1(57,pipefd[1])==0); }
static void signal_child_cases(void)
{
    const unsigned long mask=1UL<<16;
    unsigned long oldmask;
    struct abi_signal_action saved, action={0};struct wait_siginfo info;
    abi_require(SC4(135,0,&mask,&oldmask,8)==0);
    abi_require(SC4(134,17,&action,&saved,8)==0);
    while(child_wait_info(&mask,&info,1)==17) { }
    int pipefd[2],status=0;long child=child_held(pipefd);
    abi_require(SC2(129,child,19)==0 && SC4(260,child,&status,2,0)==child);
    long result=child_wait_info(&mask,&info,0);record_child("signal.child-stop",result,&info,child);
    abi_require(SC2(129,child,18)==0 && SC4(260,child,&status,8,0)==child);
    result=child_wait_info(&mask,&info,0);record_child("signal.child-continue",result,&info,child);
    child_release(pipefd);
    result=child_wait_info(&mask,&info,0);record_child("signal.child-exit",result,&info,child);
    abi_require(SC4(260,child,&status,0,0)==child && status==(37<<8));
    child=child_held(pipefd);abi_require(SC2(129,child,9)==0);
    result=child_wait_info(&mask,&info,0);record_child("signal.child-killed",result,&info,child);
    abi_require(SC1(57,pipefd[1])==0 && SC4(260,child,&status,0,0)==child && status==9);

    /* Two committed exits leave one standard signal, with the first payload. */
    long first=CALL(220,17,0,0,0,0,0);abi_require(first>=0);if(!first)abi_exit(31);
    abi_require(SC4(260,first,&status,0,0)==first);
    long second=CALL(220,17,0,0,0,0,0);abi_require(second>=0);if(!second)abi_exit(32);
    abi_require(SC4(260,second,&status,0,0)==second);
    result=child_wait_info(&mask,&info,0);record_child("signal.child-coalesced",result,&info,first);
    abi_record("signal.child-coalesced-empty",child_wait_info(&mask,&info,1),-1,-1,0,0,0);

    action.flags=1;abi_require(SC4(134,17,&action,0,8)==0);
    child=child_held(pipefd);
    abi_require(SC2(129,child,19)==0 && SC4(260,child,&status,2,0)==child);
    abi_record("signal.child-nocldstop",child_wait_info(&mask,&info,1),-1,-1,0,0,0);
    abi_require(SC2(129,child,18)==0 && SC4(260,child,&status,8,0)==child);
    abi_record("signal.child-nocldcontinue",child_wait_info(&mask,&info,1),-1,-1,0,0,0);
    child_release(pipefd);result=child_wait_info(&mask,&info,0);
    record_child("signal.child-nocldstop-exit",result,&info,child);
    abi_require(SC4(260,child,&status,0,0)==child);
    action.flags=2;abi_require(SC4(134,17,&action,0,8)==0);
    child=child_held(pipefd);child_release(pipefd);result=child_wait_info(&mask,&info,0);
    record_child("signal.child-nocldwait",result,&info,child);
    abi_record("signal.child-nocldwait-reap",SC4(260,child,&status,0,0),-1,-1,0,0,0);
    action=(struct abi_signal_action){.handler=1};abi_require(SC4(134,17,&action,0,8)==0);
    child=child_held(pipefd);child_release(pipefd);
    abi_record("signal.child-ignored-reap",SC4(260,child,&status,0,0),-1,-1,0,0,0);
    abi_record("signal.child-ignored-pending",child_wait_info(&mask,&info,1),-1,-1,0,0,0);

    action=(struct abi_signal_action){.handler=(unsigned long)child_info_handler,.flags=4};
    abi_require(SC4(134,17,&action,0,8)==0 && SC4(135,1,&mask,0,8)==0);
    child_handler_seen=0;child=child_held(pipefd);child_release(pipefd);
    do { result=SC4(260,child,&status,0,0); } while(result==-4);
    abi_require(result==child);
    /* A syscall return delivers the pending handler before user code resumes. */
    abi_record("signal.child-handler",child_handler_seen,child_handler_status,
        child_handler_code,child_handler_pid==child,0,0);
    abi_require(SC4(135,0,&mask,0,8)==0 && SC4(134,17,&saved,0,8)==0);
    while(child_wait_info(&mask,&info,1)==17) { }
    abi_require(SC4(135,2,&oldmask,0,8)==0);
}

static volatile unsigned long fault_expected_address;
static volatile int fault_expected_signal, fault_expected_code, fault_repair_mode, fault_count;
static void fault_info_handler(int signal, struct wait_siginfo *info, void *context)
{
#if defined(__aarch64__)
    unsigned long *pc = &((struct abi_arm64_ucontext *)context)->pc;
#else
    unsigned long *pc = (void *)((unsigned char *)context + 176);
#endif
    unsigned long address = *(unsigned long *)((unsigned char *)info + 16);
    if (signal != fault_expected_signal || info->code != fault_expected_code ||
        address != (fault_expected_address ? fault_expected_address : *pc)) abi_exit(91);
    fault_count++;
    if (fault_repair_mode == 1) {
        if (SC3(226, address, ABI_PAGE_SIZE, 3)) abi_exit(92);
    } else if (fault_repair_mode == 2) {
        if ((unsigned long)CALL(222, address, ABI_PAGE_SIZE, 3, 0x32, -1, 0) != address) abi_exit(93);
    } else *pc += 4;
}
static void signal_fault_cases(void)
{
    static const char *names[] = {"signal.fault-accerr", "signal.fault-maperr",
        "signal.fault-bus", "signal.fault-ill", "signal.fault-trap"};
    for (unsigned scenario = 0; scenario < 5; scenario++) {
        long child = CALL(220, 17, 0, 0, 0, 0, 0);
        abi_require(child >= 0);
        if (!child) {
            fault_count = 0; fault_expected_address = 0;
            fault_expected_signal = scenario < 2 ? 11 : scenario == 2 ? 7 : scenario == 3 ? 4 : 5;
            fault_expected_code = scenario == 0 || scenario == 2 ? 2 : 1;
            fault_repair_mode = scenario == 0 ? 1 : scenario == 1 ? 2 : 0;
            struct abi_signal_action action = {.handler = (unsigned long)fault_info_handler, .flags = 4};
            abi_require(SC4(134, fault_expected_signal, &action, 0, 8) == 0);
            if (scenario < 2) {
                long page = CALL(222, 0, ABI_PAGE_SIZE, 0, 0x22, -1, 0);
                abi_require(page > 0);
                fault_expected_address = page;
                if (scenario == 1) abi_require(SC2(215, page, ABI_PAGE_SIZE) == 0);
                *(volatile unsigned char *)page = 0x6b;
                abi_require(*(volatile unsigned char *)page == 0x6b);
            } else if (scenario == 2) {
                long fd = SC4(56, -100, "/fault-diff", 0102 | 01000, 0600);
                abi_require(fd >= 0);
                long page = CALL(222, 0, ABI_PAGE_SIZE, 1, 2, fd, 0);
                abi_require(page > 0);
                fault_expected_address = page;
                unsigned long value;
#if defined(__loongarch__)
                __asm__ volatile("ld.d %0, %1, 0"
                    : "=r"(value) : "r"(page) : "memory");
#elif defined(__aarch64__)
                __asm__ volatile("ldr %0, [%1]" : "=r"(value) : "r"(page) : "memory");
#else
                __asm__ volatile(".option push\n.option norvc\nld %0, 0(%1)\n.option pop"
                    : "=r"(value) : "r"(page) : "memory");

#endif
                (void)value;
            } else if (scenario == 3) {
#if defined(__loongarch__)
                __asm__ volatile(".word 0" ::: "memory");
#elif defined(__aarch64__)
                __asm__ volatile(".inst 0" ::: "memory");
#else
                __asm__ volatile(".option push\n.option norvc\n.word 0\n.option pop" ::: "memory");
#endif
            } else {
#if defined(__loongarch__)
                __asm__ volatile("break 0" ::: "memory");
#elif defined(__aarch64__)
                __asm__ volatile("brk #0" ::: "memory");
#else
                __asm__ volatile(".option push\n.option norvc\nebreak\n.option pop" ::: "memory");
#endif
            }
            abi_exit(fault_count == 1 ? 0 : 94);
        }
        int status = 0;
        abi_require(SC4(260, child, &status, 0, 0) == child);
        abi_record(names[scenario], status == 0, -1, -1, 0, 0, 0);
    }
    abi_require(SC3(35, -100, "/fault-diff", 0) == 0);
}
