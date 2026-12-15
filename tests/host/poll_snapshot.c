/* Actual poll core, with deterministic readiness and wait boundaries. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define BOAROS_ARCH_CONTEXT_H
static void *arch_current_cpu_get(void) { return NULL; }
static inline void *arch_current_thread_get(void) { return NULL; }
static uintptr_t arch_interrupt_save(void) { return 0; }
static void arch_interrupt_restore(uintptr_t saved) { (void)saved; }
#ifndef POLL_SOURCE
#define POLL_SOURCE "../../fs/files/poll.c"
#endif
#include POLL_SOURCE
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"poll line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#include "../../fs/open_file_internal.h"
#include "../../kernel/sched/private.h"
static struct kernel_open_file_description target;
static struct kernel_wait_queue queue;
static unsigned polls, binds, parks, finishes, refs, live, initialized, allocs;
static size_t allocated_bytes;
static int readable, at_bind, at_park, signalled, stale_hint, spurious;
static unsigned hints;
static unsigned service_entries, service_exits;
static int target_cpu0;
static int fd_closed, close_after_scan, sparse_fd;
static unsigned repins;
int kernel_open_file_poll_requires_cpu0(const struct kernel_open_file_description *f)
{ CHECK(f==&target);return target_cpu0; }
static enum kernel_open_file_kind target_kind;
const uint64_t *kernel_signal_fd_mask(struct kernel_open_file_description *f)
{ CHECK(f==&target && target_kind!=KERNEL_OPEN_FILE_KIND_SIGNALFD);return 0; }
enum kernel_open_file_kind kernel_open_file_kind(const struct kernel_open_file_description *f)
{ CHECK(f==&target);return target_kind; }
struct kernel_socket *kernel_open_file_socket(struct kernel_open_file_description *f)
{ CHECK(f==&target && refs && target_kind==KERNEL_OPEN_FILE_KIND_SOCKET);return (void *)&target; }
struct kernel_wait_queue *kernel_socket_wait_queue(struct kernel_socket *socket)
{ CHECK(socket==(void *)&target);return &queue; }
static uint64_t now_ns = 1000, wait_deadline;
void kernel_service_scope_begin(struct kernel_service_scope *scope)
{ CHECK(!scope->entered);scope->entered=1;service_entries++; }
void kernel_service_scope_end(struct kernel_service_scope *scope)
{ if(scope->entered){service_exits++;scope->entered=0;} }
int kernel_files_is_live(const struct kernel_files *f) { return f != NULL; }
static int fd_is_open(int fd)
{ return !fd_closed && (fd == 7 || fd == sparse_fd); }
void kernel_files_pin_poll(struct kernel_files *files, struct poll_active *active, uint32_t count)
{
    (void)files;
    repins++;
    for (uint32_t i = 0; i < count; i++) {
        if (!fd_is_open(active[i].pfd->fd)) continue;
        active[i].file = &target;
        refs++;
    }
}
enum kernel_open_file_status kernel_open_file_release(struct kernel_open_file_description **out)
{ CHECK(*out==&target && refs);refs--;*out=NULL;return KERNEL_OPEN_FILE_STATUS_OK; }
uint32_t kernel_open_file_poll(struct kernel_open_file_description *f,uint32_t requested,struct kernel_wait_queue **out)
{ CHECK(f==&target);CHECK(target_kind!=KERNEL_OPEN_FILE_KIND_EPOLL || !live);polls++;if(out)*out=&queue;
  if (target_kind==KERNEL_OPEN_FILE_KIND_REGULAR)
      return KERNEL_POLLIN|KERNEL_POLLRDNORM|KERNEL_POLLOUT|KERNEL_POLLWRNORM;
  return readable?(requested&(KERNEL_POLLIN|KERNEL_POLLRDNORM)):0; }
uint32_t kernel_socket_poll_mask(struct kernel_socket *socket,uint32_t mask,struct kernel_wait_queue **out)
{ CHECK(socket==(void *)&target);return kernel_open_file_poll(&target,mask,out); }
int kernel_epoll_wait_pending(struct kernel_open_file_description *f,struct kernel_wait_queue **out)
{ CHECK(f==&target && target_kind==KERNEL_OPEN_FILE_KIND_EPOLL && live);if(out)*out=&queue;hints++;if(!out && stale_hint){stale_hint--;return 1;}return readable; }
void kernel_wait_node_init(struct kernel_wait_node *n,struct kernel_task *t)
{ initialized++;*n=(struct kernel_wait_node){.task=t}; }
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *q,uint64_t d,int i,struct kernel_wait_token *t)
{ (void)q;(void)i;CHECK(!live);wait_deadline=d;*t=(struct kernel_wait_token){.task=(void *)&target};live++;return KERNEL_SCHEDULER_STATUS_OK; }
enum kernel_scheduler_status kernel_wait_node_bind(struct kernel_wait_queue *q,struct kernel_wait_node *n,const struct kernel_wait_token *t)
{ (void)n;(void)t;CHECK(q==&queue && live==1);binds++;if(at_bind)readable=1;return KERNEL_SCHEDULER_STATUS_OK; }
enum kernel_scheduler_status kernel_wait_prepare_monotonic(struct kernel_wait_queue *q,
    uint64_t target,int interruptible,struct kernel_wait_token *token)
{ return kernel_wait_prepare(q,target,interruptible,token); }
int kernel_socket_poll_prepare(struct kernel_socket *socket,uint32_t mask,uint64_t deadline,
    struct kernel_wait_token *token)
{
    unsigned ready=kernel_socket_poll_mask(socket,mask,NULL);
    if (ready) return (int)ready;
    CHECK(!kernel_wait_prepare_monotonic(&queue,deadline,1,token));
    binds++;
    if (at_bind) readable=1;
    return 0;
}
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *t,enum kernel_wait_wake_reason *r)
{
    (void)t;
    CHECK(live==1);
    parks++;
    if (at_park) readable=1;
    int notified=at_park || (at_bind && target_kind==KERNEL_OPEN_FILE_KIND_SOCKET) || spurious;
    *r=signalled?KERNEL_WAIT_SIGNALLED:(notified?KERNEL_WAIT_WOKEN:KERNEL_WAIT_TIMEOUT);
    if (spurious) spurious--;
    if (*r==KERNEL_WAIT_TIMEOUT && wait_deadline>now_ns) now_ns=wait_deadline;
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *t)
{ (void)t;CHECK(live==1);live--;finishes++;return KERNEL_SCHEDULER_STATUS_OK; }
void kernel_signal_restore_temporary_mask(struct kernel_task *t,uint64_t m,int i)
{ if(t && !i)t->signal_blocked=m; }
enum kernel_signal_status kernel_signal_set_temporary_mask(struct kernel_task *t,uint64_t m,uint64_t *saved)
{ CHECK(t && saved);*saved=t->signal_blocked;t->signal_blocked=m;return KERNEL_SIGNAL_STATUS_OK; }
uint64_t kernel_time_monotonic_ns(void) { return now_ns; }
uint64_t kernel_time_select_deadline(const struct kernel_task *task,uint64_t deadline)
{ (void)task;return deadline; }
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns,uint64_t *deadline)
{ CHECK(ns>now_ns);*deadline=ns;return KERNEL_TIME_STATUS_OK; }
enum kernel_uaccess_status kernel_copy_from_user(struct kernel_mm *mm,void *to,uint64_t from,size_t n,size_t *copied)
{ (void)mm;*copied=0;if(from<4096)return KERNEL_UACCESS_STATUS_FAULT;memcpy(to,(void *)(uintptr_t)from,n);*copied=n;return KERNEL_UACCESS_STATUS_OK; }
enum kernel_uaccess_status kernel_copy_to_user(struct kernel_mm *mm,uint64_t to,const void *from,size_t n,size_t *copied)
{ (void)mm;*copied=0;if(to<4096)return KERNEL_UACCESS_STATUS_FAULT;memcpy((void *)(uintptr_t)to,from,n);*copied=n;return KERNEL_UACCESS_STATUS_OK; }
int kernel_files_poll_immediate(struct kernel_files *files,struct kernel_pollfd *fds,uint32_t count)
{ (void)files;(void)fds;return count ? -1 : 0; }
int kernel_files_scan_select(struct kernel_files *files,unsigned nfds,const uint64_t *readfds,
    const uint64_t *writefds,const uint64_t *exceptfds,unsigned *count,int *ready,
    uint64_t *out_read,uint64_t *out_write,bool immediate,
    struct kernel_open_file_description **small_snapshot)
{
    (void)files;
    *count = 0;
    *ready = 0;
    for (unsigned fd = 0; fd < nfds; fd++) {
        unsigned word = fd / 64U;
        uint64_t bit = UINT64_C(1) << (fd % 64U);
        if (!((readfds[word] | writefds[word] | exceptfds[word]) & bit)) continue;
        if (!fd_is_open((int)fd)) return -KERNEL_EBADF;
        (*count)++;
        *ready += !!(readfds[word] & bit) + !!(writefds[word] & bit);
    }
    if (*count && target_kind != KERNEL_OPEN_FILE_KIND_REGULAR) *ready = -1;
    if (*ready>0) {
        memcpy(out_read,readfds,8*KERNEL_FILES_BITMAP_WORDS(nfds));
        memcpy(out_write,writefds,8*KERNEL_FILES_BITMAP_WORDS(nfds));
    }
    if (small_snapshot && (*ready<0 || (!immediate && !*ready)) && *count <= KERNEL_POLL_STACK_CAPACITY) {
        for (unsigned i = 0; i < *count; i++) {
            small_snapshot[i] = &target;
            refs++;
        }
    }
    if (close_after_scan) fd_closed=1;
    return 0;
}
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h,size_t n,void **out)
{ (void)h;*out=malloc(n);CHECK(*out);allocs++;allocated_bytes=n;return KERNEL_HEAP_STATUS_OK; }
void kernel_heap_release(struct kernel_heap *h,void *p)
{ (void)h;CHECK(allocs==1);allocs--;free(p); }
static int run(struct kernel_pollfd *p,unsigned n,int immediate)
{ struct kernel_files f={0};int ret=core_poll_run(&f,NULL,p,n,123,immediate,0,0,NULL);CHECK(!refs&&!live&&!allocs);return ret; }
static void reset(void)
{ polls=binds=parks=finishes=initialized=0;allocated_bytes=0;readable=at_bind=at_park=signalled=stale_hint=spurious=0;hints=0;service_entries=service_exits=0;target_cpu0=0;target_kind=KERNEL_OPEN_FILE_KIND_PIPE;fd_closed=close_after_scan=0;sparse_fd=-1;repins=0;now_ns=1000; }
static void empty_waits(void)
{
    struct kernel_files files={0};struct kernel_mm mm={0};struct kernel_task task={0};
    struct kernel_timespec ts={0};int64_t result;
    reset();
    CHECK(!kernel_files_ppoll(&files,&mm,&task,0,0,(uintptr_t)&ts,0,0,&result) && !result);
    CHECK(!service_entries && !parks && !allocs);
    reset();ts=(struct kernel_timespec){0,100};
    CHECK(!kernel_files_ppoll(&files,&mm,&task,0,0,(uintptr_t)&ts,0,0,&result) && !result);
    CHECK(!service_entries && parks==1 && finishes==1 && !ts.tv_sec && !ts.tv_nsec);
    reset();signalled=1;
    CHECK(!kernel_files_ppoll(&files,&mm,&task,0,0,0,0,0,&result) && result==-KERNEL_EINTR);
    CHECK(!service_entries && parks==1 && finishes==1);
    reset();ts=(struct kernel_timespec){0,100};
    struct kernel_sigset_argpack pack={0,8};
    CHECK(!kernel_files_pselect6(&files,&mm,&task,0,0,0,0,(uintptr_t)&ts,(uintptr_t)&pack,&result) && !result);
    CHECK(!service_entries && parks==1 && finishes==1 && !ts.tv_nsec);
    reset();uint64_t mask=4;task.signal_blocked=2;pack.sigmask_ptr=(uintptr_t)&mask;ts=(struct kernel_timespec){0};
    CHECK(!kernel_files_pselect6(&files,&mm,&task,0,0,0,0,(uintptr_t)&ts,(uintptr_t)&pack,&result) && !result);
    CHECK(!service_entries && !service_exits && task.signal_blocked==2);
    reset();
    CHECK(!kernel_files_ppoll(&files,&mm,&task,0,0,1,0,0,&result) && result==-KERNEL_EFAULT);
    CHECK(!service_entries && !parks);
    reset();struct kernel_pollfd fd={7,KERNEL_POLLIN,0};readable=1;
    CHECK(!kernel_files_ppoll(&files,&mm,&task,(uintptr_t)&fd,1,0,0,0,&result) && result==1);
    CHECK(!service_entries && !service_exits && !refs && !live && !allocs);
    reset();uint64_t readfds=UINT64_C(1)<<7;ts=(struct kernel_timespec){0};readable=1;
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,0,0,(uintptr_t)&ts,0,&result) && result==1);
    CHECK(!service_entries && !service_exits && readfds==(UINT64_C(1)<<7) && !refs && !live && !allocs);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_SOCKET;readable=close_after_scan=1;
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,0,0,0,0,&result) && result==1);
    CHECK(fd_closed && polls==1 && !initialized && !refs && readfds==(UINT64_C(1)<<7));
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,0,0,0,0,&result) && result==-KERNEL_EBADF);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_REGULAR;
    readfds=UINT64_C(1)<<7;
    uint64_t writefds=readfds,exceptfds=readfds;
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,(uintptr_t)&writefds,
        (uintptr_t)&exceptfds,0,0,&result) && result==2);
    CHECK(readfds==(UINT64_C(1)<<7) && writefds==readfds && !exceptfds);
    CHECK(!polls && !parks && !refs);
    reset();target_cpu0=1;readable=1;
    CHECK(!kernel_files_ppoll(&files,&mm,&task,(uintptr_t)&fd,1,0,0,0,&result) && result==1);
    CHECK(service_entries==1 && service_exits==1 && !refs && !live && !allocs);
    puts("ppoll/pselect: caller signal/FD waits, device snapshot selected before wait registration");
}

static void ppoll_limit_order(void)
{
    struct kernel_files files = {.nofile_limit = KERNEL_FILES_MAX_CAPACITY};
    struct kernel_mm mm = {0};
    struct kernel_resource_limits limits = {0};
    struct kernel_task task = {.limits = &limits, .signal_blocked = 2};
    struct kernel_timespec zero = {0};
    uint64_t mask = 4;
    int64_t result;

    reset();
    limits.values[KERNEL_RLIMIT_NOFILE].current = 1;
    /* The mock user copy rejects address 1. Check timeout and mask first,
     * then the count, without importing the over-limit pollfd array. */
    unsigned too_many = KERNEL_FILES_MAX_CAPACITY + 1;
    CHECK(!kernel_files_ppoll(&files, &mm, &task, 1, too_many, 1, 0, 0, &result) &&
          result == -KERNEL_EFAULT);
    CHECK(!kernel_files_ppoll(&files, &mm, &task, 1, too_many, (uintptr_t)&zero,
          1, sizeof(mask), &result) && result == -KERNEL_EFAULT);
    CHECK(!kernel_files_ppoll(&files, &mm, &task, 1, 2, (uintptr_t)&zero,
          (uintptr_t)&mask, sizeof(mask), &result) && result == -KERNEL_EINVAL);
    CHECK(task.signal_blocked == 2 && !allocated_bytes && !parks);
    limits.values[KERNEL_RLIMIT_NOFILE].current = 2;
    CHECK(!kernel_files_ppoll(&files, &mm, &task, 1, 2, (uintptr_t)&zero,
          (uintptr_t)&mask, sizeof(mask), &result) && result == -KERNEL_EFAULT);
    CHECK(task.signal_blocked == 2 && !allocated_bytes && !parks);
}

static void select_bitmap_boundaries(void)
{
    struct kernel_files files = {0};
    struct kernel_mm mm = {0};
    struct kernel_task task = {0};
    const unsigned widths[] = {64, 65, 100, 128, 129};
    const uint64_t low = UINT64_C(1) << 7;

    for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        unsigned nfds = widths[i], last = (nfds - 1) / 64;
        uint64_t high = UINT64_C(1) << ((nfds - 1) % 64);
        uint64_t readfds[3] = {low}, writefds[3] = {0}, exceptfds[3] = {0};
        struct kernel_timespec zero = {0};
        int64_t result;

        reset();
        sparse_fd = (int)nfds - 1;
        target_kind = KERNEL_OPEN_FILE_KIND_REGULAR;
        /* Include padding above nfds when the final word is partial. */
        readfds[last] |= high | (high << 1);
        writefds[last] = exceptfds[last] = high;
        CHECK(!kernel_files_pselect6(&files, &mm, &task, nfds, (uintptr_t)readfds,
              (uintptr_t)writefds, (uintptr_t)exceptfds, (uintptr_t)&zero, 0, &result));
        CHECK(result == 3 && (readfds[0] & low));
        CHECK(readfds[last] == (last ? high : low | high));
        CHECK(writefds[last] == high && !exceptfds[last]);
        CHECK(!allocs && allocated_bytes == (nfds > 128 ? 6 * sizeof(readfds) : 0));

        fd_closed = 1;
        CHECK(!kernel_files_pselect6(&files, &mm, &task, nfds, 0, (uintptr_t)writefds,
              0, (uintptr_t)&zero, 0, &result) && result == -KERNEL_EBADF);
        CHECK(!allocs && !refs && !parks);
    }
    puts("pselect: inline and heap boundaries, padding, overlapping sets and EBADF passed");
}

static void sparse_select_snapshot(void)
{
    struct kernel_files files = {0};
    struct kernel_mm mm = {0};
    struct kernel_task task = {0};
    uint64_t readfds[16] = {[0] = UINT64_C(1) << 7, [15] = UINT64_C(1) << 10};
    uint64_t exceptfds[16] = {[15] = UINT64_C(1) << 10};
    int64_t result;

    reset();
    sparse_fd = 970;
    readable = close_after_scan = 1;
    CHECK(!kernel_files_pselect6(&files, &mm, &task, 971, (uintptr_t)readfds, 0,
        (uintptr_t)exceptfds, 0, 0, &result) && result == 2);
    CHECK(fd_closed && !repins && polls == 2 && !refs && !allocs);
    CHECK(readfds[0] == (UINT64_C(1) << 7) && readfds[15] == (UINT64_C(1) << 10));
    CHECK(!exceptfds[15]);

    readfds[0] = 0;
    CHECK(!kernel_files_pselect6(&files, &mm, &task, 971, (uintptr_t)readfds, 0,
        0, 0, 0, &result) && result == -KERNEL_EBADF);
    puts("pselect: sparse descriptors across words retain their validated snapshot");
}

int main(void)
{
    empty_waits();
    ppoll_limit_order();
    select_bitmap_boundaries();
    sparse_select_snapshot();
    struct kernel_pollfd p[5];
    reset();p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};readable=1;
    CHECK(run(p,1,0)==1 && p[0].revents==KERNEL_POLLIN);
    CHECK(polls==1 && !binds && !parks && !initialized);
    reset();for(unsigned i=0;i<5;i++)p[i]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,5,1)==0 && polls==5 && initialized==0);
    CHECK(allocated_bytes==5*sizeof(struct poll_active));
    reset();p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_bind=1;
    CHECK(run(p,1,0)==1 && p[0].revents==KERNEL_POLLIN);
    CHECK(polls==3 && binds==1 && parks==0 && finishes==1);
    reset();p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_park=1;
    CHECK(run(p,1,0)==1 && p[0].revents==KERNEL_POLLIN);
    CHECK(polls==4 && binds==1 && parks==1 && finishes==1);
    reset();p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,123};
    CHECK(run(p,1,0)==0 && p[0].revents==0 && polls==4 && parks==1);
    reset();p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,123};signalled=1;
    CHECK(run(p,1,0)==-KERNEL_EINTR && finishes==1);
    reset();p[0]=(struct kernel_pollfd){-1,KERNEL_POLLIN,123};p[1]=(struct kernel_pollfd){8,KERNEL_POLLIN,123};
    CHECK(run(p,2,0)==1 && p[0].revents==0 && p[1].revents==KERNEL_POLLNVAL && !polls&&!parks);
    for (unsigned i=0;i<2;i++) {
        reset();target_kind=i?KERNEL_OPEN_FILE_KIND_EPOLL:KERNEL_OPEN_FILE_KIND_SOCKET;
        p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_park=1;
        CHECK(run(p,1,0)==1 && finishes==1);
        if (!i) CHECK(polls==2);
        reset();target_kind=i?KERNEL_OPEN_FILE_KIND_EPOLL:KERNEL_OPEN_FILE_KIND_SOCKET;
        p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_bind=1;
        CHECK(run(p,1,0)==1 && finishes==1 && parks==!i);
        if (!i) CHECK(polls==2 && binds==1);
    }
    CHECK(hints==2 && polls==2);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_SOCKET;spurious=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==0 && !p[0].revents);
    CHECK(polls==3 && binds==2 && parks==2 && finishes==2);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_SOCKET;signalled=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==-KERNEL_EINTR && polls==1 && finishes==1);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_EPOLL;stale_hint=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==0 && !p[0].revents && parks==1 && finishes==2 && polls==3);
    CHECK(hints==4);
    reset();target_kind=KERNEL_OPEN_FILE_KIND_EPOLL;at_bind=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLRDNORM,0};
    CHECK(run(p,1,0)==1 && p[0].revents==KERNEL_POLLRDNORM && !parks && finishes==1);
    puts("poll snapshots: ready, immediate, register/recheck, wake, timeout, signal, invalid passed");
}
