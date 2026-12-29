#define _POSIX_C_SOURCE 200809L
#include <kernel/time.h>
#include <kernel/wait_internal.h>
#include <kernel/sched_runqueue.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

/* Machine switching is the host seam; arbitration/cursors/runqueue are production. */
struct kernel_task {
    struct kernel_wait_record wait;
    struct kernel_wait_node node;
    struct kernel_sched_node ready_node;
    unsigned blocked, completions;
};
_Thread_local uintptr_t sync_test_irq;
static _Thread_local struct kernel_cpu cpu;
static _Thread_local struct kernel_task task;
static _Thread_local struct kernel_task *selected_task;
static struct kernel_sched_runqueue runnable;
static pthread_barrier_t committed, notified;
static struct kernel_wait_token shared_token;
static unsigned wake_after_switch;
static int switching;
static struct kernel_wait_queue closing;
static pthread_barrier_t close_entered, close_released;
static _Thread_local unsigned pause_close;
static _Thread_local struct kernel_wait_queue *finish_queues;
static _Thread_local unsigned finish_remaining;
static _Thread_local int segment_parking;
static pthread_barrier_t segment_committed, segment_woken;
static struct kernel_task *segment_tasks;
static struct kernel_wait_queue *segment_queue;
static unsigned segment_count, segment_notified;
static _Thread_local unsigned forbid_wait_lock;
static _Thread_local int observe_prepared_notify;
static unsigned prepared_notify_progress;
static pthread_barrier_t prepared_notify_start;
static struct kernel_wait_token prepared_notify_token;
static _Thread_local int prepared_during_signal_check;
static unsigned prepared_signal_progress;
static _Thread_local unsigned pause_retired;
static struct kernel_wait_queue *retired_queue;
static struct kernel_wait_node *retired_entries;
static unsigned retired_returned;
static pthread_barrier_t retired_paused, retired_resume;
static _Thread_local unsigned pause_finish_borrow;
static pthread_barrier_t finish_borrow_paused, finish_borrow_resume;
static struct kernel_wait_queue *measured_wake_queue;
static unsigned wake_queue_acquisitions;
static struct kernel_task *register_during_wake;
static struct kernel_wait_token late_wake_token;
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *,struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock,struct kernel_raw_guard *guard)
{
    if (measured_wake_queue && lock==&measured_wake_queue->lock) wake_queue_acquisitions++;
    assert(!(forbid_wait_lock && lock==&kernel_wait_domain));
    if (observe_prepared_notify && lock==&kernel_wait_domain)
        __atomic_store_n(&prepared_notify_progress,2,__ATOMIC_RELEASE);
    __real_kernel_raw_lock_acquire(lock,guard);
}
void __real_kernel_raw_lock_release(struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_release(struct kernel_raw_guard *guard)
{
    struct kernel_task *register_after_unlock=0;
    if (register_during_wake && guard->lock==&measured_wake_queue->lock) {
        register_after_unlock=register_during_wake;
        register_during_wake=0;
    }
    if (segment_tasks && guard->lock == &segment_queue->lock) {
        unsigned count = 0;
        for (unsigned i = 0; i < segment_count; i++) count += kernel_wait_record_phase(&segment_tasks[i].wait) == KERNEL_WAIT_NOTIFIED;
        assert(count >= segment_notified && count - segment_notified <= 16);
        segment_notified = count;
    }
    int pause = pause_close && guard->lock == &closing.lock && closing.closed;
    if (pause) pause_close = 0;
    int pause_batch = 0;
    if (retired_entries && guard->lock == &retired_queue->lock) {
        unsigned returned = 0;
        for (unsigned i = 0; i < 64; i++) returned += !kernel_wait_node_references(&retired_entries[i]);
        assert(returned >= retired_returned && returned - retired_returned <= 16);
        pause_batch = pause_retired && returned > retired_returned;
        retired_returned = returned;
    }
    if (pause_batch) pause_retired = 0;
    if (finish_queues && guard->lock->rank == KERNEL_RAW_RANK_WAIT_QUEUE) {
        unsigned remaining = 0;
        for (unsigned i = 0; i < 33; i++) remaining += finish_queues[i].registrations;
        assert(remaining <= finish_remaining && finish_remaining - remaining <= 1);
        finish_remaining = remaining;
    }
    __real_kernel_raw_lock_release(guard);
    if (register_after_unlock) {
        assert(!selected_task);
        selected_task=register_after_unlock;
        assert(!kernel_wait_prepare(measured_wake_queue,0,0,&late_wake_token));
        selected_task=0;
    }
    if (pause_batch) {
        int result = pthread_barrier_wait(&retired_paused);
        assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
        result = pthread_barrier_wait(&retired_resume);
        assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
    }
    if (pause) {
        int result = pthread_barrier_wait(&close_entered);
        assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
        result = pthread_barrier_wait(&close_released);
        assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD);
    }
}
void *sync_test_cpu(void) { return &cpu; }
static void initialize(unsigned id)
{
    kernel_cpu_initialize(&cpu, id, 0);
    sync_test_irq = 0;
    task = (struct kernel_task){0};
    kernel_wait_record_init(&task.wait);
    task.wait.on_cpu = 1;
    kernel_wait_node_init(&task.node, &task);
}
static void barrier(pthread_barrier_t *b)
{ int result = pthread_barrier_wait(b); assert(!result || result == PTHREAD_BARRIER_SERIAL_THREAD); }
struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *t) { return &t->wait; }
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *t) { return &t->node; }
struct kernel_task *kernel_wait_current_task(void) { return selected_task ? selected_task : &task; }
int kernel_wait_backend_initialized(void) { return 1; }
static _Thread_local uint64_t sleep_hard, sleep_soft;
static _Thread_local unsigned sleep_conversions;
static _Thread_local enum kernel_wait_wake_reason sleep_result;
static enum kernel_time_status sleep_convert(uint64_t ns, uint64_t *ticks)
{
    assert(ns == sleep_hard);
    sleep_conversions++;
    if (ns <= kernel_wait_backend_time()) return KERNEL_TIME_STATUS_DEADLINE_PASSED;
    *ticks = ns;
    return KERNEL_TIME_STATUS_OK;
}
int kernel_wait_backend_signal(struct kernel_task *t)
{
    (void)t;
    if (prepared_during_signal_check) {
        barrier(&prepared_notify_start);
        do { prepared_signal_progress=__atomic_load_n(&prepared_notify_progress,__ATOMIC_ACQUIRE); }
        while (prepared_signal_progress<2);
        /* Let the old implementation leave the domain rather than deadlock;
         * the test below still requires the actual wake to win. */
        return prepared_signal_progress==2;
    }
    return 0;
}
uint64_t kernel_wait_backend_time(void) { return 1; }
void kernel_wait_backend_commit(struct kernel_task *t, uint64_t deadline, int interruptible)
{ (void)deadline; (void)interruptible; assert(!t->blocked); t->blocked = 1; }
void kernel_wait_backend_notify(struct kernel_task *t, uint32_t reason)
{
    (void)reason;
    assert(t->blocked == 1);
    t->blocked = 0;
    t->completions++;
    /* COMMITTED通知与生产backend一样摘除默认登记，next也随之清空。 */
    kernel_wait_queue_remove(&t->node);
}
void kernel_wait_backend_ready(struct kernel_task *t)
{ assert(!t->ready_node.queued && !t->wait.on_cpu); kernel_sched_enqueue(&runnable, &t->ready_node, t, 0, 0); }
enum kernel_scheduler_status kernel_wait_backend_switch(struct kernel_task *t)
{
    if (t->wait.convert_deadline == sleep_convert) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        assert(t->blocked && t->wait.sleep_earliest_ns == sleep_soft);
        assert(t->wait.deadline == sleep_hard && t->wait.deadline > kernel_wait_backend_time());
        struct kernel_wait_token token = { t, kernel_wait_record_generation(&t->wait) };
        kernel_wait_switch_finish_locked(t);
        assert(kernel_wait_notify_locked(&token, sleep_result));
        assert(t->ready_node.queued);
        kernel_sched_dequeue(&runnable, &t->ready_node);
        t->wait.on_cpu = 1;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (segment_parking) {
        { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); kernel_wait_switch_finish_locked(t); }
        barrier(&segment_committed);
        barrier(&segment_woken);
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        assert(kernel_wait_record_phase(&t->wait) == KERNEL_WAIT_NOTIFIED && t->completions == 1 && t->ready_node.queued);
        kernel_sched_dequeue(&runnable, &t->ready_node);
        t->wait.on_cpu = 1;
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    assert(switching && !sync_test_irq && !cpu.raw_locks && !cpu.preempt_depth);
    if (wake_after_switch) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        kernel_wait_switch_finish_locked(t);
        assert(!t->ready_node.queued);
    }
    barrier(&committed);
    barrier(&notified);
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    assert(kernel_wait_record_phase(&t->wait) == KERNEL_WAIT_NOTIFIED && t->completions == 1);
    if (!wake_after_switch) {
        assert(t->wait.on_cpu && !t->ready_node.queued && t->wait.ready_pending);
        kernel_wait_switch_finish_locked(t);
    }
    assert(t->ready_node.queued && !t->wait.on_cpu);
    kernel_sched_dequeue(&runnable, &t->ready_node);
    t->wait.on_cpu = 1;
    /* The resumed owner reads the stable result and finishes its registrations
     * without returning to the shared scheduler domain. */
    forbid_wait_lock = 1;
    return KERNEL_SCHEDULER_STATUS_OK;
}
void kernel_wait_backend_quiesce(void)
{
    if (pause_finish_borrow) {
        pause_finish_borrow = 0;
        barrier(&finish_borrow_paused);
        barrier(&finish_borrow_resume);
    }
    sched_yield();
}
static void *notify_worker(void *argument)
{
    initialize(10 + (unsigned)(uintptr_t)argument);
    barrier(&committed);
    enum kernel_wait_wake_reason reason = (unsigned)(uintptr_t)argument % 3;
    assert(kernel_wait_notify(&shared_token, reason) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_notify(&shared_token, reason) == KERNEL_SCHEDULER_STATUS_OK);
    barrier(&notified);
    assert(!cpu.raw_locks && !cpu.preempt_depth);
    return 0;
}
static void *prepared_notify_worker(void *argument)
{
    (void)argument;
    initialize(30);
    barrier(&prepared_notify_start);
    __atomic_store_n(&prepared_notify_progress,1,__ATOMIC_RELEASE);
    observe_prepared_notify=1;
    assert(kernel_wait_notify(&prepared_notify_token,KERNEL_WAIT_WOKEN)==KERNEL_SCHEDULER_STATUS_OK);
    observe_prepared_notify=0;
    __atomic_store_n(&prepared_notify_progress,3,__ATOMIC_RELEASE);
    return 0;
}
static void prepared_notify_while_domain_busy(void)
{
    for (unsigned with_queue=0;with_queue<2;with_queue++) {
        struct kernel_wait_queue queue;
        kernel_wait_queue_init(&queue);
        prepared_notify_progress=0;
        assert(kernel_wait_prepare(with_queue?&queue:0,100,1,&prepared_notify_token)==KERNEL_SCHEDULER_STATUS_OK);
        assert(!pthread_barrier_init(&prepared_notify_start,0,2));
        pthread_t worker;
        assert(!pthread_create(&worker,0,prepared_notify_worker,0));
        unsigned progress;
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            barrier(&prepared_notify_start);
            do { progress=__atomic_load_n(&prepared_notify_progress,__ATOMIC_ACQUIRE); }
            while (progress<2);
        }
        assert(!pthread_join(worker,0));
        assert(!pthread_barrier_destroy(&prepared_notify_start));
        /* The notification must complete before the unrelated owner releases
         * the scheduler domain; a blocked lock attempt is detected explicitly. */
        assert(progress==3);
        enum kernel_wait_wake_reason reason;
        assert(kernel_wait_park(&prepared_notify_token,&reason)==KERNEL_SCHEDULER_STATUS_OK);
        assert(reason==KERNEL_WAIT_WOKEN && !task.blocked && !task.ready_node.queued);
        assert(kernel_wait_finish(&prepared_notify_token)==KERNEL_SCHEDULER_STATUS_OK);
        assert(!queue.registrations && !queue.borrows);
        assert(kernel_wait_queue_close(&queue)==KERNEL_SCHEDULER_STATUS_OK);
        assert(kernel_wait_queue_destroy(&queue)==KERNEL_SCHEDULER_STATUS_OK);
    }
    puts("wait: prepared notifications complete while another CPU owns the scheduler domain");
}
static void prepared_notify_during_park_check(void)
{
    struct kernel_wait_queue queue;
    kernel_wait_queue_init(&queue);
    prepared_notify_progress=prepared_signal_progress=0;
    assert(kernel_wait_prepare(&queue,100,1,&prepared_notify_token)==KERNEL_SCHEDULER_STATUS_OK);
    assert(!pthread_barrier_init(&prepared_notify_start,0,2));
    pthread_t worker;
    assert(!pthread_create(&worker,0,prepared_notify_worker,0));
    prepared_during_signal_check=1;
    enum kernel_wait_wake_reason reason;
    assert(kernel_wait_park(&prepared_notify_token,&reason)==KERNEL_SCHEDULER_STATUS_OK);
    prepared_during_signal_check=0;
    assert(!pthread_join(worker,0) && !pthread_barrier_destroy(&prepared_notify_start));
    assert(prepared_signal_progress==3 && reason==KERNEL_WAIT_WOKEN &&
           !task.blocked && !task.ready_node.queued);
    assert(kernel_wait_finish(&prepared_notify_token)==KERNEL_SCHEDULER_STATUS_OK);
    assert(!queue.registrations && !queue.borrows);
    assert(kernel_wait_queue_close(&queue)==KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_destroy(&queue)==KERNEL_SCHEDULER_STATUS_OK);
    puts("wait: notification wins during the interruptible park check without committing sleep");
}
static void arbitration(unsigned count)
{
    pthread_t workers[4];
    struct kernel_wait_queue queue;
    kernel_wait_queue_init(&queue);
    assert(kernel_wait_prepare(&queue, 100, 1, &shared_token) == KERNEL_SCHEDULER_STATUS_OK);

    assert(!pthread_barrier_init(&committed, 0, count + 1));
    assert(!pthread_barrier_init(&notified, 0, count + 1));
    for (unsigned i = 0; i < count; i++) assert(!pthread_create(&workers[i], 0, notify_worker, (void *)(uintptr_t)i));
    switching = 1;
    enum kernel_wait_wake_reason reason;
    assert(kernel_wait_park(&shared_token, &reason) == KERNEL_SCHEDULER_STATUS_OK);
    forbid_wait_lock = 0;
    switching = 0;
    for (unsigned i = 0; i < count; i++) assert(!pthread_join(workers[i], 0));
    assert(reason <= KERNEL_WAIT_SIGNALLED);
    struct kernel_wait_token old = shared_token;
    assert(kernel_wait_finish(&shared_token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(!pthread_barrier_destroy(&committed) && !pthread_barrier_destroy(&notified));
    assert(kernel_wait_prepare(&queue, 0, 0, &shared_token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_notify(&old, KERNEL_WAIT_TIMEOUT) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_PREPARED);
    assert(kernel_wait_finish(&shared_token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_close(&queue) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_destroy(&queue) == KERNEL_SCHEDULER_STATUS_OK);
    task.completions = 0;
}
static struct kernel_wait_queue callbacks, nested;
static struct kernel_wait_node nodes[64];
static pthread_barrier_t callback_entered, callback_release;
static unsigned callback_calls;
static void callback(struct kernel_wait_node *node, uint32_t reason,uint64_t event)
{ (void)event;
    assert(reason == KERNEL_WAIT_WOKEN && cpu.preempt_depth && !cpu.raw_locks);
    assert(node->context == &callback_calls);
    callback_calls++;
    if (node == nodes) {
        barrier(&callback_entered);
        barrier(&callback_release);
        kernel_wait_queue_remove(node); /* self cancellation may only detach */
        assert(kernel_wait_queue_wake_all(&nested) == KERNEL_SCHEDULER_STATUS_OK);
    }
}
static void *wake_worker(void *argument)
{
    (void)argument;
    initialize(7);
    struct kernel_wait_cursor cursor={0};
    assert(kernel_wait_cursor_prepare(&callbacks,&cursor));
    kernel_wait_cursor_wake(&cursor,1);
    return 0;
}
static void callback_lifetime(void)
{
    kernel_wait_queue_init(&callbacks);
    kernel_wait_queue_init(&nested);
    for (unsigned i = 0; i < 64; i++) {
        kernel_wait_node_init_callback(&nodes[i], callback, &callback_calls);
        kernel_wait_queue_add(&callbacks, &nodes[i]);
    }
    assert(!pthread_barrier_init(&callback_entered, 0, 2));
    assert(!pthread_barrier_init(&callback_release, 0, 2));
    pthread_t worker;
    assert(!pthread_create(&worker, 0, wake_worker, 0));
    barrier(&callback_entered);
    /* Detach a whole successor chain while the first callback owns the cursor. */
    for (unsigned i = 0; i < 64; i++) kernel_wait_queue_remove(&nodes[i]);
    struct kernel_wait_cursor empty={0};
    forbid_wait_lock=1;
    assert(!kernel_wait_cursor_prepare(&callbacks,&empty) && !empty.queue);
    forbid_wait_lock=0;
    assert(callbacks.borrows);
    assert(kernel_wait_queue_close(&callbacks) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_destroy(&callbacks) == KERNEL_SCHEDULER_STATUS_BUSY);
    barrier(&callback_release);
    assert(!pthread_join(worker, 0));
    for (unsigned i = 0; i < 64; i++) {
        assert(kernel_wait_node_remove_sync(&nodes[i]) == KERNEL_SCHEDULER_STATUS_OK);
        assert(!nodes[i].borrow_owner && !kernel_wait_node_references(&nodes[i]) && !nodes[i].retired_next);
    }
    assert(callback_calls == 1 && !callbacks.borrows && !callbacks.registrations);
    assert(kernel_wait_queue_destroy(&callbacks) == KERNEL_SCHEDULER_STATUS_OK);
    assert(!pthread_barrier_destroy(&callback_entered) && !pthread_barrier_destroy(&callback_release));
}
struct retired_cursor_case { struct kernel_wait_cursor cursor; int advance; };
static void *finish_retired_cursor(void *argument)
{
    struct retired_cursor_case *test=argument;
    initialize(12);pause_retired=1;
    if (test->advance) {
        kernel_wait_cursor_advance(&test->cursor);
        assert(!test->cursor.node);
    }
    kernel_wait_cursor_end(&test->cursor);
    return 0;
}
static void retired_cursor_batches(void)
{
    for (int advance=0;advance<2;advance++) {
        struct kernel_wait_queue queue;
        struct kernel_wait_node entries[64];
        struct kernel_task owners[64]={0};
        struct retired_cursor_case test={.advance=advance};
        kernel_wait_queue_init(&queue);
        for (unsigned i=0;i<64;i++) {
            kernel_wait_node_init(&entries[i],&owners[i]);
            kernel_wait_queue_add(&queue,&entries[i]);
            if (advance && !i) kernel_wait_cursor_begin(&queue,&test.cursor);
        }
        if (!advance) kernel_wait_cursor_begin(&queue,&test.cursor);
        for (unsigned i=0;i<64;i++) kernel_wait_queue_remove(&entries[i]);
        assert(!kernel_wait_queue_close(&queue));
        retired_queue=&queue;retired_entries=entries;retired_returned=0;
        assert(!pthread_barrier_init(&retired_paused,0,2));
        assert(!pthread_barrier_init(&retired_resume,0,2));
        pthread_t worker;assert(!pthread_create(&worker,0,finish_retired_cursor,&test));
        barrier(&retired_paused);
        assert(kernel_wait_queue_destroy(&queue)==KERNEL_SCHEDULER_STATUS_BUSY);
        { KERNEL_RAW_SCOPE(guard,&queue.lock);
          assert(retired_returned && retired_returned<=16);
          assert(queue.borrows==65-retired_returned && !kernel_wait_queue_registrations(&queue));
          for (unsigned i=0;i<64;i++) {
              assert(kernel_wait_node_references(&entries[i])==(i>=retired_returned));
              assert(kernel_wait_record_borrows(&owners[i].wait)==(i>=retired_returned));
          }
          if (advance) assert(!test.cursor.node); }
        barrier(&retired_resume);assert(!pthread_join(worker,0));
        for (unsigned i=0;i<64;i++)
            assert(!entries[i].borrow_owner && !kernel_wait_node_references(&entries[i]) &&
                   !kernel_wait_record_borrows(&owners[i].wait));
        assert(retired_returned==64);
        assert(!queue.borrows && !kernel_wait_queue_destroy(&queue));
        assert(!pthread_barrier_destroy(&retired_paused) && !pthread_barrier_destroy(&retired_resume));
        retired_entries=0;retired_queue=0;
    }
    puts("wait: retired cursor end and sequence boundary retain queue and task owners across bounded batches");
}
static void *close_worker(void *argument)
{
    (void)argument;
    initialize(8);
    pause_close = 1;
    assert(kernel_wait_queue_close(&closing) == KERNEL_SCHEDULER_STATUS_OK);
    return 0;
}
static void close_lifetime(void)
{
    kernel_wait_queue_init(&closing);
    assert(!pthread_barrier_init(&close_entered, 0, 2));
    assert(!pthread_barrier_init(&close_released, 0, 2));
    pthread_t worker;
    assert(!pthread_create(&worker, 0, close_worker, 0));
    barrier(&close_entered);
    /* 已停止登记但close还要访问空队列，destroy不能提前归还owner。 */
    assert(kernel_wait_queue_destroy(&closing) == KERNEL_SCHEDULER_STATUS_BUSY);
    barrier(&close_released);
    assert(!pthread_join(worker, 0));
    assert(!closing.borrows && !closing.registrations);
    assert(kernel_wait_queue_destroy(&closing) == KERNEL_SCHEDULER_STATUS_OK);
    assert(!pthread_barrier_destroy(&close_entered) && !pthread_barrier_destroy(&close_released));
}
static struct kernel_wait_queue published_queue;
static pthread_barrier_t publish_entered,publish_completed;
static unsigned empty_notification;
static void *published_notification_worker(void *unused)
{
    (void)unused;initialize(11);
    if(empty_notification) {
        barrier(&publish_entered);
        struct kernel_wait_cursor cursor={0};
        forbid_wait_lock=1;
        assert(!kernel_wait_cursor_prepare(&published_queue,&cursor) && !cursor.queue);
        assert(!kernel_wait_queue_wake_one(&published_queue));
        assert(!kernel_wait_queue_wake_all(&published_queue));
        forbid_wait_lock=0;
        barrier(&publish_completed);
    } else {
        struct kernel_wait_token token={0};
        assert(!kernel_wait_prepare(&published_queue,0,0,&token));
        barrier(&publish_entered);barrier(&publish_completed);
        enum kernel_wait_wake_reason reason;
        assert(!kernel_wait_park(&token,&reason) && reason==KERNEL_WAIT_WOKEN);
        assert(!task.blocked && !kernel_wait_finish(&token));
    }
    return 0;
}
static void published_notifications(void)
{
    for(unsigned empty=0;empty<2;empty++) {
        empty_notification=empty;kernel_wait_queue_init(&published_queue);
        assert(!pthread_barrier_init(&publish_entered,0,2));
        assert(!pthread_barrier_init(&publish_completed,0,2));
        pthread_t worker;assert(!pthread_create(&worker,0,published_notification_worker,0));
        if(empty) {
            /* 无登记的通知不能等待另一CPU持有的全局调度锁。 */
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            barrier(&publish_entered);barrier(&publish_completed);
        } else {
            barrier(&publish_entered);
            assert(kernel_wait_queue_registrations(&published_queue)==1);
            struct kernel_wait_cursor cursor={0};
            assert(kernel_wait_cursor_prepare(&published_queue,&cursor) && cursor.queue==&published_queue);
            kernel_wait_cursor_wake(&cursor,1);
            barrier(&publish_completed);
        }
        assert(!pthread_join(worker,0));
        assert(!published_queue.registrations && !published_queue.borrows);
        assert(!kernel_wait_queue_close(&published_queue) && !kernel_wait_queue_destroy(&published_queue));
        assert(!pthread_barrier_destroy(&publish_entered) && !pthread_barrier_destroy(&publish_completed));
    }
    puts("wait: published registrations notify before park; empty notification completes while another CPU owns wait domain");
}
static void early_and_multi(void)
{
    struct kernel_wait_queue queues[2];
    struct kernel_wait_node other;
    for (unsigned i = 0; i < 2; i++) kernel_wait_queue_init(&queues[i]);
    struct kernel_wait_token token;
    kernel_wait_node_init(&other, &task);
    assert(kernel_wait_prepare(&queues[0], 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_node_bind(&queues[1], &other, &token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_wake_one(&queues[1]) == KERNEL_SCHEDULER_STATUS_OK);
    enum kernel_wait_wake_reason reason;
    assert(kernel_wait_park(&token, &reason) == KERNEL_SCHEDULER_STATUS_OK);
    assert(reason == KERNEL_WAIT_WOKEN && !task.blocked && !task.ready_node.queued);
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    for (unsigned i = 0; i < 2; i++) {
        assert(kernel_wait_queue_close(&queues[i]) == KERNEL_SCHEDULER_STATUS_OK);
        assert(kernel_wait_queue_destroy(&queues[i]) == KERNEL_SCHEDULER_STATUS_OK);
    }
    int waited = 0;
    assert(KERNEL_WAIT_RECHECK(0, 0, 0, &reason, (++waited, 0)) == KERNEL_SCHEDULER_STATUS_OK);
    assert(waited == 1 && kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_FINISHED);
    struct kernel_wait_cursor cursor;
    kernel_wait_queue_init(&queues[0]);
    kernel_wait_queue_init(&queues[1]);
    assert(kernel_wait_prepare(&queues[0], 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    kernel_wait_cursor_begin(&queues[0], &cursor);
    assert(cursor.node == &task.node);
    kernel_wait_task_pin(&task);
    kernel_wait_cursor_advance(&cursor);
    assert(!cursor.node);
    kernel_wait_cursor_end(&cursor);
    { KERNEL_RAW_SCOPE(source_guard,&queues[0].lock);
      KERNEL_RAW_SCOPE(target_guard,&queues[1].lock);
      assert(kernel_wait_node_move_locked(&task.node, &queues[1]) == KERNEL_SCHEDULER_STATUS_OK); }
    assert(task.node.queue == &queues[1]);
    kernel_wait_task_unpin(&task);
    assert(kernel_wait_queue_wake_one(&queues[1]) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    kernel_wait_record_init(&task.wait);
    task.wait.on_cpu = 1;
    assert(kernel_wait_prepare(&queues[0], 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    struct kernel_wait_token retired_task = token;
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    /* Same storage, a new task owner: pointer equality must not revive an old token. */
    kernel_wait_record_init(&task.wait);
    task.wait.on_cpu = 1;
    assert(kernel_wait_prepare(&queues[0], 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_notify(&retired_task, KERNEL_WAIT_SIGNALLED) == KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_PREPARED);
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    kernel_wait_record_store(&task.wait,KERNEL_WAIT_GENERATION_MAX,KERNEL_WAIT_FINISHED,KERNEL_WAIT_WOKEN);
    assert(kernel_wait_prepare(0, 0, 0, &token) == KERNEL_SCHEDULER_STATUS_INVALID_STATE);
    assert(!task.wait.nodes && kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_FINISHED);
    kernel_wait_record_store(&task.wait,0,KERNEL_WAIT_FINISHED,KERNEL_WAIT_WOKEN);
}
static void finish_many(void)
{
    struct kernel_wait_queue queues[33];
    struct kernel_wait_node nodes[32];
    struct kernel_wait_token token;
    for (unsigned i = 0; i < 33; i++) kernel_wait_queue_init(&queues[i]);
    assert(kernel_wait_prepare(&queues[0], 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    for (unsigned i = 0; i < 32; i++) {
        kernel_wait_node_init(&nodes[i], &task);
        assert(kernel_wait_node_bind(&queues[i + 1], &nodes[i], &token) == KERNEL_SCHEDULER_STATUS_OK);
    }
    finish_queues = queues;
    finish_remaining = 33;
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(!finish_remaining && !task.wait.nodes && !kernel_wait_record_borrows(&task.wait));
    finish_queues = 0;
    for (unsigned i = 0; i < 33; i++) {
        assert(kernel_wait_queue_close(&queues[i]) == KERNEL_SCHEDULER_STATUS_OK);
        assert(kernel_wait_queue_destroy(&queues[i]) == KERNEL_SCHEDULER_STATUS_OK);
    }
}
static void owner_failures(void)
{
    for (unsigned which = 0; which < 6; which++) {
        if (which == 2 && !BOAROS_LOCK_DEBUG) continue;
        pid_t child = fork(); assert(child >= 0);
        if (!child) {
            struct kernel_wait_queue queue;
            struct kernel_wait_node node;
            kernel_wait_queue_init(&queue);
            kernel_wait_node_init_callback(&node, callback, 0);
            kernel_wait_queue_add(&queue, &node);
            if (!which) kernel_wait_queue_add(&queue, &node);
            else if (which == 1) { queue.registrations = 0; queue.closed = 1; kernel_wait_queue_destroy(&queue); }
            else if (which == 2) { node.previous = &node; kernel_wait_queue_wake_all(&queue); }
            else if (which == 3) {
                struct kernel_wait_token token;
                kernel_wait_prepare(0, 0, 0, &token);
                kernel_wait_prepare(0, 0, 0, &token);
            } else if (which == 4) {
                struct kernel_wait_token token = {(void *)1, 1};
                kernel_wait_finish(&token);
            } else {
                kernel_wait_queue_remove(&node);
                struct kernel_wait_token token;
                assert(kernel_wait_prepare(&queue, 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
                task.node.borrow_owner = 0;
                kernel_wait_queue_wake_all(&queue);
            }
            _exit(1);
        }
        int status; assert(waitpid(child, &status, 0) == child);
        assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGILL);
    }
}
struct segment_job { struct kernel_wait_queue *queue; unsigned cpu_id; };
static void *segment_worker(void *argument)
{
    struct segment_job *job = argument;
    struct kernel_wait_queue *queue = job->queue;
    initialize(job->cpu_id);
    segment_parking = 1;
    struct kernel_wait_token token;
    assert(kernel_wait_prepare(queue, 0, 0, &token) == KERNEL_SCHEDULER_STATUS_OK);
    enum kernel_wait_wake_reason reason;
    assert(kernel_wait_park(&token, &reason) == KERNEL_SCHEDULER_STATUS_OK && reason == KERNEL_WAIT_WOKEN);
    assert(kernel_wait_finish(&token) == KERNEL_SCHEDULER_STATUS_OK);
    assert(!kernel_wait_node_references(&task.node) && !kernel_wait_record_borrows(&task.wait));
    segment_parking = 0;
    return 0;
}
static void committed_segments(void)
{
    for (unsigned count = 2; count <= 4; count *= 2) {
        struct kernel_wait_queue queue;
        pthread_t workers[4];
        struct segment_job jobs[4];
        kernel_wait_queue_init(&queue);
        assert(!pthread_barrier_init(&segment_committed, 0, count + 1));
        assert(!pthread_barrier_init(&segment_woken, 0, count + 1));
        for (unsigned i = 0; i < count; i++) {
            jobs[i] = (struct segment_job){&queue, 100 + i};
            assert(!pthread_create(&workers[i], 0, segment_worker, &jobs[i]));
        }
        barrier(&segment_committed);
        assert(queue.registrations == count);
        assert(kernel_wait_queue_wake_all(&queue) == KERNEL_SCHEDULER_STATUS_OK);
        /* 真实backend在notify时摘默认节点；不能在通知后读取被清空的next。 */
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            assert(!queue.registrations && runnable.count);
        }
        barrier(&segment_woken);
        for (unsigned i = 0; i < count; i++) assert(!pthread_join(workers[i], 0));
        assert(!runnable.count && !queue.borrows);
        assert(kernel_wait_queue_close(&queue) == KERNEL_SCHEDULER_STATUS_OK);
        assert(kernel_wait_queue_destroy(&queue) == KERNEL_SCHEDULER_STATUS_OK);
        assert(!pthread_barrier_destroy(&segment_committed) && !pthread_barrier_destroy(&segment_woken));
    }
}

struct mixed_context {
    struct kernel_task *actors;
    struct kernel_wait_queue *queue;
    struct kernel_wait_node *extra;
    unsigned before, after, calls, extra_calls;
};
static void mixed_callback(struct kernel_wait_node *node, uint32_t reason,uint64_t event)
{ (void)event;
    struct mixed_context *context = node->context;
    assert(reason == KERNEL_WAIT_WOKEN && cpu.preempt_depth && !cpu.raw_locks);
    for (unsigned i = 0; i < context->before; i++) assert(kernel_wait_record_phase(&context->actors[i].wait) == KERNEL_WAIT_NOTIFIED);
    for (unsigned i = context->before; i < context->after; i++) assert(kernel_wait_record_phase(&context->actors[i].wait) == KERNEL_WAIT_PREPARED);
    /* 回调新增的登记不能越过本次游标sequence；下一次通知才可执行。 */
    kernel_wait_queue_add(context->queue, context->extra);
    context->calls++;
}
static void appended_callback(struct kernel_wait_node *node, uint32_t reason,uint64_t event)
{ (void)event;
    struct mixed_context *context = node->context;
    assert(reason == KERNEL_WAIT_WOKEN && cpu.preempt_depth && !cpu.raw_locks);
    context->extra_calls++;
}
static void task_segments(void)
{
    const unsigned counts[] = {2, 8, 16, 17, 33, 64};
    for (unsigned c = 0; c < sizeof(counts) / sizeof(*counts); c++) {
        for (unsigned mixed = 0; mixed < 2; mixed++) {
            unsigned count = counts[c];
            struct kernel_task actors[65] = {0};
            struct kernel_wait_token tokens[65] = {0};
            struct kernel_wait_queue queue;
            struct kernel_wait_node callback_node, extra_node;
            struct mixed_context context = {actors, &queue, &extra_node, count / 2, count, 0, 0};
            kernel_wait_queue_init(&queue);
            kernel_wait_node_init_callback(&callback_node, mixed_callback, &context);
            kernel_wait_node_init_callback(&extra_node, appended_callback, &context);
            for (unsigned i = 0; i < count; i++) {
                kernel_wait_record_init(&actors[i].wait);
                actors[i].wait.on_cpu = 1;
                kernel_wait_node_init(&actors[i].node, &actors[i]);
                if (mixed && i == count / 2) kernel_wait_queue_add(&queue, &callback_node);
                selected_task = &actors[i];
                assert(kernel_wait_prepare(&queue, 0, 0, &tokens[i]) == KERNEL_SCHEDULER_STATUS_OK);
            }
            selected_task = 0;
            segment_tasks = actors;
            segment_queue = &queue;
            segment_count = count;
            segment_notified = 0;
            if (!mixed) {
                assert(kernel_wait_queue_wake_one(&queue) == KERNEL_SCHEDULER_STATUS_OK);
                assert(kernel_wait_record_phase(&actors[0].wait) == KERNEL_WAIT_NOTIFIED);
                for (unsigned i = 1; i < count; i++) assert(kernel_wait_record_phase(&actors[i].wait) == KERNEL_WAIT_PREPARED);
            }
            assert(kernel_wait_queue_wake_all(&queue) == KERNEL_SCHEDULER_STATUS_OK);
            segment_tasks = 0;
            segment_queue = 0;
            assert(context.calls == mixed);
            if (mixed) {
                assert(!context.extra_calls);
                kernel_wait_queue_remove(&callback_node);
                assert(kernel_wait_queue_wake_all(&queue) == KERNEL_SCHEDULER_STATUS_OK);
                assert(context.extra_calls == 1);
                kernel_wait_queue_remove(&extra_node);
            }
            for (unsigned i = 0; i < count; i++) {
                selected_task = &actors[i];
                assert(kernel_wait_record_phase(&actors[i].wait) == KERNEL_WAIT_NOTIFIED);
                assert(kernel_wait_finish(&tokens[i]) == KERNEL_SCHEDULER_STATUS_OK);
                assert(!kernel_wait_record_borrows(&actors[i].wait) && !kernel_wait_node_references(&actors[i].node));
            }
            selected_task = 0;
            assert(!queue.registrations && !queue.borrows);
            assert(kernel_wait_queue_close(&queue) == KERNEL_SCHEDULER_STATUS_OK);
            assert(kernel_wait_queue_destroy(&queue) == KERNEL_SCHEDULER_STATUS_OK);
        }
    }
}

/* A cursor must keep visiting ordinary observers even after a callback
 * has won. A timed-out owner, or poll on the epoll fd, cannot win. */
static unsigned take_claim(struct kernel_wait_node *node, uint64_t event, unsigned claimed)
{
    assert(!event && !cpu.raw_locks && cpu.preempt_depth);
    if (claimed) return 0;
    ((struct mixed_context *)node->context)->calls++;
    return 1;
}
static void exclusive_notifications(void)
{
    struct kernel_wait_queue queue;
    struct kernel_wait_node callbacks[3], observer;
    struct mixed_context ctx = {0};
    struct kernel_task actors[4] = {0};
    struct kernel_wait_token tokens[4];
    struct kernel_wait_cursor cursor;
    kernel_wait_queue_init(&queue);
    for (unsigned i=0; i<3; i++) {
        kernel_wait_node_init_callback(&callbacks[i], appended_callback, &ctx);
        if (i != 1) callbacks[i].exclusive = take_claim;
        kernel_wait_queue_add(&queue, &callbacks[i]);
    }
    for (unsigned i=0; i<2; i++) assert(!kernel_wait_queue_wake_all(&queue));
    assert(ctx.calls == 2 && ctx.extra_calls == 2);
    for (unsigned i=0; i<3; i++) assert(!kernel_wait_node_remove_sync(&callbacks[i]));

    for (unsigned i=0; i<4; i++) {
        selected_task = &actors[i];
        actors[i].wait.on_cpu = 1;
        kernel_wait_node_init(&actors[i].node, &actors[i]);
        if (i != 3) assert(!kernel_wait_prepare(&queue, 0, 0, &tokens[i]));
        else {
            kernel_wait_node_init(&observer, &actors[i]);
            assert(!kernel_wait_prepare(NULL, 0, 0, &tokens[i]));
            assert(!kernel_wait_node_bind(&queue, &observer, &tokens[i]));
        }
    }
    selected_task = NULL;
    kernel_wait_queue_add(&queue, &callbacks[1]);
    assert(!kernel_wait_notify(&tokens[0], KERNEL_WAIT_TIMEOUT));
    assert(kernel_wait_cursor_prepare(&queue, &cursor));
    assert(kernel_wait_cursor_wake_one_owner(&cursor));
    assert(kernel_wait_record_reason(&actors[0].wait) == KERNEL_WAIT_TIMEOUT);
    assert(kernel_wait_record_phase(&actors[1].wait) == KERNEL_WAIT_NOTIFIED);
    assert(kernel_wait_record_phase(&actors[2].wait) == KERNEL_WAIT_PREPARED);
    assert(kernel_wait_record_phase(&actors[3].wait) == KERNEL_WAIT_NOTIFIED);
    assert(ctx.extra_calls == 3);
    for (unsigned i=0; i<2; i++) {
        assert(kernel_wait_cursor_prepare(&queue,&cursor));
        assert(kernel_wait_cursor_wake_one_owner(&cursor) == !i);
    }
    assert(ctx.extra_calls == 5 && !queue.borrows);
    for (unsigned i=0; i<4; i++) {
        selected_task = &actors[i];
        assert(!kernel_wait_finish(&tokens[i]));
    }
    selected_task = NULL;
    assert(!kernel_wait_node_remove_sync(&callbacks[1]));
    for (unsigned i=0; i<3; i++) kernel_wait_queue_add(&queue, &callbacks[i]);
    assert(!kernel_wait_queue_close(&queue));
    assert(ctx.extra_calls == 8 && ctx.calls == 2);
    for (unsigned i=0; i<3; i++) assert(!kernel_wait_node_remove_sync(&callbacks[i]));
    assert(!kernel_wait_queue_destroy(&queue));
    puts("wait: exclusive wake keeps observers, skips stale owners and drains on close");
}

static struct kernel_wait_queue notification_queues[2];
static uint64_t callback_sequence;
static unsigned notification_calls;
static void sequence_callback(struct kernel_wait_node *node, uint32_t reason,uint64_t event)
{ (void)event;
    (void)reason;
    uint64_t sequence = kernel_wait_notification_sequence();
    assert(sequence && cpu.preempt_depth && !cpu.raw_locks);
    if (!notification_calls++) callback_sequence = sequence;
    else assert(sequence == callback_sequence);
    if (node->context) assert(!kernel_wait_queue_wake_all(&notification_queues[1]));
}
static void notification_sequences(void)
{
    struct kernel_wait_node nodes[3];
    for (unsigned i = 0; i < 2; i++) kernel_wait_queue_init(&notification_queues[i]);
    for (unsigned i = 0; i < 3; i++) {
        kernel_wait_node_init_callback(&nodes[i], sequence_callback, i ? NULL : &nodes[0]);
        kernel_wait_queue_add(&notification_queues[i ? 1 : 0], &nodes[i]);
    }
    uint64_t previous = 0;
    for (unsigned i = 0; i < 2; i++) {
        notification_calls = 0;
        assert(!kernel_wait_queue_wake_all(&notification_queues[0]));
        assert(notification_calls == 3 && previous != callback_sequence);
        assert(!kernel_wait_notification_sequence());
        previous = callback_sequence;
    }
    for (unsigned i = 0; i < 3; i++) assert(!kernel_wait_node_remove_sync(&nodes[i]));
    for (unsigned i = 0; i < 2; i++) {
        assert(!notification_queues[i].borrows && !notification_queues[i].registrations);
        assert(!kernel_wait_queue_close(&notification_queues[i]));
        assert(!kernel_wait_queue_destroy(&notification_queues[i]));
    }
}
static struct kernel_wait_queue retiring;
static struct kernel_wait_node retiring_node;
static pthread_barrier_t retiring_entered,retiring_leave;
static void pollfree_callback(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event;
    assert(reason==KERNEL_WAIT_POLL_FREE);
    assert(node==&retiring_node && !kernel_cpu_current()->raw_locks);
    kernel_wait_queue_remove(node);
    barrier(&retiring_entered);barrier(&retiring_leave);
}
static void *pollfree_worker(void *unused)
{
    (void)unused;initialize(1);kernel_wait_queue_pollfree(&retiring);return 0;
}
static void pollfree_lifetime(void)
{
    kernel_wait_queue_init(&retiring);
    kernel_wait_node_init_callback(&retiring_node,pollfree_callback,0);
    kernel_wait_queue_add(&retiring,&retiring_node);
    /* A prior wake cursor must keep the queue alive even after POLLFREE
     * detached its registration and completed its own notification. */
    struct kernel_wait_cursor prior;kernel_wait_cursor_begin(&retiring,&prior);
    assert(!pthread_barrier_init(&retiring_entered,0,2));
    assert(!pthread_barrier_init(&retiring_leave,0,2));
    pthread_t worker;assert(!pthread_create(&worker,0,pollfree_worker,0));barrier(&retiring_entered);
    assert(retiring.closed && !retiring.registrations);
    assert(kernel_wait_queue_destroy(&retiring)==KERNEL_SCHEDULER_STATUS_BUSY);
    barrier(&retiring_leave);assert(!pthread_join(worker,0));
    assert(kernel_wait_queue_destroy(&retiring)==KERNEL_SCHEDULER_STATUS_BUSY);
    kernel_wait_cursor_wake(&prior,1);
    assert(!retiring.borrows && !kernel_wait_node_references(&retiring_node) && !kernel_wait_queue_destroy(&retiring));
    assert(!pthread_barrier_destroy(&retiring_entered)&&!pthread_barrier_destroy(&retiring_leave));
    puts("wait: POLLFREE detaches callbacks and retains source through prior cursors passed");
}
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *deadline)
{ *deadline=ns;return KERNEL_TIME_STATUS_OK; }
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns,uint64_t *deadline)
{ *deadline=ns;return KERNEL_TIME_STATUS_OK; }
static unsigned event_calls[2];
static uint64_t observed_event;
static void event_callback(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ assert(reason==KERNEL_WAIT_WOKEN);observed_event=event;(*(unsigned *)node->context)++; }
static void enroll_during_callback(struct kernel_wait_node *node, uint32_t reason, uint64_t event)
{
    struct kernel_task *next = register_during_wake;
    assert(next && !selected_task && !cpu.raw_locks);
    register_during_wake = NULL;
    selected_task = next;
    assert(!kernel_wait_prepare(measured_wake_queue,0,0,&late_wake_token));
    selected_task = NULL;
    event_callback(node, reason, event);
}
static void singleton_callback_wake(void)
{
    struct kernel_wait_queue queue;
    struct kernel_wait_node node;
    struct kernel_wait_notification notification;
    struct kernel_task late={0};
    unsigned called=0;
    kernel_wait_queue_init(&queue);
    kernel_wait_node_init_callback(&node,enroll_during_callback,&called);
    kernel_wait_queue_add(&queue,&node);
    kernel_wait_record_init(&late.wait);
    late.wait.on_cpu=1;
    kernel_wait_node_init(&late.node,&late);
    assert(kernel_wait_notification_prepare(&queue,&notification,1));

    measured_wake_queue=&queue;
    wake_queue_acquisitions=0;
    register_during_wake=&late;
    kernel_wait_notification_wake(&notification);
    /* The later registration and return of the borrowed cursor. */
    assert(wake_queue_acquisitions==2);
    assert(called==1 && observed_event==1 && !queue.borrows && !node.references);
    assert(kernel_wait_record_phase(&late.wait)==KERNEL_WAIT_PREPARED);
    measured_wake_queue=0;
    selected_task=&late;
    assert(!kernel_wait_finish(&late_wake_token));
    selected_task=0;
    /* A detached callback cannot observe a pending notification. */
    assert(kernel_wait_notification_prepare(&queue,&notification,1));
    kernel_wait_queue_remove(&node);
    kernel_wait_notification_wake(&notification);
    assert(called == 1 && !queue.borrows && !node.references);
    assert(!kernel_wait_node_remove_sync(&node));
    assert(!kernel_wait_queue_close(&queue) && !kernel_wait_queue_destroy(&queue));
}
static void event_filtering(void)
{
    struct kernel_wait_queue queue;kernel_wait_queue_init(&queue);
    struct kernel_task actors[3]={0};struct kernel_wait_token tokens[3];uint64_t masks[2]={1,2};
    for(unsigned i=0;i<3;i++) {
        kernel_wait_record_init(&actors[i].wait);actors[i].wait.on_cpu=1;kernel_wait_node_init(&actors[i].node,&actors[i]);
        selected_task=&actors[i];assert(!kernel_wait_prepare(&queue,0,0,&tokens[i]));actors[i].node.event_mask=&masks[i==1];
    }
    selected_task=0;struct kernel_wait_node callbacks[2];
    for(unsigned i=0;i<2;i++){kernel_wait_node_init_callback(&callbacks[i],event_callback,&event_calls[i]);callbacks[i].event_mask=&masks[i];kernel_wait_queue_add(&queue,&callbacks[i]);}
    struct kernel_wait_cursor cursor={0};
    assert(kernel_wait_cursor_prepare_event(&queue,&cursor,1,&actors[0]));
    kernel_wait_cursor_wake(&cursor,1);
    assert(kernel_wait_record_phase(&actors[0].wait)==KERNEL_WAIT_NOTIFIED && kernel_wait_record_phase(&actors[1].wait)==KERNEL_WAIT_PREPARED && kernel_wait_record_phase(&actors[2].wait)==KERNEL_WAIT_PREPARED);
    assert(event_calls[0]==1&&!event_calls[1] && observed_event==1);
    assert(kernel_wait_cursor_prepare_event(&queue,&cursor,1,0));
    kernel_wait_cursor_wake(&cursor,1);assert(kernel_wait_record_phase(&actors[2].wait)==KERNEL_WAIT_NOTIFIED&&kernel_wait_record_phase(&actors[1].wait)==KERNEL_WAIT_PREPARED);
    /* A mask replacement wakes the whole source, independent of old interest. */
    masks[0]=masks[1]=0;assert(!kernel_wait_queue_wake_all(&queue));assert(kernel_wait_record_phase(&actors[1].wait)==KERNEL_WAIT_NOTIFIED);
    for(unsigned i=0;i<3;i++){selected_task=&actors[i];assert(!kernel_wait_finish(&tokens[i]));assert(!actors[i].node.event_mask);}
    selected_task=0;for(unsigned i=0;i<2;i++)assert(!kernel_wait_node_remove_sync(&callbacks[i]));
    for (unsigned i=0; i<2; i++) {
        selected_task=&actors[i];
        if (i==1) {
            assert(!kernel_wait_cursor_prepare_event(&queue,&cursor,2,0));
            assert(!queue.borrows && !actors[0].node.references);
        }
        assert(!kernel_wait_prepare(&queue,0,0,&tokens[i]));
        actors[i].node.readiness_mask=1U<<i;
    }
    assert(kernel_wait_cursor_prepare_event(&queue,&cursor,2,0));
    kernel_wait_cursor_wake(&cursor,1);
    assert(kernel_wait_record_phase(&actors[0].wait)==KERNEL_WAIT_PREPARED);
    assert(kernel_wait_record_phase(&actors[1].wait)==KERNEL_WAIT_NOTIFIED);
    assert(!kernel_wait_queue_wake_all(&queue));
    assert(kernel_wait_record_phase(&actors[0].wait)==KERNEL_WAIT_NOTIFIED);
    for (unsigned i=0; i<2; i++) {
        selected_task=&actors[i];
        assert(!kernel_wait_finish(&tokens[i]) && !actors[i].node.readiness_mask);
    }
    selected_task=0;
    assert(!kernel_wait_queue_close(&queue)&&!kernel_wait_queue_destroy(&queue));
    puts("wait: directed event filters, shared callbacks and mask-change broadcast passed");
}
static void consuming_readers(void)
{
    struct kernel_wait_queue queue;
    struct kernel_wait_node callback;
    struct kernel_task readers[5] = {0};
    struct kernel_wait_token tokens[5];
    struct kernel_wait_notification notification;
    unsigned calls = 0;
    kernel_wait_queue_init(&queue);
    for (unsigned i = 0; i < 5; i++) {
        selected_task = &readers[i];
        readers[i].wait.on_cpu = 1;
        kernel_wait_node_init(&readers[i].node, &readers[i]);
        if (i == 2)
            assert(!kernel_wait_prepare_poll(&queue, 0, 3, &tokens[i]));
        else
            assert(!kernel_wait_prepare_consumer(&queue, i ? 0 : 50, 3, 1, &tokens[i]));
    }
    selected_task = NULL;
    kernel_wait_node_init_callback(&callback, event_callback, &calls);
    kernel_wait_queue_add(&queue, &callback);
    /* The first reader times out between sampling and issuing the wake.
     * A poll task and a callback behind the winner must still both run. */
    assert(kernel_wait_notification_prepare(&queue, &notification, 1));
    assert(!kernel_wait_notify(&tokens[0], KERNEL_WAIT_TIMEOUT));
    kernel_wait_notification_wake(&notification);
    assert(calls == 1 && kernel_wait_record_reason(&readers[0].wait) == KERNEL_WAIT_TIMEOUT);
    for (unsigned i = 1; i < 5; i++)
        assert(kernel_wait_record_phase(&readers[i].wait) ==
               (i <= 2 ? KERNEL_WAIT_NOTIFIED : KERNEL_WAIT_PREPARED));
    assert(kernel_wait_notification_prepare(&queue, &notification, 1));
    kernel_wait_notification_wake(&notification);
    assert(calls == 2 && kernel_wait_record_phase(&readers[3].wait) == KERNEL_WAIT_NOTIFIED &&
           kernel_wait_record_phase(&readers[4].wait) == KERNEL_WAIT_PREPARED);
    assert(!kernel_wait_queue_close(&queue));
    assert(calls == 3 && kernel_wait_record_phase(&readers[4].wait) == KERNEL_WAIT_NOTIFIED);
    assert(!kernel_wait_node_remove_sync(&callback));
    for (unsigned i = 0; i < 5; i++) {
        selected_task = &readers[i];
        assert(!kernel_wait_finish(&tokens[i]));
    }
    selected_task = NULL;
    assert(!kernel_wait_queue_destroy(&queue));
    kernel_wait_queue_init(&queue);
    selected_task = &readers[0];
    assert(!kernel_wait_prepare_consumer(&queue, 0, 3, 1, &tokens[0]));
    assert(kernel_wait_notification_prepare(&queue, &notification, 1));
    assert(notification.direct && !queue.registrations && !readers[0].node.queue);
    kernel_wait_notification_wake(&notification);
    assert(!kernel_wait_finish(&tokens[0]));
    for (unsigned i = 0; i < 5; i++) {
        selected_task = &readers[i];
        assert(!kernel_wait_prepare_consumer(&queue, 0, 3, 1, &tokens[i]));
    }
    selected_task = NULL;
    assert(kernel_wait_notification_prepare(&queue, &notification, 1));
    assert(!kernel_wait_notify(&tokens[0], KERNEL_WAIT_SIGNALLED));
    kernel_wait_notification_wake(&notification);
    for (unsigned i = 0; i < 5; i++)
        assert(kernel_wait_record_phase(&readers[i].wait) ==
               (i < 2 ? KERNEL_WAIT_NOTIFIED : KERNEL_WAIT_PREPARED));
    assert(kernel_wait_notification_prepare(&queue, &notification, 3));
    kernel_wait_notification_wake(&notification);
    for (unsigned i = 0; i < 5; i++) {
        selected_task = &readers[i];
        assert(kernel_wait_record_phase(&readers[i].wait) == KERNEL_WAIT_NOTIFIED);
        assert(!kernel_wait_finish(&tokens[i]));
    }
    selected_task = NULL;
    assert(!kernel_wait_queue_close(&queue) && !kernel_wait_queue_destroy(&queue));
    puts("wait: one live consumer per event, all observers and close notifications");
}
static void singleton_default_wake(void)
{
    for (unsigned committed=0;committed<2;committed++) {
        struct kernel_wait_queue queue;
        struct kernel_task late={0};
        struct kernel_wait_token token;
        kernel_wait_record_init(&late.wait);
        late.wait.on_cpu=1;
        kernel_wait_node_init(&late.node,&late);
        kernel_wait_queue_init(&queue);
        assert(!kernel_wait_prepare(&queue,0,0,&token));
        if (committed) {
            kernel_wait_backend_commit(&task,0,0);
            kernel_wait_record_transition(&task.wait,token.generation,KERNEL_WAIT_COMMITTED,KERNEL_WAIT_WOKEN);
            task.wait.on_cpu=0;
        }
        measured_wake_queue=&queue;
        wake_queue_acquisitions=0;
        register_during_wake=&late;
        assert(!(committed?kernel_wait_queue_wake_all(&queue):kernel_wait_queue_wake_one(&queue)));
        /* The guarded snapshot and late registration each take the lock
         * once. Waking a committed token also removes its default node. */
        assert(wake_queue_acquisitions==2+committed);
        assert(!register_during_wake && !queue.borrows &&
            !kernel_wait_record_borrows(&task.wait) && !kernel_wait_node_references(&task.node));
        measured_wake_queue=0;
        assert(queue.registrations==2-committed);
        assert(kernel_wait_record_phase(&late.wait)==KERNEL_WAIT_PREPARED);
        assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_NOTIFIED);
        if (committed) {
            assert(task.completions==1 && task.ready_node.queued && !task.node.queue);
            kernel_sched_dequeue(&runnable,&task.ready_node);
            task.wait.on_cpu=1;
            task.completions=0;
        }
        assert(!kernel_wait_finish(&token));
        assert(!kernel_wait_queue_close(&queue));
        assert(kernel_wait_record_phase(&late.wait)==KERNEL_WAIT_NOTIFIED);
        selected_task=&late;
        assert(!kernel_wait_finish(&late_wake_token));
        selected_task=0;
        assert(!kernel_wait_queue_destroy(&queue));
    }
    puts("wait: single default wake preserves commit, later registration and close with no cursor locks");
}

static void singleton_notification(void)
{
    for (unsigned committed = 0; committed < 2; committed++) {
        struct kernel_wait_queue queue;
        struct kernel_wait_token token;
        struct kernel_wait_notification notification = {0};
        kernel_wait_queue_init(&queue);
        uint64_t deadline = committed ? 0 : 123;
        assert(!kernel_wait_prepare_poll(&queue, deadline, 1, &token));
        assert(task.wait.deadline == deadline && task.node.queue == &queue);
        measured_wake_queue = &queue;
        wake_queue_acquisitions = 0;
        assert(!kernel_wait_notification_prepare(&queue, &notification, 2));
        assert(!wake_queue_acquisitions);
        assert(!queue.borrows && !kernel_wait_record_borrows(&task.wait));
        if (!committed) {
            unsigned calls=0;
            struct kernel_wait_node callback;
            kernel_wait_node_init_callback(&callback,event_callback,&calls);
            callback.readiness_mask=2;
            kernel_wait_queue_add(&queue,&callback);
            assert(kernel_wait_notification_prepare(&queue,&notification,2) && !notification.direct);
            kernel_wait_notification_wake(&notification);
            assert(calls==1 && kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_PREPARED);
            assert(!kernel_wait_node_remove_sync(&callback));
        }
        if (committed) {
            kernel_wait_backend_commit(&task, 0, 1);
            kernel_wait_record_transition(&task.wait, token.generation,
                KERNEL_WAIT_COMMITTED, KERNEL_WAIT_WOKEN);
            task.wait.on_cpu = 0;
        }
        wake_queue_acquisitions = 0;
        assert(kernel_wait_notification_prepare(&queue, &notification, 1));
        assert(wake_queue_acquisitions == 1 && notification.direct &&
            !queue.borrows && !task.node.references && kernel_wait_record_borrows(&task.wait) == 1);
        kernel_wait_queue_remove(&task.node);
        assert(!kernel_wait_queue_close(&queue) && !kernel_wait_queue_destroy(&queue));
        unsigned acquired = wake_queue_acquisitions;
        kernel_wait_notification_wake(&notification);
        assert(wake_queue_acquisitions == acquired && !kernel_wait_record_borrows(&task.wait));
        measured_wake_queue = NULL;
        assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_NOTIFIED);
        if (committed) {
            assert(task.completions == 1 && task.ready_node.queued);
            kernel_sched_dequeue(&runnable, &task.ready_node);
            task.wait.on_cpu = 1;
            task.completions = 0;
        }
        assert(!kernel_wait_finish(&token));
        assert(!task.node.readiness_mask && !task.wait.deadline);
    }
    struct kernel_wait_queue queue;
    struct kernel_wait_node node, callback;
    struct kernel_wait_token token;
    struct kernel_wait_notification notification = {0};
    uint64_t dynamic_mask = 1;
    unsigned calls = 0;
    kernel_wait_queue_init(&queue);
    kernel_wait_node_init(&node, &task);
    node.event_mask = &dynamic_mask;
    assert(!kernel_wait_prepare(NULL, 0, 1, &token));
    assert(!kernel_wait_node_bind(&queue, &node, &token));
    assert(kernel_wait_notification_prepare(&queue, &notification, 1) && !notification.direct);
    dynamic_mask = 2;
    kernel_wait_notification_wake(&notification);
    assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_PREPARED);
    kernel_wait_node_init_callback(&callback, event_callback, &calls);
    kernel_wait_queue_add(&queue, &callback);
    assert(kernel_wait_notification_prepare(&queue, &notification, 2) && !notification.direct);
    kernel_wait_notification_wake(&notification);
    assert(calls == 1 && observed_event == 2);
    assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_NOTIFIED);
    assert(!kernel_wait_finish(&token));
    assert(kernel_wait_notification_prepare(&queue, &notification, 4) && !notification.direct);
    kernel_wait_notification_wake(&notification);
    assert(calls == 2 && observed_event == 4);
    assert(!kernel_wait_node_remove_sync(&callback));
    assert(!kernel_wait_queue_close(&queue) && !kernel_wait_queue_destroy(&queue));
    puts("wait: singleton masked notifications borrow only the task, preserving callbacks, dynamic masks and multiple waiters");
}

static void independent_wait_registration(void)
{
    struct kernel_wait_queue queue;
    struct kernel_wait_token token;
    kernel_wait_queue_init(&queue);
    /* 独立队列的登记、提前完成和撤销不应进入全机调度保护；
     * 拦截该锁取得，避免把缺少独立性的反例变成无限等待。 */
    forbid_wait_lock=1;
    assert(kernel_wait_prepare(&queue,0,1,&token)==KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_notify(&token,KERNEL_WAIT_WOKEN)==KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_finish(&token)==KERNEL_SCHEDULER_STATUS_OK);
    forbid_wait_lock=0;
    assert(!queue.registrations && !queue.borrows && !queue.head && !queue.tail);
    assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_FINISHED);
    assert(kernel_wait_queue_close(&queue)==KERNEL_SCHEDULER_STATUS_OK);
    assert(kernel_wait_queue_destroy(&queue)==KERNEL_SCHEDULER_STATUS_OK);
}

static void independent_registration(void)
{
    struct kernel_wait_queue queue;
    struct kernel_wait_token token;
    struct kernel_wait_node extra;
    kernel_wait_queue_init(&queue);
    kernel_wait_node_init(&extra, &task);
    /* Independent event registration and cleanup must not acquire the shared
     * task/ready-state lock. The original implementation fails at prepare. */
    forbid_wait_lock=1;
    assert(!kernel_wait_prepare(0,0,0,&token));
    assert(!kernel_wait_node_bind(&queue,&extra,&token));
    if (BOAROS_MAX_CPUS==1) forbid_wait_lock=0;
    assert(!kernel_wait_notify(&token,KERNEL_WAIT_WOKEN));
    forbid_wait_lock=1;
    assert(!kernel_wait_finish(&token));
    assert(!kernel_wait_queue_close(&queue));
    assert(!kernel_wait_queue_destroy(&queue));
    forbid_wait_lock=0;
}
static pthread_barrier_t registration_started,registration_completed;
static void *registration_worker(void *unused)
{
    (void)unused;initialize(40);
    barrier(&registration_started);
    independent_registration();
    barrier(&registration_completed);
    return 0;
}
static void registration_while_unrelated_locks_busy(void)
{
    struct kernel_wait_queue unrelated;
    kernel_wait_queue_init(&unrelated);
    assert(!pthread_barrier_init(&registration_started,0,2));
    assert(!pthread_barrier_init(&registration_completed,0,2));
    pthread_t worker;assert(!pthread_create(&worker,0,registration_worker,0));
    {
        KERNEL_RAW_SCOPE(domain_guard,&kernel_wait_domain);
        KERNEL_RAW_SCOPE(queue_guard,&unrelated.lock);
        barrier(&registration_started);
        /* The peer must finish prepare/bind/notify/cleanup while both unrelated
         * locks remain held; its acquire seam rejects any domain attempt. */
        barrier(&registration_completed);
    }
    assert(!pthread_join(worker,0));
    assert(!kernel_wait_queue_close(&unrelated) && !kernel_wait_queue_destroy(&unrelated));
    assert(!pthread_barrier_destroy(&registration_started) && !pthread_barrier_destroy(&registration_completed));
    puts("wait: independent registration and cleanup finish while unrelated queue and scheduler locks are held");
}
static struct kernel_wait_queue finish_borrow_queue;
static struct kernel_task *finish_borrow_task;
static struct kernel_wait_token finish_borrow_old;
static pthread_barrier_t finish_borrow_step;
static void *finish_borrow_worker(void *unused)
{
    (void)unused;initialize(41);
    struct kernel_wait_token token;
    assert(!kernel_wait_prepare(&finish_borrow_queue,0,0,&token));
    finish_borrow_task=&task;finish_borrow_old=token;
    barrier(&finish_borrow_step);
    barrier(&finish_borrow_step);
    pause_finish_borrow=1;
    assert(!kernel_wait_finish(&token));
    assert(!task.wait.nodes && !kernel_wait_record_borrows(&task.wait));
    /* Finish must return all cursor borrows before this storage can become a
     * new task owner with a new token generation. */
    kernel_wait_record_init(&task.wait);task.wait.on_cpu=1;
    assert(!kernel_wait_prepare(&finish_borrow_queue,0,0,&token));
    barrier(&finish_borrow_step);
    barrier(&finish_borrow_step);
    assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_PREPARED);
    assert(!kernel_wait_finish(&token));
    return 0;
}
static void finish_waits_for_cursor_before_storage_reuse(void)
{
    kernel_wait_queue_init(&finish_borrow_queue);
    assert(!pthread_barrier_init(&finish_borrow_step,0,2));
    assert(!pthread_barrier_init(&finish_borrow_paused,0,2));
    assert(!pthread_barrier_init(&finish_borrow_resume,0,2));
    pthread_t worker;assert(!pthread_create(&worker,0,finish_borrow_worker,0));
    barrier(&finish_borrow_step);
    struct kernel_wait_cursor cursor;
    kernel_wait_cursor_begin(&finish_borrow_queue,&cursor);
    assert(cursor.node==&finish_borrow_task->node);
    barrier(&finish_borrow_step);
    barrier(&finish_borrow_paused);
    assert(!kernel_wait_queue_registrations(&finish_borrow_queue));
    assert(finish_borrow_task->wait.nodes==&finish_borrow_task->node &&
           kernel_wait_node_references(&finish_borrow_task->node)==1 &&
           kernel_wait_record_borrows(&finish_borrow_task->wait)==1);
    assert(kernel_wait_record_generation(&finish_borrow_task->wait)==finish_borrow_old.generation);
    kernel_wait_cursor_end(&cursor);
    barrier(&finish_borrow_resume);
    barrier(&finish_borrow_step);
    assert(kernel_wait_record_generation(&finish_borrow_task->wait)!=finish_borrow_old.generation);
    assert(!kernel_wait_notify(&finish_borrow_old,KERNEL_WAIT_SIGNALLED));
    assert(kernel_wait_record_phase(&finish_borrow_task->wait)==KERNEL_WAIT_PREPARED);
    barrier(&finish_borrow_step);
    assert(!pthread_join(worker,0));
    finish_borrow_task=0;
    assert(!finish_borrow_queue.borrows && !kernel_wait_queue_registrations(&finish_borrow_queue));
    assert(!kernel_wait_queue_close(&finish_borrow_queue) && !kernel_wait_queue_destroy(&finish_borrow_queue));
    assert(!pthread_barrier_destroy(&finish_borrow_step) &&
           !pthread_barrier_destroy(&finish_borrow_paused) && !pthread_barrier_destroy(&finish_borrow_resume));
    puts("wait: finish retains borrowed task storage until cursor release; old token cannot wake the reused owner");
}
static void stale_signal_generation(void)
{
    struct kernel_wait_token token;
    assert(!kernel_wait_prepare(0,0,1,&token));
    struct kernel_wait_token old_signal={&task,kernel_wait_signal_generation(&task.wait,0)};
    assert(old_signal.generation==token.generation);
    assert(!kernel_wait_finish(&token));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(!kernel_wait_notify_locked(&old_signal,KERNEL_WAIT_SIGNALLED));
        assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_FINISHED);
        assert(!kernel_wait_signal_generation(&task.wait,0));
    }
    assert(!kernel_wait_prepare(0,0,0,&token));
    assert(token.generation!=old_signal.generation && !kernel_wait_signal_generation(&task.wait,0));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(!kernel_wait_notify_locked(&old_signal,KERNEL_WAIT_SIGNALLED));
    }
    assert(!kernel_wait_notify(&old_signal,KERNEL_WAIT_SIGNALLED));
    assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_PREPARED &&
           kernel_wait_record_reason(&task.wait)==KERNEL_WAIT_WOKEN &&
           !kernel_wait_record_interruptible(&task.wait));
    assert(!kernel_wait_finish(&token));
    puts("wait: stale signal generation preserves finished and later noninterruptible waits");
}

#if BOAROS_MAX_CPUS > 1
enum { GENERATIONS_PER_WORKER = 137 };
static uint64_t issued_generations[2][GENERATIONS_PER_WORKER];
static pthread_barrier_t start_generations;

static void *allocate_wait_generations(void *arg)
{
    unsigned id = (unsigned)(uintptr_t)arg;
    initialize(id);
    barrier(&start_generations);
    unsigned refills = 0;
    for (unsigned i = 0; i < GENERATIONS_PER_WORKER; i++) {
        struct kernel_wait_token token;
        uint64_t before = cpu.wait_generation_end;
        assert(!kernel_wait_prepare(NULL, 0, 1, &token));
        issued_generations[id][i] = token.generation;
        refills += before != cpu.wait_generation_end;
        assert(!kernel_wait_finish(&token));
        if (i) assert(issued_generations[id][i - 1] < issued_generations[id][i]);
    }
    assert(refills == 3);
    return NULL;
}

static void wait_generation_ranges(void)
{
    pthread_t workers[2];
    assert(!pthread_barrier_init(&start_generations, NULL, 2));
    assert(!pthread_create(&workers[0], NULL, allocate_wait_generations, (void *)0));
    assert(!pthread_create(&workers[1], NULL, allocate_wait_generations, (void *)1));
    assert(!pthread_join(workers[0], NULL) && !pthread_join(workers[1], NULL));
    assert(!pthread_barrier_destroy(&start_generations));
    unsigned i = 0, j = 0;
    while (i < GENERATIONS_PER_WORKER && j < GENERATIONS_PER_WORKER) {
        assert(issued_generations[0][i] != issued_generations[1][j]);
        if (issued_generations[0][i] < issued_generations[1][j]) i++;
        else j++;
    }
    puts("wait: independent CPUs reserve disjoint generations in batches without token reuse");
}
#endif
static pthread_barrier_t signal_generation_step;
static struct kernel_task *signal_generation_task;
static void *signal_generation_worker(void *unused)
{
    (void)unused;initialize(42);
    struct kernel_wait_token token;
    forbid_wait_lock=1;
    barrier(&signal_generation_step);
    assert(!kernel_wait_prepare(0,0,1,&token));
    signal_generation_task=&task;
    barrier(&signal_generation_step);
    barrier(&signal_generation_step);
    assert(!kernel_wait_finish(&token));
    barrier(&signal_generation_step);
    barrier(&signal_generation_step);
    assert(!kernel_wait_prepare(0,0,0,&token));
    barrier(&signal_generation_step);
    barrier(&signal_generation_step);
    assert(kernel_wait_record_phase(&task.wait)==KERNEL_WAIT_PREPARED &&
           kernel_wait_record_reason(&task.wait)==KERNEL_WAIT_WOKEN);
    assert(!kernel_wait_finish(&token));
    forbid_wait_lock=0;
    return 0;
}
static void stale_signal_while_domain_busy(void)
{
    assert(!pthread_barrier_init(&signal_generation_step,0,2));
    pthread_t worker;assert(!pthread_create(&worker,0,signal_generation_worker,0));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        barrier(&signal_generation_step);
        barrier(&signal_generation_step);
        struct kernel_wait_record *record=&signal_generation_task->wait;
        struct kernel_wait_token old_signal={signal_generation_task,kernel_wait_signal_generation(record,0)};
        assert(old_signal.generation && old_signal.generation==kernel_wait_record_generation(record));
        /* The owner finishes the sampled interruptible wait while this CPU
         * retains the domain and its old signal token. */
        barrier(&signal_generation_step);
        barrier(&signal_generation_step);
        assert(!kernel_wait_notify_locked(&old_signal,KERNEL_WAIT_SIGNALLED));
        assert(kernel_wait_record_phase(record)==KERNEL_WAIT_FINISHED && !kernel_wait_signal_generation(record,0));
        barrier(&signal_generation_step);
        barrier(&signal_generation_step);
        uint64_t next_generation=kernel_wait_record_generation(record);
        assert(next_generation!=old_signal.generation && !kernel_wait_signal_generation(record,0));
        assert(!kernel_wait_notify_locked(&old_signal,KERNEL_WAIT_SIGNALLED));
        assert(!kernel_wait_notify(&old_signal,KERNEL_WAIT_SIGNALLED));
        assert(kernel_wait_record_generation(record)==next_generation &&
               kernel_wait_record_phase(record)==KERNEL_WAIT_PREPARED &&
               kernel_wait_record_reason(record)==KERNEL_WAIT_WOKEN &&
               !kernel_wait_record_interruptible(record));
        barrier(&signal_generation_step);
    }
    assert(!pthread_join(worker,0));
    signal_generation_task=0;
    assert(!pthread_barrier_destroy(&signal_generation_step));
    puts("wait: domain holder cannot revive its sampled signal token after owner finish and next prepare");
}
static void sleep_intervals(void)
{
    static const struct {
        uint64_t requested, slack, soft, hard;
        enum kernel_wait_wake_reason reason;
    } cases[] = {
        { 20, 50, 20, 70, KERNEL_WAIT_SIGNALLED },
        { 1, 0, 0, 1, KERNEL_WAIT_TIMEOUT },
        { 10, 0, 0, 10, KERNEL_WAIT_TIMEOUT },
        { INT64_MAX - 1, 50, INT64_MAX - 1, INT64_MAX, KERNEL_WAIT_TIMEOUT },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        sleep_conversions = 0;
        sleep_soft = cases[i].soft;
        sleep_hard = cases[i].hard;
        sleep_result = cases[i].reason;
        unsigned before = task.completions;
        enum kernel_wait_wake_reason reason;
        assert(!kernel_wait_sleep_clock(cases[i].requested, cases[i].slack,
                                        &reason, sleep_convert));
        assert(reason == sleep_result && sleep_conversions == 1);
        assert(task.completions == before + (sleep_hard > kernel_wait_backend_time()));
        assert(kernel_wait_record_phase(&task.wait) == KERNEL_WAIT_FINISHED);
        assert(!task.wait.sleep_earliest_ns && !task.wait.deadline && !task.wait.convert_deadline);
    }
    puts("wait: sleep converts the hard deadline once and clears slack after signal or timeout");
}

int main(void)
{
    struct rlimit limit = {0}; assert(!setrlimit(RLIMIT_CORE, &limit));
    initialize(0);
    kernel_wait_domain_init();
    singleton_default_wake();
    singleton_notification();
    independent_wait_registration();
    independent_registration();
    stale_signal_generation();
#if BOAROS_MAX_CPUS > 1
    wait_generation_ranges();
#endif
    if (BOAROS_MAX_CPUS>1) {
        stale_signal_while_domain_busy();
        registration_while_unrelated_locks_busy();
        prepared_notify_while_domain_busy();
        prepared_notify_during_park_check();
        published_notifications();
    }
    owner_failures();
    early_and_multi();
    finish_many();
    if (BOAROS_MAX_CPUS>1) {
        sync_test_irq = 1;
        arbitration(2);
        assert(sync_test_irq == 1);
        sync_test_irq = 0;
        arbitration(4);
        wake_after_switch = 1;
        arbitration(2);
        arbitration(4);
    }
    callback_lifetime();
    retired_cursor_batches();
    close_lifetime();
    pollfree_lifetime();
    singleton_callback_wake();
    event_filtering();
    consuming_readers();
    finish_waits_for_cursor_before_storage_reuse();
    if (BOAROS_MAX_CPUS>1) committed_segments();
    task_segments();
    notification_sequences();
    exclusive_notifications();
    sleep_intervals();
    puts("wait: early wake, stale tokens, multi-queue, borrowed retired cursors and callback lifetime passed");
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
