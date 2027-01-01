/* Actual poll core, with deterministic readiness and wait boundaries. */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#define BOAROS_ARCH_CONTEXT_H
static void *arch_current_cpu_get(void) { return NULL; }
static void *current_user;
static inline void *arch_current_thread_get(void) { return current_user; }
static uintptr_t arch_interrupt_save(void) { return 0; }
static void arch_interrupt_restore(uintptr_t saved) { (void)saved; }
#ifndef POLL_SOURCE
#define POLL_SOURCE "../../fs/files/poll.c"
#endif
#include POLL_SOURCE
#include "../../fs/files/table.c"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"poll line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#include "../../fs/open_file_internal.h"
#include "../../kernel/sched/private.h"
static struct kernel_open_file_description target;
static struct kernel_open_file_description regular = {.kind = KERNEL_OPEN_FILE_KIND_REGULAR};
static struct kernel_event_fd counter = {.file.kind = KERNEL_OPEN_FILE_KIND_EVENTFD};
static struct kernel_wait_queue queue;
static unsigned polls, binds, parks, finishes, refs, live, initialized, allocs;
static size_t allocated_bytes;
static int readable, at_bind, at_park, signalled, stale_hint, spurious;
static unsigned hints;
static unsigned service_entries, service_exits;
static int target_cpu0;
static int close_after_scan, replace_after_scan, fail_alloc;
static unsigned table_locked, scans, pins, allocations;
static struct kernel_raw_lock unix_state;
static unsigned unix_locked, unix_polls, unix_batches, unix_batch_size;
static uint32_t unix_events;
static unsigned rights_changes;
void kernel_socket_rights_changed(void)
{ CHECK(!table_locked && !unix_locked); rights_changes++; }
static struct kernel_file_slot slots[1024];
static struct kernel_fd_bits indexed[16];
static struct kernel_files_record record = {.bits = indexed, .slots = slots, .statistics.capacity = 1024};
static struct kernel_heap heap;
static struct kernel_files live_files = {
    .state = KERNEL_FILES_LIVE, .heap = &heap, .record = &record
};
int kernel_open_file_poll_requires_cpu0(const struct kernel_open_file_description *f)
{ CHECK(f==&target || f==&counter.file);return target_cpu0; }

const uint64_t *kernel_signal_fd_mask(struct kernel_open_file_description *f)
{ CHECK(f==&target && target.kind!=KERNEL_OPEN_FILE_KIND_SIGNALFD);return 0; }
enum kernel_open_file_kind kernel_open_file_kind(const struct kernel_open_file_description *f)
{ CHECK(f==&target || f==&counter.file);return f->kind; }
struct kernel_socket *kernel_open_file_socket(struct kernel_open_file_description *f)
{ CHECK(f==&target && refs && target.kind==KERNEL_OPEN_FILE_KIND_SOCKET);return (void *)&target; }
struct kernel_wait_queue *kernel_socket_wait_queue(struct kernel_socket *socket)
{ CHECK(socket==(void *)&target);return &queue; }
static uint64_t now_ns = 1000, wait_deadline;
void kernel_service_scope_begin(struct kernel_service_scope *scope)
{ CHECK(!scope->entered);scope->entered=1;service_entries++; }
void kernel_service_scope_end(struct kernel_service_scope *scope)
{ if(scope->entered){service_exits++;scope->entered=0;} }
void kernel_raw_lock_acquire(struct kernel_raw_lock *lock, struct kernel_raw_guard *guard)
{
    CHECK(!unix_locked);
    CHECK(lock == &record.metadata_lock.writer && !table_locked && !guard->lock);
    guard->lock = lock;
    table_locked = 1;
    scans++;
}
void kernel_raw_lock_release(struct kernel_raw_guard *guard)
{
    if (guard->lock == &unix_state) {
        CHECK(!table_locked && unix_locked);
        unix_locked = 0;
        guard->lock = NULL;
        return;
    }
    CHECK(guard->lock == &record.metadata_lock.writer && table_locked && !unix_locked);
    table_locked = 0;
    guard->lock = NULL;
    if (close_after_scan) memset(slots, 0, sizeof(slots));
    if (replace_after_scan && pins == (unsigned)replace_after_scan + 1)
        slots[replace_after_scan].description = &regular;
}
void kernel_raw_rwlock_write_acquire(struct kernel_raw_rwlock *lock, struct kernel_raw_guard *guard)
{ kernel_raw_lock_acquire(&lock->writer, guard); }
void kernel_raw_rwlock_read_acquire(struct kernel_raw_rwlock *lock, struct kernel_raw_read_guard *guard)
{ kernel_raw_lock_acquire(&lock->writer, &guard->raw); }
void kernel_raw_rwlock_read_release(struct kernel_raw_read_guard *guard)
{ kernel_raw_lock_release(&guard->raw); }
enum kernel_open_file_status kernel_open_file_acquire(struct kernel_open_file_description *f)
{
    CHECK((f==&target || f==&counter.file) && !unix_locked);
    CHECK(table_locked || (current_user && record.references == 1));
    refs++;
    pins++;
    return KERNEL_OPEN_FILE_STATUS_OK;
}
enum kernel_open_file_status kernel_open_file_release(struct kernel_open_file_description **out)
{ CHECK((*out==&target || *out==&counter.file) && refs && !table_locked);refs--;*out=NULL;return KERNEL_OPEN_FILE_STATUS_OK; }
uint32_t kernel_open_file_poll(struct kernel_open_file_description *f,uint32_t requested,struct kernel_wait_queue **out)
{ CHECK(refs && !table_locked);polls++;if(out)*out=&queue;
  if (f==&counter.file) return kernel_event_counter_snapshot(f);
  CHECK(f==&target && (target.kind!=KERNEL_OPEN_FILE_KIND_EPOLL || !live));
  if (target.kind==KERNEL_OPEN_FILE_KIND_PATH) return KERNEL_POLLNVAL;
  if (target.kind==KERNEL_OPEN_FILE_KIND_REGULAR)
      return KERNEL_POLLIN|KERNEL_POLLRDNORM|KERNEL_POLLOUT|KERNEL_POLLWRNORM;
  return readable?(requested&(KERNEL_POLLIN|KERNEL_POLLRDNORM)):0; }
uint32_t kernel_socket_poll_mask(struct kernel_socket *socket,uint32_t mask,struct kernel_wait_queue **out)
{
    CHECK(socket==(void *)&target);
    if (target.unix_socket && record.references>1 && unix_events) {
        CHECK(refs && !table_locked && !out);
        polls++;
        return unix_events & mask;
    }
    return kernel_open_file_poll(&target,mask,out);
}
uint32_t kernel_socket_unix_poll_snapshot(struct kernel_socket *socket, uint32_t mask,
    struct kernel_raw_guard *state)
{
    CHECK(!table_locked && current_user && record.references == 1);
    CHECK(socket == (void *)&target && target.unix_socket);
    if (!state->lock) {
        CHECK(!unix_locked);
        state->lock = &unix_state;
        unix_locked = 1;
        unix_batches++;
        unix_batch_size = 0;
    }
    CHECK(++unix_batch_size <= KERNEL_SOCKET_POLL_BATCH);
    unix_polls++;
    return unix_events & mask;
}
void kernel_socket_poll_batch(struct kernel_socket_poll_entry *entries,unsigned count)
{
    CHECK(count && count <= KERNEL_SOCKET_POLL_BATCH && !table_locked);
    for(unsigned i=0;i<count;++i)
        entries[i].ready=kernel_socket_poll_mask(entries[i].socket,entries[i].mask,NULL);
}
int kernel_epoll_wait_pending(struct kernel_open_file_description *f,struct kernel_wait_queue **out)
{ CHECK(f==&target && target.kind==KERNEL_OPEN_FILE_KIND_EPOLL && live);if(out)*out=&queue;hints++;if(!out && stale_hint){stale_hint--;return 1;}return readable; }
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
    if (at_park) readable=counter.count=1;
    int notified=at_park || (at_bind && target.kind==KERNEL_OPEN_FILE_KIND_SOCKET) || spurious;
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
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h,size_t n,void **out)
{ (void)h;CHECK(!table_locked);if(fail_alloc)return KERNEL_HEAP_STATUS_EMPTY;*out=malloc(n);CHECK(*out);allocs++;allocations++;allocated_bytes=n;return KERNEL_HEAP_STATUS_OK; }
void kernel_heap_release(struct kernel_heap *h,void *p)
{ (void)h;CHECK(allocs && !table_locked);allocs--;free(p); }
static int run(struct kernel_pollfd *p,unsigned n,int immediate)
{ struct kernel_files f=live_files;int ret=core_poll_run(&f,NULL,p,n,123,immediate,0,0,NULL);CHECK(!refs&&!live&&!allocs);return ret; }
static void reset(void)
{
    CHECK(!refs && !allocs && !live && !table_locked && !unix_locked);
    current_user = NULL;
    record.references = 2;
    unix_polls = unix_batches = unix_events = 0;
    polls=binds=parks=finishes=initialized=0;
    allocated_bytes=counter.count=0;
    readable=at_bind=at_park=signalled=stale_hint=spurious=0;
    hints=service_entries=service_exits=target_cpu0=0;
    target.kind=KERNEL_OPEN_FILE_KIND_PIPE;
    target.socket=(void *)&target;
    target.pipe = NULL;
    target.pipe_endpoint = 0;
    close_after_scan=replace_after_scan=fail_alloc=0;
    scans=pins=allocations=0;
    now_ns=1000;
    memset(indexed, 0, sizeof(indexed));
    memset(slots, 0, sizeof(slots));
    slots[7].description=&target;
}
static void empty_waits(void)
{
    struct kernel_files files=live_files;struct kernel_mm mm={0};struct kernel_task task={0};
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
    reset();target.kind=KERNEL_OPEN_FILE_KIND_SOCKET;readable=close_after_scan=1;
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,0,0,0,0,&result) && result==1);
    CHECK(!slots[7].description && polls==1 && !initialized && !refs && readfds==(UINT64_C(1)<<7));
    CHECK(!kernel_files_pselect6(&files,&mm,&task,8,(uintptr_t)&readfds,0,0,0,0,&result) && result==-KERNEL_EBADF);
    reset();target.kind=KERNEL_OPEN_FILE_KIND_REGULAR;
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
    struct kernel_files files = live_files;
    struct kernel_mm mm = {0};
    struct kernel_task task = {0};
    const unsigned widths[] = {64, 65, 100, 128, 129, 511, 512, 513};
    const uint64_t low = UINT64_C(1) << 7;

    for (unsigned i = 0; i < sizeof(widths) / sizeof(widths[0]); i++) {
        unsigned nfds = widths[i], last = (nfds - 1) / 64;
        uint64_t high = UINT64_C(1) << ((nfds - 1) % 64);
        uint64_t readfds[9] = {low}, writefds[9] = {0}, exceptfds[9] = {0};
        struct kernel_timespec zero = {0};
        int64_t result;

        reset();
        slots[nfds - 1].description = &target;
        target.kind = KERNEL_OPEN_FILE_KIND_REGULAR;
        /* Include padding above nfds when the final word is partial. */
        readfds[last] |= high | (high << 1);
        writefds[last] = exceptfds[last] = high;
        CHECK(!kernel_files_pselect6(&files, &mm, &task, nfds, (uintptr_t)readfds,
              (uintptr_t)writefds, (uintptr_t)exceptfds, (uintptr_t)&zero, 0, &result));
        CHECK(result == 3 && (readfds[0] & low));
        CHECK(readfds[last] == (last ? high : low | high));
        CHECK(writefds[last] == high && !exceptfds[last]);
        CHECK(!allocs && allocated_bytes == (nfds > 512 ? 6 * sizeof(readfds) : 0));

        slots[nfds - 1].description = NULL;
        CHECK(!kernel_files_pselect6(&files, &mm, &task, nfds, 0, (uintptr_t)writefds,
              0, (uintptr_t)&zero, 0, &result) && result == -KERNEL_EBADF);
        CHECK(!allocs && !refs && !parks);
    }
    puts("pselect: inline and heap boundaries, padding, overlapping sets and EBADF passed");
}

static void sparse_select_snapshot(void)
{
    struct kernel_files files = live_files;
    struct kernel_mm mm = {0};
    struct kernel_task task = {0};
    uint64_t readfds[16] = {[0] = UINT64_C(1) << 7, [15] = UINT64_C(1) << 10};
    uint64_t exceptfds[16] = {[15] = UINT64_C(1) << 10};
    int64_t result;

    reset();
    slots[970].description = &target;
    readable = close_after_scan = 1;
    CHECK(!kernel_files_pselect6(&files, &mm, &task, 971, (uintptr_t)readfds, 0,
        (uintptr_t)exceptfds, 0, 0, &result) && result == 2);
    CHECK(!slots[970].description && scans == 1 && polls == 2 && !refs && !allocs);
    CHECK(readfds[0] == (UINT64_C(1) << 7) && readfds[15] == (UINT64_C(1) << 10));
    CHECK(!exceptfds[15]);

    readfds[0] = 0;
    CHECK(!kernel_files_pselect6(&files, &mm, &task, 971, (uintptr_t)readfds, 0,
        0, 0, 0, &result) && result == -KERNEL_EBADF);
    puts("pselect: sparse descriptors across words retain their validated snapshot");
}

static void select_pipe_read_end(void)
{
    struct kernel_mm mm = {0};
    struct kernel_task task = {0};
    struct kernel_pipe pipe = {.writers = 1};
    struct kernel_timespec zero = {0};
    int64_t result;
    const uint64_t bit = 1U << 7;
    uint64_t reads = bit;
    reset();
    target.pipe = &pipe;
    target.pipe_endpoint = KERNEL_PIPE_ENDPOINT_READ;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)&reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(!result && !reads && !pins && !polls);

    pipe.bytes = 1;
    reads = bit;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)&reads,
        0, 0, 0, 0, &result));
    CHECK(result == 1 && reads == bit && !pins && !polls);

    /* An empty read end must still register and recheck before sleep. */
    pipe.bytes = 0;
    at_bind = 1;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)&reads,
        0, 0, 0, 0, &result));
    CHECK(result == 1 && reads == bit && pins == 1 && binds == 1 && !parks && !refs);

    /* The backend decides whether a closed writer produces a hangup. */
    pipe.writers = 0;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)&reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(result == 1 && pins == 2 && !refs);
}

static void mixed_select(void)
{
    struct kernel_mm mm = {0};
    struct kernel_task task = {.signal_blocked = 2};
    uint64_t mask = 4;
    struct kernel_sigset_argpack pack = {(uintptr_t)&mask, sizeof(mask)};
    int64_t result;
    const unsigned positions[] = {0, 63, 64, 99};
    const uint64_t high = (UINT64_C(1) << 36) - 1;

    for (unsigned i = 0; i < sizeof(positions) / sizeof(*positions); i++) {
        reset();
        unsigned fd = positions[i];
        slots[7].description = NULL;
        record.statistics.current_open_fds = record.next_fd = 0;
        for (unsigned j = 0; j < 100; j++) {
            struct kernel_open_file_description *file = &regular;
            CHECK(!kernel_files_install_owned_locked(&live_files, j, 0, &file));
        }
        CHECK(indexed[0].ready == UINT64_MAX && indexed[1].ready == high);
        CHECK(detach_fd_locked(&live_files, fd) == &regular);
        struct kernel_open_file_description *file = &target;
        CHECK(!kernel_files_install_owned_locked(&live_files, fd, 0, &file));
        CHECK(!(indexed[fd / 64].ready & (UINT64_C(1) << (fd % 64))));
        uint64_t reads[2] = {UINT64_MAX, high}, writes[2] = {UINT64_MAX, high};
        uint64_t except[2] = {UINT64_MAX, high};
        struct kernel_timespec ts = {0, 100};
        readable = i & 1;
        CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 100, (uintptr_t)reads,
            (uintptr_t)writes, (uintptr_t)except, (uintptr_t)&ts, (uintptr_t)&pack, &result));
        CHECK(result == 198 + readable && !except[0] && !except[1]);
        uint64_t bit = UINT64_C(1) << (fd % 64);
        CHECK(writes[fd / 64] == ((fd >= 64 ? high : UINT64_MAX) & ~bit));
        CHECK(reads[fd / 64] == (writes[fd / 64] | (readable ? bit : 0)));
        CHECK(reads[1 - fd / 64] == (fd >= 64 ? UINT64_MAX : high));
        CHECK(writes[1 - fd / 64] == reads[1 - fd / 64]);
        CHECK(pins == 1 && polls == 1 && !initialized && !parks && !allocated_bytes);
        CHECK(!refs && ts.tv_nsec == 100 && task.signal_blocked == 2);
    }

    /* Bitmap width and number of pinned objects grow independently. */
    for (unsigned n = KERNEL_SELECT_INLINE; n <= KERNEL_SELECT_INLINE + 1; ++n) {
        reset();
        uint64_t set = (UINT64_C(1) << n) - 1;
        struct kernel_timespec immediate = {0};
        for (unsigned i = 0; i < n; ++i) slots[i].description = &target;
        CHECK(!kernel_files_pselect6(&live_files, &mm, &task, n, (uintptr_t)&set,
            0, 0, (uintptr_t)&immediate, 0, &result));
        CHECK(!result && !set && !refs && !allocs && pins == n && polls == n);
        CHECK(allocations == (n > KERNEL_SELECT_INLINE));
    }

    /* Reusing the slot that triggered growth cannot replace its pinned file. */
    reset();
    uint64_t reads[2] = {UINT64_MAX, high};
    for (unsigned i = 0; i < 100; i++) slots[i].description = &target;
    replace_after_scan = KERNEL_SELECT_INLINE;
    struct kernel_timespec zero = {0};
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 100, (uintptr_t)reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(!result && !reads[0] && !reads[1] && !refs && !allocs && !parks);
    CHECK(pins == 100 && polls == 100 && slots[replace_after_scan].description == &regular);
    CHECK(allocations == 1); /* The bitsets fit on the stack. */

    reset();
    target.kind = KERNEL_OPEN_FILE_KIND_SOCKET;
    readable = 1;
    reads[0] = UINT64_MAX;
    reads[1] = high;
    for (unsigned i = 0; i < 100; i++) slots[i].description = &target;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 100, (uintptr_t)reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(result == 100 && reads[0] == UINT64_MAX && reads[1] == high);
    CHECK(pins == 100 && polls == 100 && allocations == 1 && !refs && !allocs);

    /* A late bad slot suppresses all output, including directly ready bits. */
    reset();
    reads[0] = UINT64_MAX;
    for (unsigned i = 0; i < 63; i++) slots[i].description = i ? &target : &regular;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 64, (uintptr_t)reads,
        0, 0, 0, (uintptr_t)&pack, &result));
    CHECK(result == -KERNEL_EBADF && reads[0] == UINT64_MAX && task.signal_blocked == 2);
    CHECK(!polls && !refs && !allocs && pins == 62);

    fail_alloc = 1;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 63, (uintptr_t)reads,
        0, 0, 0, (uintptr_t)&pack, &result));
    CHECK(result == -KERNEL_ENOMEM && !polls && !refs && !allocs && task.signal_blocked == 2);

    /* A path-only description still goes through the invalid-event mapping. */
    reset();
    slots[0].description = &regular;
    target.kind = KERNEL_OPEN_FILE_KIND_PATH;
    reads[0] = (1U << 7) | 1;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)reads,
        0, 0, 0, 0, &result));
    CHECK(result == 2 && reads[0] == ((1U << 7) | 1));
    CHECK(pins == 1 && polls == 1 && !refs && !parks);

    reset();
    slots[0].description = &regular;
    reads[0] = 1U << 7;
    uint64_t except = 1;
    struct kernel_timespec timeout = {0, 100};
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)reads,
        0, (uintptr_t)&except, (uintptr_t)&timeout, (uintptr_t)&pack, &result));
    CHECK(!result && !reads[0] && !except && !timeout.tv_nsec && task.signal_blocked == 2);
    CHECK(pins == 1 && binds == 1 && parks == 1 && finishes == 1 && !refs);

    reset();
    slots[0].description = &regular;
    slots[7].description = &counter.file;
    reads[0] = 1U << 7;
    except = 1;
    at_park = 1;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)reads,
        0, (uintptr_t)&except, 0, (uintptr_t)&pack, &result));
    CHECK(result == 1 && reads[0] == (1U << 7) && !except && task.signal_blocked == 2);
    CHECK(pins == 1 && binds == 1 && parks == 1 && finishes == 1 && !refs);

    reset();
    slots[0].description = &regular;
    except = 1;
    signalled = 1;
    CHECK(!kernel_files_pselect6(&live_files, &mm, &task, 8, (uintptr_t)reads,
        0, (uintptr_t)&except, 0, (uintptr_t)&pack, &result));
    CHECK(result == -KERNEL_EINTR && reads[0] == (1U << 7) && except == 1);
    CHECK(pins == 1 && binds == 1 && parks == 1 && finishes == 1 && !refs);
    CHECK(task.signal_blocked == mask); /* restoration deferred to signal delivery */
    puts("pselect: mixed masks, pinned growth, error unwind, counter wake and signal passed");
}

static void unix_select(void)
{
    struct kernel_mm mm = {0};
    struct kernel_task task = {.files = live_files};
    struct kernel_timespec zero = {0};
    int64_t result;
    reset();
    current_user = &task;
    task.arch.user_mode = 1;
    record.references = 1;
    target.kind = KERNEL_OPEN_FILE_KIND_SOCKET;
    target.unix_socket = 1;
    for (unsigned i = 0; i < 100; i++) slots[i].description = &target;
    uint64_t reads[] = {UINT64_MAX, (UINT64_C(1) << 36) - 1};
    CHECK(!kernel_files_pselect6(&task.files, &mm, &task, 100, (uintptr_t)reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(!result && !reads[0] && !reads[1] && !scans && !pins && !allocations);
    CHECK(unix_polls == 100 && unix_batches == 13 && !unix_locked);

    const uint32_t events[] = {KERNEL_POLLIN, KERNEL_POLLOUT, KERNEL_POLLHUP, KERNEL_POLLERR};
    for (unsigned i = 0; i < sizeof(events) / sizeof(events[0]); ++i) {
        uint64_t r = 1, w = 1, e = 1;
        unix_events = events[i];
        CHECK(!kernel_files_pselect6(&task.files, &mm, &task, 1,
            (uintptr_t)&r, (uintptr_t)&w, (uintptr_t)&e, 0, 0, &result));
        CHECK(result == 1 + (i == 3) && r == (i != 1) && w == (i == 1 || i == 3) && !e);
        CHECK(!pins && !allocations && !parks && !unix_locked);
    }
    struct kernel_pollfd pfds[] = {
        {-1, KERNEL_POLLIN, 11}, {7, KERNEL_POLLIN, 0},
        {7, KERNEL_POLLOUT, 12}, {101, KERNEL_POLLIN, 0}
    };
    unix_events = KERNEL_POLLIN;
    CHECK(!kernel_files_ppoll(&task.files, &mm, &task, (uintptr_t)pfds, 4,
        (uintptr_t)&zero, 0, 0, &result));
    CHECK(result == 2 && !pfds[0].revents && pfds[1].revents == KERNEL_POLLIN &&
          !pfds[2].revents && pfds[3].revents == KERNEL_POLLNVAL && !unix_locked && !pins);

    /* The dynamic suffix cannot cause an already sampled socket to be
     * pinned or polled again. */
    unsigned prefix_polls = unix_polls;
    counter.file.kind = KERNEL_OPEN_FILE_KIND_TIMERFD;
    counter.count = 1;
    slots[101].description = &counter.file;
    CHECK(!kernel_files_ppoll(&task.files, &mm, &task, (uintptr_t)pfds, 4,
        (uintptr_t)&zero, 0, 0, &result));
    CHECK(result == 2 && !pfds[0].revents && pfds[1].revents == KERNEL_POLLIN &&
          !pfds[2].revents && pfds[3].revents == KERNEL_POLLIN && pins == 1);
    CHECK(unix_polls == prefix_polls + 2 && !refs && !unix_locked);
    counter.file.kind = KERNEL_OPEN_FILE_KIND_EVENTFD;
    pins = 0;

    /* Unready sources keep their ordinary registration and wait path. */
    unix_events = 0;
    at_park = 1;
    reads[0] = 1;
    CHECK(!kernel_files_pselect6(&task.files, &mm, &task, 1, (uintptr_t)reads,
        0, 0, 0, 0, &result));
    CHECK(result == 1 && reads[0] == 1 && pins == 1 && parks == 1 && !refs && !unix_locked);

    /* Once shared, every socket must be pinned before releasing its slot. */
    record.references = 2;
    close_after_scan = 1;
    scans = 0;
    unsigned before = unix_polls;
    CHECK(!kernel_files_pselect6(&task.files, &mm, &task, 1, (uintptr_t)reads,
        0, 0, (uintptr_t)&zero, 0, &result));
    CHECK(result == 1 && reads[0] == 1 && pins == 2 && !refs && unix_polls == before);
    CHECK(!slots[0].description && !unix_locked && scans == 1);

    struct poll_active aliases[KERNEL_SOCKET_POLL_BATCH + 2];
    const unsigned n = sizeof(aliases) / sizeof(*aliases);
    for (unsigned i = 0; i < n; i++) aliases[i].file = &target;
    target.references = n;
    refs = 1; /* Only the last reference should go through the full release. */
    rights_changes = 0;
    poll_release(&task.files, aliases, n);
    CHECK(!refs && target.references == 1 && rights_changes == 2);
    for (unsigned i = 0; i < n; i++) CHECK(!aliases[i].file);
    target.references = 0;
    reset();
    puts("UNIX sockets: bounded borrowed snapshots, masks, waits and shared close passed");
}

static void shared_unix_sets(void)
{
    struct kernel_mm mm = {0};
    struct kernel_task task = {.files=live_files,.signal_blocked=2};
    uint64_t mask=4;
    struct kernel_sigset_argpack pack={(uintptr_t)&mask,sizeof(mask)};
    const uint64_t high=(UINT64_C(1)<<36)-1;
    /* A regular file makes the request nonblocking. The 99 pinned sockets
     * cross a bitmap word, the inline array and a partial final batch. */
    for (unsigned hangup=0;hangup<2;hangup++) {
        reset();
        target.kind=KERNEL_OPEN_FILE_KIND_SOCKET;
        target.unix_socket=1;
        for (unsigned i=0;i<100;i++) slots[i].description=&target;
        slots[64].description=&regular;
        indexed[1].ready=1;
        unix_events=hangup?KERNEL_POLLHUP:KERNEL_POLLERR;
        uint64_t r[]={UINT64_MAX,high},w[]={UINT64_MAX,high},e[]={UINT64_MAX,high};
        int64_t result;
        CHECK(!kernel_files_pselect6(&task.files,&mm,&task,100,(uintptr_t)r,
            (uintptr_t)w,(uintptr_t)e,0,(uintptr_t)&pack,&result));
        CHECK(result==(hangup?101:200) && r[0]==UINT64_MAX && r[1]==high);
        CHECK(w[0]==(hangup?0:UINT64_MAX) && w[1]==(hangup?1:high) && !e[0] && !e[1]);
        CHECK(pins==99 && polls==99 && !refs && !allocs && !parks && task.signal_blocked==2);
    }
    /* Read-only batches may be consumed before validation ends. A late
     * bad fd must discard the partial result and put every remaining pin. */
    for (unsigned bad=0;bad<2;bad++) {
        reset();
        target.kind=KERNEL_OPEN_FILE_KIND_SOCKET;
        target.unix_socket=1;
        for (unsigned i=0;i<100-bad;i++) slots[i].description=&target;
        struct kernel_timespec zero={0};
        uint64_t r[]={UINT64_MAX,high};
        int64_t result;
        fail_alloc=1;
        unix_events=bad?0:KERNEL_POLLHUP;
        CHECK(!kernel_files_pselect6(&task.files,&mm,&task,100,(uintptr_t)r,0,0,
            (uintptr_t)&zero,(uintptr_t)&pack,&result));
        CHECK(result==(bad?-KERNEL_EBADF:100) && r[0]==UINT64_MAX && r[1]==high);
        CHECK(pins==100-bad && polls==(bad?96:100) && !refs && !allocations &&
              !parks && task.signal_blocked==2);
    }
    reset();
}

int main(void)
{
    empty_waits();
    ppoll_limit_order();
    select_bitmap_boundaries();
    sparse_select_snapshot();
    mixed_select();
    select_pipe_read_end();
    unix_select();
    shared_unix_sets();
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
        reset();target.kind=i?KERNEL_OPEN_FILE_KIND_EPOLL:KERNEL_OPEN_FILE_KIND_SOCKET;
        p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_park=1;
        CHECK(run(p,1,0)==1 && finishes==1);
        if (!i) CHECK(polls==2);
        reset();target.kind=i?KERNEL_OPEN_FILE_KIND_EPOLL:KERNEL_OPEN_FILE_KIND_SOCKET;
        p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};at_bind=1;
        CHECK(run(p,1,0)==1 && finishes==1 && parks==!i);
        if (!i) CHECK(polls==2 && binds==1);
    }
    CHECK(hints==2 && polls==2);
    reset();target.kind=KERNEL_OPEN_FILE_KIND_SOCKET;spurious=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==0 && !p[0].revents);
    CHECK(polls==3 && binds==2 && parks==2 && finishes==2);
    reset();target.kind=KERNEL_OPEN_FILE_KIND_SOCKET;signalled=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==-KERNEL_EINTR && polls==1 && finishes==1);
    reset();target.kind=KERNEL_OPEN_FILE_KIND_EPOLL;stale_hint=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLIN,0};
    CHECK(run(p,1,0)==0 && !p[0].revents && parks==1 && finishes==2 && polls==3);
    CHECK(hints==4);
    reset();target.kind=KERNEL_OPEN_FILE_KIND_EPOLL;at_bind=1;
    p[0]=(struct kernel_pollfd){7,KERNEL_POLLRDNORM,0};
    CHECK(run(p,1,0)==1 && p[0].revents==KERNEL_POLLRDNORM && !parks && finishes==1);
    puts("poll snapshots: ready, immediate, register/recheck, wake, timeout, signal, invalid passed");
}
