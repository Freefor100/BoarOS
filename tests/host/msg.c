/* Focused ownership/interleaving fixture: real msg.c, raw_lock.c and park.c;
 * heap, usercopy, PID registry and context-switch machine boundaries are modeled. */
#include "../../kernel/msg.c"
#define IPC_FIXTURE_MSG
#include "ipc_namespace_fixture.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Thread_local uintptr_t sync_test_irq = 2;
static _Thread_local struct kernel_cpu cpu = {.initialized = KERNEL_CPU_INITIALIZED};
static struct kernel_task task[4];
static struct kernel_pid pid[4];
static struct kernel_pid_registry root_pid_view;
kernel_pid_t kernel_task_identity_user_number(const struct kernel_pid *p)
{
    struct kernel_pid *self=cpu.current->identities[KERNEL_PID_TGID].identity;
    if(!self)self=cpu.current->group_leader->identities[KERNEL_PID_TGID].identity;
    return kernel_pid_number_in(p,self->registry);
}

static struct kernel_heap heap;
static unsigned allocations;
static _Thread_local int fail_at = -1;
static unsigned empty_namespace_allocations;
static _Thread_local unsigned allocation_calls;
static struct kernel_credentials cred = {.euid = 10, .egid = 20};
static uint64_t time_ns = 1000000000;
static _Thread_local int block_handshake;
static pthread_mutex_t handshake_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t handshake_cond = PTHREAD_COND_INITIALIZER;
static unsigned entered, released;
static _Thread_local int abandon_import;
static int abandon_park;
static _Thread_local int abandon_export;
static _Thread_local int pause_export;
static _Thread_local uint64_t output_fault_at;
static _Thread_local struct kernel_uaccess_write_cursor *active_output;
static _Thread_local int wake_on_park = -1;
static _Thread_local int use_permission;
static _Thread_local int pause_before_park, pause_notify;
static _Thread_local struct kernel_task *aborting;
static struct kernel_credentials nobody = {.euid = 40, .egid = 50};
/* Keep the abandoned stack mapped until the reaper returns its request. */
static pthread_barrier_t teardown;
static void teardown_step(void)
{
    int status=pthread_barrier_wait(&teardown);
    assert(!status || status==PTHREAD_BARRIER_SERIAL_THREAD);
}
static void stop_syscall(void)
{
    teardown_step();
    teardown_step();
    pthread_exit(0);
}
static void release_stack(pthread_t t)
{
    assert(!task[1].msg_request);
    teardown_step();
    assert(!pthread_join(t, NULL));
}
static void hold_at_boundary(void)
{
    unsigned bit = 1U << (unsigned)(cpu.current - task);
    assert(!pthread_mutex_lock(&handshake_lock));
    entered |= bit;
    assert(!pthread_cond_broadcast(&handshake_cond));
    while (!(released & bit))
        assert(!pthread_cond_wait(&handshake_cond, &handshake_lock));
    assert(!pthread_mutex_unlock(&handshake_lock));
}
enum kernel_scheduler_status __real_kernel_wait_park(const struct kernel_wait_token *,
                                                    enum kernel_wait_wake_reason *);
enum kernel_scheduler_status __wrap_kernel_wait_park(const struct kernel_wait_token *token,
                                                    enum kernel_wait_wake_reason *reason)
{
    if (pause_before_park) {
        pause_before_park = 0;
        hold_at_boundary();
    }
    return __real_kernel_wait_park(token, reason);
}
enum kernel_scheduler_status __real_kernel_wait_notify(const struct kernel_wait_token *,
                                                      enum kernel_wait_wake_reason);
enum kernel_scheduler_status __wrap_kernel_wait_notify(const struct kernel_wait_token *token,
                                                      enum kernel_wait_wake_reason reason)
{
    if (pause_notify) {
        pause_notify = 0;
        hold_at_boundary();
    }
    return __real_kernel_wait_notify(token, reason);
}
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *, struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock, struct kernel_raw_guard *guard)
{
    if (aborting && aborting->msg_request && lock == &aborting->msg_request->queue->lock) {
        assert(!pthread_mutex_lock(&handshake_lock));
        entered |= 1U << (unsigned)(cpu.current - task);
        assert(!pthread_cond_broadcast(&handshake_cond));
        assert(!pthread_mutex_unlock(&handshake_lock));
    }
    __real_kernel_raw_lock_acquire(lock, guard);
}
void *sync_test_cpu(void)
{
    return &cpu;
}
void *sync_test_current_task(void)
{
    return cpu.current;
}
struct kernel_task *kernel_task_current(void)
{
    return cpu.current;
}
void kernel_cpu_flush_notifications(void)
{
    assert(!cpu.outbound);
}
void kernel_assert_can_block(void)
{
    assert(!cpu.raw_locks);
}
const struct kernel_credentials *kernel_credentials_current(void)
{
    return use_permission ? &nobody : &cred;
}
int kernel_credentials_in_group(const struct kernel_credentials *c, uint32_t g)
{
    return c->egid == g;
}
int kernel_credentials_capable(const struct kernel_credentials *c, unsigned cap)
{
    (void)c;
    (void)cap;
    return 0;
}
uint64_t kernel_time_realtime_ns(void)
{
    return time_ns;
}
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t n,uint64_t *d)
{*d=n;return n<=time_ns?KERNEL_TIME_STATUS_DEADLINE_PASSED:0;}
uint64_t kernel_time_monotonic_ns(void)
{
    return time_ns;
}
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t n, uint64_t *d)
{
    *d = n;
    return n <= time_ns ? KERNEL_TIME_STATUS_DEADLINE_PASSED : 0;
}
enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *h, size_t n, size_t z,
                                                    void **p)
{
    (void)h;
    assert(!cpu.raw_locks);
    if ((int)allocation_calls++ == fail_at)
        return KERNEL_HEAP_STATUS_EMPTY;
    *p = calloc(n, z);
    assert(*p);
    __atomic_fetch_add(&allocations, 1, __ATOMIC_RELAXED);
    return 0;
}
void kernel_heap_release(struct kernel_heap *h, void *p)
{
    (void)h;
    assert(!cpu.raw_locks && p && allocations);
    __atomic_fetch_sub(&allocations, 1, __ATOMIC_RELAXED);
    free(p);
}
enum kernel_uaccess_status kernel_copy_from_user(struct kernel_mm *m, void *d, uint64_t s, size_t n,
                                                 size_t *c)
{
    (void)m;
    assert(!cpu.raw_locks && c);
    if (s < 4096)
        return KERNEL_UACCESS_STATUS_FAULT;
    if (abandon_import && !--abandon_import)
        stop_syscall();
    memcpy(d, (void *)(uintptr_t)s, n);
    *c = n;
    return 0;
}
enum kernel_uaccess_status kernel_copy_to_user(struct kernel_mm *m, uint64_t d, const void *s,
                                               size_t n, size_t *c)
{
    if (pause_export) {
        pause_export = 0;
        unsigned bit = 1U << (unsigned)(cpu.current - task);
        assert(!pthread_mutex_lock(&handshake_lock));
        entered |= bit;
        assert(!pthread_cond_broadcast(&handshake_cond));
        while (!(released & bit))
            assert(!pthread_cond_wait(&handshake_cond, &handshake_lock));
        assert(!pthread_mutex_unlock(&handshake_lock));
    }
    if (abandon_export)
        stop_syscall();
    if (d < 4096 || d == output_fault_at)
        return KERNEL_UACCESS_STATUS_FAULT;
    return kernel_copy_from_user(m, (void *)(uintptr_t)d, (uintptr_t)s, n, c);
}
/* This seam checks cursor completion and shares the existing usercopy fault
 * boundary. It does not model physical page pinning or its performance. */
enum kernel_uaccess_status kernel_uaccess_write_cursor_copy(
    struct kernel_mm *m, struct kernel_uaccess_write_cursor *cursor,
    uint64_t destination, const void *source, size_t size, size_t *copied)
{
    assert(!active_output || active_output == cursor);
    active_output = cursor;
    return kernel_copy_to_user(m, destination, source, size, copied);
}
void kernel_uaccess_write_cursor_finish(struct kernel_uaccess_write_cursor *cursor)
{
    assert(active_output == cursor);
    active_output = 0;
}
void __wrap_kernel_pid_get(struct kernel_pid *p)
{
    assert(cpu.raw_locks && cpu.raw_locks->lock == &kernel_wait_domain && p && p->references);
    p->references++;
}
void __wrap_kernel_pid_put(struct kernel_pid *p)
{
    assert(cpu.raw_locks && cpu.raw_locks->lock == &kernel_wait_domain && p && p->references > 1);
    p->references--;
}
void kernel_task_identity_put(struct kernel_pid *p)
{
    KERNEL_RAW_SCOPE(g, &kernel_wait_domain);
    kernel_pid_put(p);
}
struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *t)
{
    return &t->wait;
}
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *t)
{
    return &t->default_wait_node;
}
struct kernel_task *kernel_wait_current_task(void)
{
    return cpu.current;
}
int kernel_wait_backend_initialized(void)
{
    return 1;
}
int kernel_signal_has_pending(const struct kernel_task *t)
{
    return __atomic_load_n(&t->signal_pending, __ATOMIC_RELAXED) != 0;
}
int kernel_signal_termination_requested(const struct kernel_task *t)
{
    return __atomic_load_n(&t->terminate_requested, __ATOMIC_RELAXED) != 0;
}
int kernel_wait_backend_signal(struct kernel_task *t)
{
    (void)t;
    return 0;
}
uint64_t kernel_wait_backend_time(void)
{
    return time_ns;
}
void kernel_wait_backend_commit(struct kernel_task *t, uint64_t d, int i)
{
    (void)d;
    (void)i;
    t->wait.on_cpu = 0;
}
void kernel_wait_backend_notify(struct kernel_task *t, uint32_t r)
{
    (void)t;
    (void)r;
}
void kernel_wait_backend_ready(struct kernel_task *t)
{
    (void)t;
}
void kernel_wait_backend_quiesce(void)
{
    sched_yield();
}
enum kernel_scheduler_status kernel_wait_backend_switch(struct kernel_task *t)
{

    if (block_handshake) {
        unsigned bit = 1U << (unsigned)(t - task);
        assert(!pthread_mutex_lock(&handshake_lock));
        entered |= bit;
        assert(!pthread_cond_broadcast(&handshake_cond));
        while (!(released & bit))
            assert(!pthread_cond_wait(&handshake_cond, &handshake_lock));
        assert(!pthread_mutex_unlock(&handshake_lock));
        if (abandon_park) {
            /* Model forced scheduler teardown: finish the stopped wait on its
             * executing CPU, then abandon the syscall stack without unwinding. */
            struct kernel_wait_token token = {t, kernel_wait_record_generation(&t->wait)};
            kernel_wait_notify(&token, KERNEL_WAIT_SIGNALLED);
            assert(!kernel_wait_finish(&token));
            stop_syscall();
        }
    }
    if (wake_on_park >= 0) {
        struct kernel_wait_token token = {t, kernel_wait_record_generation(&t->wait)};
        kernel_wait_notify(&token, wake_on_park);
    }
    {
        KERNEL_RAW_SCOPE(g, &kernel_wait_domain);
        assert(kernel_wait_record_phase(&t->wait) == KERNEL_WAIT_NOTIFIED);
        t->wait.on_cpu = 1;
    }
    return 0;
}
static void current(unsigned n)
{
    cpu.current = &task[n];
}
static int make(void)
{
    int q = (int)kernel_msg_get(cpu.current, 0, 0600);
    assert(q >= 0);
    return q;
}
static int64_t ctl(int q, int cmd, void *p)
{
    return kernel_msg_ctl(cpu.current, &cpu.current->mm, q, cmd, (uintptr_t)p);
}
static void rm(int q)
{
    assert(!ctl(q, KERNEL_IPC_RMID, 0));
}
struct packet {
    int64_t type;
    char data[8192];
};
static int64_t send(int q, struct packet *p, uint64_t n, int flags)
{
    return kernel_msg_send(cpu.current, &cpu.current->mm, q, (uintptr_t)p, n, flags);
}
static int64_t recv(int q, void *p, uint64_t n, int64_t type, int flags)
{
    int64_t result = kernel_msg_receive(cpu.current, &cpu.current->mm, q, (uintptr_t)p, n, type,
                                       flags);
    assert(!active_output);
    return result;
}
static struct kernel_msqid64_ds statq(int q)
{
    struct kernel_msqid64_ds d;
    assert(!ctl(q, KERNEL_IPC_STAT, &d));
    return d;
}
static void limit(int q, uint64_t n)
{
    struct kernel_msqid64_ds d = statq(q);
    d.msg_qbytes = n;
    assert(!ctl(q, KERNEL_IPC_SET, &d));
}
static void clean(void)
{
    assert(!msg_namespace_table(kernel_ipc_initial(),0)->queues && !msg_namespace_table(kernel_ipc_initial(),0)->messages &&
        !msg_namespace_table(kernel_ipc_initial(),0)->bytes && allocations == empty_namespace_allocations);
    for (unsigned i = 0; i < 4; i++)
        assert(!task[i].msg_request && !task[i].wait.borrows && pid[i].references == 1);
}
static void basic(void)
{
    struct packet p = {.type = 5, .data = "five"}, o;
    int q = make();
    assert(q == 0);
    assert(!send(q, &p, 4, KERNEL_IPC_NOWAIT));
    p.type = 2;
    memcpy(p.data, "two1", 4);
    assert(!send(q, &p, 4, 0));
    memcpy(p.data, "two2", 4);
    assert(!send(q, &p, 4, 0));
    p.type = 7;
    assert(!send(q, &p, 0, 0));
    assert(recv(q, &o, 4, -6, 0) == 4 && o.type == 2 && !memcmp(o.data, "two1", 4));
    assert(recv(q, &o, 4, 2, 0) == 4 && !memcmp(o.data, "two2", 4));
    assert(recv(q, &o, 0, 5, KERNEL_MSG_EXCEPT) == 0 && o.type == 7);
    assert(recv(q, &o, 4, INT64_MIN, 0) == 4 && o.type == 5);
    assert(recv(q, &o, 4, 0, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    p.type = 1;
    assert(!send(q, &p, 6, 0));
    assert(recv(q, &o, 1, 0, KERNEL_IPC_NOWAIT) == -KERNEL_E2BIG && statq(q).msg_qnum == 1);
    assert(recv(q, &o, 1, 0, KERNEL_MSG_NOERROR) == 1 && !statq(q).msg_qnum);
    limit(q, 2);
    assert(!send(q, &p, 0, 0) && !send(q, &p, 0, 0));
    assert(send(q, &p, 0, KERNEL_IPC_NOWAIT) == -KERNEL_EAGAIN);
    assert(!recv(q, &o, 0, 0, 0));
    assert(!send(q, &p, 2, 0));
    assert(send(q, &p, 1, KERNEL_IPC_NOWAIT) == -KERNEL_EAGAIN);
    rm(q);
    clean();
    puts("PASS selection FIFO negative LONG_MIN E2BIG truncation zero-length capacity");
}
static void copy_and_faults(void)
{
    int q = make();
    struct packet p = {.type = 8, .data = "payload"}, o = {0};
    assert(!send(q, &p, 7, 0));
    assert(recv(q, &o, 8192, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == 7 && o.type == 8 &&
           !memcmp(o.data, "payload", 7));
    assert(statq(q).msg_qnum == 1 && !statq(q).msg_rtime);
    assert(recv(q, &o, 1, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == -KERNEL_E2BIG);
    assert(recv(q, &o, 1, 0, KERNEL_MSG_COPY | KERNEL_MSG_NOERROR | KERNEL_IPC_NOWAIT) ==
           -KERNEL_EINVAL);
    assert(recv(q, (void *)1, 8192, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == -KERNEL_EFAULT);
    assert(recv(INT32_MAX, (void *)1, 8192, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) ==
           -KERNEL_EFAULT);
    assert(recv(q, &o, 0, 1, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 0, -1, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, 0, KERNEL_MSG_COPY) == -KERNEL_EINVAL);
    assert(kernel_msg_send(cpu.current, &cpu.current->mm, -1, 1, 8193, 0) == -KERNEL_EFAULT);
    assert(send(-1, &p, 1, 0) == -KERNEL_EINVAL);
    assert(recv(q, (void *)1, 8192, 0, 0) == -KERNEL_EFAULT && !statq(q).msg_qnum);
    for (unsigned copy = 0; copy < 2; copy++) {
        assert(!send(q, &p, 7, 0));
        o.type = -1;
        o.data[0] = 99;
        output_fault_at = (uintptr_t)o.data;
        assert(recv(q, &o, 7, 0, copy ? KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT : 0) ==
               -KERNEL_EFAULT);
        output_fault_at = 0;
        assert(o.type == 8 && o.data[0] == 99 && statq(q).msg_qnum == copy);
        if (copy)
            assert(!recv(q, &o, 0, 0, KERNEL_MSG_NOERROR));
    }
    struct kernel_msginfo i;
    assert(ctl(0, KERNEL_MSG_INFO, &i) >= 0 && i.msgpool == 1 && !i.msgmap && !i.msgtql);
    assert(ctl(q, KERNEL_IPC_STAT | KERNEL_IPC_64, &o) == -KERNEL_EINVAL);
    rm(q);
    clean();
    puts("PASS MSG_COPY prepare input faults ordinal EINVAL E2BIG no mutation and consumed EFAULT");
}
static void deep_selection(void)
{
    int q = make();
    struct packet p, o;
    unsigned char consumed[96] = {0};
    for (unsigned i = 0; i < sizeof(consumed); i++) {
        p.type = 40 - i % 40;
        p.data[0] = (char)i;
        assert(!send(q, &p, 1, 0));
    }
    assert(recv(q, &o, 0, 7, KERNEL_IPC_NOWAIT) == -KERNEL_E2BIG);
    assert(recv(q, &o, 1, 7, 0) == 1 && o.type == 7 && o.data[0] == 33);
    assert(recv(q, &o, 1, 7, 0) == 1 && o.type == 7 && o.data[0] == 73);
    consumed[33] = consumed[73] = 1;
    assert(recv(q, &o, 1, 0, 0) == 1 && o.type == 40 && o.data[0] == 0);
    consumed[0] = 1;
    assert(recv(q, &o, 1, 39, KERNEL_MSG_EXCEPT) == 1 && o.type == 38 && o.data[0] == 2);
    consumed[2] = 1;
    assert(recv(q, &o, 1, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == 1 &&
           o.type == 39 && o.data[0] == 1);
    assert(recv(q, &o, 1, 2, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == 1 &&
           o.type == 36 && o.data[0] == 4);
    assert(recv(q, &o, 1, -1, KERNEL_MSG_EXCEPT) == 1 && o.type == 1 && o.data[0] == 39);
    assert(recv(q, &o, 1, -1, 0) == 1 && o.type == 1 && o.data[0] == 79);
    consumed[39] = consumed[79] = 1;
    assert(recv(q, &o, 1, -1, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, INT64_MIN, 0) == 1 && o.type == 2 && o.data[0] == 38);
    consumed[38] = 1;
    assert(recv(q, (void *)1, 1, 39, 0) == -KERNEL_EFAULT);
    assert(recv(q, &o, 1, 39, 0) == 1 && o.type == 39 && o.data[0] == 41);
    consumed[1] = consumed[41] = 1;
    for (unsigned i = 0; i < sizeof(consumed); i++) {
        if (!consumed[i])
            assert(recv(q, &o, 1, 0, 0) == 1 && o.type == 40 - i % 40 && o.data[0] == (char)i);
    }
    assert(!statq(q).msg_qnum);

    p.type = INT64_MAX;
    for (unsigned i = 0; i < sizeof(consumed); i++) {
        p.data[0] = (char)i;
        assert(!send(q, &p, 1, 0));
    }
    assert(recv(q, &o, 1, INT64_MAX - 1, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, -INT64_MAX + 1, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, INT64_MIN, 0) == 1 && o.type == INT64_MAX && o.data[0] == 0);
    assert(recv(q, &o, 1, INT64_MAX, 0) == 1 && o.type == INT64_MAX && o.data[0] == 1);
    rm(q);
    clean();
    puts("PASS deep queue exact and minimum selection, ordinal, FIFO, and indexed removal");
}
static void type_index_growth(void)
{
    int q = make();
    struct packet p = {.data = "x"}, o;
    for (unsigned i = 1; i <= 205; i++) {
        p.type = i;
        assert(!send(q, &p, 1, 0));
    }
    allocation_calls = 0;
    fail_at = 0;
    assert(recv(q, &o, 0, 205, KERNEL_IPC_NOWAIT) == -KERNEL_E2BIG);
    assert(allocation_calls == 1);
    fail_at = -1;

    /* Build the initial block over two lookups. A failed growth allocation
     * still permits a receive from the suffix at the build cursor. */
    assert(recv(q, &o, 1, 500, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, 500, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    allocation_calls = 0;
    fail_at = 0;
    assert(recv(q, &o, 1, 97, KERNEL_IPC_NOWAIT) == 1 && o.type == 97);
    assert(allocation_calls == 1);
    fail_at = -1;

    for (unsigned i = 0; i < 4; i++)
        assert(recv(q, &o, 1, 500, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    assert(recv(q, &o, 1, 205, KERNEL_IPC_NOWAIT) == 1 && o.type == 205);
    p.type = 500;
    assert(!send(q, &p, 1, 0));
    assert(recv(q, &o, 1, 500, KERNEL_IPC_NOWAIT) == 1 && o.type == 500);
    assert(recv(q, &o, 1, -2, KERNEL_IPC_NOWAIT) == 1 && o.type == 1);
    assert(statq(q).msg_qnum == 202);

    struct msg_queue *held = queue_lookup(q, 0);
    assert(held && held->types);
    for (unsigned batch = 0; batch < 2; batch++) {
        for (unsigned i = 0; i < 63; i++)
            assert(recv(q, &o, 1, 0, KERNEL_IPC_NOWAIT) == 1);
        assert(held->types);
        if (batch == 0)
            assert(recv(q, &o, 1, 500, KERNEL_IPC_NOWAIT) == -KERNEL_ENOMSG);
    }
    assert(recv(q, &o, 1, 0, KERNEL_IPC_NOWAIT) == 1);
    assert(!held->types && statq(q).msg_qnum == 75);
    assert(recv(q, &o, 1, 200, KERNEL_IPC_NOWAIT) == 1 && o.type == 200 && held->types);
    queue_put(held);
    rm(q);
    clean();
    puts("PASS index growth, allocation fallback, cursor removal, FIFO retirement and reactivation");
}
struct wait_case {
    unsigned task;
    int id, sending, flags, permission, export_pause, before_park, notify_pause;
    uint64_t size;
    int64_t type, result;
    struct packet packet;
};
static void *waiter(void *ptr)
{
    struct wait_case *w = ptr;
    current(w->task);
    block_handshake = 1;
    use_permission = w->permission;
    pause_export = w->export_pause;
    pause_before_park = w->before_park;
    pause_notify = w->notify_pause;
    w->result = w->sending ? send(w->id, &w->packet, w->size, w->flags)
                           : recv(w->id, &w->packet, w->size, w->type, w->flags);
    return 0;
}
static pthread_t start(struct wait_case *w)
{
    pthread_t t;
    unsigned bit = 1U << w->task;
    assert(!pthread_mutex_lock(&handshake_lock));
    entered &= ~bit;
    released &= ~bit;
    assert(!pthread_mutex_unlock(&handshake_lock));
    assert(!pthread_create(&t, 0, waiter, w));
    assert(!pthread_mutex_lock(&handshake_lock));
    while (!(entered & bit))
        assert(!pthread_cond_wait(&handshake_cond, &handshake_lock));
    assert(!pthread_mutex_unlock(&handshake_lock));
    return t;
}
static void end(pthread_t t, struct wait_case *w, int64_t result)
{
    assert(!pthread_mutex_lock(&handshake_lock));
    released |= 1U << w->task;
    assert(!pthread_cond_broadcast(&handshake_cond));
    assert(!pthread_mutex_unlock(&handshake_lock));
    assert(!pthread_join(t, 0));
    if (w->result != result)
        fprintf(stderr, "wait result actual=%lld expected=%lld\n", (long long)w->result,
                (long long)result);
    assert(w->result == result && !task[w->task].msg_request && !task[w->task].wait.borrows);
}
static void waits(void)
{
    int q = make();
    struct wait_case small = {.task = 1, .id = q, .size = 1, .type = 3},
                     large = {.task = 2, .id = q, .size = 20, .type = 3};
    pthread_t a = start(&small), b = start(&large);
    struct packet p = {.type = 3, .data = "delivery"};
    assert(!send(q, &p, 8, 0));
    end(a, &small, -KERNEL_E2BIG);
    end(b, &large, 8);
    assert(!memcmp(large.packet.data, "delivery", 8));
    assert(!statq(q).msg_qnum && statq(q).msg_lrpid == pid[2].number);
    limit(q, 0);
    struct wait_case capacity = {
        .task = 1, .id = q, .size = 0, .sending = 1, .packet = {.type = 3}};
    a = start(&capacity);
    /* Capacity is checked before direct delivery, even with a matching receiver. */
    large = (struct wait_case){.task = 2, .id = q, .size = 20, .type = 3};
    b = start(&large);
    assert(send(q, &p, 0, KERNEL_IPC_NOWAIT) == -KERNEL_EAGAIN);
    limit(q, 1);
    /* IPC_SET removes receivers for permission recheck. The sender commits only
     * after its own caller resumes; release receiver after sender publication. */
    end(a, &capacity, 0);
    end(b, &large, 0);
    assert(!statq(q).msg_qnum);
    rm(q);
    clean();
    puts("PASS explicit parked handshake direct E2BIG then delivery and capacity before handoff");
}
static void removal_and_permissions(void)
{
    int q = make();
    struct wait_case w = {.task = 1, .id = q, .size = 8};
    pthread_t t = start(&w);
    rm(q);
    end(t, &w, -KERNEL_EIDRM);
    clean();
    q = make();
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 0, .packet = {.type = 1}};
    t = start(&w);
    rm(q);
    end(t, &w, -KERNEL_EIDRM);
    clean();
    q = make();
    struct kernel_msqid64_ds d = statq(q);
    d.msg_perm.mode = 0666;
    assert(!ctl(q, KERNEL_IPC_SET, &d));
    w = (struct wait_case){.task = 1, .id = q, .size = 8, .permission = 1};
    t = start(&w);
    d.msg_perm.mode = 0600;
    assert(!ctl(q, KERNEL_IPC_SET, &d));
    end(t, &w, -KERNEL_EACCES);
    rm(q);
    clean();
    q = make();
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 0, .packet = {.type = 1}};
    t = start(&w);
    limit(q, 1);
    task[1].signal_pending = 1;
    end(t, &w, -KERNEL_EINTR);
    task[1].signal_pending = 0;
    assert(!statq(q).msg_qnum);
    rm(q);
    clean();
    /* The sender has already left the wait list after a capacity wake.
     * RMID must still win over a later signal before the sender resumes. */
    q = make();
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 0, .packet = {.type = 1}};
    t = start(&w);
    limit(q, 1);
    assert(!task[1].msg_request->queued && task[1].msg_request->result == 1);
    rm(q);
    task[1].signal_pending = 1;
    end(t, &w, -KERNEL_EIDRM);
    task[1].signal_pending = 0;
    clean();
    /* A termination request without a pending signal also cancels retry;
     * the imported message must never be published on this recovery path. */
    q = make();
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 0, .packet = {.type = 1}};
    t = start(&w);
    limit(q, 1);
    task[1].terminate_requested = 1;
    end(t, &w, -KERNEL_EINTR);
    task[1].terminate_requested = 0;
    assert(!statq(q).msg_qnum);
    rm(q);
    clean();
    q = make();
    wake_on_park = KERNEL_WAIT_SIGNALLED;
    struct packet p;
    assert(recv(q, &p, 8, 0, 0) == -KERNEL_EINTR);
    limit(q, 0);
    p.type = 1;
    assert(send(q, &p, 0, 0) == -KERNEL_EINTR);
    wake_on_park = -1;
    rm(q);
    clean();
    puts("PASS RMID terminal receiver sender IPC_SET permission reevaluation EINTR and pending "
         "signal after capacity wake");
}
static void oom(void)
{
    for (int n = 0; n < 1; n++) {
        fail_at = n;
        allocation_calls = 0;
        assert(kernel_msg_get(cpu.current, 0, 0600) == -KERNEL_ENOMEM);
        fail_at = -1;
        clean();
    }
    int q = make();
    _Alignas(128) struct packet p = {.type = 1};
    unsigned before = allocations;
    fail_at = 0;
    allocation_calls = 0;
    assert(send(q, &p, 8, 0) == -KERNEL_ENOMEM);
    assert(allocations == before && !task[0].msg_request);
    allocation_calls = 0;
    assert(recv(q, &p, 8, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) == -KERNEL_ENOMEM);
    assert(allocations == before && !task[0].msg_request);
    fail_at = -1;
    allocation_calls = 0;
    assert(!send(q, &p, 8, 0) && allocation_calls == 1);
    allocation_calls = 0;
    fail_at = 0;
    assert(recv(q, &p, 8, 0, KERNEL_IPC_NOWAIT) == 8 && !allocation_calls);
    /* A completed receive leaves a bounded spare in its namespace. A larger
     * payload in the same class must replace, not append to, the old body. */
    assert(allocations == before + 1 && !task[0].msg_request);
    p.type = 7;
    memset(p.data, 42, 24);
    assert(!send(q, &p, 24, 0) && !allocation_calls);
    memset(&p, 0, sizeof(p));
    assert(recv(q, &p, 24, 7, KERNEL_IPC_NOWAIT) == 24 && !allocation_calls);
    assert(p.type == 7 && p.data[0] == 42 && p.data[23] == 42);
    assert(send(q, &p, 25, 0) == -KERNEL_ENOMEM && allocation_calls == 1);
    fail_at = -1;
    assert(allocations == before + 1 && !task[0].msg_request);
    rm(q);
    clean();
    puts("PASS queue body and MSG_COPY rollback, allocation-free receive");
}
static int abandoned_id;
static unsigned abandon_mode;
static void *abandoner(void *unused)
{
    (void)unused;
    current(1);
    struct packet p = {.type = 1};
    if (abandon_mode == 0) {
        abandon_import = 2;
        send(abandoned_id, &p, 8, 0);
    } else if (abandon_mode == 1) {
        abandon_export = 1;
        recv(abandoned_id, &p, 8, 0, 0);
    } else if (abandon_mode == 2) {
        abandon_import = 1;
        recv(abandoned_id, &p, 8, 0, KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT);
    } else {
        block_handshake = 1;
        recv(abandoned_id, &p, 8, 0, 0);
    }
    assert(!"must abandon syscall stack");
    return 0;
}
static void forced_exit(void)
{
    struct packet p = {.type = 1};
    for (abandon_mode = 0; abandon_mode < 3; abandon_mode++) {
        int q = make();
        abandoned_id = q;
        if (abandon_mode == 1)
            assert(!send(q, &p, 8, 0));
        unsigned before = allocations;
        pthread_t t;
        assert(!pthread_create(&t, 0, abandoner, 0));
        teardown_step();
        assert(task[1].msg_request);
        kernel_msg_abort(&task[1]);
        release_stack(t);
        assert(!task[1].msg_request);
        if (abandon_mode == 1)
            assert(allocations == before - 1);
        else
            assert(allocations == before);
        rm(q);
        clean();
    }
    int q = make();
    struct wait_case w = {.task = 1, .id = q, .size = 8};
    abandon_park = 1;
    pthread_t t = start(&w);
    assert(!pthread_mutex_lock(&handshake_lock));
    released |= 2;
    assert(!pthread_cond_broadcast(&handshake_cond));
    assert(!pthread_mutex_unlock(&handshake_lock));
    teardown_step();
    abandon_park = 0;
    assert(task[1].msg_request);
    kernel_msg_abort(&task[1]);
    release_stack(t);
    rm(q);
    clean();
    puts("PASS forced exit import COPY preparation detached export and queued wait release "
         "ownership");
}
static void copy_remove_race(void)
{
    for (unsigned copy = 0; copy < 2; copy++) {
        int q = make();
        struct packet p = {.type = 6, .data = "still-owned"};
        assert(!send(q, &p, 11, 0));
        struct wait_case w = {.task = 1,
                              .id = q,
                              .size = 8192,
                              .flags = copy ? (KERNEL_MSG_COPY | KERNEL_IPC_NOWAIT) : 0,
                              .export_pause = 1};
        pthread_t t = start(&w);
        assert(statq(q).msg_qnum == copy);
        rm(q);
        assert(!msg_namespace_table(kernel_ipc_initial(),0)->queues && allocations);
        end(t, &w, 11);
        assert(w.packet.type == 6 && !memcmp(w.packet.data, "still-owned", 11));
        clean();
    }
    int q = make();
    struct wait_case w = {.task = 1, .id = q, .size = 8};
    pthread_t t = start(&w);
    struct packet p = {.type = 1};
    assert(!send(q, &p, 8, 0));
    assert(task[1].msg_request->message && !statq(q).msg_qnum);
    rm(q);
    abandon_park = 1;
    assert(!pthread_mutex_lock(&handshake_lock));
    released |= 2;
    assert(!pthread_cond_broadcast(&handshake_cond));
    assert(!pthread_mutex_unlock(&handshake_lock));
    teardown_step();
    abandon_park = 0;
    kernel_msg_abort(&task[1]);
    release_stack(t);
    clean();
    q = make();
    limit(q, 0);
    w = (struct wait_case){
        .task = 1, .id = q, .sending = 1, .size = 8, .packet = {.type = 1, .data = "snapshot"}};
    t = start(&w);
    memcpy(w.packet.data, "changed!", 8);
    limit(q, 8);
    end(t, &w, 0);
    struct packet out;
    assert(recv(q, &out, 8, 0, 0) == 8 && !memcmp(out.data, "snapshot", 8));
    rm(q);
    clean();
    q = make();
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 8, .packet = {.type = 1}};
    t = start(&w);
    abandon_park = 1;
    assert(!pthread_mutex_lock(&handshake_lock));
    released |= 2;
    assert(!pthread_cond_broadcast(&handshake_cond));
    assert(!pthread_mutex_unlock(&handshake_lock));
    teardown_step();
    abandon_park = 0;
    kernel_msg_abort(&task[1]);
    release_stack(t);
    rm(q);
    clean();
    puts("PASS immutable COPY and detached receive survive RMID during output; delivered owner "
         "forced exit");
}
static void namespace_and_pid(void)
{
    int q = (int)kernel_msg_get(cpu.current, 123456, KERNEL_IPC_CREAT | KERNEL_IPC_EXCL | 0600);
    assert(q >= 0);
    assert(kernel_msg_get(cpu.current, 123456, 0) == q);
    assert(kernel_msg_get(cpu.current, 123456, KERNEL_IPC_CREAT | KERNEL_IPC_EXCL) ==
           -KERNEL_EEXIST);
    struct kernel_msqid64_ds d = statq(q);
    d.msg_qbytes = UINT64_C(0x100000001);
    assert(!ctl(q, KERNEL_IPC_SET, &d) && statq(q).msg_qbytes == 1);
    d.msg_qbytes = UINT64_C(0xffffffff);
    assert(ctl(q, KERNEL_IPC_SET, &d) == -KERNEL_EPERM);
    task[1].group_leader = &task[0];
    current(1);
    struct packet p = {.type = 1};
    assert(!send(q, &p, 1, 0));
    assert(recv(q, &p, 1, 0, 0) == 1);
    assert(statq(q).msg_lspid == pid[0].number && statq(q).msg_lrpid == pid[0].number);
    current(0);
    task[1].group_leader = &task[1];
    use_permission = 1;
    assert(ctl(q, KERNEL_IPC_STAT, &d) == -KERNEL_EACCES);
    assert(ctl((int)(q & 32767), KERNEL_MSG_STAT_ANY, &d) == q && d.msg_perm.key == 123456);
    assert(send(q, &p, 0, KERNEL_IPC_NOWAIT) == -KERNEL_EACCES &&
           ctl(q, KERNEL_IPC_RMID, 0) == -KERNEL_EPERM);
    use_permission = 0;
    rm(q);
    assert(kernel_msg_get(cpu.current, 123456, 0) == -KERNEL_ENOENT);
    msg_namespace_table(kernel_ipc_initial(),0)->next_slot = (uint32_t)q & 32767U;
    int next = make();
    assert(next != q && ((uint32_t)next & 32767U) == ((uint32_t)q & 32767U));
    assert(ctl(q, KERNEL_IPC_STAT, &d) == -KERNEL_EINVAL);
    rm(next);
    clean();
    puts("PASS indexed key generation stale IDs STAT_ANY permissions native qbytes truncation and "
         "thread TGID");
}
static void nonleader_receive_pid(void)
{
    int q = make();
    task[1].group_leader = &task[0];
    struct wait_case w = {.task = 1, .id = q, .size = 8};
    pthread_t t = start(&w);
    struct packet p = {.type = 1};
    assert(!send(q, &p, 8, 0));
    /* Linux direct handoff records the receiver TID, queued receive its TGID. */
    assert(statq(q).msg_lrpid == pid[1].number);
    end(t, &w, 8);
    assert(!send(q, &p, 8, 0));
    current(1);
    assert(recv(q, &p, 8, 0, 0) == 8);
    assert(statq(q).msg_lrpid == pid[0].number);
    current(0);
    task[1].group_leader = &task[1];
    rm(q);
    clean();
    puts("PASS nonleader blocked direct receive records TID while queued receive records TGID");
}
static void *remote_abort(void *target)
{
    current(3);
    aborting = target;
    kernel_msg_abort(aborting);
    return 0;
}
static void completion_ownership(void)
{
    int q = make();
    struct packet p = {.type = 1, .data = "before-park"};
    struct wait_case w = {.task = 1, .id = q, .size = 11, .before_park = 1};
    pthread_t t = start(&w);
    assert(!send(q, &p, 11, 0));
    end(t, &w, 11);
    assert(!memcmp(w.packet.data, "before-park", 11));
    limit(q, 0);
    w = (struct wait_case){.task = 1, .id = q, .sending = 1, .size = 0,
                           .before_park = 1, .packet = {.type = 1}};
    t = start(&w);
    limit(q, 1);
    rm(q);
    end(t, &w, -KERNEL_EIDRM);
    clean();

    q = make();
    /* Stop the receiver's syscall stack before abort. Its request stays on the
     * queue, as it does between scheduler teardown and resource cleanup. */
    abandon_park = 1;
    w = (struct wait_case){.task = 1, .id = q, .size = 8};
    t = start(&w);
    assert(!pthread_mutex_lock(&handshake_lock));
    released |= 2;
    assert(!pthread_cond_broadcast(&handshake_cond));
    assert(!pthread_mutex_unlock(&handshake_lock));
    teardown_step();
    abandon_park = 0;
    assert(task[1].msg_request && task[1].msg_request->queued);
    struct wait_case sender = {.task = 2, .id = q, .sending = 1, .size = 8,
                               .notify_pause = 1, .packet = {.type = 1}};
    pthread_t sending = start(&sender);
    assert(!pthread_mutex_lock(&handshake_lock));
    entered &= ~8U;
    assert(!pthread_mutex_unlock(&handshake_lock));
    pthread_t aborter;
    assert(!pthread_create(&aborter, 0, remote_abort, &task[1]));
    assert(!pthread_mutex_lock(&handshake_lock));
    while (!(entered & 8))
        assert(!pthread_cond_wait(&handshake_cond, &handshake_lock));
    assert(!pthread_mutex_unlock(&handshake_lock));
    end(sending, &sender, 0);
    assert(!pthread_join(aborter, 0));
    release_stack(t);
    assert(!task[1].msg_request && !statq(q).msg_qnum);
    rm(q);
    clean();
    puts("PASS completion before park and remote abort during completed-request notification");
}
static void quota(void)
{
    int *ids = calloc(KERNEL_MSGMNI, sizeof(*ids));
    assert(ids);
    for (unsigned i = 0; i < KERNEL_MSGMNI; i++)
        ids[i] = make();
    assert(kernel_msg_get(cpu.current, 0, 0600) == -KERNEL_ENOSPC);
    struct kernel_msginfo i;
    assert(ctl(0, KERNEL_MSG_INFO, &i) == KERNEL_MSGMNI - 1 && i.msgpool == KERNEL_MSGMNI &&
           !i.msgmap && !i.msgtql);
    unsigned start = (uint32_t)ids[0] & 32767U;
    unsigned first = (KERNEL_MSGMNI - start) % KERNEL_MSGMNI;
    unsigned second = (KERNEL_MSGMNI / 2U + KERNEL_MSGMNI - start) % KERNEL_MSGMNI;
    int old_first = ids[first], old_second = ids[second];
    rm(old_first);
    rm(old_second);
    msg_namespace_table(kernel_ipc_initial(), 0)->next_slot = 1;
    ids[second] = make();
    ids[first] = make();
    assert(ids[second] != old_second && ((uint32_t)ids[second] & 32767U) == KERNEL_MSGMNI / 2U);
    assert(ids[first] != old_first && ((uint32_t)ids[first] & 32767U) == 0);
    for (unsigned n = 0; n < KERNEL_MSGMNI; n++)
        rm(ids[n]);
    free(ids);
    clean();
    puts("PASS published 32000 queue quota and INFO counters return to zero");
}
static void proc_rows(void)
{
    int first = make(), second = make();
    struct packet p = {.type = 9, .data = "proc"};
    assert(!send(first, &p, 4, KERNEL_IPC_NOWAIT));
    rm(second);
    unsigned before = allocations;
    uint32_t cursor = 0; int32_t id; struct kernel_msqid64_ds row;
    assert(kernel_msg_proc_next(kernel_ipc_initial(),NULL,&cursor, &id, &row) && id == first);
    assert(row.msg_perm.uid == cred.euid && row.msg_perm.gid == cred.egid &&
        row.msg_perm.mode == 0600 && row.msg_cbytes == 4 && row.msg_qnum == 1 &&
        row.msg_lspid == pid[0].number && row.msg_stime == 1);
    assert(before == allocations && !kernel_msg_proc_next(kernel_ipc_initial(),NULL,&cursor, &id, &row));
    rm(first);
    assert(row.msg_cbytes == 4 && row.msg_qnum == 1); /* A row owns no live queue data. */
    cursor = 0; assert(!kernel_msg_proc_next(kernel_ipc_initial(),NULL,&cursor, &id, &row));
    clean();
    puts("PASS proc queue rows use real metadata, skip removed slots and retain no owners");
}
static void namespace_isolation(void)
{
    unsigned before=allocations;
    struct kernel_namespace *left=0,*right=0;
    assert(!kernel_ipc_namespace_create(&heap,&left));
    assert(!kernel_ipc_namespace_create(&heap,&right));
    host_ipc_namespace=left;
    unsigned empty=allocations;uint32_t cursor=0;int32_t id;struct kernel_msqid64_ds row;
    assert(kernel_msg_get(cpu.current,123,0)==-KERNEL_ENOENT);
    assert(!kernel_msg_proc_next(left,NULL,&cursor,&id,&row)&&allocations==empty);
    struct kernel_msginfo info;assert(!ctl(0,KERNEL_MSG_INFO,&info));
    assert(!info.msgpool&&!info.msgmap&&!info.msgtql&&allocations==empty);
    for (int fail = 0; fail < 2; fail++) {
        allocation_calls = 0;
        fail_at = fail;
        assert(kernel_msg_get(cpu.current,123,KERNEL_IPC_CREAT|0600)==-KERNEL_ENOMEM);
        fail_at = -1;
        assert(!kernel_ipc_namespace_state(left)->msg && allocations == empty);
    }
    int first=(int)kernel_msg_get(cpu.current,123,KERNEL_IPC_CREAT|0600);
    struct packet packet={.type=1,.data="left"};assert(first>=0&&!send(first,&packet,5,0));
    struct msg_queue *held=queue_lookup(first,0);assert(held);
    host_ipc_namespace=right;
    assert(kernel_msg_get(cpu.current,123,0)==-KERNEL_ENOENT);
    assert(ctl(first,KERNEL_IPC_STAT,&row)==-KERNEL_EINVAL);
    int second=(int)kernel_msg_get(cpu.current,123,KERNEL_IPC_CREAT|0600);
    assert(second==first&&statq(second).msg_qnum==0);
    cursor=0;assert(kernel_msg_proc_next(left,NULL,&cursor,&id,&row)&&row.msg_qnum==1);
    kernel_namespace_put(left);
    assert(held->removed&&!held->table->queues&&!held->table->messages&&!held->table->bytes);
    queue_put(held);kernel_namespace_put(right);host_ipc_namespace=0;
    assert(allocations==before);
    puts("PASS namespace isolation, lazy empty lookup and old queue/table lifetime");
}
static void pid_views(void)
{
    struct kernel_pid_registry inner={.depth=1,.parent=&root_pid_view},sibling={.depth=1,.parent=&root_pid_view};
    struct {struct kernel_pid id;struct kernel_pid_binding ancestor;} owner={
        .id={.number=11,.references=1,.registry=&inner},.ancestor={.registry=&root_pid_view,.number=101}};
    struct kernel_pid observer={.number=11,.references=1,.registry=&sibling};
    task[0].identities[KERNEL_PID_TGID].identity=&owner.id;
    task[1].identities[KERNEL_PID_TGID].identity=&observer;
    current(0);int q=kernel_msg_get(cpu.current,0,0600);assert(q>=0);struct packet p={.type=1};
    assert(!send(q,&p,0,0));assert(statq(q).msg_lspid==11);
    current(1);assert(statq(q).msg_lspid==0);
    uint32_t cursor=0;int32_t row_id;struct kernel_msqid64_ds row;
    assert(kernel_msg_proc_next(kernel_ipc_initial(),&root_pid_view,&cursor,&row_id,&row)&&row_id==q&&row.msg_lspid==101);
    cursor=0;assert(kernel_msg_proc_next(kernel_ipc_initial(),&inner,&cursor,&row_id,&row)&&row.msg_lspid==11);

    current(2);assert(statq(q).msg_lspid==101);
    task[0].identities[KERNEL_PID_TGID].identity=&pid[0];
    assert(statq(q).msg_lspid==101 && owner.id.references==2);
    task[1].identities[KERNEL_PID_TGID].identity=&pid[1];current(1);
    /* New sender root TID11 equals old sender's leaf11, not its identity. */
    assert(!send(q,&p,0,0));assert(statq(q).msg_lspid==11 && owner.id.references==1);
    assert(!recv(q,&p,0,0,0));assert(statq(q).msg_lrpid==11);
    rm(q);current(0);
    puts("PASS msg PID views and canonical owner replacement despite equal leaf/root numbers");
}
int main(void)
{
    assert(!pthread_barrier_init(&teardown,NULL,2));
    kernel_wait_domain_init();
    assert(!kernel_msg_init(&heap));
    assert(msg_namespace_table(kernel_ipc_initial(),1));
    empty_namespace_allocations = allocations;
    for (unsigned i = 0; i < 4; i++) {
        pid[i].number = (int)i + 10;
        pid[i].references = 1;
        pid[i].registry = &root_pid_view;
        task[i].tid = pid[i].number;
        task[i].identities[KERNEL_PID_TGID].identity = &pid[i];
        task[i].identities[KERNEL_PID_TID].identity = &pid[i];
        task[i].group_leader = &task[i];
    }
    current(0);
    basic();
    copy_and_faults();
    deep_selection();
    type_index_growth();
    waits();
    removal_and_permissions();
    oom();
    forced_exit();
    copy_remove_race();
    namespace_and_pid();
    nonleader_receive_pid();
    completion_ownership();
    quota();
    proc_rows();
    namespace_isolation();
    pid_views();
    clean();
    assert(!kernel_ipc_initial_shutdown());
    assert(!allocations);
    puts("MSG CORE HOST PASS");
    assert(!pthread_barrier_destroy(&teardown));
    return 0;
}

#if BOAROS_MAX_CPUS > 1
enum kernel_scheduler_status kernel_wait_backend_switch_locked(struct kernel_task *task,
    struct kernel_raw_guard *handoff)
{
    assert(handoff && handoff->lock == &kernel_wait_domain);
    kernel_raw_lock_release(handoff);
    return kernel_wait_backend_switch(task);
}
#endif
