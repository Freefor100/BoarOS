#include <kernel/aio.h>
#include <kernel/scheduler.h>
#include "private.h"

#include <kernel/errno.h>
#include <kernel/futex.h>
#include <kernel/mm.h>
#include <kernel/syscall.h>
#include <kernel/page.h>
#include <kernel/memory_object.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>
#include <kernel/heap.h>

#include "futex_internal.h"

struct futex_bucket futex_buckets[FUTEX_BUCKETS];
struct kernel_wait_queue futex_wait_queues[FUTEX_WAIT_QUEUES];
enum { FUTEX_WAKE_SHORT_QUEUE = 16 };

#if BOAROS_USER_SMP && defined(KERNEL_MM_LOCAL_FUTEX_LOAD)
/* An untimed wait may immediately follow a private wake on the same word.
 * Remember only the last remote handoff on this CPU, never a peer pointer.
 * The dispatch stamp discards the hint across a context switch. */
enum { FUTEX_HANDOFF_NS = 12000U };
struct futex_handoff {
    uint64_t identity, offset, dispatch, sent;
} __attribute__((aligned(64)));
static struct futex_handoff recent[BOAROS_MAX_CPUS];

static void remember_remote_wake(const struct kernel_futex_key *key)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    recent[cpu->logical_id] = (struct futex_handoff){
        key->identity, key->offset, cpu->accounting_dispatch_ticks, kernel_time_raw_ns()
    };
}

static void await_remote_reply(struct kernel_task *task, const struct kernel_futex_key *key)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct futex_handoff *last = &recent[cpu->logical_id];
    uint64_t sent = last->sent;
    last->sent = 0;
    if (!sent || last->dispatch != cpu->accounting_dispatch_ticks ||
        last->identity != key->identity || last->offset != key->offset ||
        __atomic_load_n(&task->scheduling.priority, __ATOMIC_RELAXED) ||
        __atomic_load_n(&cpu->runqueue.count, __ATOMIC_RELAXED)) return;
    uint64_t start = kernel_time_raw_ns();
    if (start - sent > FUTEX_HANDOFF_NS) return;

    /* The node is already linked and both locks are released. Only the
     * ordinary notifier can complete this wait. Stop as soon as this CPU
     * has work or the short reply interval expires. */
    for (unsigned i = 0; i < 1024; i++) {
        if (kernel_wait_record_phase(&task->wait) != KERNEL_WAIT_PREPARED ||
            kernel_cpu_schedule_requested(cpu)) break;
        if ((i & 7U) == 7U && (kernel_time_raw_ns() - start >= FUTEX_HANDOFF_NS ||
            __atomic_load_n(&cpu->runqueue.count, __ATOMIC_RELAXED))) break;
    }
}
#endif

/* 桶表在任务与secondary发布前初始化，热路径只取得实际桶资格。 */
void kernel_futex_init(void)
{
    for (unsigned i = 0; i < FUTEX_WAIT_QUEUES; i++)
        kernel_wait_queue_init(&futex_wait_queues[i]);
    for (unsigned i = 0; i < FUTEX_BUCKETS; i++)
        kernel_mutex_init(&futex_buckets[i].operation, 26, (uintptr_t)i + 1U);
}

static int futex_waiter_matches(struct kernel_wait_node *node,
    struct kernel_wait_queue *queue, const struct kernel_futex_key *key)
{
    return node->task && node->queue == queue &&
        futex_key_equal(&futex_entry(node)->key, key) && !futex_entry(node)->woken;
}

static void futex_order_entry_locked(struct kernel_wait_queue *queue,struct kernel_futex_entry *entry)
{
    /* 与Linux futex桶一致：登记时的基础RT优先级，其余线程按FIFO。 */
    struct kernel_wait_node *at=queue->head,*node=&entry->node;
    while(at!=node && futex_entry(at)->priority>=entry->priority)at=at->next;
    if(at==node)return;
    queue->tail=node->previous;
    if(node->previous)node->previous->next=0;
    node->previous=at->previous;node->next=at;
    if(at->previous)at->previous->next=node;else queue->head=node;
    at->previous=node;
}

void futex_bind_entry_locked(struct kernel_wait_queue *queue,struct kernel_futex_entry *entry,
    const struct kernel_wait_token *token)
{
    if(kernel_wait_node_bind_locked(queue,&entry->node,token))__builtin_trap();
    if (entry->priority) futex_order_entry_locked(queue,entry);
}
/* 每个排队项独立消费；超时/信号通知不等于调用者已经摘除该项。 */
static int futex_wake_entry_locked(struct kernel_wait_node *node,struct kernel_wait_token *token)
{
    struct kernel_futex_entry *entry=futex_entry(node);
    if(entry->kind==FUTEX_ENTRY_REQUEUE_PI)return -KERNEL_EINVAL;
    kernel_wait_task_pin(node->task);
    *token=(struct kernel_wait_token){node->task,node->generation};
    __atomic_store_n(&entry->woken,1,__ATOMIC_RELEASE);
    /* The token borrow keeps the vector alive through notification. */
    if (entry->kind == FUTEX_ENTRY_VECTOR)
        __atomic_store_n(&entry->vector->notified,1,__ATOMIC_RELEASE);
    kernel_wait_node_remove_locked(node);
    return 1;
}
void kernel_futex_request_release(struct kernel_futex_request *request)
{
    if(kernel_wait_record_phase(&request->task->wait)!=KERNEL_WAIT_FINISHED)__builtin_trap();
    /* token和节点借用已经结束；此时由执行者或独占退出清理者拥有请求。 */
    if(request->task->futex_request!=request)__builtin_trap();
    request->task->futex_request=0;
    for(unsigned i=0;i<request->count;i++)futex_key_release(&request->entries[i].key);
    if(request->heap)kernel_heap_release(request->heap,request->entries);
}
void kernel_futex_abort(struct kernel_task *task)
{ if(task->futex_request)kernel_futex_request_release(task->futex_request); }

/* 桶操作锁跨扫描保留比较/登记/迁移的次序，raw内扫描有界。
 * moved个源后备引用由caller在解桶锁、归还用户pin之后释放。 */
static int64_t futex_wake(const struct kernel_futex_key *source,
    uint32_t count, uint32_t requeue, const struct kernel_futex_key *target,
    uint32_t bitset, uint32_t *moved_count, unsigned source_slot,
    unsigned target_slot)
{
    struct futex_bucket *bucket = futex_slot_bucket(source_slot);
    struct kernel_wait_queue *queue = futex_slot_queue(source_slot);
    struct kernel_wait_queue *destination = target ? futex_slot_queue(target_slot) : 0;
    struct kernel_wait_cursor cursor;
    uint32_t woken = 0, moved = 0;
    int error=0;
    if (__atomic_load_n(&bucket->pi_states,__ATOMIC_RELAXED)) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if (futex_pi_conflict_locked(bucket,source))return -KERNEL_EINVAL;
    }
    /* The operation guard or the IRQ-off UP path excludes registration and
     * requeue while we examine the source queue. */
    if (!kernel_wait_queue_registrations(queue)) {
        if (moved_count) *moved_count=0;
        return 0;
    }
    if (!target) {
        struct kernel_wait_token tokens[FUTEX_WAKE_SHORT_QUEUE];
        int short_scan=0;
        {
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
            /* UP has no remote queue reader. Publish short-chain wakes in
             * this IRQ-off control section instead of acquiring it per item. */
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
#else
            KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
#endif
            /* 短链一次摘队；每个真实task借用覆盖锁外通知与owner的finish。 */
            if (queue->registrations <= FUTEX_WAKE_SHORT_QUEUE) {
                short_scan=1;
                struct kernel_wait_node *node=queue->head;
                while (node && woken<count) {
                    struct kernel_wait_node *next=node->next;
                    if (futex_waiter_matches(node,queue,source) &&
                        (futex_entry(node)->bitset & bitset)) {
                        int result=futex_wake_entry_locked(node,&tokens[woken]);
                        if(result<0){error=result;break;}
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
                        (void)kernel_wait_notify_locked(&tokens[woken],KERNEL_WAIT_WOKEN);
                        kernel_wait_task_unpin(tokens[woken].task);
#endif
                        woken++;
                    }
                    node=next;
                }
            }
        }
        if(short_scan) {
#if BOAROS_MAX_CPUS > 1 || BOAROS_LOCK_DEBUG || BOAROS_COST_DIAGNOSTICS
            for(unsigned i=0;i<woken;i++) {
                if(kernel_wait_notify(&tokens[i],KERNEL_WAIT_WOKEN))__builtin_trap();
                kernel_wait_task_unpin(tokens[i].task);
            }
#endif
            if (moved_count) *moved_count = 0;
            return error?error:(int64_t)woken;
        }
    }
    kernel_wait_cursor_begin(queue, &cursor);
    while (cursor.node && (woken < count || moved < requeue)) {
        struct kernel_wait_node *node = cursor.node;
        struct kernel_task *task = node->task;
        struct kernel_wait_token token={0};
        int move = 0;
        {
            KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
            if (futex_waiter_matches(node, queue, source)) {
                if (woken < count && (futex_entry(node)->bitset & bitset)) {
                    int result=futex_wake_entry_locked(node,&token);
                    if(result<0) { error=result;goto finished; }
                    woken++;
                } else if(moved<requeue) {
                    if(futex_entry(node)->kind==FUTEX_ENTRY_REQUEUE_PI) {
                        error=-KERNEL_EINVAL;goto finished;
                    }
                    move=1;
                    kernel_wait_task_pin(task);
                }
            }
        }
        if(token.task) {
            if(kernel_wait_notify(&token,KERNEL_WAIT_WOKEN))__builtin_trap();
            kernel_wait_task_unpin(token.task);
        }
        if (move) {
            /* 当前node借用覆盖task_pin，放游标后task借用阻止finish回收。
             * 桶操作锁排除同一等待队列的其他futex游标。 */
            kernel_wait_cursor_advance(&cursor);
            {
                struct kernel_wait_queue *first=queue,*second=destination;
                if((uintptr_t)first>(uintptr_t)second) {first=destination;second=queue;}
                KERNEL_RAW_SCOPE(first_guard,&first->lock);
                struct kernel_raw_guard second_guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
                if(second!=first)kernel_raw_lock_acquire(&second->lock,&second_guard);
                if (node->queue == queue && futex_key_equal(&futex_entry(node)->key, source)) {
                    enum kernel_scheduler_status result =
                        kernel_wait_node_move_locked(node, destination);
                    if (result == KERNEL_SCHEDULER_STATUS_OK) {
                        futex_key_hold(target);
                        futex_entry(node)->key = *target;
                        if (destination != queue) futex_order_entry_locked(destination,futex_entry(node));
                        moved++;
                    } else if (result != KERNEL_SCHEDULER_STATUS_EMPTY) __builtin_trap();
                }
            }
            kernel_wait_task_unpin(task);
            continue;
        }
        kernel_wait_cursor_advance(&cursor);
    }
finished:
    kernel_wait_cursor_end(&cursor);
    if (moved_count) *moved_count = moved;
    return error?error:(int64_t)woken + moved;
}

static uint32_t futex_wake_count(uint32_t count)
{
    /* legacy WAKE/WAKE_OP先唤醒再比较signed count，非正数仍可唤醒一个。 */
    return (int32_t)count <= 0 ? 1U : count;
}

static int futex_atomic_op(uint32_t *word, uint32_t encoded)
{
    unsigned op = (encoded >> 28) & 7U, comparison = (encoded >> 24) & 15U;
    int32_t argument = (int32_t)(encoded << 8) >> 20;
    int32_t compare_argument = (int32_t)(encoded << 20) >> 20;
    uint32_t operand = (uint32_t)argument, old;
    if (encoded & UINT32_C(0x80000000)) operand = UINT32_C(1) << (operand & 31U);
    switch (op) {
    case 0: old = __atomic_exchange_n(word, operand, __ATOMIC_SEQ_CST); break;
    case 1: old = __atomic_fetch_add(word, operand, __ATOMIC_SEQ_CST); break;
    case 2: old = __atomic_fetch_or(word, operand, __ATOMIC_SEQ_CST); break;
    case 3: old = __atomic_fetch_and(word, ~operand, __ATOMIC_SEQ_CST); break;
    case 4: old = __atomic_fetch_xor(word, operand, __ATOMIC_SEQ_CST); break;
    default: return -KERNEL_ENOSYS;
    }
    /* 未知comparison仍保留已经完成的原子更新，与Linux错误顺序一致。 */
    switch (comparison) {
    case 0: return (int32_t)old == compare_argument;
    case 1: return (int32_t)old != compare_argument;
    case 2: return (int32_t)old < compare_argument;
    case 3: return (int32_t)old <= compare_argument;
    case 4: return (int32_t)old > compare_argument;
    case 5: return (int32_t)old >= compare_argument;
    default: return -KERNEL_ENOSYS;
    }
}

/* Called with local interrupts masked. On UP an idle operation lock can
 * neither become busy nor admit a waiter until this caller can sleep. */
static inline int futex_up_bucket_idle(unsigned slot)
{
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    return !kernel_rwlock_busy_locked(&futex_slot_bucket(slot)->operation.lock, 1);
#else
    (void)slot;
    return 0;
#endif
}

static int futex_numa_node(struct kernel_mm *mm, uint64_t address)
{
    address = kernel_user_access_address(address);
    if (address & 7U) return -KERNEL_EINVAL;
    if (kernel_user_range_check(address, 2 * sizeof(uint32_t))) return -KERNEL_EFAULT;

    /* The supported platforms have only node 0. With no VMA policy, MPOL
     * leaves the node unspecified; NUMA then uses the caller's node. */
    uint64_t field = address + sizeof(uint32_t);
    uint32_t node;
    struct kernel_mm_user_pin pin = {0};
    if (kernel_mm_try_futex_read(mm, field, &node)) {
        if (kernel_mm_resolve_user_pin(mm, field, KERNEL_MM_READ, &pin)) return -KERNEL_EFAULT;
        const uint32_t *word = (const void *)((const unsigned char *)pin.page + (field & BOAROS_PAGE_MASK));
        node = __atomic_load_n(word, __ATOMIC_RELAXED);
        kernel_mm_unpin_user_page(&pin);
    }
    if (node != UINT32_MAX) return node ? -KERNEL_EINVAL : 0;

    enum kernel_mm_status pinned = kernel_mm_pin_user_page(mm, field, KERNEL_MM_WRITE, &pin);
    if (pinned == KERNEL_MM_STATUS_NOT_MAPPED || pinned == KERNEL_MM_STATUS_ACCESS)
        pinned = kernel_mm_resolve_user_pin(mm, field, KERNEL_MM_WRITE, &pin);
    if (pinned) return -KERNEL_EFAULT;
    uint32_t *word = (void *)((unsigned char *)pin.page + (field & BOAROS_PAGE_MASK));
    __atomic_store_n(word, 0U, __ATOMIC_RELAXED);
    kernel_mm_unpin_user_page(&pin);
    return 0;
}

int64_t futex_prepare_numa(struct kernel_task *task, const uint64_t *addresses,
    unsigned count, uint32_t operation, unsigned pin_index, uint32_t access,
    struct kernel_futex_key *keys, struct kernel_mm_user_pin *pin,
    enum kernel_scheduler_status *status)
{
    for (unsigned i = 0; i < count; ++i) {
        int64_t result = futex_numa_node(&task->mm, addresses[i]);
        if (!result)
            result = futex_prepare_mm(task, &addresses[i], 1, operation, 0,
                                      count == 1 ? access : 0, &keys[i], pin, status);
        if (result || *status) {
            while (i) futex_key_release(&keys[--i]);
            return result;
        }
        /* Linux directs explicit private node keys to the global table.
         * Keep that partition distinct from ordinary private waiters.
         * The byte offset of a private key is always word aligned. */
        if (operation & FUTEX_PRIVATE) keys[i].offset |= 1U;
    }

    if (count == 1 || !access ||
        !kernel_mm_try_futex_pin(&task->mm, addresses[pin_index], 1, access, &keys[pin_index], pin))
        return 0;
    /* A shared mapping changed or the read needs a fault. No backing
     * reference survives into the common two-address preparation. */
    futex_key_release(&keys[1]);
    futex_key_release(&keys[0]);
    return futex_prepare_mm(task, addresses, count, operation, pin_index, access,
                            keys, pin, status);
}

static __attribute__((noinline)) int64_t fault_private_wait_word(struct kernel_task *task,
    uint64_t address, uint32_t operation, enum kernel_scheduler_status *status)
{
    struct kernel_futex_key resolved;
    struct kernel_mm_user_pin pin = {0};
    int64_t result = futex_prepare_mm(task, &address, 1, operation, 0, KERNEL_MM_READ,
                                     &resolved, &pin, status);
    if (!result && !*status) kernel_mm_unpin_user_page(&pin);
    return result;
}

/* Only a successful comparison needs a queue node. Finish constructing
 * both records before exposing either to wake, requeue or exit cleanup. */
static inline void prepare_single_wait(struct kernel_task *task,
    struct kernel_futex_entry *entry, struct kernel_futex_request *request,
    const struct kernel_futex_key *key, uint32_t bitset, unsigned priority)
{
    if (task->futex_request) __builtin_trap();
    *entry = (struct kernel_futex_entry){
        .node = {.task = task}, .key = *key, .bitset = bitset, .priority = priority
    };
    *request = (struct kernel_futex_request){.task = task, .entries = entry, .count = 1};
    task->futex_request = request;
}

static int64_t futex_wait_until(struct kernel_task *task, uint64_t address,
    uint32_t operation, uint32_t value, int legacy, int has_timeout, uint64_t deadline_ns,
    uint32_t bitset, enum kernel_scheduler_status *status)
{
    struct kernel_futex_key key;
    struct kernel_mm_user_pin pin, *held = NULL;
    struct kernel_lock_guard guard = {0};
    int realtime = (operation & FUTEX_CLOCK_REALTIME) != 0;
    int private = (operation & FUTEX_PRIVATE) != 0;
    unsigned slot = 0;
    uint32_t actual;
    int shared_ready = 0;
    struct kernel_futex_entry entry;
    struct kernel_futex_request request;
#ifdef KERNEL_MM_LOCAL_FUTEX_LOAD
    if (private && !has_timeout && !(operation & FUTEX_NUMA_KEY)) {
        int64_t result = futex_prepare(task, &address, 1, operation, 0, 0, &key, NULL, status);
        if (*status != KERNEL_SCHEDULER_STATUS_OK || result) return result;
        slot = futex_slot(&key);
        struct futex_bucket *bucket = futex_slot_bucket(slot);
        unsigned priority = futex_wait_priority(task);
        int matched = 0, fast = 0;
        {
            KERNEL_RAW_SCOPE(meta, &bucket->operation.lock.metadata);
            if (!kernel_rwlock_busy_locked(&bucket->operation.lock, 1) &&
                kernel_mm_try_futex_read_local(&task->mm, address, &actual)) {
                fast = 1;
                if (actual == value) {
                    matched = 1;
                    prepare_single_wait(task, &entry, &request, &key, bitset, priority);
                    struct kernel_wait_queue *queue = futex_slot_queue(slot);
                    KERNEL_IRQ_LOCK_SCOPE(queue_guard, &queue->lock);
                    *status = kernel_wait_prepare_node_locked(queue, &entry.node, 1, &request.token);
                    if (!*status && entry.priority) futex_order_entry_locked(queue, &entry);
                }
            } else {
                /* The ordinary path needs the same bucket. Keep our place
                 * while acquiring the grant, then drop raw protection before
                 * taking the (lower ranked) address-space lock. */
                kernel_mutex_lock_metadata(&bucket->operation, &guard, &meta);
            }
        }
        if (fast) {
            if (!matched) {
                futex_key_release(&key);
                return -KERNEL_EAGAIN;
            }
            goto finish_wait;
        }
        goto slow_lock;
    }
#endif
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    if (!private && !(operation & FUTEX_NUMA_KEY) &&
        !kernel_mm_try_resident_shared_futex(&task->mm, address, &key, &actual)) {
        slot = futex_slot(&key);
        shared_ready = futex_up_bucket_idle(slot);
        if (!shared_ready) futex_key_release(&key);
    }
#endif
    if (!shared_ready) {
        if (!private) {
            pin = (struct kernel_mm_user_pin){0};
            held = &pin;
        }
        int64_t result = futex_prepare(task, &address, 1, operation, 0,
                                       private ? 0 : KERNEL_MM_READ, &key, held, status);
        if (*status != KERNEL_SCHEDULER_STATUS_OK || result) return result;
        slot = futex_slot(&key);
#ifdef KERNEL_MM_LOCAL_FUTEX_LOAD
slow_lock: ;
#endif
        struct futex_bucket *bucket = futex_slot_bucket(slot);
        for (;;) {
            int idle = private && futex_up_bucket_idle(slot);
            if (!idle && !guard.lock) kernel_mutex_lock(&bucket->operation, &guard);
            if (!private) {
                uint32_t *word = (uint32_t *)((unsigned char *)pin.page + (address & BOAROS_PAGE_MASK));
                actual = __atomic_load_n(word, __ATOMIC_ACQUIRE);
                break;
            }
            enum kernel_mm_status read = kernel_mm_try_futex_read(&task->mm, address, &actual);
            if (read == KERNEL_MM_STATUS_OK) break;
            if (!idle) kernel_lock_release(&guard);
            if (read != KERNEL_MM_STATUS_CONFLICT) {
                futex_key_release(&key);
                *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
                return 0;
            }
            /* Fault and pin admission may sleep; restart the comparison. */
            int64_t fault_result = fault_private_wait_word(task, address, operation, status);
            if (*status != KERNEL_SCHEDULER_STATUS_OK || fault_result) return fault_result;
        }
    }
    if (actual != value) {
        if (guard.lock) kernel_lock_release(&guard);
        if (held) kernel_mm_unpin_user_page(held);
        futex_key_release(&key);
        return -KERNEL_EAGAIN;
    }
    /* On UP, no scheduling point separates a read at an idle bucket from
     * node publication. Other callers still hold the operation guard. */
    prepare_single_wait(task, &entry, &request, &key, bitset, 0);
    uint64_t effective = has_timeout && legacy ?
        kernel_time_slack_deadline(realtime ? KERNEL_TIME_REALTIME : KERNEL_TIME_MONOTONIC,
                                   deadline_ns, kernel_task_timerslack_get(task)) : deadline_ns;
    *status=has_timeout && realtime ?
        kernel_wait_prepare_realtime(0,effective,1,&request.token) :
        has_timeout ? kernel_wait_prepare_monotonic(0,effective,1,&request.token) :
        KERNEL_SCHEDULER_STATUS_OK;
    if(!*status) {
        entry.priority=futex_wait_priority(task);
        struct kernel_wait_queue *queue=futex_slot_queue(slot);
        KERNEL_IRQ_LOCK_SCOPE(queue_guard,&queue->lock);
        if (has_timeout) futex_bind_entry_locked(queue,&entry,&request.token);
        else {
            *status = kernel_wait_prepare_node_locked(queue, &entry.node, 1, &request.token);
            if (!*status && entry.priority) futex_order_entry_locked(queue, &entry);
        }
    }
    /* token登记后不再取得任何可睡眠锁；先放桶锁再归还pin，MM编辑可排空它。 */
    if (guard.lock) kernel_lock_release(&guard);
    if (held) kernel_mm_unpin_user_page(held);
#ifdef KERNEL_MM_LOCAL_FUTEX_LOAD
finish_wait:
#endif
    if (*status != KERNEL_SCHEDULER_STATUS_OK) {
        kernel_futex_request_release(&request);
        return 0;
    }
#if BOAROS_USER_SMP && defined(KERNEL_MM_LOCAL_FUTEX_LOAD)
    if (private && !has_timeout && !(operation & FUTEX_NUMA_KEY))
        await_remote_reply(task, &key);
#endif
    enum kernel_wait_wake_reason reason;
    *status = kernel_wait_park_and_finish(&request.token, &reason);
    if (*status && kernel_wait_finish(&request.token) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    int woken=entry.woken;
    kernel_futex_request_release(&request);
    if (*status != KERNEL_SCHEDULER_STATUS_OK || woken) return 0;
    if (reason == KERNEL_WAIT_TIMEOUT) return -KERNEL_ETIMEDOUT;
    if (reason == KERNEL_WAIT_SIGNALLED) {
        if (legacy && has_timeout) kernel_signal_note_futex_timed_restart(task, address,
            operation, value, deadline_ns, bitset);
        return -KERNEL_ERESTARTSYS;
    }
    return 0;
}

static int64_t futex_read_timeout(struct kernel_task *task, uint64_t timeout,
    uint64_t *deadline_ns, enum kernel_scheduler_status *status)
{
    struct { int64_t seconds, nanoseconds; } duration;
    size_t copied;
    enum kernel_uaccess_status access = kernel_copy_from_user(&task->mm, &duration,
        timeout, sizeof(duration), &copied);
    if (access != KERNEL_UACCESS_STATUS_OK && access != KERNEL_UACCESS_STATUS_FAULT) {
        *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        return 0;
    }
    if (access != KERNEL_UACCESS_STATUS_OK || copied != sizeof(duration))
        return -KERNEL_EFAULT;
    if (duration.seconds < 0 || duration.nanoseconds < 0 ||
        duration.nanoseconds >= 1000000000) return -KERNEL_EINVAL;
    __uint128_t ns = (__uint128_t)(uint64_t)duration.seconds * 1000000000U +
        (uint64_t)duration.nanoseconds;
    *deadline_ns = ns > INT64_MAX ? INT64_MAX : (uint64_t)ns;
    return 0;
}

#if BOAROS_MAX_CPUS > 1
static bool futex_detach_one(struct futex_bucket *bucket,struct kernel_wait_queue *queue,
    const struct kernel_futex_key *key,uint32_t mask,struct kernel_wait_token *token,int *result)
{
    /* The caller holds the bucket operation lock. Leave PI and long queues
     * to the common scanner. A detached task carries its own wake borrow. */
    if (__atomic_load_n(&bucket->pi_states,__ATOMIC_RELAXED)) return false;
    *result=0;
    if (!kernel_wait_queue_registrations(queue)) return true;
    KERNEL_IRQ_LOCK_SCOPE(guard,&queue->lock);
    if (queue->registrations>FUTEX_WAKE_SHORT_QUEUE) return false;
    for (struct kernel_wait_node *node=queue->head;node;node=node->next) {
        if (futex_waiter_matches(node,queue,key) && (futex_entry(node)->bitset&mask)) {
            *result=futex_wake_entry_locked(node,token);
            break;
        }
    }
    return true;
}
#endif

#if BOAROS_MAX_CPUS > 1
static void wake_detached(const struct kernel_wait_token *token, const struct kernel_futex_key *key)
{
    /* Finish the borrow before sending the IPI. Otherwise a remote waiter
     * can resume while its notifier is still running firmware. */
    struct kernel_cpu_notification_batch batch;
    kernel_cpu_notification_batch_begin(&batch);
    if (kernel_wait_notify(token,KERNEL_WAIT_WOKEN)) __builtin_trap();
#if BOAROS_USER_SMP && defined(KERNEL_MM_LOCAL_FUTEX_LOAD)
    int remote = key->kind == KERNEL_FUTEX_KEY_PRIVATE &&
        __atomic_load_n(&token->task->cpu, __ATOMIC_RELAXED) != kernel_cpu_current();
#else
    (void)key;
#endif
    kernel_wait_task_unpin(token->task);
    kernel_cpu_notification_batch_end(&batch);
#if BOAROS_USER_SMP && defined(KERNEL_MM_LOCAL_FUTEX_LOAD)
    if (remote) remember_remote_wake(key);
#endif
}
#endif

static int64_t futex_wake_word(struct kernel_task *task, uint64_t address,
    uint32_t operation, uint32_t count, uint32_t mask, enum kernel_scheduler_status *status)
{
    struct kernel_futex_key key;
    int64_t result = futex_prepare(task, &address, 1, operation, 0, 0, &key, 0, status);
    if (result || *status) return result;

    if (count) {
        unsigned slot = futex_slot(&key);
        struct futex_bucket *bucket = futex_slot_bucket(slot);
        if (futex_up_bucket_idle(slot) &&
            !__atomic_load_n(&bucket->pi_states, __ATOMIC_RELAXED)) {
            uint32_t queued = kernel_wait_queue_registrations(futex_slot_queue(slot));
            if (queued <= FUTEX_WAKE_SHORT_QUEUE) {
                /* This scan and its notifications never schedule. The idle
                 * bucket stays exclusive on UP until the scan is complete. */
                if (queued) result = futex_wake(&key, count, 0, 0, mask, 0, slot, 0);
                futex_key_release(&key);
                return result;
            }
        }
#if BOAROS_MAX_CPUS > 1 && !BOAROS_COST_DIAGNOSTICS
        if (count == 1) {
            struct kernel_wait_token token = {0};
            int detached = 0;
            int handled = 0;
            {
                KERNEL_RAW_SCOPE(meta, &bucket->operation.lock.metadata);
                if (!kernel_rwlock_busy_locked(&bucket->operation.lock, 1))
                    handled = futex_detach_one(bucket, futex_slot_queue(slot), &key, mask,
                                               &token, &detached);
            }
            if (handled) {
                if (detached > 0) wake_detached(&token,&key);
                futex_key_release(&key);
                return detached;
            }
        }
#endif
        struct kernel_lock_guard guard = {0};
        kernel_mutex_lock(&bucket->operation, &guard);
#if BOAROS_MAX_CPUS > 1
        if (count==1) {
            struct kernel_wait_token token={0};
            int detached;
            if (futex_detach_one(bucket,futex_slot_queue(slot),&key,mask,&token,&detached)) {
                kernel_lock_release(&guard);
                if (detached > 0) wake_detached(&token,&key);
                futex_key_release(&key);
                return detached;
            }
        }
#endif
        struct kernel_cpu_notification_batch notifications;
        kernel_cpu_notification_batch_begin(&notifications);
        result = futex_wake(&key, count, 0, 0, mask, 0, slot, 0);
        kernel_lock_release(&guard);
        kernel_cpu_notification_batch_end(&notifications);
    }
    futex_key_release(&key);
    return result;
}

static int64_t futex_update_pair(struct kernel_task *task, uint64_t address,
    uint64_t address2, uint32_t operation, uint32_t command, uint32_t wake_count,
    uint32_t second_count, uint32_t value, enum kernel_scheduler_status *status)
{
    uint64_t addresses[2] = {address, address2};
    struct kernel_futex_key keys[2];
    struct kernel_mm_user_pin pin = {0};
    struct kernel_lock_guard guards[2] = {0};
    unsigned resolved[2];
    uint32_t access = command == 4U ? KERNEL_MM_READ : command == 5U ? KERNEL_MM_WRITE : 0;
    int private_compare = command == 4U && (operation & FUTEX_PRIVATE);
    int wake_op = command == 5U;
    int unknown_op = wake_op && ((value >> 28) & 7U) > 4U;
    /* 私有键只依赖地址空间与地址，无法执行的操作无需先访问用户字。 */
    if (unknown_op && (operation & FUTEX_PRIVATE)) access = 0;
    unsigned pin_index = wake_op ? 1 : 0;
    int64_t result = futex_prepare(task, addresses, 2, operation, pin_index,
                                   private_compare ? 0 : access, keys, &pin, status);
    if (result || *status) return result;

    int have_buckets = 0;
    int compared = 0;
    uint32_t moved = 0;
    if (private_compare) {
        int idle = futex_up_bucket_idle(futex_slot(&keys[0])) &&
                   futex_up_bucket_idle(futex_slot(&keys[1]));
        if (!idle) {
            futex_lock_buckets(keys, 2, resolved, guards);
            have_buckets = 1;
        }
        uint32_t actual;
        if (kernel_mm_try_futex_read(&task->mm, address, &actual) == KERNEL_MM_STATUS_OK) {
            if (actual != value) {
                if (have_buckets) futex_unlock_buckets(guards);
                return -KERNEL_EAGAIN;
            }
            compared = 1;
        } else {
            /* Slow user access can fault. Prepare both keys and borrow the
             * source page on the existing path outside the futex locks. */
            if (have_buckets) futex_unlock_buckets(guards);
            have_buckets = 0;
            struct kernel_futex_key resolved_key;
            result = futex_prepare_mm(task, &address, 1, operation, 0,
                                      access, &resolved_key, &pin, status);
            if (result || *status) return result;
        }
    }
    if (!have_buckets) futex_lock_buckets(keys, 2, resolved, guards);

    uint32_t *word = pin.registration ? (uint32_t *)((unsigned char *)pin.page +
                                       (addresses[pin_index] & BOAROS_PAGE_MASK)) : 0;
    if (command == 4U && !compared && __atomic_load_n(word, __ATOMIC_ACQUIRE) != value) {
        futex_unlock_buckets(guards);
        result = -KERNEL_EAGAIN;
        goto release;
    }

    struct kernel_cpu_notification_batch notifications;
    kernel_cpu_notification_batch_begin(&notifications);
    if (wake_op) {
        int comparison = unknown_op ? -KERNEL_ENOSYS : futex_atomic_op(word, value);
        if (comparison < 0) result = comparison;
        else {
            result = futex_wake(&keys[0], futex_wake_count(wake_count), 0, 0,
                                FUTEX_BITSET_MATCH_ANY, 0, resolved[0], 0);
            if (result >= 0 && comparison) {
                int64_t second = futex_wake(&keys[1], futex_wake_count(second_count), 0, 0,
                    FUTEX_BITSET_MATCH_ANY, 0, resolved[1], 0);
                result = second < 0 ? second : result + second;
            }
        }
    } else result = futex_wake(&keys[0], wake_count, second_count, &keys[1],
                               FUTEX_BITSET_MATCH_ANY, &moved, resolved[0], resolved[1]);
    futex_unlock_buckets(guards);
    kernel_cpu_notification_batch_end(&notifications);
release:
    if (pin.registration) kernel_mm_unpin_user_page(&pin);
    while (moved--) {
        struct kernel_futex_key retired = keys[0];
        futex_key_release(&retired);
    }
    futex_key_release(&keys[1]);
    futex_key_release(&keys[0]);
    return result;
}

int64_t kernel_futex(struct kernel_task *task, uint64_t address,
                     uint32_t operation, uint32_t value,
                     uint64_t timeout_or_count, uint64_t address2,
                     uint32_t bitset,
                     enum kernel_scheduler_status *status)
{
    uint32_t command = operation & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);
    uint64_t deadline_ns = 0U;
    int64_t result;

    *status = KERNEL_SCHEDULER_STATUS_OK;
    if (task != kernel_cpu_current()->current || arch_interrupt_is_enabled()) {
        *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        return 0;
    }
    if(command==11U)return kernel_futex_wait_requeue_pi(task,address,operation,value,timeout_or_count,address2,status);
    if(command==12U)return kernel_futex_cmp_requeue_pi(task,address,operation,value,(uint32_t)timeout_or_count,address2,bitset,status);
    if (command==6U || command==7U || command==8U || command==13U)
        return kernel_futex_pi(task,address,operation,timeout_or_count,status);
    if (command != 0U && command != 1U && command != 3U &&
        command != 4U && command != 5U &&
        command != FUTEX_WAIT_BITSET && command != FUTEX_WAKE_BITSET)
        return -KERNEL_ENOSYS;
    if ((command == 0U || command == FUTEX_WAIT_BITSET) &&
        timeout_or_count != 0U) {
        result = futex_read_timeout(task, timeout_or_count, &deadline_ns, status);
        if (result || *status) return result;
        if (command == 0U) {
            uint64_t now = kernel_time_monotonic_ns();
            deadline_ns = now >= INT64_MAX ||
                          deadline_ns > (uint64_t)INT64_MAX - now
                              ? INT64_MAX
                              : now + deadline_ns;
        }
    }
    if ((operation & FUTEX_CLOCK_REALTIME) != 0U &&
        command != FUTEX_WAIT_BITSET) return -KERNEL_ENOSYS;
    if ((command == FUTEX_WAIT_BITSET || command == FUTEX_WAKE_BITSET) &&
        bitset == 0U) return -KERNEL_EINVAL;
    int requeue = command == 3U || command == 4U;
    uint32_t second_count = (uint32_t)timeout_or_count;
    if (requeue && ((int32_t)value < 0 || (int32_t)second_count < 0))
        return -KERNEL_EINVAL;
    if ((address & 3U) != 0U) return -KERNEL_EINVAL;
    if (kernel_user_range_check(address, sizeof(uint32_t)) != KERNEL_UACCESS_STATUS_OK)
        return -KERNEL_EFAULT;
    if (command == 1U || command == FUTEX_WAKE_BITSET)
        return futex_wake_word(task, address, operation, futex_wake_count(value),
            command == FUTEX_WAKE_BITSET ? bitset : FUTEX_BITSET_MATCH_ANY, status);
    if (requeue || command == 5U)
        return futex_update_pair(task, address, address2, operation, command,
                                 value, second_count, bitset, status);
    return futex_wait_until(task, address, operation, value, 1,
                            timeout_or_count != 0U, deadline_ns,
                            command == FUTEX_WAIT_BITSET
                                ? bitset : FUTEX_BITSET_MATCH_ANY,
                            status);
}

static inline uint32_t futex2_operation(uint32_t flags)
{
    /* No per-VMA policy is installed on BoarOS's single memory node.
     * MPOL alone keeps the default key, just as Linux without a VMA policy. */
    return (flags & FUTEX_PRIVATE) | ((flags & FUTEX2_NUMA) ? FUTEX_NUMA_KEY : 0);
}

static int64_t futex2_requeue(struct kernel_task *task, const uint64_t *args,
    enum kernel_scheduler_status *status)
{
    if (!args[0] || (uint32_t)args[1]) return -KERNEL_EINVAL;
    struct futex_waitv_user source, target;
    if (sizeof(source) + sizeof(target) <= BOAROS_PAGE_SIZE - (args[0] & BOAROS_PAGE_MASK)) {
        struct futex_waitv_user pair[2];
        size_t copied;
        if (kernel_copy_from_user(&task->mm, pair, args[0], sizeof(pair), &copied) ||
            copied != sizeof(pair)) return -KERNEL_EFAULT;
        source = pair[0];
        target = pair[1];
        int error = futex2_validate_waiter(&source);
        if (!error) error = futex2_validate_waiter(&target);
        if (error) return error;
    } else {
        /* Preserve the order of validation and faults when the pair spans pages. */
        int error = futex2_read_waiter(task, args[0], &source);
        if (error) return error;
        error = futex2_read_waiter(task, args[0] + sizeof(source), &target);
        if (error) return error;
    }
    if (source.flags != target.flags) return -KERNEL_EINVAL;
    if ((int32_t)args[2] < 0 || (int32_t)args[3] < 0) return -KERNEL_EINVAL;

    return futex_update_pair(task, source.address, target.address, futex2_operation(source.flags),
        4U, (uint32_t)args[2], (uint32_t)args[3], (uint32_t)source.value, status);
}

int64_t kernel_futex2(struct kernel_task *task, const struct kernel_syscall_request *request,
    enum kernel_scheduler_status *status)
{
    *status = KERNEL_SCHEDULER_STATUS_OK;
    if (task != kernel_cpu_current()->current || arch_interrupt_is_enabled()) {
        *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        return 0;
    }

    const uint64_t *args = request->arguments;
    if (request->number == LINUX_SYSCALL_FUTEX_REQUEUE)
        return futex2_requeue(task, args, status);

    int wait = request->number == LINUX_SYSCALL_FUTEX_WAIT;
    uint64_t mask = args[wait ? 2 : 1];
    uint32_t flags = (uint32_t)args[3];
    int error = futex2_validate_flags(flags, mask);
    if (error) return error;
    if (wait && args[1] > UINT32_MAX) return -KERNEL_EINVAL;
    uint32_t operation = futex2_operation(flags);
    uint64_t address = args[0];
    if (!wait) {
        if (!mask) return -KERNEL_EINVAL;
        uint32_t count = (uint32_t)args[2];
        return futex_wake_word(task, address, operation,
            count ? futex_wake_count(count) : 0, (uint32_t)mask, status);
    }

    uint64_t timeout = args[4];
    uint64_t deadline_ns = 0;
    int32_t clock = (int32_t)args[5];
    if (timeout) {
        if (clock != 0 && clock != 1) return -KERNEL_EINVAL;
        int64_t result = futex_read_timeout(task, timeout, &deadline_ns, status);
        if (result || *status) return result;
    }

    if (!mask) return -KERNEL_EINVAL;
    if (!(operation & FUTEX_NUMA_KEY)) {
        if (address & 3U) return -KERNEL_EINVAL;
        if (kernel_user_range_check(address, sizeof(uint32_t)) != KERNEL_UACCESS_STATUS_OK)
            return -KERNEL_EFAULT;
    }

    if (timeout && clock == 0) operation |= FUTEX_CLOCK_REALTIME;
    return futex_wait_until(task, address, operation, (uint32_t)args[1], 0,
        timeout != 0, deadline_ns, (uint32_t)mask, status);
}

int64_t kernel_futex_restart_timed(
    struct kernel_task *task, uint64_t address, uint32_t operation,
    uint32_t value, uint64_t deadline_ns, uint32_t bitset,
    enum kernel_scheduler_status *status)
{
    uint32_t command = operation & ~(FUTEX_PRIVATE | FUTEX_CLOCK_REALTIME);

    *status = KERNEL_SCHEDULER_STATUS_OK;
    if (task != kernel_cpu_current()->current || arch_interrupt_is_enabled()) {
        *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        return 0;
    }
    if ((command != 0U && command != FUTEX_WAIT_BITSET) ||
        ((operation & FUTEX_CLOCK_REALTIME) != 0U &&
         command != FUTEX_WAIT_BITSET) || bitset == 0U ||
        (address & 3U) != 0U ||
        kernel_user_range_check(address, sizeof(uint32_t)) !=
            KERNEL_UACCESS_STATUS_OK) {
        *status = KERNEL_SCHEDULER_STATUS_INVALID_STATE;
        return 0;
    }
    return futex_wait_until(task, address, operation, value, 1, 1,
                            deadline_ns, bitset, status);
}

static void futex_wake_user(struct kernel_task *task, uint64_t address)
{
    enum kernel_scheduler_status status = KERNEL_SCHEDULER_STATUS_OK;
    if ((address & 3U) || kernel_user_range_check(address, sizeof(uint32_t)) !=
        KERNEL_UACCESS_STATUS_OK) return;
    /* Both clear_child_tid and robust cleanup perform a shared FUTEX_WAKE
     * of one waiter, including the ordinary PI and requeue checks. */
    (void)futex_wake_word(task, address, 0, 1, FUTEX_BITSET_MATCH_ANY, &status);
}

uint32_t kernel_futex_release_mm(struct kernel_task *task)
{
    uint64_t address = task->clear_tid_address;
    uint32_t zero = 0U;
    size_t copied;

    task->clear_tid_address = 0U;
    if (address != 0U && kernel_mm_user_count(&task->mm) > 1U) {
        (void)kernel_copy_to_user(&task->mm, address, &zero, sizeof(zero), &copied);
        futex_wake_user(task, address);
    }
    /* 用户复制可能睡眠；返回前仍是 MM 使用者，不能让另一退出者误判为独占。 */
    uint32_t users = kernel_mm_remove_user(&task->mm);
    if (!users && kernel_mm_aio_registry(&task->mm)->head)
        kernel_aio_exit(&task->mm);
    return users;
}

void kernel_futex_set_robust_list(struct kernel_task *task, uint64_t head)
{
    __atomic_store_n(&task->robust_list_head,head,__ATOMIC_RELAXED);
}

uint64_t kernel_futex_get_robust_list(const struct kernel_task *task)
{
    return __atomic_load_n(&task->robust_list_head,__ATOMIC_RELAXED);
}

static int robust_read_u64(struct kernel_mm *mm, uint64_t address,
                           uint64_t *value)
{
    size_t copied = 0U;

    return kernel_copy_from_user(mm, value, address, sizeof(*value),
                                 &copied) == KERNEL_UACCESS_STATUS_OK &&
           copied == sizeof(*value);
}

static int robust_word_address(uint64_t entry, int64_t offset,
                               uint64_t *address)
{
    __int128 sum = (__int128)entry + (__int128)offset;

    if (sum < 0 || sum > UINT64_MAX) return 0;
    *address = (uint64_t)sum;
    return (*address & 3U) == 0U &&
           kernel_user_range_check(*address, sizeof(uint32_t)) ==
               KERNEL_UACCESS_STATUS_OK;
}

static int robust_release_word(struct kernel_task *task, uint64_t entry,
                               int64_t offset, uint32_t owner_tid,
                               int pending)
{
    uint64_t address;
    uint32_t value, observed;
    size_t copied = 0U;

    if (!robust_word_address(entry, offset, &address)) return 0;
    for (unsigned attempt = 0U; attempt < 32U; attempt++) {
        copied = 0U;
        if (kernel_copy_from_user(&task->mm, &value, address,
                                  sizeof(value), &copied) !=
                KERNEL_UACCESS_STATUS_OK ||
            copied != sizeof(value)) return 0;
        if ((value & FUTEX_TID_MASK) != owner_tid) {
            if (pending &&
                ((value & FUTEX_TID_MASK) == 0U ||
                 (value & FUTEX_WAITERS) == 0U))
                futex_wake_user(task, address);
            return 1;
        }
        if (kernel_user_cmpxchg_u32(
                &task->mm, address, value,
                (value & FUTEX_WAITERS) | FUTEX_OWNER_DIED,
                &observed) != KERNEL_UACCESS_STATUS_OK)
            return 0;
        if (observed != value) continue;
        if ((value & FUTEX_WAITERS) != 0U)
            futex_wake_user(task, address);
        return 1;
    }
    return 0;
}

static void robust_words(struct kernel_task *task, int32_t owner_tid)
{
    uint64_t head = __atomic_exchange_n(&task->robust_list_head,0U,__ATOMIC_RELAXED);
    struct {
        uint64_t first;
        int64_t offset;
        uint64_t pending;
    } snapshot;
    size_t copied;
    uint64_t next;
    uint32_t limit = ROBUST_LIST_LIMIT;

    if (head == 0U || task->mm.state != KERNEL_MM_LIVE)
        return;
    if (kernel_copy_from_user(&task->mm, &snapshot, head, sizeof(snapshot), &copied) !=
        KERNEL_UACCESS_STATUS_OK || copied != sizeof(snapshot))
        return;
    uint64_t entry = snapshot.first;
    uint64_t pending_entry = snapshot.pending & ~UINT64_C(1);
    while ((entry & ~UINT64_C(1)) != head && limit-- != 0U) {
        uint64_t current = entry & ~UINT64_C(1);

        /* Read the next link before a word update can wake another thread. */
        if (!robust_read_u64(&task->mm, current, &next)) return;
        if (current != pending_entry) {
            if (entry & 1U) {
                uint64_t address;
                if (!robust_word_address(current,snapshot.offset,&address) ||
                    !kernel_futex_pi_robust(task,address,(uint32_t)owner_tid))return;
            } else if (!robust_release_word(task,current,snapshot.offset,(uint32_t)owner_tid,0))return;
        }
        entry = next;
    }
    if (pending_entry != 0U) {
        if(snapshot.pending&1U) {
            uint64_t address;
            if(robust_word_address(pending_entry,snapshot.offset,&address))
                (void)kernel_futex_pi_robust(task,address,(uint32_t)owner_tid);
        } else (void)robust_release_word(task,pending_entry,snapshot.offset,(uint32_t)owner_tid,1);
    }
}
void kernel_futex_release_robust(struct kernel_task *task,int32_t owner_tid)
{
    kernel_futex_pi_cleanup_begin(task);
    robust_words(task,owner_tid);
    kernel_futex_pi_cleanup_end(task);
}
