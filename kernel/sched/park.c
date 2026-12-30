#include <kernel/time.h>
#include <kernel/wait_internal.h>
#include <kernel/irq.h>
#if BOAROS_USER_SMP
#include <kernel/task_state.h>
#include <arch/timer.h>
#endif
#include <string.h>

/* The multicore scheduler already exposes the task layout here. Keep
 * the opaque backend for configurations with a separate task model. */
static inline struct kernel_wait_record *wait_record(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    return &task->wait;
#else
    return kernel_wait_record_of(task);
#endif
}
static inline struct kernel_wait_node *default_node(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    return &task->default_wait_node;
#else
    return kernel_wait_default_node(task);
#endif
}

struct kernel_raw_lock kernel_wait_domain __attribute__((section(".bss.scheduler.wait")));
#if BOAROS_MAX_CPUS > 1
_Static_assert(__atomic_always_lock_free(8, 0), "wait states require inline 64-bit atomics");
#endif
/* 不重复的代次覆盖任务页复用，旧token不能命中同地址的新owner。 */
static uint64_t wait_generation;
#if BOAROS_MAX_CPUS > 1
static __attribute__((noinline)) uint64_t refill_wait_generations(struct kernel_cpu *cpu)
{
    enum { BATCH = 64 };
    uint64_t previous = __atomic_load_n(&wait_generation, __ATOMIC_RELAXED);
    uint64_t end;
    do {
        uint64_t remaining = KERNEL_WAIT_GENERATION_MAX - previous;
        if (!remaining) return 0;
        end = previous + (remaining < BATCH ? remaining : BATCH);
    } while (!__atomic_compare_exchange_n(&wait_generation, &previous, end, 0,
                __ATOMIC_RELAXED, __ATOMIC_RELAXED));
    cpu->wait_generation_end = end;
    cpu->wait_generation = previous + 1;
    return cpu->wait_generation;
}
#endif

void kernel_wait_domain_init(void)
{ kernel_raw_lock_init(&kernel_wait_domain, KERNEL_RAW_RANK_SCHEDULER); }
void kernel_wait_record_init(struct kernel_wait_record *record)
{ *record = (struct kernel_wait_record){0}; }
void kernel_wait_queue_init(struct kernel_wait_queue *queue)
{
    if (!queue) return;
    *queue=(struct kernel_wait_queue){.initialized=KERNEL_WAIT_QUEUE_INITIALIZED};
    kernel_raw_lock_init(&queue->lock,KERNEL_RAW_RANK_WAIT_QUEUE);
}
void kernel_wait_node_init(struct kernel_wait_node *node, struct kernel_task *task)
{ if (node) *node = (struct kernel_wait_node){ .task = task }; }
void kernel_wait_node_init_callback(struct kernel_wait_node *node,
    kernel_wait_callback_fn callback, void *context)
{ if (node) *node = (struct kernel_wait_node){ .callback = callback, .context = context }; }

static void queue_shape(const struct kernel_wait_queue *queue)
{
    if (queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED || queue->closed > 1 ||
        (!!queue->head != !!queue->tail) ||
        (!!__atomic_load_n(&queue->registrations,__ATOMIC_RELAXED) != !!queue->head) ||
        (queue->head && queue->head->previous) || (queue->tail && queue->tail->next))
        __builtin_trap();
}

static inline void publish_references(struct kernel_wait_node *node,uint32_t references)
{
#if BOAROS_MAX_CPUS > 1
    __atomic_store_n(&node->references,references,__ATOMIC_RELEASE);
#else
    node->references=references;
#endif
}
static inline void publish_queue(struct kernel_wait_node *node,struct kernel_wait_queue *queue)
{
#if BOAROS_MAX_CPUS > 1
    __atomic_store_n(&node->queue,queue,__ATOMIC_RELEASE);
#else
    node->queue=queue;
#endif
}
static void record_get(struct kernel_wait_record *record)
{
#if BOAROS_MAX_CPUS > 1
    if (__atomic_fetch_add(&record->borrows,1,__ATOMIC_ACQ_REL)==UINT32_MAX) __builtin_trap();
#else
    if (record->borrows==UINT32_MAX) __builtin_trap();
    record->borrows++;
#endif
}
static void record_put(struct kernel_wait_record *record)
{
#if BOAROS_MAX_CPUS > 1
    if (!__atomic_fetch_sub(&record->borrows,1,__ATOMIC_RELEASE)) __builtin_trap();
#else
    if (!record->borrows) __builtin_trap();
    record->borrows--;
#endif
}
static void borrow(struct kernel_wait_node *node)
{
    uint32_t references=kernel_wait_node_references(node);
    if (!node->borrow_owner || references==UINT32_MAX ||
        node->borrow_owner->borrows==UINT32_MAX) __builtin_trap();
    node->borrow_owner->borrows++;
    if (node->task) record_get(wait_record(node->task));
    publish_references(node,references+1);
}
/* 原队列保护内最多归还16项；剩余后继继续由游标借用保活。 */
static struct kernel_wait_node *put_batch_locked(struct kernel_wait_node *node)
{
    for (unsigned count=0; node && count<16; count++) {
        uint32_t references=kernel_wait_node_references(node);
        struct kernel_wait_queue *queue=node->borrow_owner;
        if (!references || !queue || !queue->borrows) __builtin_trap();
        queue->borrows--;
        struct kernel_wait_node *next=0;
        if (references==1 && !node->queue) {
            next=node->retired_next;
            node->retired_next=0;
            node->borrow_owner=0;
        }
        if (node->task) record_put(wait_record(node->task));
        /* Last access: finish/remove_sync may now release the node owner. */
        publish_references(node,references-1);
        node=next;
    }
    return node;
}
/* 退休链迭代归还，不能递归消耗任务栈。 */
static void put(struct kernel_wait_node *node)
{
    while (node) {
        /* A cursor borrow keeps this original queue alive through retirement. */
        struct kernel_wait_queue *queue=node->borrow_owner;
        if (!queue) __builtin_trap();
        KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
        node=put_batch_locked(node);
    }
}
void kernel_wait_node_add_locked(struct kernel_wait_queue *queue, struct kernel_wait_node *node)
{
    if (BOAROS_LOCK_DEBUG && queue) queue_shape(queue);
    uint32_t registrations=queue?__atomic_load_n(&queue->registrations,__ATOMIC_RELAXED):0;
    if (!queue || queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED || queue->closed ||
        !node || node->queue || node->borrow_owner || registrations == UINT32_MAX ||
        queue->sequence == UINT64_MAX) __builtin_trap();
    node->sequence = ++queue->sequence;
    node->borrow_owner=queue;
    publish_queue(node,queue);
    node->previous = queue->tail;
    node->next = 0;
    if (queue->tail) queue->tail->next = node;
    else queue->head = node;
    queue->tail = node;
    if (!registrations && node->readiness_mask && !node->callback)
        __atomic_store_n(&queue->single_poll_interest,node->readiness_mask,__ATOMIC_RELEASE);
    else if (registrations==1 && queue->single_poll_interest)
        __atomic_store_n(&queue->single_poll_interest,0,__ATOMIC_RELEASE);
    __atomic_store_n(&queue->registrations,registrations+1,__ATOMIC_RELEASE);
}
void kernel_wait_node_remove_locked(struct kernel_wait_node *node)
{
    if (!node || !node->queue) return;
    struct kernel_wait_queue *queue = node->queue;
    if (BOAROS_LOCK_DEBUG) queue_shape(queue);
    uint32_t registrations=__atomic_load_n(&queue->registrations,__ATOMIC_RELAXED);
    if (queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED || !registrations ||
        (node->previous ? node->previous->next != node : queue->head != node) ||
        (node->next ? node->next->previous != node : queue->tail != node)) __builtin_trap();
    if (kernel_wait_node_references(node) && node->next) {
        borrow(node->next);
        node->retired_next = node->next;
    }
    if (node->previous) node->previous->next = node->next;
    else queue->head = node->next;
    if (node->next) node->next->previous = node->previous;
    else queue->tail = node->previous;
    node->previous=node->next=0;
    if (!kernel_wait_node_references(node)) node->borrow_owner=0;
    publish_queue(node,0);
    if (registrations==1 && queue->single_poll_interest)
        __atomic_store_n(&queue->single_poll_interest,0,__ATOMIC_RELEASE);
    __atomic_store_n(&queue->registrations,registrations-1,__ATOMIC_RELEASE);
}
static __attribute__((noinline)) void remove_linked_node(struct kernel_wait_node *node,
    struct kernel_wait_queue *queue)
{
    /* Caller owns the source, or serializes source detach (epoll POLLFREE).
     * Never capture borrow_owner here: a detached source may already be gone. */
    do {
        {
            KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
            if (node->queue==queue) {
                kernel_wait_node_remove_locked(node);
                return;
            }
        }
        queue=__atomic_load_n(&node->queue,__ATOMIC_ACQUIRE);
    } while (queue);
}
static inline void remove_wait_node(struct kernel_wait_node *node)
{
    struct kernel_wait_queue *queue=__atomic_load_n(&node->queue,__ATOMIC_ACQUIRE);
    if (queue) remove_linked_node(node,queue);
}
void kernel_wait_queue_remove(struct kernel_wait_node *node)
{
    if (node) remove_wait_node(node);
}
void kernel_wait_queue_add(struct kernel_wait_queue *queue, struct kernel_wait_node *node)
{
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    if (node && node->task) {
        struct kernel_wait_record *record=wait_record(node->task);
        if (kernel_wait_record_phase(record)!=KERNEL_WAIT_FINISHED && !node->generation) {
            if (node->task!=kernel_wait_current_task()) __builtin_trap();
            node->generation=kernel_wait_record_generation(record);
            node->token_next=record->nodes;
            record->nodes=node;
        }
    }
    kernel_wait_node_add_locked(queue,node);
}
static int matches(const struct kernel_wait_token *token)
{
    return token && token->task && token->generation &&
        kernel_wait_record_generation(wait_record(token->task)) == token->generation &&
        kernel_wait_record_phase(wait_record(token->task)) != KERNEL_WAIT_FINISHED;
}
enum kernel_scheduler_status kernel_wait_node_bind_locked(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, const struct kernel_wait_token *token)
{
    if (queue->closed || !matches(token)) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (node->task != token->task || node->generation) __builtin_trap();
    struct kernel_wait_record *record = wait_record(token->task);
    node->generation = token->generation;
    node->token_next = record->nodes;
    record->nodes = node;
    kernel_wait_node_add_locked(queue, node);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_node_bind(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, const struct kernel_wait_token *token)
{
    if (!queue || !node || !token || queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    return kernel_wait_node_bind_locked(queue,node,token);
}
struct wait_interest { uint32_t mask, consume; };
static enum kernel_scheduler_status prepare_owner(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, uint64_t deadline, int interruptible, struct wait_interest interest,
    struct kernel_wait_token *token)
{
    struct kernel_task *task=kernel_wait_current_task();
    if (!task) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    struct kernel_wait_record *record=wait_record(task);
#if BOAROS_MAX_CPUS > 1
    uint64_t state=kernel_wait_record_load(record);
    unsigned phase=(unsigned)(state&3U);
    uint64_t old_generation=kernel_wait_state_generation(state);
#else
    unsigned phase=kernel_wait_record_phase(record);
    uint64_t old_generation=kernel_wait_record_generation(record);
#endif
    if (phase!=KERNEL_WAIT_FINISHED || record->nodes ||
        kernel_wait_record_borrows(record)) __builtin_trap();
    if (old_generation==KERNEL_WAIT_GENERATION_MAX ||
        (queue && queue->closed)) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    uint64_t generation;
#if BOAROS_MAX_CPUS > 1
    /* IRQs pin the allocator to the current CPU; only refill is shared. */
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (cpu->wait_generation != cpu->wait_generation_end) generation = ++cpu->wait_generation;
    else {
        generation = refill_wait_generations(cpu);
        if (!generation) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    }
#else
    if (wait_generation==KERNEL_WAIT_GENERATION_MAX) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    generation=++wait_generation;
#endif
    record->deadline=deadline;record->convert_deadline=0;record->interruptible=interruptible;
    kernel_wait_record_store(record,generation,KERNEL_WAIT_PREPARED,KERNEL_WAIT_WOKEN);
    *token=(struct kernel_wait_token){task,generation};
    if (queue) {
        if (!node) {
            node=default_node(task);
            node->consume_mask=interest.consume;
        }
        if (node->generation || node->queue || kernel_wait_node_references(node) ||
            (node->task && node->task!=task)) __builtin_trap();
        node->task=task;node->generation=generation;node->readiness_mask=interest.mask;
        record->nodes=node;
        kernel_wait_node_add_locked(queue,node);
    }
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_prepare_node_locked(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node, int interruptible, struct kernel_wait_token *token)
{
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    return prepare_owner(queue,node,0,interruptible,(struct wait_interest){0},token);
}
static enum kernel_scheduler_status wait_prepare(struct kernel_wait_queue *queue,
    uint64_t deadline,int interruptible,struct wait_interest interest,struct kernel_wait_token *token)
{
    if (!token || (unsigned)interruptible>KERNEL_WAIT_BLOCK_IO ||
        (queue && queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED))
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (queue) {
        KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
        return prepare_owner(queue,NULL,deadline,interruptible,interest,token);
    }
    KERNEL_IRQ_SCOPE(irq);
    return prepare_owner(NULL,NULL,deadline,interruptible,(struct wait_interest){0},token);
}
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *queue,
    uint64_t deadline,int interruptible,struct kernel_wait_token *token)
{
    return wait_prepare(queue,deadline,interruptible,(struct wait_interest){0},token);
}
static enum kernel_scheduler_status wait_prepare_clock(struct kernel_wait_queue *queue,
    uint64_t ns,int interruptible,struct wait_interest interest,struct kernel_wait_token *token,
    enum kernel_time_status (*convert)(uint64_t,uint64_t *))
{
    uint64_t deadline;
    enum kernel_time_status time=convert(ns,&deadline);
    if (time==KERNEL_TIME_STATUS_DEADLINE_PASSED) deadline=1;
    else if (time!=KERNEL_TIME_STATUS_OK) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    enum kernel_scheduler_status status=wait_prepare(queue,deadline,interruptible,interest,token);
    if (!status) {
        struct kernel_wait_record *record=wait_record(token->task);
        record->clock_deadline=ns;
        record->convert_deadline=convert;
    }
    return status;
}

enum kernel_scheduler_status kernel_wait_prepare_clock(struct kernel_wait_queue *queue,
    uint64_t ns,int interruptible,struct kernel_wait_token *token,
    enum kernel_time_status (*convert)(uint64_t,uint64_t *))
{
    return wait_prepare_clock(queue,ns,interruptible,(struct wait_interest){0},token,convert);
}

enum kernel_scheduler_status kernel_wait_prepare_realtime(struct kernel_wait_queue *queue,
    uint64_t ns,int interruptible,struct kernel_wait_token *token)
{
    return kernel_wait_prepare_clock(queue,ns,interruptible,token,kernel_time_deadline_from_realtime);
}
enum kernel_scheduler_status kernel_wait_prepare_monotonic(struct kernel_wait_queue *queue,
    uint64_t ns,int interruptible,struct kernel_wait_token *token)
{
    return kernel_wait_prepare_clock(queue,ns,interruptible,token,kernel_time_deadline_from_monotonic);
}

enum kernel_scheduler_status kernel_wait_prepare_poll(struct kernel_wait_queue *queue,
    uint64_t deadline, uint32_t mask, struct kernel_wait_token *token)
{
    return kernel_wait_prepare_consumer(queue,deadline,mask,0,token);
}
enum kernel_scheduler_status kernel_wait_prepare_consumer(struct kernel_wait_queue *queue,
    uint64_t deadline, uint32_t mask, uint32_t consume_mask, struct kernel_wait_token *token)
{
    if (!queue || !mask || (consume_mask & ~mask)) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    struct wait_interest interest = {mask, consume_mask};
    return deadline ? wait_prepare_clock(queue,deadline,KERNEL_WAIT_INTERRUPTIBLE,
        interest,token,kernel_time_deadline_from_monotonic) :
        wait_prepare(queue,0,KERNEL_WAIT_INTERRUPTIBLE,interest,token);
}
static inline void notify_committed(const struct kernel_wait_token *token,
    struct kernel_wait_record *record,uint32_t reason,unsigned ready_flags)
{
    record->ready_flags |= ready_flags;
    kernel_wait_backend_notify(token->task,reason);
    /* A ready task may run as soon as the destination run lock drops.
     * Complete this generation before handing the task to another CPU. */
    COST_ADD(WAIT_NOTIFICATIONS,1);
    kernel_wait_record_transition(record,token->generation,KERNEL_WAIT_NOTIFIED,reason);
    if (record->on_cpu) record->ready_pending=1;
    else kernel_wait_backend_ready(token->task);
}

static int notify_locked(const struct kernel_wait_token *token,uint32_t reason,
    int committed_locked, unsigned ready_flags)
{
    if (!token || !token->task || !token->generation) return 0;
    struct kernel_wait_record *record=wait_record(token->task);
#if BOAROS_MAX_CPUS > 1
    uint64_t state=kernel_wait_record_load(record);
    if (kernel_wait_state_generation(state)!=token->generation) return 0;
    unsigned phase=(unsigned)(state&3U);
#else
    if (record->generation!=token->generation) return 0;
    unsigned phase=record->phase;
#endif
    if (phase==KERNEL_WAIT_FINISHED || phase==KERNEL_WAIT_NOTIFIED) return 0;
#if BOAROS_MAX_CPUS > 1
    if (phase==KERNEL_WAIT_PREPARED) {
        uint64_t notified=(state&~UINT64_C(15))|((uint64_t)reason<<2)|KERNEL_WAIT_NOTIFIED;
        if (!__atomic_compare_exchange_n(&record->state,&state,notified,0,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            /* The owner can finish or start its next wait without this domain. */
            if (kernel_wait_state_generation(state)==token->generation && (state&3U)==KERNEL_WAIT_COMMITTED) {
                if (committed_locked) __builtin_trap();
                return -1; /* Local park won; acquire its run queue before notifying. */
            }
            return 0;
        }
        COST_ADD(WAIT_NOTIFICATIONS,1);
        return 1;
    }
#endif
    if (phase==KERNEL_WAIT_COMMITTED) {
        if (!committed_locked) return -1;
        notify_committed(token,record,reason,ready_flags);
        return 1;
    }
    COST_ADD(WAIT_NOTIFICATIONS,1);
    kernel_wait_record_transition(record,token->generation,KERNEL_WAIT_NOTIFIED,reason);
    return 1;
}
#if BOAROS_USER_SMP
static int notify_blocked_locked(const struct kernel_wait_token *token,uint32_t reason)
{
    struct kernel_raw_guard run __attribute__((cleanup(kernel_raw_scope_release)))={0};
    int local=kernel_wait_backend_lock_local(token,&run,1,NULL);
    if (local>=0) {
        /* The run lock fixes the generation, blocked state and local I/O
         * deadline. Clock-converted waits also hold the wait domain here. */
        if (local) notify_committed(token,wait_record(token->task),reason,0);
        return local;
    }
    KERNEL_RUN_SET(runs);
    return notify_locked(token,reason,1,0);
}
#endif
int kernel_wait_notify_locked(const struct kernel_wait_token *token,uint32_t reason)
{
#if BOAROS_USER_SMP
    int notified=notify_locked(token,reason,0,0);
    return notified>=0 ? notified : notify_blocked_locked(token,reason);
#else
    return notify_locked(token,reason,1,0);
#endif
}
static int notify_token(const struct kernel_wait_token *token,uint32_t reason)
{
#if BOAROS_MAX_CPUS > 1
    struct kernel_wait_record *record=wait_record(token->task);
    uint64_t state=kernel_wait_record_load(record);
    if (kernel_wait_state_generation(state)!=token->generation || (state&3U)==KERNEL_WAIT_FINISHED ||
        (state&3U)==KERNEL_WAIT_NOTIFIED) return 0;
    if ((state&3U)==KERNEL_WAIT_PREPARED) {
        uint64_t notified=(state&~UINT64_C(15))|((uint64_t)reason<<2)|KERNEL_WAIT_NOTIFIED;
        if (__atomic_compare_exchange_n(&record->state,&state,notified,0,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            COST_ADD(WAIT_NOTIFICATIONS,1);
            return 1;
        }
        if (kernel_wait_state_generation(state)!=token->generation || (state&3U)==KERNEL_WAIT_FINISHED ||
            (state&3U)==KERNEL_WAIT_NOTIFIED) return 0;
    }
#if BOAROS_USER_SMP
    int device=((state>>4)&3U)==KERNEL_WAIT_BLOCK_IO;
    if ((state&3U)==KERNEL_WAIT_COMMITTED && (!(state&KERNEL_WAIT_STATE_TIMED) || device)) {
        struct kernel_raw_guard waker __attribute__((cleanup(kernel_raw_scope_release)))={0};
        struct kernel_raw_guard run __attribute__((cleanup(kernel_raw_scope_release)))={0};
        int result=kernel_wait_backend_lock_local(token,&run,0,
            device && reason==KERNEL_WAIT_WOKEN ? &waker : NULL);
        if (result>0) {
            notify_committed(token,record,reason,0);
            return 1;
        }
        if (!result) return 0;
    }
    struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
    kernel_raw_lock_acquire(&kernel_wait_domain,&guard);
    return notify_blocked_locked(token,reason);
#endif
#endif
#if !BOAROS_USER_SMP
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    return kernel_wait_notify_locked(token,reason);
#endif
}
enum kernel_scheduler_status kernel_wait_notify(const struct kernel_wait_token *token,
    enum kernel_wait_wake_reason reason)
{
    if (!token || !token->task || reason>KERNEL_WAIT_SIGNALLED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    (void)notify_token(token,reason);
    return KERNEL_SCHEDULER_STATUS_OK;
}
#if BOAROS_USER_SMP
/* A writer may block immediately for a reply. Keep only timing
 * hints for one pair of queues on this CPU. Queue addresses are compared
 * as opaque values, never dereferenced after releasing a registration. */
struct reply_history {
    uint64_t dispatch, sent, completed;
    uintptr_t destination, source;
    kernel_pid_t tid;
    uint32_t estimate, samples;
} __attribute__((aligned(64)));
static struct reply_history replies[BOAROS_MAX_CPUS];

static void record_delivery(const struct kernel_wait_token *reader,
    const struct kernel_wait_queue *queue)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct kernel_task *sender = cpu->current;
    if (!sender || !sender->arch.user_mode || sender->idle ||
        __atomic_load_n(&reader->task->cpu, __ATOMIC_RELAXED) == cpu) return;
    struct reply_history *h = &replies[cpu->logical_id];
    uint64_t now = kernel_time_raw_ns();
    if (h->tid != sender->tid || h->destination != (uintptr_t)queue ||
        now - h->completed > 250000U) h->samples = 0;
    h->tid = sender->tid;
    h->destination = (uintptr_t)queue;
    h->dispatch = cpu->accounting_dispatch_ticks;
    h->sent = now;
}

static inline int reply_work_pending(struct kernel_cpu *cpu, struct kernel_task *task)
{
    return kernel_cpu_schedule_requested(cpu) || __atomic_load_n(&cpu->events, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&cpu->runqueue.count, __ATOMIC_RELAXED) ||
        __atomic_load_n(&cpu->remote_rt_ready, __ATOMIC_RELAXED) ||
        kernel_wait_backend_signal(task);
}

static uint64_t check_reply(struct kernel_task *task, struct kernel_wait_record *record, uintptr_t irq)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct reply_history *h = &replies[cpu->logical_id];
    uint64_t sent = h->sent;
    if (!sent) return 0;
    h->sent = 0;
    if (h->dispatch != cpu->accounting_dispatch_ticks || h->tid != task->tid || record->deadline ||
        record->interruptible != KERNEL_WAIT_INTERRUPTIBLE || !record->nodes ||
        record->nodes != default_node(task) || record->nodes->token_next ||
        __atomic_load_n(&task->scheduling.priority, __ATOMIC_RELAXED) || task->sched_deadline ||
        reply_work_pending(cpu, task)) return 0;
    uintptr_t source = (uintptr_t)__atomic_load_n(&record->nodes->queue, __ATOMIC_ACQUIRE);
    if (!source || kernel_time_raw_ns() - sent > 30000U) return 0;
    if (h->source != source) {
        h->source = source;
        h->samples = 0;
    }
    if (h->samples < 2) return sent;

    /* The measured interval includes the user-side turn. Leave half a
     * recent interval for jitter, bounded by the next timer and 64 us
     * since delivery. The ordinary notifier owns the completion. */
    uint64_t span = h->estimate + h->estimate / 2U;
    if (span > 64000U) span = 64000U;
    uint64_t deadline;
    if (kernel_time_deadline_from_raw(sent + span, &deadline)) return sent;
    if (cpu->timer_deadline && cpu->timer_deadline < deadline) deadline = cpu->timer_deadline;
    arch_interrupt_restore(irq | ARCH_INTERRUPT_ENABLE_MASK);
    for (unsigned i = 0; i < 4096; i++) {
        if (kernel_wait_record_phase(record) != KERNEL_WAIT_PREPARED ||
            kernel_cpu_current() != cpu || reply_work_pending(cpu, task) ||
            (int64_t)(arch_time_read() - deadline) >= 0) break;
    }
    (void)arch_interrupt_save();
    if (kernel_cpu_current() != cpu || h->tid != task->tid || h->sent) return 0;
    if (kernel_wait_record_phase(record) == KERNEL_WAIT_PREPARED) {
        h->samples = 0;
        return 0;
    }
    return sent;
}

static void learn_reply(struct kernel_task *task, uint64_t sent, int delivered)
{
    struct reply_history *h = &replies[kernel_cpu_current()->logical_id];
    if (h->tid != task->tid || h->sent) return;
    uint64_t now = kernel_time_raw_ns();
    uint64_t sample = now - sent;
    if (!delivered || sample > 200000U) {
        h->samples = 0;
        return;
    }
    h->estimate = h->samples ? (h->estimate + sample) / 2U : sample;
    if (h->samples < 2) h->samples++;
    h->completed = now;
}
#endif

static enum kernel_scheduler_status park_owner(const struct kernel_wait_token *token,
    struct kernel_wait_record *record,enum kernel_wait_wake_reason *reason)
{
#if BOAROS_MAX_CPUS > 1
    uint64_t state_fast = kernel_wait_record_load(record);
    if (kernel_wait_state_generation(state_fast) == token->generation && (state_fast & 3U) == KERNEL_WAIT_NOTIFIED) {
        *reason = (enum kernel_wait_wake_reason)((state_fast >> 2) & 3U);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    enum kernel_scheduler_status status;
#endif
#if BOAROS_USER_SMP
    if (kernel_wait_state_generation(state_fast)==token->generation && (state_fast&3U)==KERNEL_WAIT_PREPARED &&
        (!(state_fast&KERNEL_WAIT_STATE_TIMED) ||
            (record->interruptible==KERNEL_WAIT_BLOCK_IO && !record->convert_deadline)) &&
        kernel_wait_backend_park_local(token,&status)) goto resumed;
#endif
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        if (!matches(token)) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        if (kernel_wait_record_phase(record) == KERNEL_WAIT_PREPARED) {
            if (record->convert_deadline && record->convert_deadline(
                    record->clock_deadline,&record->deadline)==KERNEL_TIME_STATUS_DEADLINE_PASSED)
                record->deadline=1;
            if (kernel_wait_record_interruptible(record) && kernel_wait_backend_signal(token->task))
                kernel_wait_notify_locked(token, KERNEL_WAIT_SIGNALLED);
            else if (record->deadline && (int64_t)(kernel_wait_backend_time() - record->deadline) >= 0)
                kernel_wait_notify_locked(token, KERNEL_WAIT_TIMEOUT);
        }
        unsigned phase=kernel_wait_record_phase(record);
        if (phase == KERNEL_WAIT_NOTIFIED) {
            *reason = kernel_wait_record_reason(record); return KERNEL_SCHEDULER_STATUS_OK;
        }
        if (phase != KERNEL_WAIT_PREPARED) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
        if (!kernel_wait_try_commit(record,token->generation)) {
            *reason=kernel_wait_record_reason(record);
            return KERNEL_SCHEDULER_STATUS_OK;
        }
#else
        record->phase = KERNEL_WAIT_COMMITTED;
#endif
        kernel_wait_backend_commit(token->task, record->deadline, record->interruptible);
#if BOAROS_MAX_CPUS > 1
        status = kernel_wait_backend_switch_locked(token->task, &guard);
#endif
    }
#if BOAROS_MAX_CPUS == 1
    enum kernel_scheduler_status status = kernel_wait_backend_switch(token->task);
#endif
#if BOAROS_USER_SMP
resumed:
#endif
    if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    /* 调度交接已把CPU交还当前owner。NOTIFIED结果到本owner的finish前
     * 保持不变；IRQ仍关闭，无需为读取完成原因再次取得共享调度保护。 */
#if BOAROS_MAX_CPUS > 1
    uint64_t state = kernel_wait_record_load(record);
    if ((state & 3U) != KERNEL_WAIT_NOTIFIED || !record->on_cpu) __builtin_trap();
    *reason = (enum kernel_wait_wake_reason)((state >> 2) & 3U);
#else
    if (kernel_wait_record_phase(record) != KERNEL_WAIT_NOTIFIED || !record->on_cpu) __builtin_trap();
    *reason = kernel_wait_record_reason(record);
#endif
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    KERNEL_IRQ_SCOPE(irq);
    kernel_assert_can_block_local();
    if (!token || !reason || !token->task) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (token->task!=kernel_wait_current_task()) __builtin_trap();
    return park_owner(token,wait_record(token->task),reason);
}
enum kernel_scheduler_status kernel_wait_node_remove_sync(struct kernel_wait_node *node)
{
    if (!node) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    kernel_assert_can_block();
    kernel_wait_queue_remove(node);
    while (kernel_wait_node_references(node)) kernel_wait_backend_quiesce();
    return KERNEL_SCHEDULER_STATUS_OK;
}
static void finish_owner(struct kernel_wait_token *token,struct kernel_wait_record *record)
{
    while (record->nodes) {
        struct kernel_wait_node *node=record->nodes;
        remove_wait_node(node);
        if (kernel_wait_node_references(node)) { kernel_wait_backend_quiesce();continue; }
        record->nodes=node->token_next;
        node->generation=0;node->event_mask=0;node->readiness_mask=0;node->token_next=0;
    }
    while (kernel_wait_record_borrows(record)) kernel_wait_backend_quiesce();
    record->deadline=0;record->convert_deadline=0;record->interruptible=0;
    kernel_wait_record_transition(record,token->generation,KERNEL_WAIT_FINISHED,KERNEL_WAIT_WOKEN);
    *token=(struct kernel_wait_token){0};
}
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *token)
{
    kernel_assert_can_block();
    if (!token || !token->task) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (token->task!=kernel_wait_current_task()) __builtin_trap();
    KERNEL_IRQ_SCOPE(irq);
    if (!matches(token)) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    struct kernel_wait_record *record=wait_record(token->task);
    if (kernel_wait_record_phase(record)==KERNEL_WAIT_COMMITTED) __builtin_trap();
    finish_owner(token,record);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_park_and_finish(struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    KERNEL_IRQ_SCOPE(irq);
    kernel_assert_can_block_local();
    if (!token || !reason || !token->task) return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (token->task!=kernel_wait_current_task()) __builtin_trap();
    struct kernel_wait_record *record=wait_record(token->task);
#if BOAROS_USER_SMP
    uint64_t sent=check_reply(token->task,record,irq);
#endif
    enum kernel_scheduler_status status=park_owner(token,record,reason);
#if BOAROS_USER_SMP
    if (sent) learn_reply(token->task,sent,!status && *reason==KERNEL_WAIT_WOKEN);
#endif
    /* A successful park returns to this owner with a stable NOTIFIED result.
     * Finish under the same interrupt scope and keep the token until borrows drain. */
    if (!status) finish_owner(token,record);
    return status;
}
enum kernel_scheduler_status kernel_wait_sleep_clock(uint64_t ns, uint64_t slack,
    enum kernel_wait_wake_reason *reason,
    enum kernel_time_status (*convert)(uint64_t, uint64_t *))
{
    KERNEL_IRQ_SCOPE(irq);
    kernel_assert_can_block_local();
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    struct kernel_wait_token token;
    /* The task immediately commits the sleep. Publish the timed mode here,
     * and convert nanoseconds only once under the clock-adjustment domain. */
    enum kernel_scheduler_status status = prepare_owner(NULL,NULL,1,1,(struct wait_interest){0},&token);
    if (status) return status;
    struct kernel_wait_record *record = wait_record(token.task);
    if (slack > (uint64_t)INT64_MAX - ns) slack = (uint64_t)INT64_MAX - ns;
    record->sleep_earliest_ns = slack ? ns : 0;
    record->clock_deadline = ns + slack;
    record->convert_deadline = convert;
    status = park_owner(&token,record,reason);
    record->sleep_earliest_ns = 0;
    if (!status) finish_owner(&token,record);
    return status;
}
void kernel_wait_switch_finish_locked(struct kernel_task *task)
{
    struct kernel_wait_record *record = wait_record(task);
#if BOAROS_USER_SMP
    if (!__atomic_load_n(&record->on_cpu,__ATOMIC_RELAXED)) __builtin_trap();
    __atomic_store_n(&record->on_cpu,0,__ATOMIC_RELEASE);
#else
    if (!record->on_cpu) __builtin_trap();
    record->on_cpu = 0;
#endif
    if (record->ready_pending) {
        record->ready_pending = 0;
        kernel_wait_backend_ready(task);
    }
}
static int readiness_accepts(const struct kernel_wait_node *node,uint64_t event)
{
    uint32_t mask = __atomic_load_n(&node->readiness_mask, __ATOMIC_RELAXED);
    return !event || !mask || (mask & event);
}
static int consumes_event(const struct kernel_wait_node *node, uint64_t event)
{
    return event && node->task && !node->callback && !node->event_mask &&
        node == default_node(node->task) &&
        !(event & ~(uint64_t)node->consume_mask);
}
static int event_accepts(const struct kernel_wait_node *node,uint64_t event,struct kernel_task *recipient)
{
    if (!event) return 1;
    if (!readiness_accepts(node,event)) return 0;
    if (!node->event_mask) return 1;
    return (__atomic_load_n(node->event_mask,__ATOMIC_ACQUIRE) & event) && (!node->task || !recipient || node->task==recipient);
}
static int cursor_prepare_queue_locked(struct kernel_wait_queue *queue,
    struct kernel_wait_cursor *cursor,int allow_empty,uint64_t event,struct kernel_task *recipient)
{
    if (!queue || queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED || queue->borrows==UINT32_MAX)
        __builtin_trap();
    if (BOAROS_LOCK_DEBUG) queue_shape(queue);
    if (!allow_empty) {
        struct kernel_wait_node *head=queue->head;
        if (!head) return 0;
        if (event && head==queue->tail && !readiness_accepts(head,event)) return 0;
    }
    queue->borrows++;
    *cursor=(struct kernel_wait_cursor){.queue=queue,.node=queue->head,
        .sequence=queue->sequence,.event=event,.recipient=recipient};
    if (cursor->node) borrow(cursor->node);
    return 1;
}
int kernel_wait_cursor_prepare_event(struct kernel_wait_queue *queue,
    struct kernel_wait_cursor *cursor,uint64_t event,struct kernel_task *recipient)
{
    if (!queue || queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED) __builtin_trap();
    if (!kernel_wait_queue_registrations(queue)) return 0;
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    return cursor_prepare_queue_locked(queue,cursor,0,event,recipient);
}
int kernel_wait_cursor_prepare(struct kernel_wait_queue *queue,struct kernel_wait_cursor *cursor)
{ return kernel_wait_cursor_prepare_event(queue,cursor,0,0); }
int kernel_wait_notification_prepare(struct kernel_wait_queue *queue,
    struct kernel_wait_notification *notification, uint64_t event)
{
    if (!queue || queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED) __builtin_trap();
    if (!kernel_wait_queue_registrations(queue)) return 0;
    if (event) {
        /* A poll registration takes the producer's condition lock or checks
         * readiness after linking. Mutable callback interests use the cursor. */
        uint32_t interest=__atomic_load_n(&queue->single_poll_interest,__ATOMIC_ACQUIRE);
        if (interest && !(interest&event)) return 0;
    }
    KERNEL_IRQ_LOCK_SCOPE(guard, &queue->lock);
    struct kernel_wait_node *node = queue->head;
    if (node && node == queue->tail && node->task && node->generation &&
        !node->callback && !node->event_mask && readiness_accepts(node, event)) {
        if (BOAROS_LOCK_DEBUG) queue_shape(queue);
        if (node->borrow_owner != queue) __builtin_trap();
        notification->token = (struct kernel_wait_token){node->task, node->generation};
        kernel_wait_task_pin(node->task);
        notification->direct = KERNEL_WAIT_DELIVERY_DIRECT;
        /* The pinned generation is sufficient for this sole reader. Remove
         * its registration now, under the lock already held for selection. */
        if (consumes_event(node, event)) {
#if BOAROS_USER_SMP
            notification->direct = KERNEL_WAIT_DELIVERY_CONSUMER;
#endif
            kernel_wait_node_remove_locked(node);
        }
    } else {
        if (!cursor_prepare_queue_locked(queue, &notification->cursor, 0, event, NULL))
            return 0;
        notification->direct = KERNEL_WAIT_DELIVERY_CURSOR;
    }
    notification->queue = queue;
    return 1;
}

void kernel_wait_notification_wake(struct kernel_wait_notification *notification)
{
    if (notification->direct) {
        /* The token owns the task record. Later registrations and source
         * teardown do not change this captured notification. */
#if BOAROS_MAX_CPUS == 1
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            unsigned flags = notification->direct == KERNEL_WAIT_DELIVERY_HANDOFF ?
                SCHED_READY_HANDOFF :
                notification->direct == KERNEL_WAIT_DELIVERY_READ ? SCHED_READY_READ : 0;
            (void)notify_locked(&notification->token, KERNEL_WAIT_WOKEN, 1, flags);
        }
#else
#if BOAROS_USER_SMP
        if (notify_token(&notification->token,KERNEL_WAIT_WOKEN) && notification->direct == KERNEL_WAIT_DELIVERY_CONSUMER)
            record_delivery(&notification->token,notification->queue);
#else
        (void)notify_token(&notification->token, KERNEL_WAIT_WOKEN);
#endif
#endif
        kernel_wait_task_unpin(notification->token.task);
    } else {
        kernel_wait_cursor_wake(&notification->cursor, 1);
    }
    notification->queue = NULL;
}
void kernel_wait_cursor_begin(struct kernel_wait_queue *queue,struct kernel_wait_cursor *cursor)
{
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    (void)cursor_prepare_queue_locked(queue,cursor,1,0,0);
}
void kernel_wait_cursor_advance(struct kernel_wait_cursor *cursor)
{
    struct kernel_wait_node *old = cursor->node;
    if (!old) return;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &cursor->queue->lock);
        struct kernel_wait_node *next = old->queue ? old->next : old->retired_next;
        if (next && next->sequence <= cursor->sequence) borrow(next);
        else next = 0;
        cursor->node = next;
        /* 前后节点的借用交接属于同一保护，不必解锁后重新取得。 */
        old = put_batch_locked(old);
    }
    put(old);
}
void kernel_wait_cursor_end(struct kernel_wait_cursor *cursor)
{
    struct kernel_wait_node *remaining;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard, &cursor->queue->lock);
        remaining = put_batch_locked(cursor->node);
        if (!remaining) {
            if (!cursor->queue || !cursor->queue->borrows) __builtin_trap();
            cursor->queue->borrows--;
            *cursor = (struct kernel_wait_cursor){0};
            return;
        }
    }
    put(remaining);
    KERNEL_IRQ_LOCK_SCOPE(guard, &cursor->queue->lock);
    if (!cursor->queue || !cursor->queue->borrows) __builtin_trap();
    cursor->queue->borrows--;
    *cursor = (struct kernel_wait_cursor){0};
}
void kernel_wait_task_pin(struct kernel_task *task)
{ record_get(wait_record(task)); }
void kernel_wait_task_unpin(struct kernel_task *task)
{ record_put(wait_record(task)); }
uint64_t kernel_wait_notification_sequence(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    if (!cpu->wait_notification_depth) return 0;
    unsigned logical = 0;
#if BOAROS_MAX_CPUS > 1
    logical = cpu->logical_id;
#endif
    return (cpu->wait_notification_sequence << 8) | (logical + 1U);
}
enum kernel_scheduler_status kernel_wait_node_move_locked(struct kernel_wait_node *node, struct kernel_wait_queue *queue)
{
    if (!node || !node->task || !queue || queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    struct kernel_wait_token token = {node->task, node->generation};
    if (queue->closed) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (!node->queue || !matches(&token)) return KERNEL_SCHEDULER_STATUS_EMPTY;
    /* 调用者先归还游标node借用，另借task覆盖重查与移动；不把旧队列的
     * retired_next/borrow_owner带进新队列，也不拆开可见的登记位置。 */
    if (node->references || node->retired_next) __builtin_trap();
    if (node->queue == queue) return KERNEL_SCHEDULER_STATUS_OK;
    kernel_wait_node_remove_locked(node);
    kernel_wait_node_add_locked(queue, node);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum cursor_delivery { CURSOR_ONE, CURSOR_ALL, CURSOR_ONE_OWNER, CURSOR_CLOSE };
/* A short queue containing only competing readers needs no walk after the
 * first successful wake. Leave large or mixed queues to the normal cursor,
 * which drops the queue lock between callbacks and notifications. */
static int only_consumers_locked(const struct kernel_wait_cursor *cursor)
{
    if (cursor->queue->registrations > 16) return 0;
    for (struct kernel_wait_node *node = cursor->node->next;
         node && node->sequence <= cursor->sequence; node = node->next)
        if (!consumes_event(node, cursor->event)) return 0;
    return 1;
}
static int cursor_wake_reason(struct kernel_wait_cursor *cursor,
    enum cursor_delivery delivery, uint32_t reason)
{
    unsigned claimed = 0;
    int owner_notified = 0;
    int checked_consumers = 0;
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (!cpu->wait_notification_depth++) {
        if (cpu->wait_notification_sequence==(UINT64_MAX>>8)) __builtin_trap();
        cpu->wait_notification_sequence++;
    }
    while (cursor->node) {
        struct kernel_wait_node *node=cursor->node;
        kernel_wait_callback_fn callback=0;
        struct kernel_wait_token token={0};
        int owner = 0;
#if BOAROS_MAX_CPUS > 1
        /* A cursor pins the callback and forbids re-registration until
         * all borrows return. Detach publishes NULL. A mutable signal mask
         * and task token still need a snapshot under the queue lock. */
        if (node->callback && !node->task && !node->event_mask) {
            if (__atomic_load_n(&node->queue, __ATOMIC_ACQUIRE) == cursor->queue &&
                readiness_accepts(node, cursor->event))
                callback = node->callback;
        } else
#endif
        {
            KERNEL_IRQ_LOCK_SCOPE(guard,&cursor->queue->lock);
            if (node->queue==cursor->queue && event_accepts(node,cursor->event,cursor->recipient)) {
                callback=node->callback;
                if (!callback && node->task && node->generation) {
                    token=(struct kernel_wait_token){node->task,node->generation};
                    if (delivery == CURSOR_ONE_OWNER)
                        owner = node == default_node(node->task);
                    else if (delivery == CURSOR_ALL && consumes_event(node, cursor->event)) {
                        owner = 1;
                        if (!checked_consumers && only_consumers_locked(cursor))
                            delivery = CURSOR_ONE;
                        checked_consumers = 1;
                    }
                }
            }
        }
        int notified=0;
        /* Cursor/node borrows cover both the token and callback after unlock. */
        if (token.task) {
            /* Only a successful transition consumes this notification.
             * Stale, signalled or already notified tokens cannot take it
             * from the next reader. Always visit the remaining observers. */
            if (!owner || !owner_notified) {
                notified = notify_token(&token, KERNEL_WAIT_WOKEN);
                if (owner && notified) {
                    owner_notified = 1;
#if BOAROS_USER_SMP
                    if (checked_consumers) record_delivery(&token,cursor->queue);
#endif
                }
            }
        }
        if (callback) {
            kernel_preempt_disable();
            if (!node->task && node->exclusive && delivery != CURSOR_CLOSE)
                claimed |= node->exclusive(node, cursor->event, claimed);
            else
                callback(node,reason,cursor->event);
            kernel_preempt_enable();
            notified=1;
        }
        /* A borrowed node keeps its sequence until returned. Registrations
         * after this snapshot cannot follow its last captured node. */
        if ((notified && delivery == CURSOR_ONE) || node->sequence==cursor->sequence) break;
        kernel_wait_cursor_advance(cursor);
    }
    kernel_wait_cursor_end(cursor);
    cpu->wait_notification_depth--;
    return owner_notified;
}
void kernel_wait_cursor_wake(struct kernel_wait_cursor *cursor, int all)
{ cursor_wake_reason(cursor,all ? CURSOR_ALL : CURSOR_ONE,KERNEL_WAIT_WOKEN); }
int kernel_wait_cursor_wake_one_owner(struct kernel_wait_cursor *cursor)
{ return cursor_wake_reason(cursor,CURSOR_ONE_OWNER,KERNEL_WAIT_WOKEN); }
void kernel_wait_queue_pollfree(struct kernel_wait_queue *queue)
{
    struct kernel_wait_cursor cursor={0};
    KERNEL_IRQ_SCOPE(irq);
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
        if (queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED || queue->closed) __builtin_trap();
        queue->closed=1;
        (void)cursor_prepare_queue_locked(queue,&cursor,1,0,0);
    }
    cursor_wake_reason(&cursor,CURSOR_CLOSE,KERNEL_WAIT_POLL_FREE);
}
static enum kernel_scheduler_status wake(struct kernel_wait_queue *queue, int all, bool readers)
{
    if (!queue || queue->initialized != KERNEL_WAIT_QUEUE_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    if (!kernel_wait_backend_initialized()) return KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED;
    if (arch_interrupt_is_enabled()) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    if (!kernel_wait_queue_registrations(queue)) return KERNEL_SCHEDULER_STATUS_OK;
    struct kernel_wait_token token={0};
    struct kernel_wait_cursor cursor;
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
        struct kernel_wait_node *node=queue->head;
        if (node && node==queue->tail && !node->callback && !node->event_mask &&
            node->generation && node->task && node==default_node(node->task)) {
            if (BOAROS_LOCK_DEBUG) queue_shape(queue);
            if (node->borrow_owner!=queue) __builtin_trap();
            token=(struct kernel_wait_token){node->task,node->generation};
            kernel_wait_task_pin(token.task);
            /* A committed wait must unlink on notification. Do it under
             * this queue lock before acquiring the destination run lock.
             * A prepared owner still handles its own early completion. */
            if (kernel_wait_record_phase(wait_record(token.task))==KERNEL_WAIT_COMMITTED)
                kernel_wait_node_remove_locked(node);
        } else if (!cursor_prepare_queue_locked(queue,&cursor,0,0,0))
            return KERNEL_SCHEDULER_STATUS_OK;
    }
    /* Later registrations belong to the next wake. The owner still
     * finishes the generation and waits for outstanding cursor borrows. */
    if (token.task) {
        int notified=notify_token(&token,KERNEL_WAIT_WOKEN);
#if BOAROS_USER_SMP
        if (readers && notified) record_delivery(&token,queue);
#else
        (void)readers; (void)notified;
#endif
        kernel_wait_task_unpin(token.task);
    } else kernel_wait_cursor_wake(&cursor,all);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_queue_wake_one(struct kernel_wait_queue *queue) { return wake(queue, 0, false); }
enum kernel_scheduler_status kernel_wait_queue_wake_all(struct kernel_wait_queue *queue) { return wake(queue, 1, false); }
#if BOAROS_USER_SMP
enum kernel_scheduler_status kernel_wait_queue_wake_readers(struct kernel_wait_queue *queue) { return wake(queue, 1, true); }
#endif
enum kernel_scheduler_status kernel_wait_queue_close(struct kernel_wait_queue *queue)
{
    if (!queue || queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    KERNEL_IRQ_SCOPE(irq);
    struct kernel_wait_cursor cursor={0};
    {
        KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
        queue_shape(queue);queue->closed=1;
        (void)cursor_prepare_queue_locked(queue,&cursor,1,0,0);
    }
    cursor_wake_reason(&cursor,CURSOR_CLOSE,KERNEL_WAIT_WOKEN);
    return KERNEL_SCHEDULER_STATUS_OK;
}
enum kernel_scheduler_status kernel_wait_queue_destroy(struct kernel_wait_queue *queue)
{
    if (!queue || queue->initialized!=KERNEL_WAIT_QUEUE_INITIALIZED)
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    if (!queue->closed) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
    queue_shape(queue);
    if (kernel_wait_queue_registrations(queue) || queue->borrows) return KERNEL_SCHEDULER_STATUS_BUSY;
    /* Keep the embedded lock intact until its guard has actually released it. */
    queue->initialized=0;queue->closed=0;queue->sequence=0;
    return KERNEL_SCHEDULER_STATUS_OK;
}
