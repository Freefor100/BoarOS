#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <linux/fanotify.h>
#include <linux/openat2.h>
#include <linux/stat.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>
#include <time.h>

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#endif

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "IO_URING FAIL at line %d: %s (errno=%d)\n", __LINE__, #condition, errno); \
        exit(1); \
    } \
} while (0)

struct ring {
    struct io_uring_params params;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    uint32_t *sq_head, *sq_tail, *sq_array, *cq_head, *cq_tail, *sq_flags;
    void *shared;
    size_t shared_size, sqe_size;
    int fd;
};

static uint32_t *word(void *base, uint32_t offset)
{
    return (uint32_t *)((char *)base + offset);
}
static struct ring setup_flags(unsigned entries, unsigned flags)
{
    struct ring r = {0};
    r.params.flags = flags;
    r.fd = syscall(SYS_io_uring_setup, entries, &r.params);
    CHECK(r.fd >= 0);
    CHECK((r.params.features & IORING_FEAT_SINGLE_MMAP) != 0);
    CHECK(fcntl(r.fd, F_GETFD) == FD_CLOEXEC);
    size_t sq_size = r.params.sq_off.array + r.params.sq_entries * sizeof(uint32_t);
    size_t cq_size = r.params.cq_off.cqes + r.params.cq_entries * sizeof(*r.cqes);
    r.shared_size = sq_size > cq_size ? sq_size : cq_size;
    r.shared = mmap(NULL, r.shared_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                    r.fd, IORING_OFF_SQ_RING);
    CHECK(r.shared != MAP_FAILED);
    r.sqe_size = r.params.sq_entries * sizeof(*r.sqes);
    r.sqes = mmap(NULL, r.sqe_size, PROT_READ | PROT_WRITE, MAP_SHARED,
                  r.fd, IORING_OFF_SQES);
    CHECK(r.sqes != MAP_FAILED);
    r.sq_head = word(r.shared, r.params.sq_off.head);
    r.sq_tail = word(r.shared, r.params.sq_off.tail);
    r.sq_array = word(r.shared, r.params.sq_off.array);
    r.sq_flags = word(r.shared, r.params.sq_off.flags);
    r.cq_head = word(r.shared, r.params.cq_off.head);
    r.cq_tail = word(r.shared, r.params.cq_off.tail);
    r.cqes = (struct io_uring_cqe *)((char *)r.shared + r.params.cq_off.cqes);
    CHECK(!*r.sq_head && !*r.sq_tail && !*r.cq_head && !*r.cq_tail);
    CHECK(*word(r.shared, r.params.sq_off.ring_mask) == r.params.sq_entries - 1);
    CHECK(*word(r.shared, r.params.cq_off.ring_mask) == r.params.cq_entries - 1);
    return r;
}

static struct ring setup(unsigned entries)
{
    return setup_flags(entries, 0);
}

static void push(struct ring *r, const struct io_uring_sqe *sqe)
{
    uint32_t tail = __atomic_load_n(r->sq_tail, __ATOMIC_RELAXED);
    uint32_t slot = tail & (r->params.sq_entries - 1);
    r->sqes[slot] = *sqe;
    r->sq_array[slot] = slot;
    __atomic_store_n(r->sq_tail, tail + 1, __ATOMIC_RELEASE);
}
static long enter(struct ring *r, unsigned submit, unsigned min_complete, unsigned flags)
{
    return syscall(SYS_io_uring_enter, r->fd, submit, min_complete, flags, NULL, 0);
}
struct completion { uint64_t data; int32_t result; uint32_t flags; };
static struct completion pop(struct ring *r)
{
    uint32_t head = __atomic_load_n(r->cq_head, __ATOMIC_RELAXED);
    if (__atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE) == head)
        CHECK(enter(r, 0, 1, IORING_ENTER_GETEVENTS) == 0);
    CHECK(__atomic_load_n(r->cq_tail, __ATOMIC_ACQUIRE) != head);
    const struct io_uring_cqe *slot = &r->cqes[head & (r->params.cq_entries - 1)];
    struct completion cqe = {slot->user_data, slot->res, slot->flags};
    __atomic_store_n(r->cq_head, head + 1, __ATOMIC_RELEASE);
    return cqe;
}
static void expect(struct ring *r, uint64_t user_data, int result)
{
    struct completion cqe = pop(r);
    CHECK(cqe.data == user_data && cqe.result == result && cqe.flags == 0);
}
static int op(struct ring *r, struct io_uring_sqe sqe)
{
    sqe.user_data = 0x987;
    push(r, &sqe);
    CHECK(enter(r, 1, 1, IORING_ENTER_GETEVENTS) == 1);
    struct completion event = pop(r);
    CHECK(event.data == sqe.user_data);
    return event.result;
}
static void destroy(struct ring *r)
{
    CHECK(!close(r->fd));
    CHECK(!munmap(r->sqes, r->sqe_size));
    CHECK(!munmap(r->shared, r->shared_size));
}

static void nop_and_overflow(void)
{
    struct ring r = setup(3);
    CHECK(r.params.sq_entries == 4 && r.params.cq_entries == 8);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event interest = {.events = EPOLLIN, .data.u64 = 7};
    CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, r.fd, &interest));
    CHECK(!epoll_wait(ep, &interest, 1, 0));
    int alias = dup(r.fd);
    CHECK(alias >= 0 && !close(r.fd));
    r.fd = alias;
    for (unsigned i = 0; i < 12; i += 4) {
        for (unsigned j = 0; j < 4; j++) {
            struct io_uring_sqe sqe = {.opcode = IORING_OP_NOP, .fd = -1, .user_data = i+j};
            push(&r, &sqe);
        }
        CHECK(enter(&r, 4, 0, 0) == 4);
    }
    CHECK(*r.sq_head == 12);
    CHECK(epoll_wait(ep, &interest, 1, 0) == 1 && interest.data.u64 == 7);
    for (unsigned i = 0; i < 12; i++)
        expect(&r, i, 0);
    CHECK(!close(ep));
    destroy(&r);
    puts("IO_URING PASS mapped queues, wraparound, overflow and epoll");
}

static void completion_reservation_prefix(void)
{
    struct ring r=setup(4);
    for (unsigned i=0;i<6;i++) {
        const struct io_uring_sqe nop={.opcode=IORING_OP_NOP,.fd=-1,.user_data=i};
        push(&r,&nop);
        if (i==3 || i==5) CHECK(enter(&r,i==3?4:2,0,0)==(i==3?4:2));
    }
    const struct io_uring_sqe bad={.opcode=255,.fd=-1,.user_data=6};
    const struct io_uring_sqe next={.opcode=IORING_OP_NOP,.fd=-1,.user_data=7};
    push(&r,&bad);
    push(&r,&next);
    CHECK(enter(&r,2,0,0)==1 && *r.cq_tail==7);
    CHECK(enter(&r,1,0,0)==1 && *r.cq_tail==8);
    for (unsigned i=0;i<8;i++) expect(&r,i,i==6?-EINVAL:0);
    destroy(&r);
}

/* Span two completion batches, then fall back to a descriptor operation.
 * Submitting CLOSE on the ring itself must leave the ring usable. */
static void mixed_completion_prefix(void)
{
    struct ring r=setup(32);
    for (unsigned i=0;i<23;i++)
        push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_NOP,.fd=-1,.user_data=i});
    push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_CLOSE,.fd=r.fd,.user_data=23});
    CHECK(enter(&r,24,24,IORING_ENTER_GETEVENTS)==24);
    for (unsigned i=0;i<23;i++) expect(&r,i,0);
    expect(&r,23,-EBADF);
    CHECK(!op(&r,(struct io_uring_sqe){.opcode=IORING_OP_NOP,.fd=-1}));
    destroy(&r);
}

static void regular_io(void)
{
    int fd = open("uring-data", O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0);
    struct ring r = setup(8);
    char first[] = "buffered hello", second[sizeof(first)] = {0};
    struct io_uring_sqe sqe = {
        .opcode = IORING_OP_WRITE, .fd = fd, .off = 0, .addr = (uintptr_t)first,
        .len = sizeof(first), .user_data = 21, .flags = IOSQE_IO_LINK,
    };
    push(&r, &sqe);
    sqe = (struct io_uring_sqe){
        .opcode = IORING_OP_READ, .fd = fd, .off = 0, .addr = (uintptr_t)second,
        .len = sizeof(second), .user_data = 22,
    };
    push(&r, &sqe);
    CHECK(enter(&r, 2, 2, IORING_ENTER_GETEVENTS) == 2);
    expect(&r, 21, sizeof(first));
    expect(&r, 22, sizeof(second));
    CHECK(!memcmp(first, second, sizeof(first)));
    CHECK(!close(fd) && !unlink("uring-data"));
    destroy(&r);
    puts("IO_URING PASS linked write and read");
}

static void interrupt_wait(int sig)
{
    (void)sig;
}

static void wait_until_sleep(pid_t child)
{
    char path[64],text[512];
    snprintf(path,sizeof(path),"/proc/%ld/stat",(long)child);
    for (;;) {
        int fd=open(path,O_RDONLY);
        CHECK(fd>=0);
        ssize_t n=read(fd,text,sizeof(text)-1);
        CHECK(n>0 && !close(fd));
        text[n]=0;
        char *p=strrchr(text,')');
        CHECK(p && p[1]==' ' && p[2]!='Z');
        if (p[2]=='S') return;
        sched_yield();
    }
}

/* Let the waiting processes observe the same tail. Only the parent consumes it. */
enum wait_condition { COUNT_READY, TIMER_EXPIRED, SIGNAL_RECEIVED };
static pid_t completion_waiter(struct ring *r, unsigned minimum, enum wait_condition condition)
{
    pid_t child=fork();
    CHECK(child>=0);
    if (!child) {
        alarm(5);
        if (condition==SIGNAL_RECEIVED) {
            struct sigaction act={.sa_handler=interrupt_wait};
            sigemptyset(&act.sa_mask);
            CHECK(!sigaction(SIGUSR1,&act,NULL));
            CHECK(enter(r,0,minimum,IORING_ENTER_GETEVENTS)==-1 && errno==EINTR);
        } else {
            CHECK(!enter(r,0,minimum,IORING_ENTER_GETEVENTS));
            unsigned tail=__atomic_load_n(r->cq_tail,__ATOMIC_ACQUIRE);
            CHECK(condition==COUNT_READY ? tail>=minimum : tail==1);
        }
        _exit(0);
    }
    wait_until_sleep(child);
    return child;
}

static void joined_waiter(pid_t child)
{
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

static int shared_table_waiter(void *opaque)
{
    struct ring *r=opaque;
    alarm(5);
    CHECK(!enter(r,0,1,IORING_ENTER_GETEVENTS));
    expect(r,42,POLLIN);
    return 0;
}

static void replace_waited_descriptor(void)
{
    static _Alignas(16) unsigned char stack[65536];
    struct ring r=setup(8);
    int source=eventfd(0,EFD_NONBLOCK);
    CHECK(source>=0);
    push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_POLL_ADD,.fd=source,
        .poll32_events=POLLIN,.user_data=42});
    CHECK(enter(&r,1,0,0)==1);
    pid_t child=clone(shared_table_waiter,stack+sizeof(stack),SIGCHLD|CLONE_FILES,&r);
    CHECK(child>=0);
    wait_until_sleep(child);
    /* Replace the shared slot while the child waits on the original ring. */
    CHECK(dup2(source,r.fd)==r.fd);
    uint64_t count=1;
    CHECK(write(r.fd,&count,sizeof(count))==sizeof(count));
    joined_waiter(child);
    CHECK(!close(source));
    destroy(&r);
}

static void completion_thresholds(void)
{
    if (access("/proc/self/stat",F_OK)) {
        CHECK(errno==ENOENT);
        CHECK(!mkdir("/proc",0555) || errno==EEXIST);
        CHECK(!mount("proc","/proc","proc",0,NULL) || errno==EBUSY);
    }
    struct ring r=setup(8);
    int fd=open("uring-count",O_RDWR|O_CREAT|O_TRUNC,0600);
    CHECK(fd>=0);
    char values[]="abc";
    pid_t low=completion_waiter(&r,1,COUNT_READY);
    pid_t high=completion_waiter(&r,3,COUNT_READY);
    struct pollfd poller={.fd=r.fd,.events=POLLIN};
    CHECK(!poll(&poller,1,0));
    int status;
    for (unsigned i=0;i<3;i++) {
        struct io_uring_sqe sqe={.opcode=IORING_OP_WRITE,.flags=IOSQE_ASYNC,
            .fd=fd,.addr=(uintptr_t)&values[i],.len=1,.off=i,.user_data=i};
        push(&r,&sqe);
        CHECK(enter(&r,1,0,0)==1);
        if (!i) {
            CHECK(poll(&poller,1,3000)==1 && poller.revents&POLLIN);
            joined_waiter(low);
            CHECK(!waitpid(high,&status,WNOHANG));
            /* The first slot counts towards the original target of three. */
            expect(&r,0,1);
            CHECK(!poll(&poller,1,0));
        }
    }
    joined_waiter(high);
    unsigned seen=1;
    for (unsigned i=1;i<3;i++) {
        struct completion c=pop(&r);
        CHECK(c.result==1 && c.data<3 && !(seen&(1U<<c.data)));
        seen|=1U<<c.data;
    }
    char bytes[3];
    CHECK(pread(fd,bytes,3,0)==3 && !memcmp(bytes,values,3));
    CHECK(!close(fd) && !unlink("uring-count"));
    destroy(&r);
    r=setup(4);
    pid_t interrupted=completion_waiter(&r,2,SIGNAL_RECEIVED);
    CHECK(!kill(interrupted,SIGUSR1));
    joined_waiter(interrupted);
    pid_t timer=completion_waiter(&r,2,TIMER_EXPIRED);
    struct timespec delay={.tv_nsec=1000000};
    struct io_uring_sqe expiry={.opcode=IORING_OP_TIMEOUT,.fd=-1,
        .addr=(uintptr_t)&delay,.len=1,.user_data=22};
    push(&r,&expiry);
    CHECK(enter(&r,1,0,0)==1);
    joined_waiter(timer);
    struct timespec zero={0};
    struct io_uring_getevents_arg arg={.ts=(uintptr_t)&zero};
    CHECK(!syscall(SYS_io_uring_enter,r.fd,0,2,IORING_ENTER_GETEVENTS|IORING_ENTER_EXT_ARG,
        &arg,sizeof(arg)));
    expect(&r,22,-ETIME);
    CHECK(syscall(SYS_io_uring_enter,r.fd,0,2,IORING_ENTER_GETEVENTS|IORING_ENTER_EXT_ARG,
        &arg,sizeof(arg))==-1 && errno==ETIME);
    destroy(&r);
    puts("IO_URING PASS poll and concurrent completion thresholds");
}

static void resident_read_pair(void)
{
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    unsigned char source[96];
    for (unsigned i=0;i<sizeof(source);i++) source[i]=(unsigned char)(i+1);
    unsigned char *output=mmap(NULL,2*page,PROT_READ|PROT_WRITE,
        MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    int fd=open("uring-pair",O_CREAT|O_TRUNC|O_RDWR,0600);
    CHECK(output!=MAP_FAILED && fd>=0 && write(fd,source,sizeof(source))==sizeof(source));
    struct ring r=setup(4);
    unsigned char *cross=output+page-24;
    struct io_uring_sqe scalar={.opcode=IORING_OP_READ,.fd=fd,.off=UINT64_MAX,
        .addr=(uintptr_t)cross,.len=64};
    memset(output,0,2*page);
    CHECK(lseek(fd,32,SEEK_SET)==32 && op(&r,scalar)==64 && !memcmp(cross,source+32,64));
    CHECK(lseek(fd,0,SEEK_CUR)==96);
    scalar.off=32;
    CHECK(!madvise(output+page,page,MADV_DONTNEED));
    CHECK(op(&r,scalar)==64 && !memcmp(cross,source+32,64));
    memset(cross,0x88,64);
    CHECK(!mprotect(output+page,page,PROT_NONE));
    CHECK(op(&r,scalar)==24 && !memcmp(cross,source+32,24));
    CHECK(lseek(fd,0,SEEK_CUR)==96);
    int alias=dup(fd);
    CHECK(alias>=0);
    scalar.off=UINT64_MAX;
    for (unsigned async=0;async<2;async++) {
        scalar.flags=async ? IOSQE_ASYNC : 0;
        memset(cross,0,24);
        CHECK(lseek(alias,32,SEEK_SET)==32 && op(&r,scalar)==24);
        CHECK(!memcmp(cross,source+32,24));
        CHECK(lseek(alias,0,SEEK_CUR)==(async ? 56 : 32));
    }
    scalar.flags=0;
    CHECK(lseek(alias,72,SEEK_SET)==72 && op(&r,scalar)==24);
    CHECK(lseek(alias,0,SEEK_CUR)==96 && !memcmp(cross,source+72,24));
    CHECK(!close(alias));
    CHECK(!mprotect(output+page,page,PROT_READ|PROT_WRITE));
    for (unsigned i=24;i<64;i++) CHECK(cross[i]==0x88);
    /* A short overwrite must leave the inaccessible suffix untouched. */
    struct io_uring_sqe wr={.opcode=IORING_OP_WRITE,.fd=fd,.off=0,
        .addr=(uintptr_t)cross,.len=64};
    unsigned char check[64];
    memset(cross,0x31,64);
    CHECK(op(&r,wr)==64 && pread(fd,check,sizeof(check),0)==64);
    CHECK(!memcmp(check,cross,64));
    memset(cross,0x42,24);
    CHECK(!mprotect(output+page,page,PROT_NONE));
    CHECK(op(&r,wr)==24);
    CHECK(pread(fd,check,sizeof(check),0)==64 && lseek(fd,0,SEEK_CUR)==96);
    for (unsigned i=0;i<64;i++) CHECK(check[i]==(i<24 ? 0x42 : 0x31));
    CHECK(!mprotect(output+page,page,PROT_READ|PROT_WRITE));
    /* Check the worker copy independently of the submitter's buffer. */
    memset(output,0,64);
    scalar=(struct io_uring_sqe){.opcode=IORING_OP_READ,.flags=IOSQE_ASYNC,
        .fd=fd,.addr=(uintptr_t)output,.len=64};
    CHECK(op(&r,scalar)==64 && !memcmp(output,check,64));
    CHECK(!close(fd) && !unlink("uring-pair") && !munmap(output,2*page));
    destroy(&r);
    puts("IO_URING PASS resident, missing and protected second destination page");
}

/* Preserve the original completion boundaries across a short final
 * range, a later user fault and a descriptor change in the same batch. */
static void adjacent_io(void)
{
    struct ring r=setup(8);
    unsigned char input[512];
    for (unsigned i=0;i<sizeof(input);i++) input[i]=(unsigned char)(i^(i>>8));
    int fd=open("uring-adjacent",O_CREAT|O_TRUNC|O_RDWR,0600);
    CHECK(fd>=0 && write(fd,input,sizeof(input))==(ssize_t)sizeof(input));
    size_t page=sysconf(_SC_PAGESIZE);
    unsigned char *out=mmap(NULL,2*page,PROT_READ|PROT_WRITE,MAP_ANONYMOUS|MAP_PRIVATE,-1,0);
    CHECK(out!=MAP_FAILED);
    /* Leave three completion slots free for eight adjacent reads. After
     * draining the overflow, repeat across the end of the ring. */
    for (unsigned n=0;n<13;) {
        unsigned count=n==0 ? 8 : 5;
        for (unsigned i=0;i<count;i++)
            push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_NOP,.fd=-1,.user_data=n+i});
        CHECK(enter(&r,count,0,0)==count);
        n+=count;
    }
    for (unsigned pass=0;pass<3;pass++) {
        memset(out,0,512);
        for (unsigned i=0;i<8;i++)
            push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_READ,.fd=fd,.off=i*64,
                .len=64,.addr=(uintptr_t)(out+i*64),.user_data=60+i});
        CHECK(enter(&r,8,0,0)==8);
        if (!pass) for (unsigned i=0;i<13;i++) expect(&r,i,0);
        unsigned seen=0;
        for (unsigned i=0;i<8;i++) {
            struct completion c=pop(&r);
            CHECK(c.result==64 && !c.flags && c.data>=60 && c.data<68);
            seen|=1U<<(c.data-60);
        }
        CHECK(seen==255 && !memcmp(out,input,512));
    }
    for (unsigned async=0;async<2;async++) {
        for (unsigned pass=0;pass<4;pass++) {
            unsigned char *target=pass==2 ? out+page-192 : out;
            memset(out,0xaa,2*page);
            if (pass==2) CHECK(!mprotect(out+page,page,PROT_NONE));
            if (pass==3) CHECK(!madvise(out,page,MADV_DONTNEED));
            unsigned start=pass==1 ? 363 : 0;
            for (unsigned i=0;i<8;i++) {
                int which=(pass==0 && i==4) ? -1 : fd;
                struct io_uring_sqe sqe={.opcode=IORING_OP_READ,.fd=which,
                    .flags=async ? IOSQE_ASYNC : 0,.len=64,.off=start+i*64,
                    .addr=(uintptr_t)(target+i*64),.user_data=100+i};
                push(&r,&sqe);
            }
            unsigned submitted=0,seen=0;
            while (submitted<8) {
                long n=enter(&r,8-submitted,0,0);
                CHECK(n>0 && n<=8-submitted);
                submitted+=(unsigned)n;
            }
            for (unsigned i=0;i<8;i++) {
                struct completion c=pop(&r);
                CHECK(c.data>=100 && c.data<108);
                unsigned slot=(unsigned)c.data-100;
                CHECK(!(seen&(1U<<slot)));
                seen|=1U<<slot;
                int want=64;
                if (pass==0 && slot==4) want=-EBADF;
                if (pass==1 && slot>=2) want=slot==2 ? 21 : 0;
                if (pass==2 && slot>=3) want=-EFAULT;
                CHECK(c.result==want);
            }
            if (pass==2) CHECK(!mprotect(out+page,page,PROT_READ|PROT_WRITE));
            for (unsigned i=0;i<512;i++) {
                int skipped=(pass==0 && i/64==4) || (pass==1 && i>=149) || (pass==2 && i>=192);
                CHECK(target[i]==(skipped ? 0xaa : input[start+i]));
            }
            CHECK(lseek(fd,0,SEEK_CUR)==512);
        }
    }
    for (unsigned pass=0;pass<2;pass++) {
        unsigned char *source=pass ? out+page-192 : out;
        for (unsigned i=0;i<512;i++) source[i]=(unsigned char)(i*17+pass+1);
        if (pass) CHECK(!mprotect(out+page,page,PROT_NONE));
        for (unsigned i=0;i<8;i++) {
            struct io_uring_sqe sqe={.opcode=IORING_OP_WRITE,.fd=fd,
                .len=64,.off=i*64,.addr=(uintptr_t)(source+i*64),.user_data=100+i};
            push(&r,&sqe);
        }
        CHECK(enter(&r,8,8,IORING_ENTER_GETEVENTS)==8);
        unsigned seen=0;
        for (unsigned i=0;i<8;i++) {
            struct completion c=pop(&r);
            CHECK(c.data>=100 && c.data<108);
            unsigned slot=(unsigned)c.data-100;
            CHECK(!(seen&(1U<<slot)));
            seen|=1U<<slot;
            CHECK(c.result==(pass && slot>=3 ? -EFAULT : 64));
        }
        if (pass) CHECK(!mprotect(out+page,page,PROT_READ|PROT_WRITE));
        CHECK(pread(fd,input,512,0)==512 && lseek(fd,0,SEEK_CUR)==512);
        for (unsigned i=0;i<512;i++)
            CHECK(input[i]==(unsigned char)(i*17+1+(pass && i<192)));
    }
    CHECK(!close(fd) && !unlink("uring-adjacent") && !munmap(out,2*page));
    destroy(&r);
    puts("IO_URING PASS adjacent reads and writes preserve errors, EOF, contents and position");
}

/* Several completions can share the inode writer. Each inaccessible range
 * still fails independently and cannot hide the following valid write. */
static void worker_write_ranges(void)
{
    enum { chunk=4096, count=8, length=chunk*count };
    size_t page=sysconf(_SC_PAGESIZE);
    CHECK(page<=length/2 && !(page%chunk));
    struct ring r=setup(count);
    unsigned char *src=mmap(NULL,length,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    unsigned char *out=malloc(length);
    int fd=open("uring-ranges",O_RDWR|O_CREAT|O_TRUNC,0600);
    CHECK(fd>=0 && src!=MAP_FAILED && out);
    memset(src,0x1a,length);
    CHECK(write(fd,src,length)==length && !fsync(fd));
    CHECK(lseek(fd,17,SEEK_SET)==17);
    for (unsigned pass=0;pass<3;pass++) {
        for (unsigned i=0;i<count;i++) memset(src+i*chunk,20*pass+i,chunk);
        if (pass==1) CHECK(!mprotect(src+page,page,PROT_NONE));
        for (unsigned i=0;i<count;i++)
            push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_WRITE,.flags=IOSQE_ASYNC,
                .fd=fd,.addr=(uintptr_t)(src+i*chunk),.len=chunk,.off=i*chunk,.user_data=i});
        CHECK(enter(&r,count,count,IORING_ENTER_GETEVENTS)==count);
        unsigned seen=0;
        for (unsigned i=0;i<count;i++) {
            struct completion c=pop(&r);
            CHECK(c.data<count && !(seen&(1U<<c.data)));
            seen|=1U<<c.data;
            int fault=pass==1 && c.data*chunk>=page && c.data*chunk<2*page;
            CHECK(c.result==(fault ? -EFAULT : chunk));
        }
        if (pass==1) CHECK(!mprotect(src+page,page,PROT_READ|PROT_WRITE));
        CHECK(lseek(fd,0,SEEK_CUR)==17 && pread(fd,out,length,0)==length);
        for (unsigned i=0;i<length;i++) {
            int unchanged=pass==1 && i>=page && i<2*page;
            CHECK(out[i]==(unchanged ? 0 : pass*20)+i/chunk);
        }
    }
    CHECK(!fsync(fd) && !posix_fadvise(fd,0,length,POSIX_FADV_DONTNEED));
    CHECK(pread(fd,out,length,0)==length && !memcmp(out,src,length));
    for (unsigned worker=0;worker<2;worker++) {
        memset(src,0,length);
        CHECK(!mprotect(src+page,page,PROT_NONE));
        for (unsigned i=0;i<count;i++)
            push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_READ,
                .flags=worker ? IOSQE_ASYNC : 0,.fd=fd,.addr=(uintptr_t)(src+i*chunk),
                .len=chunk,.off=i*chunk,.user_data=i});
        CHECK(enter(&r,count,count,IORING_ENTER_GETEVENTS)==count);
        unsigned seen=0;
        for (unsigned i=0;i<count;i++) {
            struct completion c=pop(&r);
            CHECK(c.data<count && !(seen&(1U<<c.data)));
            seen|=1U<<c.data;
            int fault=c.data*chunk>=page && c.data*chunk<2*page;
            CHECK(c.result==(fault ? -EFAULT : chunk));
        }
        CHECK(!mprotect(src+page,page,PROT_READ|PROT_WRITE));
        CHECK(!memcmp(src,out,page) && !memcmp(src+2*page,out+2*page,length-2*page));
        for (size_t i=page;i<2*page;i++) CHECK(!src[i]);
    }
    CHECK(!munmap(src,length) && !close(fd) && !unlink("uring-ranges"));
    free(out);
    destroy(&r);
    puts("IO_URING PASS adjacent file I/O: per-range fault, offset and durable readback");
}

static void resident_read_vectors(void)
{
    size_t page=(size_t)sysconf(_SC_PAGESIZE);
    size_t first=page*(page==4096?28U:2U);
    size_t last=first+page;
    size_t size=last+page;
    unsigned char *source=malloc(size);
    unsigned char *output=mmap(NULL,size,PROT_READ|PROT_WRITE,
        MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(source && output!=MAP_FAILED);
    for (size_t i=0;i<size;i++) source[i]=(unsigned char)(i^(i>>7));
    int fd=open("uring-resident-read",O_CREAT|O_TRUNC|O_RDWR,0600);
    CHECK(fd>=0 && write(fd,source,size)==(ssize_t)size);
    struct ring r=setup(4);
    struct iovec vectors[]={{output+page/2,first},{output+last,page/2}};
    struct io_uring_sqe request={.opcode=IORING_OP_READV,.fd=fd,.off=page/3,
        .addr=(uintptr_t)vectors,.len=2,.user_data=201};
    for (unsigned cold=0;cold<2;cold++) {
        memset(output,0x4f,size);
        if (cold) CHECK(!madvise(output,size,MADV_DONTNEED));
        CHECK(op(&r,request)==(int)(first+page/2));
        CHECK(!memcmp(vectors[0].iov_base,source+page/3,vectors[0].iov_len));
        CHECK(!memcmp(vectors[1].iov_base,source+page/3+vectors[0].iov_len,vectors[1].iov_len));
    }
    struct iovec aligned={output,size};
    struct io_uring_sqe whole={.opcode=IORING_OP_READV,.fd=fd,
        .addr=(uintptr_t)&aligned,.len=1,.user_data=202};
    CHECK(op(&r,whole)==(int)size && !memcmp(output,source,size));
    memset(output,0x4f,size);
    CHECK(!mprotect(output+last,page,PROT_NONE));
    CHECK(op(&r,whole)==(int)last && !memcmp(output,source,last));
    CHECK(!mprotect(output+last,page,PROT_READ|PROT_WRITE));
    for (size_t i=last;i<size;i++) CHECK(output[i]==0x4f);

    struct iovec scattered[]={{output+last,page},{NULL,0},{output,first}};
    struct io_uring_sqe scatter={.opcode=IORING_OP_READV,.fd=fd,
        .addr=(uintptr_t)scattered,.len=3,.user_data=203};
    CHECK(op(&r,scatter)==(int)last);
    CHECK(!memcmp(output+last,source,page) && !memcmp(output,source+page,first));
    memset(output,0x4f,size);
    CHECK(!mprotect(output,page,PROT_NONE));
    CHECK(op(&r,scatter)==(int)page && !memcmp(output+last,source,page));
    CHECK(!mprotect(output,page,PROT_READ|PROT_WRITE));
    for (size_t i=0;i<first;i++) CHECK(output[i]==0x4f);

    CHECK(!mprotect(output+last,page,PROT_NONE));
    CHECK(lseek(fd,(off_t)(page/3),SEEK_SET)==(off_t)(page/3));
    request.off=UINT64_MAX;
    CHECK(op(&r,request)==(int)first);
    CHECK(lseek(fd,0,SEEK_CUR)==(off_t)(page/3));
    CHECK(!memcmp(vectors[0].iov_base,source+page/3,vectors[0].iov_len));
    request.flags=IOSQE_ASYNC;
    CHECK(op(&r,request)==(int)first);
    CHECK(lseek(fd,0,SEEK_CUR)==(off_t)(page/3+first));
    CHECK(!memcmp(vectors[0].iov_base,source+page/3,vectors[0].iov_len));

    unsigned char *shared=mmap(NULL,2*page,PROT_READ,MAP_SHARED,fd,0);
    CHECK(shared!=MAP_FAILED && !memcmp(shared,source,2*page));
    CHECK(pwrite(fd,shared,2*page,0)==(ssize_t)(2*page));
    CHECK(!munmap(shared,2*page));
    memset(output,0x69,2*page);
    CHECK(!mprotect(output+page,page,PROT_NONE));
    CHECK(pwrite(fd,output,2*page,0)==(ssize_t)page);
    CHECK(!mprotect(output+page,page,PROT_READ|PROT_WRITE));
    memset(source,0x69,page);
    CHECK(pread(fd,output,2*page,0)==(ssize_t)(2*page) && !memcmp(output,source,2*page));
    CHECK(!close(fd) && !unlink("uring-resident-read"));
    CHECK(!munmap(output,size));
    free(source);
    destroy(&r);
    puts("IO_URING PASS multi-page vectors, aliased input and protected pages");
}

static void registrations(void)
{
    struct ring r = setup(4);
    char source[] = "registered file borrow";
    int file = open("uring-registered", O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(file >= 0 && write(file, source, sizeof(source)) == sizeof(source));
    CHECK(lseek(file, 0, SEEK_SET) == 0);
    CHECK(syscall(SYS_io_uring_register, r.fd, IORING_REGISTER_FILES, &file, 1) == 0);
    CHECK(!close(file));
    int notification = eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    CHECK(notification >= 0);
    CHECK(syscall(SYS_io_uring_register, r.fd, IORING_REGISTER_EVENTFD, &notification, 1) == 0);
    char received[sizeof(source)] = {0};
    struct io_uring_sqe sqe = {
        .opcode = IORING_OP_READ, .flags = IOSQE_FIXED_FILE, .fd = 0, .off = -1,
        .addr = (uintptr_t)received, .len = sizeof(received), .user_data = 31,
    };
    push(&r,&sqe);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,31,sizeof(received));
    CHECK(!memcmp(source,received,sizeof(source)));
    uint64_t signals;
    CHECK(read(notification,&signals,sizeof(signals)) == sizeof(signals) && signals == 1);
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_EVENTFD,NULL,0) == 0);
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_FILES,NULL,0) == 0);
    CHECK(!unlink("uring-registered") && !close(notification));
    destroy(&r);
    puts("IO_URING PASS registered file survives descriptor reuse and event notification");
}

static void async_file_drain(void)
{
    struct ring r=setup(8);
    int fd=open("uring-async",O_CREAT|O_TRUNC|O_RDWR,0600);
    int gate=eventfd(0,EFD_CLOEXEC);
    CHECK(fd>=0 && gate>=0);
    char contents[]="deferred write";
    struct iovec vector={contents,sizeof(contents)};
    struct timespec timeout={0,20000000};
    struct io_uring_sqe poll_request={.opcode=IORING_OP_POLL_ADD,.fd=gate,
                                      .poll_events=POLLIN,.user_data=140};
    struct io_uring_sqe timer_request={.opcode=IORING_OP_TIMEOUT,.fd=-1,.len=1,
                                       .addr=(uintptr_t)&timeout,.user_data=141};
    struct io_uring_sqe write_request={.opcode=IORING_OP_WRITEV,.flags=IOSQE_ASYNC|IOSQE_IO_DRAIN,
        .fd=fd,.addr=(uintptr_t)&vector,.len=1,.user_data=142};
    struct io_uring_sqe sync_request={.opcode=IORING_OP_FSYNC,.flags=IOSQE_ASYNC,
                                      .fd=fd,.user_data=143};
    push(&r,&poll_request);
    push(&r,&timer_request);
    push(&r,&write_request);
    push(&r,&sync_request);
    CHECK(enter(&r,4,1,IORING_ENTER_GETEVENTS)==4);
    expect(&r,141,-ETIME);
    char readback[sizeof(contents)]={0};
    CHECK(pread(fd,readback,sizeof(readback),0)==0);
    uint64_t signal=1;
    CHECK(write(gate,&signal,sizeof(signal))==sizeof(signal));
    expect(&r,140,POLLIN);
    expect(&r,142,sizeof(contents));
    expect(&r,143,0);
    CHECK(pread(fd,readback,sizeof(readback),0)==sizeof(readback) &&
          !memcmp(readback,contents,sizeof(contents)));
    CHECK(!close(gate) && !close(fd) && !unlink("uring-async"));
    destroy(&r);
    puts("IO_URING PASS asynchronous file I/O, drain and independent timer");
}

static void async_file_wait(void)
{
    struct ring r=setup(8);
    const char path[]="uring-permission";
    int fd=open(path,O_CREAT|O_TRUNC|O_RDWR,0600);
    CHECK(fd>=0 && write(fd,"x",1)==1 && !close(fd));
    int permission=syscall(SYS_fanotify_init,FAN_CLASS_CONTENT|FAN_CLOEXEC|FAN_NONBLOCK,O_RDONLY);
    CHECK(permission>=0);
    CHECK(!syscall(SYS_fanotify_mark,permission,FAN_MARK_ADD,(uint64_t)FAN_ACCESS_PERM,
                   AT_FDCWD,path));
    fd=open(path,O_RDONLY);
    CHECK(fd>=0);
    for (unsigned cancel=0;cancel<2;cancel++) {
        char byte=0;
        struct io_uring_sqe rd={.opcode=IORING_OP_READ,.fd=fd,.flags=IOSQE_ASYNC,
                                .addr=(uintptr_t)&byte,.len=1,.user_data=149};
        push(&r,&rd);
        CHECK(enter(&r,1,0,0)==1);
        struct pollfd poller={.fd=permission,.events=POLLIN};
        CHECK(poll(&poller,1,3000)==1);
        struct fanotify_event_metadata event;
        CHECK(read(permission,&event,sizeof(event))==sizeof(event) &&
              event.mask==FAN_ACCESS_PERM && event.fd>=0 && event.pid==getpid());
        if (cancel) {
            destroy(&r);
            CHECK(!close(event.fd));
            break;
        }
        struct timespec timeout={0,1000000};
        struct io_uring_sqe timer={.opcode=IORING_OP_TIMEOUT,.fd=-1,.len=1,
                                   .addr=(uintptr_t)&timeout,.user_data=150};
        push(&r,&timer);
        CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS)==1);
        expect(&r,150,-ETIME);
        CHECK(!byte);
        struct fanotify_response response={event.fd,FAN_ALLOW};
        CHECK(write(permission,&response,sizeof(response))==sizeof(response) && !close(event.fd));
        expect(&r,149,1);
        CHECK(byte=='x');
    }
    CHECK(!close(permission) && !close(fd) && !unlink(path));
    puts("IO_URING PASS blocked file request, timer progress and last close");
}

static void pending_requests(void)
{
    struct ring r = setup(8);
    int source = eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    CHECK(source >= 0);
    struct io_uring_sqe sqe = {
        .opcode = IORING_OP_POLL_ADD,.fd = source,.poll32_events = POLLIN,.user_data = 41,
    };
    push(&r,&sqe);
    CHECK(enter(&r,1,0,0) == 1);
    CHECK(*r.cq_tail == *r.cq_head);
    uint64_t count = 1;
    CHECK(write(source,&count,sizeof(count)) == sizeof(count));
    expect(&r,41,POLLIN);
    CHECK(read(source,&count,sizeof(count)) == sizeof(count));
    sqe.user_data = 42;
    push(&r,&sqe);
    struct io_uring_sqe cancel = {
        .opcode = IORING_OP_POLL_REMOVE,.fd = -1,.addr = 42,.user_data = 43,
    };
    push(&r,&cancel);
    CHECK(enter(&r,2,2,IORING_ENTER_GETEVENTS) == 2);
    struct completion first = pop(&r), second = pop(&r);
    if (second.data == 42) { struct completion swap = first; first = second; second = swap; }
    CHECK(first.data == 42 && first.result == -ECANCELED &&
          second.data == 43 && second.result == 0);

    struct timespec duration = {.tv_nsec = 1000000};
    struct io_uring_sqe timeout = {
        .opcode = IORING_OP_TIMEOUT,.fd = -1,.addr = (uintptr_t)&duration,.len = 1,.user_data = 44,
    };
    push(&r,&timeout);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,44,-ETIME);
    duration.tv_sec = 30;
    timeout.user_data = 45;
    push(&r,&timeout);
    CHECK(enter(&r,1,0,0) == 1);
    CHECK(!close(source));
    destroy(&r);
    puts("IO_URING PASS deferred poll, cancellation, timer, and close");
}

static void buffer_selection(void)
{
    struct ring r = setup(8);
    int file = open("uring-selected", O_CREAT | O_TRUNC | O_RDWR, 0600);
    char storage[3][16] = {{0}};
    const char bytes[] = "selected";
    CHECK(file >= 0 && write(file, bytes, sizeof(bytes)) == sizeof(bytes));
    struct io_uring_sqe provide = {
        .opcode=IORING_OP_PROVIDE_BUFFERS, .fd=3, .off=247, .addr=(uintptr_t)storage,
        .len=sizeof(storage[0]), .buf_group=55, .user_data=51,
    };
    struct io_uring_sqe select = {
        .opcode=IORING_OP_READ, .fd=file, .len=64, .buf_group=55,
        .flags=IOSQE_BUFFER_SELECT, .user_data=52,
    };
    struct io_uring_sqe remove = {
        .opcode=IORING_OP_REMOVE_BUFFERS, .fd=2, .buf_group=55, .user_data=53,
    };
    push(&r,&provide);
    push(&r,&select);
    push(&r,&remove);
    CHECK(enter(&r,3,3,IORING_ENTER_GETEVENTS) == 3);
    expect(&r,51,0);
    struct completion event = pop(&r);
    CHECK(event.data == 52 && event.result == sizeof(bytes) &&
        event.flags == (IORING_CQE_F_BUFFER | 247U << 16));
    CHECK(!memcmp(bytes,storage[0],sizeof(bytes)));
    expect(&r,53,2);
    push(&r,&select);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,52,-ENOBUFS);

    CHECK(op(&r, remove) == 0);
    remove.buf_group = 1;
    CHECK(op(&r, remove) == -ENOENT);
    const uint16_t groups[] = {0, 1024, 4096, 8192, 32768, UINT16_MAX};
    provide.fd = 1;
    provide.addr = (uintptr_t)&storage[1];
    for (unsigned i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        provide.buf_group = groups[i];
        CHECK(op(&r, provide) == 0);
    }
    provide.buf_group = 55;
    provide.off = UINT16_MAX;
    CHECK(op(&r, provide) == 0);
    remove.buf_group = UINT16_MAX;
    CHECK(op(&r, remove) == 1 && op(&r, remove) == 0);
    push(&r, &select);
    CHECK(enter(&r, 1, 1, IORING_ENTER_GETEVENTS) == 1);
    event = pop(&r);
    CHECK(event.data == 52 && event.result == sizeof(bytes) &&
        event.flags == (IORING_CQE_F_BUFFER | (uint32_t)UINT16_MAX << 16));
    CHECK(!memcmp(bytes, storage[1], sizeof(bytes)));
    remove.buf_group = 0;
    CHECK(op(&r, remove) == 1);
    CHECK(!close(file) && !unlink("uring-selected"));
    destroy(&r);
    puts("IO_URING PASS provided-buffer FIFO, length, removal and exhaustion");
}

static void fixed_buffers(void)
{
    struct ring r = setup(8);
    int file = open("uring-fixed", O_CREAT | O_TRUNC | O_RDWR, 0600);
    size_t pagesize = sysconf(_SC_PAGESIZE);
    unsigned char *buffer = mmap(NULL, pagesize * 2, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(file >= 0 && buffer != MAP_FAILED);
    unsigned char *span = buffer + pagesize - 1;
    const unsigned char bytes[] = {19, 37, 93};
    CHECK(write(file,bytes,sizeof(bytes)) == sizeof(bytes));
    struct iovec iov = {.iov_base=span,.iov_len=sizeof(bytes)};
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_REGISTER_BUFFERS,&iov,1) == 0);
    int read_ready[2], writes_done[2];
    CHECK(!pipe(read_ready) && !pipe(writes_done));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        unsigned char child_expected[sizeof(bytes)] = {0};
        unsigned char byte;
        CHECK(write(read_ready[1],"r",1) == 1 && read(writes_done[0],&byte,1) == 1);
        CHECK(!memcmp(span,child_expected,sizeof(bytes)));
        _exit(0);
    }
    unsigned char byte;
    CHECK(read(read_ready[0],&byte,1) == 1);
    struct io_uring_sqe rw = {
        .opcode=IORING_OP_READ_FIXED, .fd=file, .addr=(uintptr_t)span,
        .len=sizeof(bytes), .user_data=61,
    };
    push(&r,&rw);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,61,sizeof(bytes));
    CHECK(!memcmp(bytes,span,sizeof(bytes)) && write(writes_done[1],"w",1) == 1);
    int status = -1;
    CHECK(waitpid(child,&status,0) == child && status == 0);
    CHECK(!close(read_ready[0]) && !close(read_ready[1]) &&
        !close(writes_done[0]) && !close(writes_done[1]));
    CHECK(!munmap(buffer,pagesize*2));
    CHECK(mmap(buffer,pagesize*2,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED,-1,0)
        == buffer);
    memset(span,11,sizeof(bytes));
    rw.opcode = IORING_OP_WRITE_FIXED;
    rw.off = sizeof(bytes);
    rw.user_data = 62;
    push(&r,&rw);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,62,sizeof(bytes));
    unsigned char written[sizeof(bytes)];
    CHECK(pread(file,written,sizeof(written),sizeof(bytes)) == sizeof(written));
    CHECK(!memcmp(bytes,written,sizeof(bytes)));
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_BUFFERS,NULL,0) == 0);
    CHECK(!munmap(buffer,pagesize*2) && !close(file) && !unlink("uring-fixed"));
    destroy(&r);
    puts("IO_URING PASS fixed pages cross page boundaries, survive unmap and preserve fork COW");
}

static void filesystem(void)
{
    const char path[] = "uring-adapter-dir";
    const char old[] = "uring-adapter-dir/original";
    const char link[] = "uring-adapter-dir/link";
    const char link2[] = "uring-adapter-dir/link2";
    const char sym[] = "uring-adapter-dir/symbol";
    unsigned char data = 43;
    struct ring r = setup(4);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=37,.fd=AT_FDCWD,.addr=(uintptr_t)path,.len=0700}) == 0);
    int fd = op(&r, (struct io_uring_sqe){.opcode=18,.fd=AT_FDCWD,.addr=(uintptr_t)old,
        .len=0600,.open_flags=O_RDWR|O_CREAT|O_EXCL});
    CHECK(fd >= 0);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=17,.fd=fd,.off=0,.addr=16384}) == 0);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=55,.fd=fd,.off=4096}) == 0);
    CHECK(pwrite(fd,&data,1,0) == 1);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=8,.fd=fd,.len=4096,.sync_range_flags=2}) == 0);
    struct statx st = {0};
    CHECK(op(&r, (struct io_uring_sqe){.opcode=21,.fd=AT_FDCWD,.addr=(uintptr_t)old,
        .off=(uintptr_t)&st,.len=STATX_SIZE}) == 0);
    CHECK((st.stx_mask & STATX_SIZE) && st.stx_size == 4096);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=41,.fd=fd,.addr=(uintptr_t)"user.ring",
        .off=(uintptr_t)"ok",.len=2}) == 0);
    char xattr[2] = {0};
    CHECK(op(&r, (struct io_uring_sqe){.opcode=44,.fd=AT_FDCWD,.addr=(uintptr_t)"user.ring",
        .off=(uintptr_t)xattr,.len=2,.addr3=(uintptr_t)old}) == 2);
    CHECK(!memcmp(xattr, "ok", 2));
    CHECK(op(&r, (struct io_uring_sqe){.opcode=39,.fd=AT_FDCWD,.addr=(uintptr_t)old,
        .off=(uintptr_t)link,.len=(uint32_t)AT_FDCWD}) == 0);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=35,.fd=AT_FDCWD,.addr=(uintptr_t)link,
        .off=(uintptr_t)link2,.len=(uint32_t)AT_FDCWD}) == 0);
    CHECK(op(&r, (struct io_uring_sqe){.opcode=38,.fd=AT_FDCWD,.addr=(uintptr_t)"link2",
        .off=(uintptr_t)sym}) == 0);
    struct open_how how = {.flags=O_RDONLY};
    int symlink_fd = op(&r,(struct io_uring_sqe){.opcode=28,.fd=AT_FDCWD,.addr=(uintptr_t)sym,
        .off=(uintptr_t)&how,.len=sizeof(how)});
    CHECK(symlink_fd >= 0 && pread(symlink_fd, &data, 1, 0) == 1 && data == 43);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=19,.fd=r.fd}) == -EBADF);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=19,.fd=symlink_fd}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=19,.fd=fd}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=36,.fd=AT_FDCWD,.addr=(uintptr_t)sym}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=36,.fd=AT_FDCWD,.addr=(uintptr_t)link2}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=36,.fd=AT_FDCWD,.addr=(uintptr_t)old}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=36,.fd=AT_FDCWD,.addr=(uintptr_t)path,
        .unlink_flags=AT_REMOVEDIR}) == 0);
    int pipe[2];
    CHECK(op(&r,(struct io_uring_sqe){.opcode=62,.addr=(uintptr_t)pipe,.rw_flags=O_CLOEXEC}) == 0);
    int ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0);
    struct epoll_event registration = {.events=EPOLLIN,.data.u64=0xa1b2}, ready;
    CHECK(op(&r,(struct io_uring_sqe){.opcode=29,.fd=ep,.off=pipe[0],.len=EPOLL_CTL_ADD,
        .addr=(uintptr_t)&registration}) == 0);
    CHECK(write(pipe[1],"a",1) == 1 && epoll_wait(ep,&ready,1,50) == 1 && ready.data.u64 == 0xa1b2);
    CHECK(!close(ep) && !close(pipe[0]) && !close(pipe[1]));
    destroy(&r);
}

static void network(void)
{
    struct ring r = setup(4);
    int ordinary[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, ordinary));
    char tx[] = "uring-dgram", rx[sizeof(tx)] = {0};
    CHECK(op(&r, (struct io_uring_sqe){.opcode=26,.fd=ordinary[0],
        .addr=(uintptr_t)tx,.len=sizeof(tx),.msg_flags=MSG_DONTWAIT}) == sizeof(tx));
    CHECK(op(&r, (struct io_uring_sqe){.opcode=27,.fd=ordinary[1],
        .addr=(uintptr_t)rx,.len=sizeof(rx),.msg_flags=MSG_DONTWAIT}) == sizeof(rx));
    CHECK(!memcmp(tx,rx,sizeof(tx)));
    struct iovec iov = {.iov_base=tx,.iov_len=sizeof(tx)};
    struct msghdr msg = {.msg_iov=&iov,.msg_iovlen=1};
    CHECK(op(&r, (struct io_uring_sqe){.opcode=9,.fd=ordinary[1],
        .addr=(uintptr_t)&msg,.len=1,.msg_flags=MSG_DONTWAIT}) == sizeof(tx));
    memset(rx,0,sizeof(rx));
    iov.iov_base=rx;
    CHECK(op(&r, (struct io_uring_sqe){.opcode=10,.fd=ordinary[0],
        .addr=(uintptr_t)&msg,.len=1,.msg_flags=MSG_DONTWAIT}) == sizeof(rx));
    CHECK(!memcmp(tx,rx,sizeof(tx)));
    struct sockaddr_un target={.sun_family=AF_UNIX,.sun_path="uring-target"};
    int peer=socket(AF_UNIX,SOCK_DGRAM,0);
    CHECK(peer>=0 && !bind(peer,(void *)&target,sizeof(target)));
    iov.iov_base=tx;
    msg.msg_name=&target;
    msg.msg_namelen=sizeof(target);
    struct io_uring_sqe send={.opcode=IORING_OP_SENDMSG,.fd=ordinary[1],
        .flags=IOSQE_ASYNC,.addr=(uintptr_t)&msg,.user_data=41};
    push(&r,&send);
    send.flags=IOSQE_IO_DRAIN;
    send.user_data++;
    push(&r,&send);
    CHECK(enter(&r,2,2,IORING_ENTER_GETEVENTS)==2);
    for (int n=0;n<2;n++) {
        expect(&r,41+n,sizeof(tx));
        memset(rx,0,sizeof(rx));
        CHECK(recv(peer,rx,sizeof(rx),MSG_DONTWAIT)==sizeof(rx) && !memcmp(tx,rx,sizeof(tx)));
    }
    CHECK(!close(peer) && !unlink(target.sun_path));
    CHECK(op(&r,send)==-ENOENT);
    CHECK(!close(ordinary[0]) && !close(ordinary[1]));

    int listener = op(&r,(struct io_uring_sqe){.opcode=45,.fd=AF_UNIX,
        .off=SOCK_STREAM|SOCK_NONBLOCK});
    int connector = op(&r,(struct io_uring_sqe){.opcode=45,.fd=AF_UNIX,
        .off=SOCK_STREAM});
    CHECK(listener >= 0 && connector >= 0);
    struct sockaddr_un addr = {.sun_family=AF_UNIX,.sun_path="uring-socket"};
    CHECK(op(&r,(struct io_uring_sqe){.opcode=56,.fd=listener,.addr=(uintptr_t)&addr,
        .off=sizeof(addr)}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=57,.fd=listener,.len=5}) == 0);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=16,.fd=connector,.addr=(uintptr_t)&addr,
        .off=sizeof(addr)}) == 0);
    int accepted = op(&r,(struct io_uring_sqe){.opcode=13,.fd=listener,
        .accept_flags=SOCK_CLOEXEC});
    CHECK(accepted >= 0 && fcntl(accepted,F_GETFD) == FD_CLOEXEC);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=34,.fd=accepted,.len=SHUT_WR}) == 0);
    CHECK(read(connector,rx,1) == 0);
    CHECK(!close(accepted) && !close(connector) && !close(listener) && !unlink(addr.sun_path));
    destroy(&r);
}

static int fill_packets(int sender,const struct sockaddr_un *target)
{
    int count=0;
    while (sendto(sender,"p",1,MSG_DONTWAIT,(const void *)target,
                  target ? sizeof(*target) : 0)==1) CHECK(++count<4096);
    CHECK(count && errno==EAGAIN);
    return count;
}

static void full_send(struct ring *r,struct io_uring_sqe send)
{
    push(r,&send);
    push(r,&(struct io_uring_sqe){.opcode=IORING_OP_NOP,.flags=IOSQE_ASYNC,.user_data=12});
    CHECK(enter(r,2,1,IORING_ENTER_GETEVENTS)==2);
    expect(r,12,0);
    struct pollfd p={.fd=r->fd,.events=POLLIN};
    CHECK(!poll(&p,1,10));
}

static void deferred_datagrams(void)
{
    struct ring r=setup(16);
    struct sockaddr_un target={.sun_family=AF_UNIX,.sun_path="uring-full"};
    int s=socket(AF_UNIX,SOCK_DGRAM,0), d=socket(AF_UNIX,SOCK_DGRAM,0);
    CHECK(s>=0 && d>=0 && !bind(d,(void *)&target,sizeof(target)));
    char payload='a',got;
    struct iovec v={&payload,1};
    struct msghdr msg={.msg_name=&target,.msg_namelen=sizeof(target),.msg_iov=&v,.msg_iovlen=1};
    struct io_uring_sqe send={.opcode=IORING_OP_SENDMSG,.flags=IOSQE_ASYNC,
        .fd=s,.addr=(uintptr_t)&msg,.len=1,.user_data=11};
    int held=fill_packets(s,&target);
    send.msg_flags=MSG_DONTWAIT;
    CHECK(op(&r,send)==-EAGAIN);
    send.msg_flags=0;
    full_send(&r,send);
    push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_ASYNC_CANCEL,.addr=11,.user_data=13});
    CHECK(enter(&r,1,2,IORING_ENTER_GETEVENTS)==1);
    struct completion a=pop(&r),b=pop(&r);
    if (a.data==13) {struct completion t=a;a=b;b=t;}
    CHECK(a.data==11 && b.data==13);
    /* Linux can interrupt an already executing worker before the cancel
     * searches for it. A queued send is instead removed before execution. */
    CHECK((a.result==-ECANCELED && !b.result) ||
          (a.result==-EINTR && (b.result==-ENOENT || b.result==-EALREADY || !b.result)));
    full_send(&r,send);
    CHECK(recv(d,&got,1,MSG_DONTWAIT)==1 && got=='p');
    expect(&r,11,1);
    while (--held) CHECK(recv(d,&got,1,MSG_DONTWAIT)==1 && got=='p');
    CHECK(recv(d,&got,1,MSG_DONTWAIT)==1 && got=='a');
    CHECK(recv(d,&got,1,MSG_DONTWAIT)<0 && errno==EAGAIN);
    int fd=open("/lockdata-uring",O_RDWR|O_CREAT|O_TRUNC,0600);
    CHECK(fd>=0 && write(fd,"x",1)==1 && !unlink("/lockdata-uring"));
    union {struct cmsghdr h; unsigned char data[CMSG_SPACE(sizeof(int))];} control={0};
    msg.msg_control=control.data;
    msg.msg_controllen=sizeof(control.data);
    control.h.cmsg_level=SOL_SOCKET;
    control.h.cmsg_type=SCM_RIGHTS;
    control.h.cmsg_len=CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(&control.h),&r.fd,sizeof(int));
    CHECK(op(&r,send)==-EINVAL);
    memcpy(CMSG_DATA(&control.h),&fd,sizeof(int));
    CHECK(op(&r,send)==1 && !close(fd));
    v.iov_base=&got;
    msg.msg_name=NULL;msg.msg_namelen=0;
    CHECK(recvmsg(d,&msg,MSG_DONTWAIT|MSG_CMSG_CLOEXEC)==1 && got=='a');
    struct cmsghdr *cm=CMSG_FIRSTHDR(&msg);
    CHECK(cm && cm->cmsg_type==SCM_RIGHTS && cm->cmsg_len==CMSG_LEN(sizeof(int)));
    memcpy(&fd,CMSG_DATA(cm),sizeof(int));
    CHECK((fcntl(fd,F_GETFD)&FD_CLOEXEC) && pread(fd,&got,1,0)==1 && got=='x' && !close(fd));
    CHECK(!close(d) && !close(s) && !unlink(target.sun_path));
    int pair[2],small=4096;
    CHECK(!socketpair(AF_UNIX,SOCK_DGRAM,0,pair));
    CHECK(!setsockopt(pair[0],SOL_SOCKET,SO_SNDBUF,&small,sizeof(small)));
    msg=(struct msghdr){.msg_iov=&v,.msg_iovlen=1};
    v.iov_base=&payload;
    send.fd=pair[0];
    held=fill_packets(pair[0],NULL);
    full_send(&r,send);
    while (held--) CHECK(recv(pair[1],&got,1,MSG_DONTWAIT)==1 && got=='p');
    expect(&r,11,1);
    CHECK(recv(pair[1],&got,1,MSG_DONTWAIT)==1 && got=='a');
    CHECK(!close(pair[0]) && !close(pair[1]));
    destroy(&r);
    puts("IO_URING PASS deferred datagrams, admission, cancellation and descriptor transfer");
}

static void exit_behind_drain(void)
{
    struct ring r=setup(8);
    int event=eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC),p[2];
    CHECK(event>=0 && !socketpair(AF_UNIX,SOCK_DGRAM,0,p));
    pid_t child=fork();CHECK(child>=0);
    if (!child) {
        char c='a';
        struct iovec v={&c,1};
        struct msghdr msg={.msg_iov=&v,.msg_iovlen=1};
        push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_POLL_ADD,.fd=event,.poll_events=POLLIN,.user_data=79});
        push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_SENDMSG,.fd=p[0],.flags=IOSQE_IO_DRAIN,
            .addr=(uintptr_t)&msg,.len=1,.user_data=80});
        CHECK(enter(&r,2,0,0)==2);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
    expect(&r,80,-ECANCELED);
    CHECK(write(event,&(uint64_t){1},8)==8);
    expect(&r,79,POLLIN);
    char c;
    CHECK(recv(p[1],&c,1,MSG_DONTWAIT)==-1 && errno==EAGAIN);
    CHECK(!close(p[0]) && !close(p[1]) && !close(event));
    destroy(&r);
    puts("IO_URING PASS exit while pending behind an unready drain");
}
static void datagram_lifetime(void)
{
    enum { TIME_LIMIT, CLOSE_READ, CLOSE_PEER, CLOSE_WRITE, DROP_RING, DRAIN, CASES };
    for (unsigned mode=0;mode<CASES;mode++) {
        struct ring r=setup(16);
        struct sockaddr_un target={.sun_family=AF_UNIX,.sun_path="uring-wait"};
        int s=socket(AF_UNIX,SOCK_DGRAM,0), d=socket(AF_UNIX,SOCK_DGRAM,0);
        CHECK(s>=0 && d>=0 && !bind(d,(void *)&target,sizeof(target)));
        char c='a';
        struct iovec v={&c,1};
        struct msghdr msg={.msg_name=&target,.msg_namelen=sizeof(target),.msg_iov=&v,.msg_iovlen=1};
        struct io_uring_sqe send={.opcode=IORING_OP_SENDMSG,.flags=IOSQE_ASYNC,.fd=s,.addr=(uintptr_t)&msg,.len=1,.user_data=11};
        fill_packets(s,&target);
        if (mode==TIME_LIMIT) {
            struct timeval t={.tv_usec=20000};
            CHECK(!setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,&t,sizeof(t)));
            CHECK(op(&r,send)==-EAGAIN);
        } else {
            if (mode==CLOSE_READ) send.flags=0;
            full_send(&r,send);
            if (mode==CLOSE_READ) {
                CHECK(!shutdown(d,SHUT_RD));expect(&r,11,-EPIPE);
            } else if (mode==CLOSE_PEER) {
                CHECK(!close(d));d=-1;
                struct completion e=pop(&r);
                CHECK(e.data==11 && (e.result==-ECONNREFUSED || e.result==-ENOENT));
            } else if (mode==CLOSE_WRITE) {
                CHECK(!shutdown(s,SHUT_WR));expect(&r,11,-EPIPE);
            } else if (mode==DROP_RING) {
                destroy(&r);
            } else {
                push(&r,&(struct io_uring_sqe){.opcode=IORING_OP_NOP,.flags=IOSQE_IO_DRAIN,.user_data=30});
                CHECK(enter(&r,1,0,0)==1);
                struct pollfd p={.fd=r.fd,.events=POLLIN};
                CHECK(!poll(&p,1,5));
                CHECK(recv(d,&c,1,0)==1);expect(&r,11,1);expect(&r,30,0);
            }
        }
        if (d>=0) CHECK(!close(d));
        CHECK(!close(s)&&!unlink(target.sun_path));
        if (mode!=DROP_RING) destroy(&r);
    }
}

static void multishot_cancel(struct ring *r, unsigned operation, unsigned tag)
{
    push(r, &(struct io_uring_sqe){.opcode=operation, .fd=-1, .addr=tag, .user_data=tag+1});
    CHECK(enter(r, 1, 0, 0) == 1);
    unsigned found = 0;
    for (int i = 0; i < 2; i++) {
        struct completion c = pop(r);
        CHECK(!c.flags);
        if (c.data == tag && c.result == -ECANCELED) found |= 1;
        if (c.data == tag + 1 && !c.result) found |= 2;
    }
    CHECK(found == 3);
}

/* Use numeric flag values for sysroots with older Linux headers. */
enum {
    timeout_multi = 1U << 6, accept_multi = 1U, recv_multi = 2U,
    accept_dontwait = 2U, accept_poll_first = 4U, recv_poll_first = 1U,
    cqe_buffer = 1U, cqe_more = 2U, sq_cq_overflow = 2U,
};

static void multishot_poll_nowait(void)
{
    struct ring r = setup(4);
    int listener = socket(AF_UNIX, SOCK_STREAM|SOCK_NONBLOCK, 0);
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family=AF_UNIX, .sun_path="\0uring-nowait"};
    CHECK(listener >= 0 && client >= 0 && !bind(listener, (void *)&addr, sizeof(addr)));
    CHECK(!listen(listener, 2));
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
    char buf[16] = {0};
    CHECK(!op(&r, (struct io_uring_sqe){.opcode=IORING_OP_PROVIDE_BUFFERS, .fd=1,
        .addr=(uintptr_t)buf, .len=sizeof(buf), .buf_group=11, .off=17}));
    struct io_uring_sqe requests[] = {
        {.opcode=IORING_OP_ACCEPT, .fd=listener, .user_data=7,
         .ioprio=accept_multi|accept_poll_first|accept_dontwait},
        {.opcode=IORING_OP_RECV, .fd=pair[1], .user_data=8, .ioprio=recv_multi|recv_poll_first,
         .flags=IOSQE_BUFFER_SELECT, .buf_group=11, .msg_flags=MSG_DONTWAIT},
    };
    for (int ready = 0; ready < 2; ready++) {
        if (ready) {
            CHECK(!connect(client, (void *)&addr, sizeof(addr)));
            CHECK(write(pair[0], "v", 1) == 1);
        }
        for (int i = 0; i < 2; i++) {
            push(&r, &requests[i]);
            CHECK(enter(&r, 1, 0, 0) == 1);
            struct pollfd p = {.fd=r.fd, .events=POLLIN};
            CHECK(poll(&p, 1, 500) == 1 && (p.revents & POLLIN));
            expect(&r, requests[i].user_data, -EAGAIN);
        }
    }
    /* Even a ready socket is untouched when poll cannot be armed. */
    CHECK(!buf[0] && op(&r, (struct io_uring_sqe){.opcode=IORING_OP_REMOVE_BUFFERS,
        .fd=1, .buf_group=11}) == 1);
    int accepted = accept(listener, NULL, NULL);
    CHECK(accepted >= 0 && recv(pair[1], buf, 1, MSG_DONTWAIT) == 1 && buf[0] == 'v');
    CHECK(!close(accepted) && !close(listener) && !close(client));
    CHECK(!close(pair[0]) && !close(pair[1]));
    destroy(&r);
}

static void multishot_timers(void)
{
    struct ring r = setup(4);
    struct timespec ts = {.tv_nsec=1000000};
    struct io_uring_sqe t = {.opcode=IORING_OP_TIMEOUT, .fd=-1, .addr=(uintptr_t)&ts,
        .len=1, .timeout_flags=timeout_multi, .off=3, .user_data=1};
    push(&r, &t);
    CHECK(enter(&r, 1, 0, 0) == 1);
    for (unsigned i = 0; i < 3; i++) {
        struct completion c = pop(&r);
        CHECK(c.data == 1 && c.result == -ETIME && c.flags == (i == 2 ? 0U : cqe_more));
    }
    t.timeout_flags |= IORING_TIMEOUT_ABS;
    CHECK(op(&r, t) == -EINVAL);
    ts.tv_sec = 20;
    t.timeout_flags = timeout_multi;
    t.off = 0;
    t.user_data = 3;
    push(&r, &t);
    CHECK(enter(&r, 1, 0, 0) == 1);
    multishot_cancel(&r, IORING_OP_TIMEOUT_REMOVE, 3);
    destroy(&r);
}

static void multishot_accept(void)
{
    struct ring r = setup(4);
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family=AF_UNIX, .sun_path="\0uring-multishot"};
    CHECK(listener >= 0 && !bind(listener, (void *)&addr, sizeof(addr)) && !listen(listener, 3));
    struct sockaddr_un peer = {0};
    socklen_t len = sizeof(peer);
    struct io_uring_sqe s = {.opcode=IORING_OP_ACCEPT, .fd=listener, .user_data=8,
        .ioprio=accept_multi, .accept_flags=SOCK_CLOEXEC|SOCK_NONBLOCK,
        .addr=(uintptr_t)&peer, .off=(uintptr_t)&len};
    push(&r, &s);
    CHECK(enter(&r, 1, 0, 0) == 1);
    for (int i = 0; i < 2; i++) {
        int client = socket(AF_UNIX, SOCK_STREAM, 0);
        CHECK(client >= 0 && !connect(client, (void *)&addr, sizeof(addr)));
        struct completion c = pop(&r);
        CHECK(c.data == 8 && c.result >= 0 && (c.flags & cqe_more));
        CHECK(fcntl(c.result, F_GETFD) == FD_CLOEXEC && (fcntl(c.result, F_GETFL) & O_NONBLOCK));
        CHECK(len == sizeof(sa_family_t) && peer.sun_family == AF_UNIX);
        char x;
        CHECK(write(client, "b", 1) == 1 && read(c.result, &x, 1) == 1 && x == 'b');
        CHECK(!close(client) && !close(c.result));
    }
    multishot_cancel(&r, IORING_OP_ASYNC_CANCEL, 8);
    destroy(&r);
    CHECK(!close(listener));
}

static void multishot_receive(void)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
    struct ring r = setup(4);
    char buffers[2][16] = {{0}};
    struct io_uring_sqe receive = {.opcode=IORING_OP_RECV, .fd=pair[1], .ioprio=recv_multi, .user_data=11};
    CHECK(op(&r, receive) == -EINVAL);
    receive.flags = IOSQE_BUFFER_SELECT;
    receive.buf_group = 7;
    receive.msg_flags = MSG_WAITALL;
    CHECK(op(&r, receive) == -EINVAL);
    receive.msg_flags = 0;
    struct io_uring_sqe supply = {.opcode=IORING_OP_PROVIDE_BUFFERS, .fd=2,
        .addr=(uintptr_t)buffers, .len=16, .buf_group=7, .off=14};
    struct io_uring_sqe remove = {.opcode=IORING_OP_REMOVE_BUFFERS, .fd=2, .buf_group=7};
    CHECK(!op(&r, supply));
    push(&r, &receive);
    CHECK(enter(&r, 1, 0, 0) == 1);
    for (unsigned i = 0; i < 2; i++) {
        char x = 'a' + i;
        CHECK(write(pair[0], &x, 1) == 1);
        struct completion c = pop(&r);
        CHECK(c.data == 11 && c.result == 1 && (c.flags & (cqe_buffer|cqe_more)) ==
            (cqe_buffer|cqe_more) && (c.flags >> 16) == 14 + i && buffers[i][0] == x);
    }
    CHECK(write(pair[0], "w", 1) == 1);
    expect(&r, 11, -ENOBUFS);
    char x = 0;
    CHECK(read(pair[1], &x, 1) == 1 && x == 'w');
    CHECK(!op(&r, supply));
    push(&r, &receive);
    CHECK(enter(&r, 1, 0, 0) == 1);
    multishot_cancel(&r, IORING_OP_ASYNC_CANCEL, 11);
    CHECK(op(&r, remove) == 2);
    CHECK(!close(pair[0]) && !close(pair[1]));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!op(&r, supply));
    receive.fd = pair[1];
    push(&r, &receive);
    CHECK(enter(&r, 1, 0, 0) == 1);
    CHECK(!close(pair[0]));
    expect(&r, 11, 0);
    CHECK(op(&r, remove) == 2);
    destroy(&r);
    CHECK(!close(pair[1]));

    /* DEFER_TASKRUN reserves delivery space until the submitting task enters.
     * Leave the request armed when closing its final ring mapping. */
    r = setup_flags(4, (1U << 12) | (1U << 13));
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    supply.len = 4;
    receive.fd = pair[1];
    CHECK(!op(&r, supply));
    push(&r, &receive);
    CHECK(enter(&r, 1, 0, 0) == 1);
    CHECK(write(pair[0], "abcd1234", 8) == 8);
    for (unsigned i = 0; i < 2; i++) {
        struct completion c = pop(&r);
        CHECK(c.data == 11 && c.result == 4 && (c.flags & cqe_more) &&
            (c.flags >> 16) == 14 + i && !memcmp((char *)buffers + i * 4, i ? "1234" : "abcd", 4));
    }
    destroy(&r);
    CHECK(!close(pair[0]) && !close(pair[1]));
}

static void multishot_overflow(void)
{
    struct ring r = setup(1);
    CHECK(r.params.cq_entries == 2);
    int s[2];
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, s));
    char b[4][8] = {{0}};
    CHECK(!op(&r, (struct io_uring_sqe){.opcode=IORING_OP_PROVIDE_BUFFERS, .fd=4,
        .addr=(uintptr_t)b, .len=8, .buf_group=9}));
    for (int i = 0; i < 4; i++) CHECK(write(s[0], "abc", 3) == 3);
    push(&r, &(struct io_uring_sqe){.opcode=IORING_OP_RECV, .ioprio=recv_multi,
        .flags=IOSQE_BUFFER_SELECT, .buf_group=9, .fd=s[1], .user_data=13});
    CHECK(enter(&r, 1, 2, IORING_ENTER_GETEVENTS) == 1);
    /* Keep both CQ slots occupied until the third result has overflowed. */
    for (int i = 0; i < 200 && !(__atomic_load_n(r.sq_flags, __ATOMIC_ACQUIRE) & sq_cq_overflow); i++)
        usleep(1000);
    CHECK(__atomic_load_n(r.sq_flags, __ATOMIC_ACQUIRE) & sq_cq_overflow);
    for (unsigned i = 0; i < 3; i++) {
        struct completion c = pop(&r);
        CHECK(c.data == 13 && c.result == 3 && (c.flags & cqe_buffer) &&
            !!(c.flags & cqe_more) == (i < 2) && (c.flags >> 16) == i && !memcmp(b[i], "abc", 3));
    }
    CHECK(recv(s[1], b[3], 8, MSG_DONTWAIT) == 3);
    CHECK(!close(s[0]) && !close(s[1]));
    destroy(&r);
}

static void ring_transfer(void)
{
    struct ring r = setup(4);
    int source[2], duplicate[2];
    CHECK(!pipe(source) && !pipe(duplicate));
    int output = open("uring-transfer", O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(output >= 0);
    int fixed[2] = {source[0],output};
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_REGISTER_FILES,fixed,2) == 0);
    CHECK(!close(source[0]) && write(source[1],"abcdef",6) == 6);
    struct io_uring_sqe tee = {.opcode=33,.fd=duplicate[1],.len=6,
        .splice_fd_in=0,.splice_flags=UINT32_C(0x80000002)};
    CHECK(op(&r,tee) == 6);
    char bytes[6];
    CHECK(read(duplicate[0],bytes,sizeof(bytes)) == sizeof(bytes));
    CHECK(!memcmp(bytes,"abcdef",sizeof(bytes)));
    struct io_uring_sqe splice = {.opcode=30,.fd=1,.flags=IOSQE_FIXED_FILE,.len=6,
        .off=4,.splice_off_in=UINT64_MAX,.splice_fd_in=0,
        .splice_flags=UINT32_C(0x80000002)};
    CHECK(op(&r,splice) == 6);
    CHECK(lseek(output,0,SEEK_CUR) == 0);
    CHECK(pread(output,bytes,sizeof(bytes),4) == sizeof(bytes));
    CHECK(!memcmp(bytes,"abcdef",sizeof(bytes)));
    CHECK(!syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_FILES,NULL,0));
    CHECK(!close(source[1]) && !close(duplicate[0]) && !close(duplicate[1]));
    CHECK(!close(output) && !unlink("uring-transfer"));
    destroy(&r);
}

static void fixed_slots(void)
{
    struct ring r = setup(4);
    struct io_uring_rsrc_register files = {.nr=2,.flags=IORING_RSRC_REGISTER_SPARSE};
    CHECK(syscall(SYS_io_uring_register,r.fd,13,&files,sizeof(files)) == 0);
    struct { uint32_t start, count; uint64_t reserved; } range = {.start=1,.count=1};
    CHECK(syscall(SYS_io_uring_register,r.fd,25,&range,0) == 0);
    struct io_uring_sqe open = {.opcode=18,.fd=AT_FDCWD,.addr=(uintptr_t)"uring-direct",
        .len=0600,.open_flags=O_RDWR|O_CREAT|O_TRUNC,.file_index=UINT32_MAX};
    CHECK(op(&r,open) == 1);
    open.open_flags=O_RDWR;
    CHECK(op(&r,open) == -ENFILE);
    struct io_uring_sqe install = {.opcode=54,.fd=1,.flags=IOSQE_FIXED_FILE};
    int fd = op(&r,install);
    CHECK(fd >= 0 && fcntl(fd,F_GETFD) == FD_CLOEXEC);
    CHECK(op(&r,(struct io_uring_sqe){.opcode=19,.file_index=2}) == 0);
    CHECK(op(&r,install) == -EBADF);
    CHECK(pwrite(fd,"Z",1,0) == 1);
    char result = 0;
    CHECK(pread(fd,&result,1,0) == 1 && result == 'Z');
    CHECK(close(fd) == 0 && unlink("uring-direct") == 0);
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_FILES,NULL,0) == 0);
    destroy(&r);
}

static void timer_clocks_and_update(void)
{
    struct ring r = setup(8);
    const unsigned immediate = 1U << 7;
    struct io_uring_sqe timeout = {
        .opcode=IORING_OP_TIMEOUT, .fd=-1, .addr=UINT64_C(30000000000), .len=1,
        .timeout_flags=immediate, .user_data=64,
    };
    push(&r,&timeout);
    CHECK(enter(&r,1,0,0) == 1);
    struct timespec wall;
    CHECK(!clock_gettime(CLOCK_REALTIME,&wall));
    uint64_t now = (uint64_t)wall.tv_sec * 1000000000 + wall.tv_nsec;
    struct io_uring_sqe abs = timeout;
    abs.timeout_flags = immediate | IORING_TIMEOUT_ABS | IORING_TIMEOUT_REALTIME;
    abs.addr = now + UINT64_C(30000000);
    abs.user_data = 65;
    push(&r,&abs);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,65,-ETIME);

    struct io_uring_sqe update = {
        .opcode=IORING_OP_TIMEOUT_REMOVE, .fd=-1, .addr=64, .off=UINT64_C(3000000),
        .timeout_flags=immediate|IORING_TIMEOUT_UPDATE, .user_data=66,
    };
    push(&r,&update);
    CHECK(enter(&r,1,2,IORING_ENTER_GETEVENTS) == 1);
    struct completion first = pop(&r), second = pop(&r);
    if (first.data == 66) { struct completion swap = first; first = second; second = swap; }
    CHECK(first.data == 64 && first.result == -ETIME && second.data == 66 && second.result == 0);
    destroy(&r);
    puts("IO_URING PASS realtime deadline and pending timeout replacement");
}

static void single_issuer(void)
{
    struct ring r = setup_flags(4, IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_R_DISABLED);
    CHECK(enter(&r,0,0,0) == -1 && errno == EBADFD);
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_REGISTER_ENABLE_RINGS,NULL,0) == 0);
    struct io_uring_sqe nop = {.opcode=IORING_OP_NOP,.user_data=67};
    push(&r,&nop);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(enter(&r,1,0,0) == -1 && errno == EEXIST);
        CHECK(syscall(SYS_io_uring_register,r.fd,IORING_REGISTER_PERSONALITY,NULL,0) == -1
            && errno == EEXIST);
        _exit(0);
    }
    int status;
    CHECK(waitpid(child,&status,0) == child && status == 0);
    int personality = syscall(SYS_io_uring_register,r.fd,IORING_REGISTER_PERSONALITY,NULL,0);
    CHECK(personality >= 0);
    CHECK(syscall(SYS_io_uring_register,r.fd,IORING_UNREGISTER_PERSONALITY,NULL,personality) == 0);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,67,0);
    destroy(&r);
    puts("IO_URING PASS disabled enable and single issuer ownership");
}

static void linked_poll_timeout(void)
{
    struct ring r = setup(8);
    int event = eventfd(0,EFD_NONBLOCK|EFD_CLOEXEC);
    CHECK(event >= 0);
    struct io_uring_sqe wait = {
        .opcode=IORING_OP_POLL_ADD,.fd=event,.flags=IOSQE_IO_LINK,
        .poll32_events=POLLIN,.user_data=68,
    };
    struct timespec duration = {.tv_nsec=5000000};
    struct io_uring_sqe timeout = {
        .opcode=IORING_OP_LINK_TIMEOUT,.fd=-1,.addr=(uintptr_t)&duration,
        .len=1,.user_data=69,
    };
    push(&r,&wait);
    push(&r,&timeout);
    CHECK(enter(&r,2,2,IORING_ENTER_GETEVENTS) == 2);
    struct completion first = pop(&r), second = pop(&r);
    if (first.data == 69) { struct completion swap = first; first = second; second = swap; }
    CHECK(first.data == 68 && first.result == -ECANCELED &&
        second.data == 69 && second.result == -ETIME);

    duration.tv_sec = 30;
    wait.user_data = 70;
    timeout.user_data = 71;
    push(&r,&wait);
    push(&r,&timeout);
    CHECK(enter(&r,2,0,0) == 2);
    uint64_t one = 1;
    CHECK(write(event,&one,sizeof(one)) == sizeof(one));
    first = pop(&r); second = pop(&r);
    if (first.data == 71) { struct completion swap = first; first = second; second = swap; }
    CHECK(first.data == 70 && first.result == POLLIN &&
        second.data == 71 && second.result == -ECANCELED);
    CHECK(!close(event));
    destroy(&r);
    puts("IO_URING PASS linked poll races its timeout in both directions");
}

static void caller_backed_rings(void)
{
    const unsigned no_mmap = 1U << 14;
    size_t page = sysconf(_SC_PAGESIZE);
    void *shared = mmap(NULL,page,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    void *entries = mmap(NULL,page,PROT_READ|PROT_WRITE,MAP_SHARED|MAP_ANONYMOUS,-1,0);
    CHECK(shared != MAP_FAILED && entries != MAP_FAILED);
    struct io_uring_params in = {.flags=no_mmap};
    in.sq_off.user_addr = (uintptr_t)entries;
    CHECK(syscall(SYS_io_uring_setup,4,&in) == -1 && errno == EFAULT);
    in.cq_off.user_addr = (uintptr_t)shared + 1;
    CHECK(syscall(SYS_io_uring_setup,4,&in) == -1 && errno == EINVAL);
    in.cq_off.user_addr = (uintptr_t)shared;
    struct io_uring_params *readonly = mmap(NULL,page,PROT_READ|PROT_WRITE,
        MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(readonly != MAP_FAILED);
    *readonly = in;
    CHECK(!mprotect(readonly,page,PROT_READ));
    CHECK(syscall(SYS_io_uring_setup,4,readonly) == -1 && errno == EFAULT);
    CHECK(!munmap(readonly,page));

    struct ring r = {.params=in,.shared=shared,.sqes=entries,.shared_size=page,.sqe_size=page};
    r.fd = syscall(SYS_io_uring_setup,4,&r.params);
    CHECK(r.fd >= 0 && r.params.sq_off.user_addr == (uintptr_t)entries &&
        r.params.cq_off.user_addr == (uintptr_t)shared);
    CHECK(mmap(NULL,page,PROT_READ|PROT_WRITE,MAP_SHARED,r.fd,IORING_OFF_SQ_RING) == MAP_FAILED &&
        errno == EINVAL);
    r.sq_head = word(shared,r.params.sq_off.head);
    r.sq_tail = word(shared,r.params.sq_off.tail);
    r.sq_array = word(shared,r.params.sq_off.array);
    r.sq_flags = word(shared,r.params.sq_off.flags);
    r.cq_head = word(shared,r.params.cq_off.head);
    r.cq_tail = word(shared,r.params.cq_off.tail);
    r.cqes = (struct io_uring_cqe *)((char *)shared + r.params.cq_off.cqes);
    struct io_uring_sqe nop = {.opcode=IORING_OP_NOP,.user_data=72};
    push(&r,&nop);
    CHECK(enter(&r,1,1,IORING_ENTER_GETEVENTS) == 1);
    expect(&r,72,0);
    destroy(&r);
    puts("IO_URING PASS caller-backed ring memory and setup rollback");
}

int main(void)
{
    struct io_uring_params p = {0};
    CHECK(syscall(SYS_io_uring_setup, 0, &p) == -1 && errno == EINVAL);
    CHECK(syscall(SYS_io_uring_setup, 1, NULL) == -1 && errno == EFAULT);
    nop_and_overflow();
    completion_reservation_prefix();
    mixed_completion_prefix();
    regular_io();
    completion_thresholds();
    replace_waited_descriptor();
    resident_read_pair();
    adjacent_io();
    worker_write_ranges();
    resident_read_vectors();
    async_file_drain();
    async_file_wait();
    registrations();
    pending_requests();
    timer_clocks_and_update();
    single_issuer();
    linked_poll_timeout();
    caller_backed_rings();
    buffer_selection();
    fixed_buffers();
    filesystem();
    network();
    deferred_datagrams();
    datagram_lifetime();
    exit_behind_drain();
    multishot_timers();
    multishot_poll_nowait();
    multishot_accept();
    multishot_receive();
    multishot_overflow();
    puts("IO_URING PASS multishot timers, accept, receive and overflow");
    fixed_slots();
    ring_transfer();
    puts("IO_URING PASS");
    fflush(stdout);
    sync();
    struct utsname name;
    CHECK(!uname(&name));
    if (!strstr(name.version, "BoarOS")) {
        CHECK(!mount("/dev/vda", "/", "ext4", MS_REMOUNT | MS_RDONLY, NULL));
        CHECK(!reboot(RB_POWER_OFF));
    }
    return 0;
}
