/* futex/MM/park/sleeping locks use production code; only CPU switching is hosted. */
#include "../../kernel/sched/futex_internal.h"
#include <kernel/mm_backend.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/uaccess.h>
#include <kernel/memory_object.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>

extern _Thread_local uintptr_t sync_test_irq;
extern _Thread_local uint64_t mm_test_context;
void mm_test_attach(unsigned);
void mm_test_bind(struct kernel_mm *);
unsigned mm_test_parked(unsigned);
static unsigned char pool[8 * 1024 * 1024] __attribute__((aligned(16384)));
static struct kernel_mm mm;
static struct kernel_heap *test_heap;
static uint64_t context;
static const uint64_t source = 0x40000, target = 0x41000;
static unsigned opposite_arm, bucket_entered, bucket_waiter;
static unsigned remap_arm, fault_entered, fault_resume;
static unsigned gate_arm, gate_entered, gate_resume, gate_attempted;
static unsigned admission_arm, admission_waited;
static unsigned measure_domain, domain_takes, queue_takes, fast_notification;
static struct kernel_wait_queue *futex_queue;
void futex_test_notifications_init(void);
struct kernel_cpu *futex_test_notification_target(unsigned);
static unsigned notification_probe, notification_sends, notification_seen;
static unsigned private_pin_probe, private_pin_returns;
long futex_test_send_ipi(uint64_t mask, uint64_t base)
{
    assert(notification_probe && mask && !(base & 63U));
    struct kernel_cpu *cpu = kernel_cpu_current();
    for (struct kernel_lock_guard *guard = kernel_io_context_current()->locks;
         guard; guard = guard->previous)
        assert(guard->lock->rank != 26);
    assert(!cpu->raw_locks && !cpu->notification_batch && !sync_test_irq);
    notification_sends++;
    for (unsigned i = 1; i < 4; i++) {
        struct kernel_cpu *target = futex_test_notification_target(i);
        uint64_t slot = target->hardware_id - base;
        if (slot >= 64 || !(mask & (UINT64_C(1) << slot))) continue;
        assert((__atomic_load_n(&target->events,__ATOMIC_ACQUIRE) & 3U) == 3U);
        notification_seen |= 1U << i;
        mask &= ~(UINT64_C(1) << slot);
    }
    assert(!mask);
    return 0;
}
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *, struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock, struct kernel_raw_guard *guard)
{
    if (kernel_cpu_current()->hardware_id == 0 && measure_domain) {
        if(lock==&kernel_wait_domain)domain_takes++;
        if(lock->rank==KERNEL_RAW_RANK_WAIT_QUEUE)queue_takes++;
    }
    __real_kernel_raw_lock_acquire(lock, guard);
}
void __real_kernel_wait_backend_notify(struct kernel_task *, uint32_t);
void __wrap_kernel_wait_backend_notify(struct kernel_task *task, uint32_t reason)
{
    if (fast_notification) {
        assert(kernel_wait_record_phase(&task->wait) == KERNEL_WAIT_COMMITTED);
        assert(!kernel_wait_node_references(&task->default_wait_node) &&
            kernel_wait_record_borrows(&task->wait));
        struct kernel_raw_guard *held=kernel_cpu_current()->raw_locks;
        assert(held && held->lock==&kernel_wait_domain);
        for(;held;held=held->previous)assert(held->lock->rank!=KERNEL_RAW_RANK_WAIT_QUEUE);
    }
    /* Production notification removes the default node before ready publication. */
    kernel_wait_queue_remove(&task->default_wait_node);
    __real_kernel_wait_backend_notify(task, reason);
    if (notification_probe && kernel_cpu_current()->hardware_id == 0) {
        struct kernel_cpu *remote = futex_test_notification_target(1);
        kernel_cpu_notify(remote, 1);
        kernel_cpu_notify(remote, 2);
        assert(!notification_sends && (remote->events & 3U) == 3U);
    }
}

static unsigned vector_pause,vector_paused,vector_resume,vector_fail_alloc;
static unsigned vector_pause_after_park;
enum kernel_scheduler_status __real_kernel_wait_park(const struct kernel_wait_token *,
    enum kernel_wait_wake_reason *);
enum kernel_scheduler_status __wrap_kernel_wait_park(const struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    enum kernel_scheduler_status status = __real_kernel_wait_park(token, reason);
    if (kernel_cpu_current()->hardware_id == 1 &&
        __atomic_exchange_n(&vector_pause_after_park, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&vector_paused, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&vector_resume, __ATOMIC_ACQUIRE)) sched_yield();
    }
    return status;
}
void __real_kernel_mm_unpin_user_page(struct kernel_mm_user_pin *);
void __wrap_kernel_mm_unpin_user_page(struct kernel_mm_user_pin *pin)
{
    if (kernel_cpu_current()->hardware_id==1 && private_pin_probe)
        __atomic_fetch_add(&private_pin_returns,1,__ATOMIC_RELAXED);
    __real_kernel_mm_unpin_user_page(pin);
    struct kernel_task *task=kernel_task_current();
    if(kernel_cpu_current()->hardware_id==1 && task->futex_request &&
       task->futex_request->token.generation && __atomic_exchange_n(&vector_pause,0,__ATOMIC_ACQ_REL)) {
        assert(!kernel_cpu_current()->raw_locks && !kernel_io_context_current()->locks && !kernel_io_context_current()->user_pins);
        __atomic_store_n(&vector_paused,1,__ATOMIC_RELEASE);
        while(!__atomic_load_n(&vector_resume,__ATOMIC_ACQUIRE))sched_yield();
    }
}
enum kernel_heap_status __real_kernel_heap_allocate_zeroed(struct kernel_heap *,size_t,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate_zeroed(struct kernel_heap *heap,size_t n,size_t size,void **out)
{
    if(vector_fail_alloc){vector_fail_alloc=0;return KERNEL_HEAP_STATUS_EMPTY;}
    return __real_kernel_heap_allocate_zeroed(heap,n,size,out);
}
static const uint64_t cold_target = 0x80000;
static struct kernel_memory_object *cold_object;
void __real_kernel_rwlock_write(struct kernel_rwlock *, struct kernel_lock_guard *);
void __wrap_kernel_rwlock_write(struct kernel_rwlock *lock, struct kernel_lock_guard *guard)
{
    if (lock->rank == 25 && kernel_cpu_current()->hardware_id != 2 &&
        __atomic_load_n(&gate_entered, __ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&gate_resume, __ATOMIC_ACQUIRE)) {
        /* Release the real gate so the old path fails an assertion, not a timeout. */
        __atomic_store_n(&gate_attempted, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&gate_resume, 1, __ATOMIC_RELEASE);
    }
    __real_kernel_rwlock_write(lock, guard);
    if (lock->rank == 25 && kernel_cpu_current()->hardware_id == 2 &&
        __atomic_exchange_n(&gate_arm, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&gate_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&gate_resume, __ATOMIC_ACQUIRE)) sched_yield();
    }
    if (lock->rank == 26 && kernel_cpu_current()->hardware_id == 2 &&
        __atomic_exchange_n(&opposite_arm, 0, __ATOMIC_ACQ_REL)) {
        __atomic_store_n(&bucket_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&bucket_waiter, __ATOMIC_ACQUIRE)) sched_yield();
    }
}
enum kernel_scheduler_status __real_kernel_wait_prepare(struct kernel_wait_queue *, uint64_t, int, struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_prepare(struct kernel_wait_queue *queue,
    uint64_t deadline, int interruptible, struct kernel_wait_token *token)
{
    enum kernel_scheduler_status result = __real_kernel_wait_prepare(queue, deadline, interruptible, token);
    if(interruptible)futex_queue=queue;
    if (kernel_cpu_current()->hardware_id == 1 && !interruptible &&
        __atomic_load_n(&admission_arm, __ATOMIC_ACQUIRE)) {
        assert(!kernel_io_context_current()->locks && !kernel_io_context_current()->user_pins);
        __atomic_store_n(&admission_waited, 1, __ATOMIC_RELEASE);
    }
    if (kernel_cpu_current()->hardware_id == 3 && !interruptible &&
        __atomic_load_n(&bucket_entered, __ATOMIC_ACQUIRE)) {
        assert(result == KERNEL_SCHEDULER_STATUS_OK && queue->registrations && token->generation);
        __atomic_store_n(&bucket_waiter, 1, __ATOMIC_RELEASE);
    }
    return result;
}
enum kernel_scheduler_status __real_kernel_wait_node_bind_locked(struct kernel_wait_queue *,struct kernel_wait_node *,const struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_node_bind_locked(struct kernel_wait_queue *queue,struct kernel_wait_node *node,const struct kernel_wait_token *token)
{
    enum kernel_scheduler_status result=__real_kernel_wait_node_bind_locked(queue,node,token);
    if(token->task->futex_request)futex_queue=queue;
    return result;
}
enum kernel_scheduler_status __real_kernel_wait_prepare_node_locked(struct kernel_wait_queue *,
    struct kernel_wait_node *, int, struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_prepare_node_locked(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, int interruptible, struct kernel_wait_token *token)
{
    enum kernel_scheduler_status result = __real_kernel_wait_prepare_node_locked(queue, node,
        interruptible, token);
    if (!result && interruptible) futex_queue = queue;
    return result;
}
enum kernel_memory_object_status __real_kernel_memory_object_prepare_fault(
    struct kernel_memory_object *, uint64_t, uint64_t *, int *, int *);
enum kernel_memory_object_status __wrap_kernel_memory_object_prepare_fault(
    struct kernel_memory_object *object, uint64_t index, uint64_t *page, int *created, int *pending)
{
    enum kernel_memory_object_status result = __real_kernel_memory_object_prepare_fault(
        object, index, page, created, pending);
    if (object == cold_object && kernel_cpu_current()->hardware_id == 2 &&
        __atomic_exchange_n(&remap_arm, 0, __ATOMIC_ACQ_REL)) {
        assert(!result && !kernel_io_context_current()->locks && !kernel_io_context_current()->user_pins);
        __atomic_store_n(&fault_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&fault_resume, __ATOMIC_ACQUIRE)) sched_yield();
    }
    return result;
}
void kernel_console_putc(char c) { fputc(c, stderr); }
void mm_test_unavailable(void) { abort(); }
void mm_test_fence(uint64_t address, int instructions)
{ (void)address; (void)instructions; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
static void *page_access(uint64_t address) { return (void *)(uintptr_t)address; }
static int page_address(const void *pointer, uint64_t *address)
{ *address = (uintptr_t)pointer; return 1; }
int kernel_vfs_node_acquire(struct kernel_vfs_node *node)
{ (void)node; abort(); }
int kernel_vfs_node_release(struct kernel_vfs_node **node)
{ (void)node; abort(); }
uint64_t kernel_time_monotonic_ns(void) { return 1; }
uint64_t kernel_task_timerslack_get(const struct kernel_task *task)
{ (void)task; return 0; }
uint64_t kernel_time_slack_deadline(enum kernel_time_domain domain, uint64_t deadline, uint64_t slack)
{ (void)domain; assert(!slack); return deadline; }
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns, uint64_t *ticks)
{ *ticks = ns; return ns ? KERNEL_TIME_STATUS_OK : KERNEL_TIME_STATUS_DEADLINE_PASSED; }
static uint64_t realtime_offset;
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns, uint64_t *ticks)
{
    uint64_t offset=__atomic_load_n(&realtime_offset,__ATOMIC_ACQUIRE);
    if(ns<=offset+1) {*ticks=1;return KERNEL_TIME_STATUS_DEADLINE_PASSED;}
    *ticks=ns-offset;return KERNEL_TIME_STATUS_OK;
}
uint64_t kernel_time_boot_realtime_offset(void)
{ return __atomic_load_n(&realtime_offset,__ATOMIC_ACQUIRE); }
void kernel_signal_note_futex_timed_restart(struct kernel_task *task, uint64_t address,
    uint32_t operation, uint32_t value, uint64_t deadline, uint32_t bitset)
{ (void)task; (void)address; (void)operation; (void)value; (void)deadline; (void)bitset; abort(); }
void kernel_signal_note_syscall_restart(struct kernel_task *task) { (void)task; }
static void attach(unsigned id)
{
    mm_test_attach(id);
    struct kernel_task *task = kernel_wait_current_task();
    assert(!kernel_mm_acquire(&task->mm, &mm));
    mm_test_bind(&task->mm);
    kernel_cpu_current()->current = task;
    task->cpu = kernel_cpu_current();
    task->files.heap=test_heap;
    mm_test_context = context;
    sync_test_irq = 0;
}
static void detach(void)
{
    struct kernel_task *task = kernel_wait_current_task();
    assert(!kernel_wait_record_borrows(&task->wait) && !task->wait.nodes && !task->futex_request);
    assert(!kernel_io_context_current()->locks && !kernel_io_context_current()->user_pins);
    assert(!kernel_mm_release(&task->mm));
    mm_test_bind(0);
    kernel_cpu_current()->current = 0;
}
static int64_t call(uint64_t a, uint32_t op, uint32_t val, uint64_t count,
                    uint64_t b, uint32_t arg)
{
    enum kernel_scheduler_status status;
    int64_t result = kernel_futex(kernel_wait_current_task(), a, op, val, count, b, arg, &status);
    assert(status == KERNEL_SCHEDULER_STATUS_OK && !sync_test_irq);
    return result;
}
static void put(uint64_t address, uint32_t value)
{ size_t n; assert(!kernel_copy_to_user(&mm, address, &value, sizeof(value), &n) && n == sizeof(value)); }
static uint32_t get(uint64_t address)
{ uint32_t value; size_t n; assert(!kernel_copy_from_user(&mm, &value, address, sizeof(value), &n) && n == sizeof(value)); return value; }
static unsigned encode(unsigned op, unsigned cmp, int arg, int comparison)
{ return op << 28 | cmp << 24 | ((unsigned)arg & 4095) << 12 | ((unsigned)comparison & 4095); }
struct waiter { unsigned id, bitset; uint64_t address; int64_t result; uint32_t expected, operation; uint64_t timeout; };
static void *waiter(void *arg)
{
    struct waiter *w = arg;
    attach(w->id);
    w->result = call(w->address, w->operation ? w->operation : (9 | 128),
        w->expected, w->timeout, 0, w->bitset);
    detach();
    return 0;
}
static void queued(unsigned id, unsigned previous)
{ while (mm_test_parked(id) == previous) sched_yield(); }

static int64_t measured_wake(uint64_t address, unsigned bitset)
{
    domain_takes=queue_takes=0;measure_domain=1;
    int64_t result = call(address, 10 | 128, INT32_MAX, 0, 0, bitset);
    measure_domain = 0;
    return result;
}
static void notification_batch(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    for (unsigned enabled = 0; enabled < 2; enabled++) {
        struct kernel_mutex first, second;
        struct kernel_lock_guard guards[2] = {0};
        kernel_mutex_init(&first, 26, 1); kernel_mutex_init(&second, 26, 2);
        sync_test_irq = enabled;
        kernel_mutex_lock(&first, &guards[0]); kernel_mutex_lock(&second, &guards[1]);
        struct kernel_cpu_notification_batch batch;
        futex_test_notification_target(1)->hardware_id = 125;
        futex_test_notification_target(2)->hardware_id = enabled ? 128 : 127;
        notification_probe = 1; notification_sends = notification_seen = 0;
        kernel_preempt_disable();
        unsigned previous_depth = cpu->preempt_depth;
        kernel_cpu_notification_batch_begin(&batch);
        assert(!sync_test_irq && cpu->notification_batch == &batch);
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            for (unsigned i = 1; i < 3; i++) {
                struct kernel_cpu *remote = futex_test_notification_target(i);
                remote->events = 0;
                kernel_cpu_notify(remote, 1); kernel_cpu_notify(remote, 2);
                kernel_cpu_notify(remote, 1);
                assert(remote->events == 3 && !notification_sends);
            }
        }
        assert(!notification_sends && batch.targets == 6 && !cpu->outbound);
        kernel_lock_release(&guards[1]); kernel_lock_release(&guards[0]);
        assert(!notification_sends);
        kernel_cpu_notification_batch_end(&batch);
        assert(notification_sends == 1 + enabled && notification_seen == 6 && !cpu->outbound &&
            !cpu->notification_batch && !batch.cpu && cpu->preempt_depth == previous_depth &&
            sync_test_irq == enabled);
        kernel_preempt_enable();
        assert(!cpu->preempt_depth);
        notification_probe = 0;
    }
    sync_test_irq = 0;
}
static struct kernel_task synthetic[64];
static struct kernel_futex_entry synthetic_entries[64];
static void synthetic_add(unsigned count, const struct kernel_futex_key *key)
{
    KERNEL_RAW_SCOPE(guard,&futex_queue->lock);
    for (unsigned i = 0; i < count; i++) {
        struct kernel_task *task = &synthetic[i];
        *task = (struct kernel_task){0};
        synthetic_entries[i]=(struct kernel_futex_entry){.key=*key,.bitset=1};
        kernel_wait_record_store(&task->wait,1000+i,KERNEL_WAIT_PREPARED,KERNEL_WAIT_WOKEN);
        task->wait.on_cpu = 1;
        kernel_wait_node_init(&synthetic_entries[i].node, task);
        synthetic_entries[i].node.generation = kernel_wait_record_generation(&task->wait);
        task->wait.nodes = &synthetic_entries[i].node;
        kernel_wait_node_add_locked(futex_queue, &synthetic_entries[i].node);
    }
}
static void synthetic_remove(unsigned count)
{
    KERNEL_RAW_SCOPE(guard,&futex_queue->lock);
    for (unsigned i = 0; i < count; i++) {
        struct kernel_task *task = &synthetic[i];
        kernel_wait_node_remove_locked(&synthetic_entries[i].node);
        assert(!kernel_wait_record_borrows(&task->wait) && !kernel_wait_node_references(&synthetic_entries[i].node) &&
            !synthetic_entries[i].node.borrow_owner);
        *task = (struct kernel_task){0};
    }
    assert(!futex_queue->head && !futex_queue->registrations && !futex_queue->borrows);
}
static void wait_priority_snapshot(void)
{
    struct kernel_task *task=kernel_wait_current_task();
    measure_domain=1;domain_takes=0;
    assert(!futex_wait_priority(task) && !domain_takes);
    task->scheduling.priority=30;
    assert(futex_wait_priority(task)==30 && domain_takes==1);
    /* PI提升改变实际优先级，普通futex的登记仍使用基础优先级。 */
    task->pi_base_priority=1;
    assert(!futex_wait_priority(task) && domain_takes==2);
    task->pi_base_priority=11;
    assert(futex_wait_priority(task)==10 && domain_takes==3);
    task->pi_base_priority=0;task->scheduling.priority=0;
    measure_domain=0;
}

static void wake_batches(void)
{
    assert(measured_wake(source,1)==0 && !domain_takes && !queue_takes);
    put(source, 0);
    struct waiter w = {1, 1, source, -99, 0, 0, 0};
    unsigned before = mm_test_parked(1); pthread_t worker;
    assert(!pthread_create(&worker, 0, waiter, &w)); queued(1, before);
    struct kernel_futex_key key;
    assert(!kernel_mm_prepare_futex(&mm, &source, 1, 0, 0, 0, &key, 0));
    assert(futex_queue && futex_queue->registrations == 1);
    synthetic_add(3, &key);
    /* Only the real COMMITTED waiter needs the scheduler domain; collision
     * and mask filtering stay in the queue, and PREPARED notification uses CAS. */
    synthetic_entries[0].key.offset += 4096 + 4;
    synthetic_entries[1].bitset = 2;
    fast_notification = 1;
    notification_probe = 1; notification_sends = notification_seen = 0;
    futex_test_notification_target(1)->events = 0;
    assert(measured_wake(source,1)==2 && domain_takes==1 && queue_takes==1);
    assert(notification_sends == 1 && notification_seen == 2 &&
        !kernel_cpu_current()->notification_batch && !kernel_cpu_current()->outbound &&
        !kernel_cpu_current()->preempt_depth);
    notification_probe = 0;
    fast_notification = 0;
    assert(kernel_wait_record_phase(&synthetic[0].wait) == KERNEL_WAIT_PREPARED &&
        kernel_wait_record_phase(&synthetic[1].wait) == KERNEL_WAIT_PREPARED &&
        kernel_wait_record_phase(&synthetic[2].wait) == KERNEL_WAIT_NOTIFIED);
    assert(!pthread_join(worker, 0) && w.result == 0);
    assert(measured_wake(source+4096+4,1)==1 && !domain_takes && queue_takes==1);
    assert(measured_wake(source,2)==1 && !domain_takes && queue_takes==1);
    assert(measured_wake(source,3)==0 && !domain_takes && !queue_takes);
    synthetic_remove(3);
    /* More than sixteen registrations retain the borrowed cursor path. */
    synthetic_add(17, &key);
    assert(measured_wake(source,1)==17 && !domain_takes && queue_takes>1);
    for (unsigned i = 0; i < 17; i++)
        assert(kernel_wait_record_phase(&synthetic[i].wait) == KERNEL_WAIT_NOTIFIED);
    synthetic_remove(17);
    /* Timeout notification does not dequeue a still-running waiter. A real
     * wake before unqueue must consume this entry and report its wake count. */
    synthetic_add(1, &key);
    kernel_wait_record_store(&synthetic[0].wait,1000,KERNEL_WAIT_NOTIFIED,KERNEL_WAIT_TIMEOUT);
    assert(measured_wake(source, 1) == 1);
    synthetic_remove(1);
    synthetic_add(1,&key);
    kernel_wait_record_store(&synthetic[0].wait,1000,KERNEL_WAIT_NOTIFIED,KERNEL_WAIT_TIMEOUT);
    assert(call(source,3|128,0,1,target,0)==1);
    assert(call(target,1|128,1,0,0,0)==1);
    synthetic_remove(1);
}

static void wake_colliding_bucket(void)
{
    uint64_t other=source+1024;
    struct kernel_futex_key key,target_key;
    assert(!kernel_mm_prepare_futex(&mm,&other,1,0,0,0,&key,0));
    assert(!kernel_mm_prepare_futex(&mm,&source,1,0,0,0,&target_key,0));
    assert(futex_bucket(&key)==futex_bucket(&target_key));
    put(other,0);
    struct waiter w={1,1,other,-99,0,0,0};
    unsigned before=mm_test_parked(1);
    pthread_t worker;
    assert(!pthread_create(&worker,0,waiter,&w));queued(1,before);
    synthetic_add(64,&key);
    assert(measured_wake(source,1)==0 && !queue_takes && !domain_takes);
    assert(measured_wake(other,1)==65);
    assert(!pthread_join(worker,0) && w.result==0);
    synthetic_remove(64);
}

static void requeue_priority(void)
{
    uint64_t other=source+1024;
    put(source,0);
    put(other,0);
    struct waiter waiters[]={{1,1,other,-99,0,0,0},{2,1,source,-99,0,0,0}};
    pthread_t workers[2];
    for (unsigned i=0;i<2;i++) {
        unsigned before=mm_test_parked(waiters[i].id);
        assert(!pthread_create(&workers[i],0,waiter,&waiters[i]));
        queued(waiters[i].id,before);
    }
    struct kernel_futex_key key;
    assert(!kernel_mm_prepare_futex(&mm,&source,1,0,0,0,&key,0));
    synthetic_add(1,&key);
    synthetic_entries[0].priority=30;
    assert(call(source,3|128,0,2,other,0)==2);
    assert(call(other,1|128,1,0,0,0)==1);
    assert(kernel_wait_record_phase(&synthetic[0].wait)==KERNEL_WAIT_NOTIFIED);
    assert(measured_wake(other,1)==2);
    for (unsigned i=0;i<2;i++) assert(!pthread_join(workers[i],0) && !waiters[i].result);
    synthetic_remove(1);
}
static void operations(void)
{
    /* The old implementation returns ENOSYS for both commands. */
    assert(call(source, 4 | 128, 0, 0, target, 1) == -KERNEL_EAGAIN);
    assert(call(source, 4 | 128, 0, 0, target, 0) == 0);
    put(target, 0);
    assert(call(source, 5 | 128, 0, 0, target, encode(1, 0, 7, 0)) == 0);
    assert(get(target) == 7);
    const unsigned ops[] = {0, 1, 2, 3, 4, 8, 9};
    const uint32_t expected[] = {0xfffffffd, 0xfffffffa, 0xfffffffb, 2, 0xfffffffd, 0x80000000, 0};
    const int args[] = {-3, -3, 1, -3, -1, 31, -1};
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        assert(call(source, 5 | 128, 0, 0, target, encode(ops[i], 2, args[i], 0)) == 0);
        assert(get(target) == expected[i]);
    }
    put(target, 17);
    assert(call(source, 5 | 128, 0, 0, target, encode(7, 0, 0, 0)) == -KERNEL_ENOSYS && get(target) == 17);
    assert(call(source, 5 | 128, 0, 0, target, encode(0, 7, 3, 0)) == -KERNEL_ENOSYS && get(target) == 3);
    assert(call(source, 3 | 128, 0, UINT64_C(0x100000000), target, 0) == 0);
    assert(call(source, 4 | 128, 0, UINT64_C(0x100000000), target, 0) == 0);
    assert(call(source, 4 | 128, 0, UINT32_MAX, target, 0) == -KERNEL_EINVAL);
    assert(call(source, 3 | 128, 0, 0, source, 0) == 0);
    assert(call(source, 4 | 128, 0, 0, source, 0) == 0);
    assert(call(8, 1 | 128, 1, 0, 0, 0) == 0);
    assert(call(8, 1, 1, 0, 0, 0) == -KERNEL_EFAULT);
}
static void *hold_mm_gate(void *unused)
{
    (void)unused; attach(2);
    struct kernel_vma vma;
    assert(!kernel_mm_vma_lookup(&kernel_wait_current_task()->mm, source, &vma));
    detach(); return 0;
}
static void private_with_mm_gate_busy(void)
{
    put(source, 0); put(target, 0);
    gate_entered = gate_resume = gate_attempted = 0; gate_arm = 1;
    pthread_t holder, waiting;
    assert(!pthread_create(&holder, 0, hold_mm_gate, 0));
    while (!__atomic_load_n(&gate_entered, __ATOMIC_ACQUIRE)) sched_yield();
    assert(call(8, 1 | 128, 1, 0, 0, 0) == 0);
    assert(!gate_attempted && !gate_resume);
    assert(call(source, 3 | 128, 0, 1, 8, 0) == 0);
    assert(call(source, 4 | 128, 0, 1, target, 0) == 0);
    assert(call(source, 5 | 128, 0, 0, target, encode(1, 0, 1, 0)) == 0);
    assert(call(source, 0 | 128, 1, 0, 0, 0) == -KERNEL_EAGAIN);
    struct waiter w = {1, 1, source, -99, 0, 0, 0};
    unsigned before = mm_test_parked(1);
    private_pin_probe=1;private_pin_returns=0;
    assert(!pthread_create(&waiting, 0, waiter, &w)); queued(1, before);
    assert(call(source, 1 | 128, 1, 0, 0, 0) == 1);
    assert(!pthread_join(waiting, 0) && w.result == 0);
    private_pin_probe=0;assert(!private_pin_returns);
    assert(!gate_attempted && !gate_resume);
    __atomic_store_n(&gate_resume, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(holder, 0)); gate_entered = 0;
    assert(get(target) == 1);
}
static void private_access(void)
{
    const uint64_t address = 0xc0000;
    uint64_t out;
    assert(call(address, 0 | 128, 1, 0, 0, 0) == -KERNEL_EFAULT);
    assert(call(source, 4 | 128, 0, 0, target + 1, 0) == -KERNEL_EINVAL);
    assert(call(source, 3 | 128, 0, 0, ARCH_MMU_USER_LIMIT, 0) == -KERNEL_EFAULT);
    assert(!kernel_mm_mmap_anonymous(&mm, address, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &out));
    /* Cold READ and WRITE use the real resolver before borrowing the page. */
    assert(call(address, 0 | 128, 1, 0, 0, 0) == -KERNEL_EAGAIN);
    assert(call(source, 5 | 128, 0, 0, address, encode(1, 0, 3, 0)) == 0);
    assert(get(address) == 3);
    struct kernel_mm child = {0};
    assert(!kernel_mm_fork(&child, &mm));
    assert(call(source, 5 | 128, 0, 0, address, encode(1, 0, 1, 3)) == 0);
    uint32_t copied; size_t bytes;
    assert(get(address) == 4 && !kernel_copy_from_user(&child, &copied, address,
        sizeof(copied), &bytes) && bytes == sizeof(copied) && copied == 3);
    assert(!kernel_mm_release(&child));
    assert(!kernel_mm_mprotect(&mm, address, BOAROS_PAGE_SIZE, KERNEL_MM_READ));
    assert(call(address, 0 | 128, 3, 0, 0, 0) == -KERNEL_EAGAIN);
    assert(call(source, 5 | 128, 0, 0, address, encode(1, 0, 1, 0)) == -KERNEL_EFAULT);
    assert(get(address) == 4);
    assert(!kernel_mm_mprotect(&mm, address, BOAROS_PAGE_SIZE, 0));
    assert(call(address, 0 | 128, 3, 0, 0, 0) == -KERNEL_EFAULT);
    assert(call(address, 1 | 128, 1, 0, 0, 0) == 0);
    assert(!kernel_mm_munmap(&mm, address, BOAROS_PAGE_SIZE));
}
static void *revoke_private_read(void *unused)
{
    (void)unused; attach(2);
    assert(!kernel_mm_mprotect(&kernel_wait_current_task()->mm,
        source, BOAROS_PAGE_SIZE, 0));
    detach(); return 0;
}
static void private_admission(void)
{
    put(source, 0);
    struct kernel_mm_user_pin held = {0};
    assert(!kernel_mm_pin_user_page(&mm, source, KERNEL_MM_READ, &held));
    unsigned before_edit = mm_test_parked(2), before_read = mm_test_parked(1);
    pthread_t edit, read;
    assert(!pthread_create(&edit, 0, revoke_private_read, 0)); queued(2, before_edit);
    struct waiter w = {1, 1, source, -99, 1, 0, 0};
    admission_waited = 0; admission_arm = 1;
    assert(!pthread_create(&read, 0, waiter, &w)); queued(1, before_read);
    assert(__atomic_load_n(&admission_waited, __ATOMIC_ACQUIRE));
    kernel_mm_unpin_user_page(&held);
    assert(!pthread_join(edit, 0) && !pthread_join(read, 0));
    assert(w.result == -KERNEL_EFAULT); admission_arm = 0;
    assert(!kernel_mm_mprotect(&mm, source, BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_WRITE));
}
static void comparisons(void)
{
    for (unsigned cmp = 0; cmp < 6; cmp++) for (int value = -1; value <= 1; value++) {
        put(target, (uint32_t)value);
        struct waiter w = {.id = 1, .bitset = 1, .address = target, .result = -99, .expected = (uint32_t)value};
        unsigned before = mm_test_parked(1); pthread_t worker;
        assert(!pthread_create(&worker, 0, waiter, &w)); queued(1, before);
        int expected = cmp == 0 ? value == 0 : cmp == 1 ? value != 0 :
                       cmp == 2 ? value < 0 : cmp == 3 ? value <= 0 :
                       cmp == 4 ? value > 0 : value >= 0;
        int check_notification = cmp == 0 && value == 0;
        if (check_notification) {
            notification_probe = 1; notification_sends = notification_seen = 0;
            futex_test_notification_target(1)->events = 0;
        }
        int64_t result = call(source, 5 | 128, 1, 1, target, encode(1, cmp, 0, 0));
        if (check_notification) {
            assert(notification_sends == 1 && notification_seen == 2 &&
                !kernel_cpu_current()->notification_batch && !kernel_cpu_current()->outbound);
            notification_probe = 0;
        }
        if (result != expected) fprintf(stderr, "comparison %u old=%d result=%lld expected=%d\n", cmp, value, (long long)result, expected);
        assert(result == expected && get(target) == (uint32_t)value);
        if (!expected) assert(call(target, 1 | 128, 1, 0, 0, 0) == 1);
        assert(!pthread_join(worker, 0) && w.result == 0);
    }
}
static void requeue(uint64_t destination)
{
    put(source, 0); put(target, 0);
    struct waiter a = {1, 1, source, -99, 0, 0, 0}, b = {2, 2, source, -99, 0, 0, 0};
    unsigned before_a = mm_test_parked(1), before_b = mm_test_parked(2);
    pthread_t x, y;
    assert(!pthread_create(&x, 0, waiter, &a)); queued(1, before_a);
    assert(!pthread_create(&y, 0, waiter, &b)); queued(2, before_b);
    assert(call(source, 3 | 128, 0, INT32_MAX, source, 0) == 2);
    assert(call(source, 4 | 128, 0, 2, target, 1) == -KERNEL_EAGAIN);
    assert(call(source, 4 | 128, 0, 2, destination, 0) == 2);
    assert(call(source, 1 | 128, 2, 0, 0, 0) == 0);
    assert(call(destination, 10 | 128, 2, 0, 0, 1) == 1);
    assert(!pthread_join(x, 0) && a.result == 0);
    assert(call(destination, 10 | 128, 2, 0, 0, 2) == 1);
    assert(!pthread_join(y, 0) && b.result == 0);
}
struct mover { unsigned id; uint64_t from, to; int64_t result; };
static void *mover(void *argument)
{
    struct mover *m = argument; attach(m->id);
    if (m->id == 3) while (!__atomic_load_n(&bucket_entered, __ATOMIC_ACQUIRE)) sched_yield();
    m->result = call(m->from, 3 | 128, 0, 1, m->to, 0);
    detach(); return 0;
}
static void opposite(uint64_t destination)
{
    put(source, 0);
    struct waiter w = {1, 1, source, -99, 0, 0, 0};
    unsigned before = mm_test_parked(1); pthread_t wait_thread, first, second;
    assert(!pthread_create(&wait_thread, 0, waiter, &w)); queued(1, before);
    bucket_entered = bucket_waiter = 0; opposite_arm = 1;
    struct mover a = {2, source, destination, -99}, b = {3, destination, source, -99};
    assert(!pthread_create(&first, 0, mover, &a) && !pthread_create(&second, 0, mover, &b));
    assert(!pthread_join(first, 0) && !pthread_join(second, 0));
    assert(a.result == 1 && b.result == 1 && bucket_waiter);
    assert(call(destination, 1 | 128, 1, 0, 0, 0) == 0);
    assert(call(source, 1 | 128, 1, 0, 0, 0) == 1);
    assert(!pthread_join(wait_thread, 0) && w.result == 0);
    bucket_entered = 0;
}
static uint64_t old_identity;
static void *prepare_after_remap(void *unused)
{
    (void)unused; attach(2);
    struct kernel_futex_key keys[2]; struct kernel_mm_user_pin pin = {0};
    uint64_t addresses[2] = {source, cold_target};
    assert(!kernel_mm_prepare_futex(&kernel_wait_current_task()->mm,
        addresses, 2, 1, 0, KERNEL_MM_READ, keys, &pin));
    assert(keys[0].identity != old_identity && keys[0].kind == KERNEL_FUTEX_KEY_SHARED_MEMORY);
    uint32_t *word = (uint32_t *)((unsigned char *)pin.page + (source & BOAROS_PAGE_MASK));
    assert(__atomic_load_n(word, __ATOMIC_ACQUIRE) == UINT32_C(0x44556677));
    kernel_mm_unpin_user_page(&pin);
    for (unsigned i = 0; i < 2; i++) kernel_memory_object_release(&keys[i].shared_object);
    detach(); return 0;
}
static void coherent_remap(void)
{
    uint64_t out;
    assert(!kernel_mm_mmap_anonymous(&mm, source, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED | KERNEL_MM_MAP_SHARED, &out));
    put(source, 0);
    struct kernel_futex_key old;
    assert(!kernel_mm_prepare_futex(&mm, &source, 1, 1, 0, 0, &old, 0));
    old_identity = old.identity;
    assert(!kernel_mm_mmap_anonymous(&mm, cold_target, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED | KERNEL_MM_MAP_SHARED, &out));
    struct kernel_vma vma;
    assert(!kernel_mm_vma_lookup(&mm, cold_target, &vma)); cold_object = vma.backing;
    remap_arm = 1; fault_entered = fault_resume = 0;
    pthread_t worker; assert(!pthread_create(&worker, 0, prepare_after_remap, 0));
    while (!__atomic_load_n(&fault_entered, __ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_mm_munmap(&mm, source, BOAROS_PAGE_SIZE));
    assert(!kernel_mm_mmap_anonymous(&mm, source, BOAROS_PAGE_SIZE,
        KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED | KERNEL_MM_MAP_SHARED, &out));
    put(source, UINT32_C(0x44556677));
    __atomic_store_n(&fault_resume, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(worker, 0));
    kernel_memory_object_release(&old.shared_object);
}
static void shared_wake(void)
{
    /* coherent_remap left source backed by a shared object. */
    put(source, 0);
    struct waiter w = {.id = 1, .bitset = 1, .address = source,
        .result = -99, .operation = 9};
    unsigned before = mm_test_parked(1); pthread_t worker;
    assert(!pthread_create(&worker, 0, waiter, &w)); queued(1, before);
    fast_notification = 1;
    assert(call(source, 10, 1, 0, 0, 1) == 1);
    fast_notification = 0;
    assert(!pthread_join(worker, 0) && w.result == 0);
    assert(!futex_queue->borrows && !futex_queue->registrations);
}
static void partial_requeue_backing(void)
{
    put(source,0);put(cold_target,0);
    struct waiter w={.id=1,.bitset=1,.address=source,.result=-99,.operation=9};
    unsigned before=mm_test_parked(1);pthread_t thread;
    assert(!pthread_create(&thread,0,waiter,&w));queued(1,before);
    struct kernel_futex_key key;
    assert(!kernel_mm_prepare_futex(&mm,&source,1,1,0,0,&key,0));
    synthetic_add(1,&key);synthetic_entries[0].kind=FUTEX_ENTRY_REQUEUE_PI;
    assert(call(source,3,0,2,cold_target,0)==-KERNEL_EINVAL);
    synthetic_remove(1);futex_key_release(&key);
    assert(call(cold_target,1,1,0,0,0)==1);
    assert(!pthread_join(thread,0)&&w.result==0);
}
extern int64_t kernel_futex_waitv(struct kernel_task *,uint64_t,unsigned,unsigned,uint64_t,int,
    enum kernel_scheduler_status *);
static int64_t vector_call(uint64_t address,unsigned count,unsigned flags,uint64_t timeout,int clock)
{
    enum kernel_scheduler_status status=KERNEL_SCHEDULER_STATUS_OK;
    int64_t r=kernel_futex_waitv(kernel_task_current(),address,count,flags,timeout,clock,&status);
    assert(!status);return r;
}
struct vector_user {uint64_t value,address;uint32_t flags,reserved;};
static const uint64_t vector_address=0x40400;
static void vector_set(struct vector_user *items,unsigned n)
{size_t copied;assert(!kernel_copy_to_user(&mm,vector_address,items,n*sizeof(*items),&copied)&&copied==n*sizeof(*items));}
struct vector_actor {unsigned count;int64_t result;uint64_t timeout;int clock;};
static void *vector_waiter(void *arg)
{
    struct vector_actor *v=arg;attach(1);v->result=vector_call(vector_address,v->count,0,v->timeout,v->clock);detach();return 0;
}
static void waitv_cases(void)
{
    assert(vector_call(source,0,0,0,0)==-KERNEL_EINVAL);
    assert(vector_call(source,129,0,0,0)==-KERNEL_EINVAL);
    assert(vector_call(0,1,0,0,0)==-KERNEL_EINVAL);
    assert(vector_call(source,1,1,0,0)==-KERNEL_EINVAL);
    assert(vector_call(8,1,0,0,0)==-KERNEL_EFAULT);
    struct vector_user items[128];
    put(source,7);put(target,7);
    for(unsigned i=0;i<128;i++)items[i]=(struct vector_user){.value=8,.address=source,.flags=130};
    vector_set(items,128);
    assert(vector_call(vector_address,1,0,0,999)==-KERNEL_EAGAIN);
    assert(vector_call(vector_address,128,0,0,999)==-KERNEL_EAGAIN);
    items[1].address=source+1;vector_set(items,2);
    assert(vector_call(vector_address,2,0,0,1)==-KERNEL_EINVAL);
    items[1].address=8;items[1].flags=2;vector_set(items,2);
    assert(vector_call(vector_address,2,0,0,1)==-KERNEL_EFAULT);
    items[0].value=UINT64_C(1)<<32;vector_set(items,1);
    assert(vector_call(vector_address,1,0,0,1)==-KERNEL_EINVAL);
    items[0].value=7;items[0].flags=134;vector_set(items,1);
    assert(vector_call(vector_address,1,0,0,1)==-KERNEL_EOPNOTSUPP);
    for(unsigned round=0;round<3;round++) {
        unsigned n=round==2?128:8;
        for(unsigned i=0;i<n;i++)items[i]=(struct vector_user){.value=7,.address=source,.flags=130};
        vector_set(items,n);struct vector_actor v={.count=n,.result=-99};
        unsigned before=mm_test_parked(1);pthread_t thread;
        assert(!pthread_create(&thread,0,vector_waiter,&v));queued(1,before);
        if(round==1) {
            assert(call(source,4|128,0,n,target,7)==n);
            assert(call(source,1|128,n,0,0,0)==0);
            assert(call(target,1|128,n,0,0,0)==n);
        } else {
            int64_t n_wake=call(source,1|128,n,0,0,0);
            assert(n_wake>=1 && n_wake<=n);
            if(n==8)assert(n_wake==8);
        }
        assert(!pthread_join(thread,0)&&v.result>=0&&v.result<n);
    }
    items[0]=(struct vector_user){.value=7,.address=source,.flags=130};
    items[1]=(struct vector_user){.value=8,.address=target,.flags=130};
    vector_set(items,2);
    vector_pause=1;vector_paused=vector_resume=0;
    struct vector_actor race={.count=2,.result=-99};pthread_t worker;
    assert(!pthread_create(&worker,0,vector_waiter,&race));
    while(!__atomic_load_n(&vector_paused,__ATOMIC_ACQUIRE))sched_yield();
    assert(call(source,1|128,1,0,0,0)==1);
    __atomic_store_n(&vector_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(worker,0)&&race.result==0);
    items[1].value=7;
    vector_set(items,2);
    race=(struct vector_actor){.count=2,.result=-99};
    vector_pause_after_park=1;
    vector_paused=vector_resume=0;
    unsigned before=mm_test_parked(1);
    assert(!pthread_create(&worker,0,vector_waiter,&race));queued(1,before);
    assert(call(target,1|128,1,0,0,0)==1);
    while(!__atomic_load_n(&vector_paused,__ATOMIC_ACQUIRE))sched_yield();
    assert(call(source,1|128,1,0,0,0)==1);
    __atomic_store_n(&vector_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(worker,0)&&race.result==0);
    vector_fail_alloc=1;
    assert(vector_call(vector_address,2,0,0,1)==-KERNEL_ENOMEM && !kernel_task_current()->futex_request);
    uint64_t fresh;
    assert(!kernel_mm_mmap_anonymous(&mm,0x180000,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&fresh));
    items[1]=(struct vector_user){.value=0,.address=fresh,.flags=130};vector_set(items,2);
    race=(struct vector_actor){.count=2,.result=-99};before=mm_test_parked(1);
    assert(!pthread_create(&worker,0,vector_waiter,&race));queued(1,before);
    assert(call(fresh,1|128,1,0,0,0)==1);
    assert(!pthread_join(worker,0)&&race.result==1);
    assert(!kernel_mm_munmap(&mm,fresh,BOAROS_PAGE_SIZE));
    assert(!kernel_mm_mmap_anonymous(&mm,0x180000,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&fresh));put(fresh,0);
    items[0]=(struct vector_user){.value=7,.address=source,.flags=130};
    items[1]=(struct vector_user){.value=0,.address=fresh,.flags=2};vector_set(items,2);
    race=(struct vector_actor){.count=2,.result=-99};before=mm_test_parked(1);
    assert(!pthread_create(&worker,0,vector_waiter,&race));queued(1,before);
    assert(call(fresh,1,1,0,0,0)==1);
    assert(!pthread_join(worker,0)&&race.result==1);
    assert(!kernel_mm_munmap(&mm,fresh,BOAROS_PAGE_SIZE));
    put(source,0);put(target,0);
    puts("waitv ABI, full-key precedence, duplicate wake count, vector requeue and128 owners PASS");
}
/* Hosted clock changes here exercise PREPARED -> COMMITTED conversion only.
 * The production scheduler's retiming of already committed waits is tested in
 * the guest; this model has no timer interrupt/deadline AVL. */
static void realtime_prepared_cases(void)
{
    const uint64_t timeout_address=source+512;
    struct {int64_t seconds,nanoseconds;} expiry={0,100};size_t copied;
    assert(!kernel_copy_to_user(&mm,timeout_address,&expiry,sizeof(expiry),&copied) && copied==sizeof(expiry));
    put(source,0);
    for(unsigned vector=0;vector<2;vector++)for(unsigned backward=0;backward<2;backward++) {
        struct waiter w={.id=1,.bitset=1,.address=source,.result=-99,.operation=9|256,
            .timeout=timeout_address};
        struct vector_actor v={.count=1,.result=-99,.timeout=timeout_address,.clock=0};
        if(vector) {
            struct vector_user item={.value=0,.address=source,.flags=2};
            vector_set(&item,1);
        }
        __atomic_store_n(&realtime_offset,backward?200:0,__ATOMIC_RELEASE);
        vector_pause=1;vector_paused=vector_resume=0;
        unsigned before=mm_test_parked(1);pthread_t worker;
        assert(!pthread_create(&worker,0,vector?vector_waiter:waiter,vector?(void *)&v:(void *)&w));
        while(!__atomic_load_n(&vector_paused,__ATOMIC_ACQUIRE))sched_yield();
        assert(futex_queue && futex_queue->head &&
            futex_queue->head->task->wait.clock_deadline==100 &&
            kernel_wait_record_phase(&futex_queue->head->task->wait)==KERNEL_WAIT_PREPARED);
        __atomic_store_n(&realtime_offset,backward?0:200,__ATOMIC_RELEASE);
        __atomic_store_n(&vector_resume,1,__ATOMIC_RELEASE);
        if(backward) {queued(1,before);assert(call(source,1,1,0,0,0)==1);}
        assert(!pthread_join(worker,0));
        assert((vector?v.result:w.result)==(backward?0:-KERNEL_ETIMEDOUT));
    }
    __atomic_store_n(&realtime_offset,0,__ATOMIC_RELEASE);
    puts("futex BITSET/waitv preserve wall deadlines across forward/backward prepared waits PASS");
}
int main(void)
{
    struct physical_page_allocator allocator = {0};
    struct boot_memory_layout layout = {.usable_count = 1};
    struct arch_mmu_page_table table = {0}; struct arch_mmu_user_space space = {0};
    struct kernel_heap heap = {0};
    mm_test_attach(0);
    futex_test_notifications_init();
    kernel_futex_init();
    layout.usable[0].base = (uintptr_t)pool; layout.usable[0].size = sizeof(pool);
    assert(!physical_page_allocator_init(&allocator, &layout));
    assert(!physical_page_allocator_bind_access(&allocator, page_access));
    assert(!physical_page_allocator_finalize(&allocator));
    assert(!kernel_heap_init(&heap, &allocator, page_address));
    assert(!riscv_sv39_page_table_init(&table, &allocator)); table.state = ARCH_MMU_STATE_ACTIVE;
    uint64_t baseline = physical_page_available(&allocator), out;
    assert(!arch_mmu_user_space_init(&space, &allocator, &table));
    assert(!kernel_mm_create(&mm, &space) && !kernel_mm_vma_enable(&mm, &heap));
    assert(!kernel_mm_brk_initialize(&mm, 0x10000, 0x20000));
    assert(!kernel_mm_context(&mm, &context)); mm_test_context = context;
    assert(!kernel_mm_mmap_anonymous(&mm, source, 2 * BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_WRITE, KERNEL_MM_MAP_FIXED, &out));
    test_heap=&heap;
    attach(0);
    wait_priority_snapshot();
    waitv_cases();
    realtime_prepared_cases();
    notification_batch();
    wake_batches(); wake_colliding_bucket(); requeue_priority(); operations(); private_with_mm_gate_busy(); private_access(); private_admission();
    requeue(target); requeue(source + 1024); requeue(source + 4096 + 4); comparisons();
    opposite(target); opposite(source + 1024); coherent_remap(); shared_wake();partial_requeue_backing();
    detach(); mm_test_context = 0;
    assert(!kernel_mm_release(&mm));
    assert(physical_page_available(&allocator) == baseline && !physical_page_allocator_audit(&allocator));
    puts("futex native operations, gate-independent private keys/pins, queue/domain wake ownership and batches, post-bucket IPI/IRQ ownership, admission/COW, requeue/bitset, coherent remap and owners PASS");
}

/* 此fixture验证普通等待键、重排与MM交接；PI对象由独立优先级及客机用例验证。 */
struct futex_bucket;
int futex_pi_conflict_locked(struct futex_bucket *bucket,const struct kernel_futex_key *key)
{ (void)bucket;(void)key;abort(); }
int64_t kernel_futex_pi(struct kernel_task *task,uint64_t address,uint32_t operation,uint64_t timeout,enum kernel_scheduler_status *status)
{ (void)task;(void)address;(void)operation;(void)timeout;(void)status;abort(); }

int64_t kernel_futex_wait_requeue_pi(struct kernel_task *t,uint64_t a,uint32_t o,uint32_t v,uint64_t d,uint64_t b,enum kernel_scheduler_status *s)
{(void)t;(void)a;(void)o;(void)v;(void)d;(void)b;(void)s;abort();}
int64_t kernel_futex_cmp_requeue_pi(struct kernel_task *t,uint64_t a,uint32_t o,uint32_t w,uint32_t n,uint64_t b,uint32_t v,enum kernel_scheduler_status *s)
{(void)t;(void)a;(void)o;(void)w;(void)n;(void)b;(void)v;(void)s;abort();}
