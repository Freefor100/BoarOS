#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { dprintf(2, "epoll failure line=%d errno=%d: %s\n", __LINE__, errno, #x); exit(1); } } while (0)

static void control_boundaries(void)
{
    int ep = epoll_create1(0), p[2];
    /* Both the RV and LA disk fixtures install this regular executable. */
    int file = open("/init", O_RDONLY), path = open("/init", O_PATH);
    int alias = dup(ep);
    struct epoll_event event = {.events = EPOLLIN, .data.u64 = 19};
    CHECK(ep >= 0 && file >= 0 && path >= 0 && alias >= 0 && !pipe(p));

    /* DEL alone skips event import. Both descriptors must exist before
     * testing target poll support, epfd type, or a prior registration. */
    CHECK(epoll_ctl(ep, 77, p[0], NULL) == -1 && errno == EFAULT);
    CHECK(epoll_ctl(ep, 77, p[0], &event) == -1 && errno == EINVAL);
    CHECK(epoll_ctl(-1, EPOLL_CTL_ADD, p[0], NULL) == -1 && errno == EFAULT);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, -1, NULL) == -1 && errno == EFAULT);
    CHECK(epoll_ctl(p[0], EPOLL_CTL_DEL, -1, NULL) == -1 && errno == EBADF);
    CHECK(epoll_ctl(p[0], EPOLL_CTL_DEL, path, NULL) == -1 && errno == EBADF);
    CHECK(epoll_ctl(path, EPOLL_CTL_DEL, file, NULL) == -1 && errno == EBADF);
    CHECK(epoll_ctl(p[0], EPOLL_CTL_DEL, file, NULL) == -1 && errno == EPERM);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, file, &event) == -1 && errno == EPERM);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, file, &event) == -1 && errno == EPERM);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, file, NULL) == -1 && errno == EPERM);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, alias, NULL) == -1 && errno == EINVAL);

    /* Raw arguments carry int descriptors in their low 32 bits. */
    const uint64_t high = UINT64_C(1) << 32;
    CHECK(!syscall(SYS_epoll_ctl, high | ep, EPOLL_CTL_ADD, p[0], &event));
    CHECK(!syscall(SYS_epoll_ctl, ep, EPOLL_CTL_DEL, high | p[0], NULL));
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, p[0], NULL) == -1 && errno == ENOENT);

    CHECK(!close(alias) && !close(ep) && !close(file) && !close(path));
    CHECK(!close(p[0]) && !close(p[1]));
    puts("EPOLL PASS control descriptor and error order");
}

static void exclusive_control(void)
{
    int ep[2], p[2];
    struct epoll_event event = {.events = EPOLLIN | EPOLLEXCLUSIVE}, out;
    const unsigned invalid[] = {EPOLLONESHOT, EPOLLPRI, EPOLLRDHUP, 1U << 24};
    CHECK(!pipe(p));
    for (unsigned i = 0; i < 2; ++i) {
        ep[i] = epoll_create1(0);
        CHECK(ep[i] >= 0);
    }

    CHECK(epoll_ctl(ep[0], EPOLL_CTL_ADD, ep[1], &event) == -1 && errno == EINVAL);
    CHECK(epoll_ctl(ep[0], EPOLL_CTL_MOD, p[0], &event) == -1 && errno == EINVAL);
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        event.events = EPOLLIN | EPOLLEXCLUSIVE | invalid[i];
        CHECK(epoll_ctl(ep[0], EPOLL_CTL_ADD, p[0], &event) == -1 && errno == EINVAL);
    }
    event.events = EPOLLIN | EPOLLEXCLUSIVE;
    CHECK(!epoll_ctl(ep[0], EPOLL_CTL_ADD, p[0], &event));
    CHECK(epoll_ctl(ep[0], EPOLL_CTL_ADD, p[0], &event) == -1 && errno == EEXIST);
    event.events = EPOLLIN;
    CHECK(epoll_ctl(ep[0], EPOLL_CTL_MOD, p[0], &event) == -1 && errno == EINVAL);
    event.events = EPOLLIN | EPOLLEXCLUSIVE | EPOLLET | EPOLLWAKEUP | EPOLLERR | EPOLLHUP;
    event.data.u64 = 1;
    CHECK(!epoll_ctl(ep[1], EPOLL_CTL_ADD, p[0], &event));

    /* No blocked epoll_wait can consume the wake. Both instances must
     * still retain readiness; only the level-triggered one repeats. */
    CHECK(write(p[1], "x", 1) == 1);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(epoll_wait(ep[i], &out, 1, 0) == 1 && out.events == EPOLLIN && out.data.u64 == i);
        CHECK(epoll_wait(ep[i], &out, 1, 0) == !i);
    }
    CHECK(!epoll_ctl(ep[0], EPOLL_CTL_DEL, p[0], NULL));
    CHECK(!epoll_wait(ep[0], &out, 1, 0));
    CHECK(!epoll_ctl(ep[0], EPOLL_CTL_ADD, p[0], &event));
    CHECK(epoll_wait(ep[0], &out, 1, 0) == 1 && out.data.u64 == 1);
    CHECK(!close(ep[0]) && !close(p[0]) && !close(p[1]));
    CHECK(!epoll_wait(ep[1], &out, 1, 0) && !close(ep[1]));
    puts("EPOLL PASS exclusive control and passive LT/ET readiness");
}

static void wait_boundaries(void)
{
    /* Empty set: a large capacity exercises range checks without allocating
     * or touching a multi-gigabyte result array. Keep its base off the stack. */
    static struct epoll_event event;
    const int max = INT_MAX / sizeof(event);
    int ep = epoll_create1(0);
    struct timespec zero = {0}, invalid = {.tv_nsec = 1000000000};
    uint64_t before, during, after;
    CHECK(ep >= 0);
    CHECK(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &before, sizeof(before)));
    during = before ^ (UINT64_C(1) << (SIGUSR1 - 1));

    CHECK(syscall(SYS_epoll_pwait2, -1, &event, 1, &invalid, NULL, 0) == -1 && errno == EINVAL);
    for (unsigned i = 0; i < 2; i++) {
        long nr = i ? SYS_epoll_pwait2 : SYS_epoll_pwait;
        uintptr_t timeout = i ? (uintptr_t)&zero : 0;
        CHECK(!syscall(nr, ep, &event, max, timeout, NULL, 0));
        CHECK(syscall(nr, ep, &event, max + 1, timeout, NULL, 0) == -1 && errno == EINVAL);
        CHECK(syscall(nr, ep, &event, 0, timeout, &during, sizeof(during)) == -1 && errno == EINVAL);
        CHECK(syscall(nr, -1, &event, max + 1, timeout, &during, sizeof(during)) == -1 && errno == EBADF);
        CHECK(syscall(nr, -1, &event, 1, timeout, &during, 1) == -1 && errno == EINVAL);
        CHECK(!syscall(SYS_rt_sigprocmask, SIG_SETMASK, NULL, &after, sizeof(after)));
        CHECK(after == before);
    }
    CHECK(!close(ep));
    puts("EPOLL PASS wait capacity and error order");
}

static void delivery(unsigned mode, const char *name, unsigned prefix)
{
    int pipes[2][2], ep = epoll_create1(0);
    CHECK(ep >= 0);
    long page=sysconf(_SC_PAGESIZE);CHECK(page>=4096);
    char *pages = mmap(NULL, (size_t)page*2, PROT_READ | PROT_WRITE,
                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(pages != MAP_FAILED && !mprotect(pages + page, (size_t)page, PROT_NONE));
    for (unsigned i = 0; i < 2; i++) {
        CHECK(!pipe(pipes[i]));
        struct epoll_event event = {.events = EPOLLIN | mode, .data.u64 = i + 1};
        CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, pipes[i][0], &event));
        CHECK(write(pipes[i][1], "x", 1) == 1);
    }
    /* prefix=0 faults immediately; 8 faults inside a native event; one whole
     * event succeeds before the next page faults in the remaining case. */
    struct epoll_event *fault = (void *)(pages + page - prefix);
    errno = 0;
    int first = epoll_wait(ep, fault, 2, 0);
    unsigned delivered = prefix / sizeof(*fault);
    CHECK(delivered ? first == (int)delivered : first == -1 && errno == EFAULT);
    struct epoll_event events[2];
    int count = epoll_wait(ep, events, 2, 0);
    CHECK(count == (mode ? 2 - (int)delivered : 2));
    for (int i = 0; i < count; i++) {
        CHECK(events[i].events == EPOLLIN);
        CHECK(events[i].data.u64 >= 1 && events[i].data.u64 <= 2);
        if (mode && delivered) CHECK(events[i].data.u64 != fault[0].data.u64);
    }
    if (mode) CHECK(epoll_wait(ep, events, 2, 0) == 0);
    if (mode == EPOLLONESHOT) {
        struct epoll_event event = {.events = EPOLLIN | mode, .data.u64 = 9};
        CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, pipes[0][0], &event));
        CHECK(epoll_wait(ep, events, 2, 0) == 1 && events[0].data.u64 == 9);
    }
    for (unsigned i = 0; i < 2; i++) CHECK(!close(pipes[i][0]) && !close(pipes[i][1]));
    CHECK(!close(ep) && !munmap(pages, (size_t)page*2));
    printf("EPOLL PASS %s prefix=%u\n", name, prefix);
}

static void counter_batch(unsigned mode)
{
    enum { N = 17, PREFIX = 9 };
    int ep = epoll_create1(0), fd[N];
    long page = sysconf(_SC_PAGESIZE);
    CHECK(ep >= 0 && page >= 4096);
    for (unsigned i = 0; i < N; ++i) {
        fd[i] = eventfd(1, EFD_NONBLOCK);
        struct epoll_event interest = {.events=EPOLLIN | mode, .data.u64=i};
        CHECK(fd[i] >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &interest));
    }
    char *p = mmap(NULL, 2*page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED && !mprotect(p+page, page, PROT_NONE));
    struct epoll_event *out = (void *)(p+page-PREFIX*sizeof(*out));
    /* Touch the destination before the copy, then fault on the next page. */
    out[0].events = 0;
    CHECK(epoll_wait(ep, out, N, 0) == PREFIX);
    struct epoll_event rest[N];
    CHECK(epoll_wait(ep, rest, N-PREFIX, 0) == N-PREFIX);
    for (unsigned i=0; i<N; ++i) {
        struct epoll_event e = i<PREFIX ? out[i] : rest[i-PREFIX];
        CHECK(e.events == EPOLLIN && e.data.u64 == i);
    }
    CHECK(epoll_wait(ep, rest, N, 0) == (mode ? 0 : N));
    for (unsigned i=0; i<N; ++i) CHECK(!close(fd[i]));
    CHECK(!epoll_wait(ep, rest, N, 0) && !close(ep) && !munmap(p,2*page));
}

/* Consume one item at a time and then cross the eight-record scan
 * boundary. The ready level must rotate, an edge must be consumed once. */
static void counter_rotation(void)
{
    enum { N = 13 };
    int ep = epoll_create1(0), fd[N];
    CHECK(ep >= 0);
    for (unsigned i = 0; i < N; ++i) {
        fd[i] = eventfd(1, EFD_NONBLOCK);
        struct epoll_event interest = {.events=EPOLLIN, .data.u64=i};
        CHECK(fd[i] >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, fd[i], &interest));
    }
    struct epoll_event out[N+1];
    for (unsigned i = 0; i < N; ++i) {
        CHECK(epoll_wait(ep, out, 1, 0)==1 && out[0].data.u64==i);
    }
    CHECK(epoll_wait(ep, out, N+1, 0)==N);
    for (unsigned i=0; i<N; ++i) {
        CHECK(out[i].data.u64==i);
        if (i) CHECK(!close(fd[i]));
    }
    long page=sysconf(_SC_PAGESIZE);
    void *fault=mmap(NULL,page,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
    CHECK(fault!=MAP_FAILED);
    const unsigned modes[]={EPOLLET,EPOLLONESHOT};
    for (unsigned i=0; i<2; ++i) {
        struct epoll_event watch={.events=EPOLLIN|modes[i],.data.u64=77+i};
        CHECK(!epoll_ctl(ep,EPOLL_CTL_MOD,fd[0],&watch));
        CHECK(epoll_wait(ep,fault,1,0)==-1 && errno==EFAULT);
        CHECK(epoll_wait(ep,out,N,0)==1 && out[0].data.u64==77+i);
        CHECK(epoll_wait(ep,out,1,0)==0);
    }
    CHECK(!munmap(fault,page) && !close(fd[0]) && !close(ep));
    puts("EPOLL PASS ready rotation and single-event fault replay");
}

static void socket_event_interest(void)
{
    int pair[2], ep = epoll_create1(0);
    CHECK(ep >= 0);
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    struct epoll_event watch = {.events = EPOLLIN | EPOLLET, .data.u64 = 42};
    struct epoll_event event;
    char byte;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, pair[0], &watch));
    CHECK(send(pair[1], "a", 1, 0) == 1);
    long page = sysconf(_SC_PAGESIZE);
    CHECK(page > 0);
    void *fault = mmap(NULL, (size_t)page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(fault != MAP_FAILED);
    CHECK(epoll_wait(ep, fault, 1, 0) == -1 && errno == EFAULT);
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.events == EPOLLIN);
    CHECK(!munmap(fault, (size_t)page));

    /* Leave the first input unread. Returning the sender's output space
     * cannot deliver a second input edge. */
    CHECK(send(pair[0], "b", 1, 0) == 1);
    CHECK(recv(pair[1], &byte, 1, 0) == 1 && byte == 'b');
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    CHECK(send(pair[1], "c", 1, 0) == 1);
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.events == EPOLLIN);

    watch.events = EPOLLOUT | EPOLLET;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, pair[0], &watch));
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.events == EPOLLOUT);
    CHECK(send(pair[1], "d", 1, 0) == 1);
    CHECK(epoll_wait(ep, &event, 1, 0) == 0);
    CHECK(send(pair[0], "e", 1, 0) == 1);
    CHECK(recv(pair[1], &byte, 1, 0) == 1 && byte == 'e');
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && event.events == EPOLLOUT);
    CHECK(!shutdown(pair[0], SHUT_RDWR));
    CHECK(epoll_wait(ep, &event, 1, 0) == 1 && (event.events & EPOLLHUP));
    CHECK(!close(pair[0]) && !close(pair[1]) && !close(ep));
    puts("EPOLL PASS socket interest");
}

/* Changing direction while the new condition is false must change which
 * future transition can wake the waiter. Keep the same file throughout. */
static void counter_change_direction(void)
{
    int ep = epoll_create1(0), fd = eventfd(0, EFD_NONBLOCK);
    struct epoll_event ev = {.events=EPOLLOUT|EPOLLET, .data.u64=10}, out;
    uint64_t value = UINT64_MAX - 1, got;
    CHECK(ep >= 0 && fd >= 0);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev));
    CHECK(epoll_wait(ep,&out,1,0)==1 && out.events==EPOLLOUT);
    ev.events=EPOLLIN|EPOLLET;
    ev.data.u64=11;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev));
    CHECK(!epoll_wait(ep,&out,1,0));
    CHECK(write(fd,&value,8)==8);
    CHECK(epoll_wait(ep,&out,1,0)==1 && out.events==EPOLLIN && out.data.u64==11);
    CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, fd, NULL));
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev));
    CHECK(epoll_wait(ep,&out,1,0)==1 && out.events==EPOLLIN);
    ev.events=EPOLLOUT|EPOLLONESHOT;
    ev.data.u64=12;
    CHECK(!epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev));
    CHECK(!epoll_wait(ep,&out,1,0));
    CHECK(read(fd,&got,8)==8 && got==value);
    CHECK(epoll_wait(ep,&out,1,0)==1 && out.events==EPOLLOUT && out.data.u64==12);
    CHECK(!epoll_wait(ep,&out,1,0));
    CHECK(!close(fd) && !close(ep));
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    control_boundaries();
    exclusive_control();
    wait_boundaries();
    const unsigned modes[] = {0, EPOLLET, EPOLLONESHOT};
    const char *names[] = {"LT", "ET", "ONESHOT"};
    for (unsigned i = 0; i < 3; i++) {
        counter_batch(modes[i]);
        delivery(modes[i], names[i], 0);
        delivery(modes[i], names[i], 8);
        delivery(modes[i], names[i], sizeof(struct epoll_event));
    }
    counter_rotation();
    counter_change_direction();
    socket_event_interest();
    puts("EPOLL PASS delivery");
    return 0;
}
