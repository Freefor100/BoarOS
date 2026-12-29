#include <kernel/avl.h>
#include <kernel/heap.h>
#include <kernel/msg.h>
#include <kernel/ipc_namespace.h>
#include <kernel/raw_lock.h>
#include <kernel/signal.h>
#include <kernel/socket_task.h>
#include <kernel/task_state.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>
#include <kernel/wait_internal.h>
#include "ipc_slots.h"
#include "../mm/uaccess_internal.h"
#include <stddef.h>
#include <string.h>

#define MSG_TYPE_INDEX_START 64U
#define MSG_TYPE_INDEX_STOP 32U
#define MSG_TYPE_INDEX_STEP 64U
#define MSG_TYPE_INDEX_FIFO_IDLE 64U
#define MSG_TYPE_BLOCK_NODES 96U
#define MSG_RECEIVE_PREPARE_TYPE_BLOCK 2

/* Namespace discovery owns one queue reference; queue state is independently
 * locked. Lock order: index(25), queue(30), scheduler/PID domain(40).
 * Message contents never change after import. A request owns every allocation
 * used across usercopy or a wait, including detached receive messages. */
struct msg_message {
    struct msg_message *previous, *next;
    struct msg_message *type_next;
    uint32_t references, size;
    int64_t type;
    unsigned char data[];
};
_Static_assert(offsetof(struct msg_message,data)==offsetof(struct msg_message,type)+sizeof(int64_t),
    "The native user message starts with a contiguous type and body");
struct msg_type {
    union {
        struct kernel_avl_node node;
        struct msg_type *next_free;
    };
    struct msg_message *tail;
};
/* Only the newest block holds the active root, free list and build cursor.
 * Older blocks retain the storage for their type nodes until index retirement. */
struct msg_type_block {
    struct msg_type_block *older;
    struct kernel_avl_node *root;
    struct msg_type *free;
    struct msg_message *unindexed;
    unsigned used, fifo_receives;
    struct msg_type types[MSG_TYPE_BLOCK_NODES];
};
/* Exclude the padding/reserved fields of the userspace ipc64_perm layout. */
struct msg_permission {
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint16_t mode, seq;
};
struct msg_queue {
    struct kernel_msg_table *table;
    struct kernel_avl_node slot_node, key_node;
    struct kernel_raw_lock lock;
    uint32_t references, removed;
    int32_t id;
    struct msg_permission permission;
    int64_t stime, rtime, ctime;
    uint64_t bytes, count, limit;
    struct kernel_pid *spid, *rpid;
    struct msg_message *head, *tail;
    struct msg_type_block *types;
    struct kernel_msg_request *send_head, *send_tail, *recv_head, *recv_tail;
};
struct kernel_msg_request {
    struct msg_queue *queue;
    struct kernel_task *task;
    struct kernel_pid *displaced_pid;
    struct msg_message *message, *copy;
    struct msg_type_block *type_blocks;
    struct kernel_msg_request *previous, *next;
    struct kernel_wait_token token;
    uint32_t sending, queued;
    int result, flags;
    int64_t type;
    uint64_t size;
};
struct kernel_msg_table {
    uint32_t references;
    struct kernel_raw_lock lock;
    struct kernel_avl_node *slots, *keys;
    uint32_t queues, next_slot;
    uint64_t bytes, messages;
    uint16_t *sequence;
    /* Unreferenced storage only. Import must finish before queue lookup. */
    struct msg_message *spare[2];
    struct ipc_slot_bitmap slot_bitmap;
};
_Static_assert(KERNEL_MSGMNI <= IPC_SLOT_LIMIT, "message queue slot range");
static struct kernel_heap *msg_heap;
static void *msg_allocate(size_t size)
{
    void *p = 0;
    enum kernel_heap_status s = kernel_heap_allocate_zeroed(msg_heap, 1, size, &p);
    if (s == KERNEL_HEAP_STATUS_EMPTY || s == KERNEL_HEAP_STATUS_OVERFLOW)
        return 0;
    if (s != KERNEL_HEAP_STATUS_OK)
        __builtin_trap();
    return p;
}
static void msg_free(void *p)
{
    if (p)
        kernel_heap_release(msg_heap, p);
}
static void msg_type_blocks_release(struct msg_type_block *block)
{
    while (block) {
        struct msg_type_block *older = block->older;
        msg_free(block);
        block = older;
    }
}
static void msg_table_put(struct kernel_msg_table *table)
{
    /* Final queue release drains both size classes, even if the namespace
     * lives on. A racing import either owns its buffer or misses the cache. */
    for (unsigned i = 0; i < 2; i++)
        msg_free(__atomic_exchange_n(&table->spare[i], NULL, __ATOMIC_ACQUIRE));
    if (__atomic_sub_fetch(&table->references,1,__ATOMIC_ACQ_REL)) return;
    msg_free(table->sequence);
    msg_free(table);
}
static struct kernel_msg_table *msg_namespace_table(struct kernel_namespace *base,int create)
{
    struct kernel_ipc_namespace *ns=kernel_ipc_namespace_state(base);
    struct kernel_msg_table *table=__atomic_load_n(&ns->msg,__ATOMIC_ACQUIRE);
    if(table||!create)return table;
    struct kernel_msg_table *candidate=msg_allocate(sizeof(*candidate));
    if(!candidate)return 0;
    candidate->references=1;
    /* Keep the bitmap separate so the sequence table fits in 64 KiB. */
    candidate->sequence=msg_allocate(IPC_SLOT_LIMIT * sizeof(*candidate->sequence));
    if(!candidate->sequence) { msg_table_put(candidate); return 0; }
    kernel_raw_lock_init(&candidate->lock,25);
    {KERNEL_RAW_SCOPE(g,&ns->lock);
     if(!ns->msg)__atomic_store_n(&ns->msg,candidate,__ATOMIC_RELEASE);
     table=ns->msg;}
    if(table!=candidate)msg_table_put(candidate);
    return table;
}
static int64_t msg_now(void)
{
    return (int64_t)(kernel_time_realtime_ns() / UINT64_C(1000000000));
}
static struct kernel_avl_node *index_find(struct kernel_avl_node *n, uint64_t key)
{
    while (n && n->key != key)
        n = key < n->key ? n->left : n->right;
    return n;
}
static struct msg_queue *slot_queue(struct kernel_avl_node *n)
{
    return n ? (struct msg_queue *)((char *)n - offsetof(struct msg_queue, slot_node)) : 0;
}
static struct msg_queue *key_queue(struct kernel_avl_node *n)
{
    return n ? (struct msg_queue *)((char *)n - offsetof(struct msg_queue, key_node)) : 0;
}
static void queue_get(struct msg_queue *q)
{
    uint32_t old = __atomic_fetch_add(&q->references, 1, __ATOMIC_RELAXED);
    if (!old || old == UINT32_MAX)
        __builtin_trap();
}
static void queue_put(struct msg_queue *q)
{
    if (__atomic_sub_fetch(&q->references, 1, __ATOMIC_ACQ_REL))
        return;
    if (!q->removed || q->head || q->types || q->send_head || q->recv_head)
        __builtin_trap();
    if (q->spid)
        kernel_task_identity_put(q->spid);
    if (q->rpid)
        kernel_task_identity_put(q->rpid);
    struct kernel_msg_table *table=q->table;
    msg_free(q);
    msg_table_put(table);
}
static struct msg_queue *queue_lookup_in(struct kernel_ipc_namespace *ns,int32_t id,int by_slot)
{
    if (id < 0)
        return 0;
    struct kernel_msg_table *table=__atomic_load_n(&ns->msg,__ATOMIC_ACQUIRE);
    if(!table)return 0;
    KERNEL_RAW_SCOPE(g, &table->lock);
    struct msg_queue *q =
        slot_queue(index_find(table->slots, by_slot ? (uint32_t)id : ((uint32_t)id & 32767U)));
    if (q && (by_slot || q->id == id))
        queue_get(q);
    else
        q = 0;
    return q;
}
static struct msg_queue *queue_lookup(int32_t id, int by_slot)
{
    return queue_lookup_in(kernel_ipc_namespace_state(kernel_task_ipc_namespace()),id,by_slot);
}
/* Syscall entry already owns the executing task. Its namespace is fixed
 * through import, lookup and a possible wait. Kernel callers can use init. */
static inline struct kernel_ipc_namespace *message_namespace(struct kernel_task *task)
{
    struct kernel_namespace *base=task->ipc_namespace;
    return kernel_ipc_namespace_state(base ? base : kernel_task_ipc_namespace());
}
static void queue_descriptor(const struct msg_queue *q, struct kernel_msqid64_ds *d,struct kernel_pid_registry *view)
{
    const struct msg_permission *p = &q->permission;
    *d = (struct kernel_msqid64_ds){
        .msg_perm = {.key = p->key, .uid = p->uid, .gid = p->gid, .cuid = p->cuid,
                     .cgid = p->cgid, .mode = p->mode, .seq = p->seq},
        .msg_stime = q->stime, .msg_rtime = q->rtime,
        .msg_ctime = q->ctime, .msg_cbytes = q->bytes, .msg_qnum = q->count,
        .msg_qbytes = q->limit, .msg_lspid = view?kernel_pid_number_in(q->spid,view):kernel_task_identity_user_number(q->spid),
        .msg_lrpid = view?kernel_pid_number_in(q->rpid,view):kernel_task_identity_user_number(q->rpid),
    };
}
int kernel_msg_proc_next(struct kernel_namespace *ns,struct kernel_pid_registry *view, uint32_t *cursor, int32_t *id, struct kernel_msqid64_ds *row)
{
    struct kernel_msg_table *table=msg_namespace_table(ns,0);
    if(!table)return 0;
    KERNEL_RAW_SCOPE(index, &table->lock);
    struct kernel_avl_node *node = *cursor
        ? kernel_avl_after(table->slots, (uint64_t)*cursor - 1U)
        : kernel_avl_first(table->slots);
    if (!node) return 0;
    struct msg_queue *q = slot_queue(node);
    KERNEL_RAW_SCOPE(state, &q->lock);
    /* Discovery owns the queue until index protection is released. RMID takes
     * the same index→object order, so this row needs no temporary owner. */
    if (q->removed) __builtin_trap();
    *cursor = (uint32_t)node->key + 1U;
    *id = q->id;
    queue_descriptor(q, row,view);
    return 1;
}
static int permission(const struct msg_queue *q, const struct kernel_credentials *c,
                      unsigned requested)
{
    const struct msg_permission *p = &q->permission;
    return kernel_ipc_permission(c, p->mode, p->uid, p->gid, p->cuid, p->cgid, requested);
}
static int owner(const struct msg_queue *q, const struct kernel_credentials *c)
{
    return kernel_ipc_owner(c, q->permission.uid, q->permission.cuid);
}
static struct kernel_pid *pid_set(struct kernel_pid **target, struct kernel_task *task, int direct)
{
    /* Linux pipelined_send records a sleeping receiver's TID; dequeue records
     * the executing receiver's TGID. Executing tasks retain their group, and
     * abort must acquire this queue lock before releasing a waiting task. */
    struct kernel_task *identity_task = direct || !task->group_leader ? task : task->group_leader;
    /* Executing callers and queue-protected sleepers retain their role.
     * Compare canonical identity, not local/root integers; repeated operations
     * by the same owner still avoid the global PID domain. */
    struct kernel_pid *pid =
        identity_task->identities[direct ? KERNEL_PID_TID : KERNEL_PID_TGID].identity;
    if (*target == pid) return 0;
    KERNEL_RAW_SCOPE(g, &kernel_wait_domain);
    if (!pid)
        __builtin_trap();
    kernel_pid_get(pid);
    struct kernel_pid *old = *target;
    *target = pid;
    /* 将原队列引用交给请求，结束调用或弃栈时再在 raw 外归还。 */
    return old;
}
/* Never round a zero-length message up to the larger heap class. */
static size_t message_storage(uint32_t size)
{
    size_t bytes = sizeof(struct msg_message) + size;
    return bytes <= 64 ? 64 : bytes <= 128 ? 128 : bytes;
}
static struct msg_message *message_create(uint32_t size)
{
    struct msg_message *m = msg_allocate(message_storage(size));
    if (m) {
        m->references = 1;
        m->size = size;
    }
    return m;
}
static void message_get(struct msg_message *m)
{
    uint32_t old = __atomic_fetch_add(&m->references, 1, __ATOMIC_RELAXED);
    if (!old || old == UINT32_MAX)
        __builtin_trap();
}
static void message_put(struct msg_message *m, struct kernel_msg_table *table)
{
    if (!m || __atomic_sub_fetch(&m->references, 1, __ATOMIC_ACQ_REL)) return;
    if (table && message_storage(m->size) <= 128) {
        struct msg_message *empty = NULL;
        if (__atomic_compare_exchange_n(&table->spare[message_storage(m->size) > 64],
                &empty, m, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED))
            return;
    }
    msg_free(m);
}
int kernel_msg_init(struct kernel_heap *heap)
{
    if (!heap)
        return -KERNEL_EINVAL;
    if (msg_heap)
        return msg_heap == heap ? 0 : -KERNEL_EINVAL;
    int error=kernel_ipc_namespace_boot(heap);if(error)return error;
    msg_heap = heap;
    return 0;
}
static struct msg_queue *prepare_msg(struct kernel_msg_table *table, int32_t key,
    int32_t flags, const struct kernel_credentials *c)
{
    struct msg_queue *candidate = msg_allocate(sizeof(*candidate));
    if (!candidate) return NULL;
    kernel_raw_lock_init(&candidate->lock, 30);
    candidate->references = 1;
    candidate->table=table;
    candidate->slot_node.height = candidate->key_node.height = 1;
    candidate->ctime = msg_now();
    candidate->permission = (struct msg_permission){.key = key, .uid = c->euid,
                                                   .cuid = c->euid, .gid = c->egid,
                                                   .cgid = c->egid, .mode = flags & 0777};
    return candidate;
}

int64_t kernel_msg_get(struct kernel_task *task, int32_t key, int32_t flags)
{
    (void)task;
    if (!msg_heap)
        return -KERNEL_ENOSPC;
    struct kernel_ipc_namespace *ns=kernel_ipc_namespace_state(kernel_task_ipc_namespace());
    struct kernel_msg_table *table=msg_namespace_table(&ns->base,
        key==KERNEL_IPC_PRIVATE || (flags&KERNEL_IPC_CREAT));
    if(!table)return key!=KERNEL_IPC_PRIVATE && !(flags&KERNEL_IPC_CREAT)?-KERNEL_ENOENT:-KERNEL_ENOMEM;
    const struct kernel_credentials *c = kernel_credentials_current();
    /* IPC_PRIVATE never matches an existing key. Keep the quota check
     * ahead of the allocation error, including at namespace capacity. */
    struct msg_queue *candidate = key == KERNEL_IPC_PRIVATE
        ? prepare_msg(table, key, flags, c) : NULL;
    int64_t result;
    for (;;) {
        struct msg_queue *found = 0;
        {
            KERNEL_RAW_SCOPE(g, &table->lock);
            uint32_t limit=(uint32_t)kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MNI);
            if (key != KERNEL_IPC_PRIVATE)
                found = key_queue(index_find(table->keys, (uint32_t)key));
            if (found)
                queue_get(found);
            else if (key != KERNEL_IPC_PRIVATE && !(flags & KERNEL_IPC_CREAT))
                result = -KERNEL_ENOENT;
            else if (table->queues >= limit)
                result = -KERNEL_ENOSPC;
            else if (!candidate)
                result = key == KERNEL_IPC_PRIVATE ? -KERNEL_ENOMEM : INT64_MIN;
            else {
                uint32_t slot = ipc_slot_reserve(&table->slot_bitmap, &table->next_slot,
                    limit > KERNEL_MSGMNI ? limit : KERNEL_MSGMNI);
                candidate->limit = kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MNB);
                candidate->slot_node.key = slot;
                candidate->key_node.key = (uint32_t)key;
                candidate->permission.seq = table->sequence[slot];
                candidate->id = (int32_t)(((uint32_t)candidate->permission.seq << 15) | slot);
                table->slots = kernel_avl_insert_node(table->slots, &candidate->slot_node);
                if (key != KERNEL_IPC_PRIVATE)
                    table->keys = kernel_avl_insert_node(table->keys, &candidate->key_node);
                __atomic_fetch_add(&table->references,1,__ATOMIC_RELAXED);
                table->queues++;
                result = candidate->id;
                candidate = 0;
            }
        }
        if (found) {
            {
                KERNEL_RAW_SCOPE(g, &found->lock);
                if (found->removed)
                    result = -KERNEL_EIDRM;
                else if ((flags & (KERNEL_IPC_CREAT | KERNEL_IPC_EXCL)) ==
                         (KERNEL_IPC_CREAT | KERNEL_IPC_EXCL))
                    result = -KERNEL_EEXIST;
                else {
                    unsigned a = (unsigned)flags & 0777;
                    int e = permission(found, c, (a | (a >> 3) | (a >> 6)) & 7);
                    result = e ? e : found->id;
                }
            }
            queue_put(found);
        }
        if (found || result != INT64_MIN)
            break;
        candidate = prepare_msg(table, key, flags, c);
        if (!candidate) { result = -KERNEL_ENOMEM; break; }
    }
    msg_free(candidate);
    return result;
}
/* The exit path unlinks requests before releasing the suspended stack.
 * Only messages and type blocks may outlive this syscall. */
static void request_begin(struct kernel_msg_request *r, struct kernel_task *task, int sending)
{
    if (task->msg_request) __builtin_trap();
    *r = (struct kernel_msg_request){.task=task, .sending=(uint32_t)sending};
    task->msg_request = r;
}
static void request_release(struct kernel_msg_request *r, int completed)
{
    if (r->queued)
        __builtin_trap();
    if (r->displaced_pid)
        kernel_task_identity_put(r->displaced_pid);
    message_put(r->message, completed && r->queue && !r->sending ? r->queue->table : NULL);
    message_put(r->copy, NULL);
    msg_type_blocks_release(r->type_blocks);
    if (r->queue)
        queue_put(r->queue);
}
static void request_finish(struct kernel_msg_request *r)
{
    if (r->task->msg_request != r)
        __builtin_trap();
    r->task->msg_request = 0;
    request_release(r, 1);
}
static void request_remove(struct kernel_msg_request *r)
{
    if (!r->queued)
        return;
    struct msg_queue *q = r->queue;
    struct kernel_msg_request **head = r->sending ? &q->send_head : &q->recv_head;
    struct kernel_msg_request **tail = r->sending ? &q->send_tail : &q->recv_tail;
    if (r->previous)
        r->previous->next = r->next;
    else
        *head = r->next;
    if (r->next)
        r->next->previous = r->previous;
    else
        *tail = r->previous;
    r->previous = r->next = 0;
    r->queued = 0;
}
static void request_complete(struct kernel_msg_request *r, int result)
{
    request_remove(r);
    r->result = result;
    /* 结果读取和 abort 都要先取队列锁，通知返回前请求与任务仍有效。
     * notify 只更新调度状态；远端 IPI 在最外层 raw 解锁后提交。 */
    if (kernel_wait_notify(&r->token, KERNEL_WAIT_WOKEN))
        __builtin_trap();
}
static int fits(struct msg_queue *q, uint64_t size)
{
    return q->bytes <= q->limit && size <= q->limit - q->bytes && q->count < q->limit;
}
static void wake_senders(struct msg_queue *q)
{
    struct kernel_msg_request *r = q->send_head;
    while (r) {
        struct kernel_msg_request *next = r->next;
        if (fits(q, r->size))
            request_complete(r, 1);
        r = next;
    }
}
static void request_prepare(struct kernel_msg_request *r)
{
    struct msg_queue *q = r->queue;
    struct kernel_msg_request **head = r->sending ? &q->send_head : &q->recv_head;
    struct kernel_msg_request **tail = r->sending ? &q->send_tail : &q->recv_tail;
    if (kernel_wait_prepare(0, 0, 1, &r->token))
        __builtin_trap();
    r->result = 1;
    r->previous = *tail;
    if (*tail)
        (*tail)->next = r;
    else
        *head = r;
    *tail = r;
    r->queued = 1;
}
static int request_wait(struct kernel_msg_request *r)
{
    enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
    if (kernel_wait_park(&r->token, &reason))
        __builtin_trap();
    int result;
    {
        KERNEL_RAW_SCOPE(g, &r->queue->lock);
        if (r->queued) {
            request_remove(r);
            r->result = -KERNEL_EINTR;
        }
        result = r->result;
        /* A capacity wake has already unlinked this sender. RMID cannot find
         * it there, so classify removal before a later signal, as Linux does
         * after schedule. A delivered receive retains its completed result. */
        if (r->sending && r->queue->removed)
            result = -KERNEL_EIDRM;
        else if (result == 1 &&
                 (reason == KERNEL_WAIT_SIGNALLED || kernel_signal_has_pending(r->task) ||
                  kernel_signal_termination_requested(r->task)))
            result = -KERNEL_EINTR;
    }
    struct kernel_wait_token token = r->token;
    if (kernel_wait_finish(&token))
        __builtin_trap();
    return result;
}
static int matches(struct msg_message *m, int64_t type, int flags)
{
    if (!type)
        return 1;
    if (type < 0)
        return m->type <= (type == INT64_MIN ? INT64_MAX : -type);
    return flags & KERNEL_MSG_EXCEPT ? m->type != type : m->type == type;
}
/* Each type has a circular FIFO. The index covers the insertion-order prefix
 * before unindexed, so it already knows the first message of any indexed type. */
static int message_type_append(struct msg_type_block *block, struct msg_message *m)
{
    struct msg_type *type = (void *)index_find(block->root, (uint64_t)m->type);
    if (type) {
        m->type_next = type->tail->type_next;
        type->tail->type_next = m;
    } else {
        if (block->free) {
            type = block->free;
            block->free = type->next_free;
        } else if (block->used < MSG_TYPE_BLOCK_NODES) {
            type = &block->types[block->used++];
        } else {
            return 0;
        }
        m->type_next = m;
        type->node = (struct kernel_avl_node){.key = (uint64_t)m->type, .height = 1};
        block->root = kernel_avl_insert_node(block->root, &type->node);
    }
    type->tail = m;
    return 1;
}
static void message_type_remove(struct msg_type_block *block, struct msg_message *m)
{
    if (block->unindexed == m)
        block->unindexed = m->next;
    struct msg_type *type = (void *)index_find(block->root, (uint64_t)m->type);
    /* Every consuming mode selects the earliest message of the chosen type.
     * If it is absent from the indexed prefix, only the FIFO needs updating. */
    if (!type || type->tail->type_next != m)
        return;
    if (type->tail != m) {
        type->tail->type_next = m->type_next;
    } else {
        block->root = kernel_avl_remove_node(block->root, &type->node);
        type->next_free = block->free;
        block->free = type;
    }
}
static int message_prepare_index(struct kernel_msg_request *r, int allocation_failed)
{
    struct msg_queue *q = r->queue;
    struct msg_type_block *block = q->types;
    if (r->type > 0 ? q->head->type == r->type : q->head->type == 1)
        return 0;
    if (!block || (block->unindexed && !block->free && block->used == MSG_TYPE_BLOCK_NODES &&
                   !index_find(block->root, (uint64_t)block->unindexed->type))) {
        if (r->type_blocks) {
            struct msg_type_block *fresh = r->type_blocks;
            r->type_blocks = 0;
            fresh->older = block;
            fresh->root = block ? block->root : 0;
            fresh->unindexed = block ? block->unindexed : q->head;
            q->types = block = fresh;
        } else if (!allocation_failed) {
            return 1;
        }
    }
    if (block) {
        block->fifo_receives = 0;
        for (unsigned n = 0; n < MSG_TYPE_INDEX_STEP && block->unindexed; n++) {
            if (!message_type_append(block, block->unindexed))
                break;
            block->unindexed = block->unindexed->next;
        }
    }
    return 0;
}
static struct msg_message *message_find(struct msg_queue *q, int64_t type, int flags)
{
    struct msg_message *m = q->head;
    if (flags & KERNEL_MSG_COPY) {
        if (type < 0 || (uint64_t)type >= q->count)
            return 0;
        while (type--)
            m = m->next;
        return m;
    }
    if (!type)
        return m;
    if (m && (type > 0 ? matches(m, type, flags) : m->type == 1))
        return m;
    struct msg_message *best = 0;
    if (q->types && (type < 0 || !(flags & KERNEL_MSG_EXCEPT))) {
        struct msg_type *group = type < 0 ? (void *)kernel_avl_first(q->types->root)
                                         : (void *)index_find(q->types->root, (uint64_t)type);
        if (group && matches(group->tail, type, flags)) {
            best = group->tail->type_next;
            if (type > 0 || best->type == 1)
                return best;
        }
        m = q->types->unindexed;
    }
    for (; m; m = m->next) {
        if (!matches(m, type, flags))
            continue;
        if (type >= 0 || m->type == 1)
            return m;
        if (!best || m->type < best->type)
            best = m;
    }
    return best;
}
static void message_enqueue(struct msg_queue *q, struct msg_message *m)
{
    m->previous = q->tail;
    if (q->tail)
        q->tail->next = m;
    else
        q->head = m;
    q->tail = m;
    q->count++;
    q->bytes += m->size;
    if (q->types && !q->types->unindexed && !message_type_append(q->types, m))
        q->types->unindexed = m;
    __atomic_fetch_add(&q->table->messages, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&q->table->bytes, m->size, __ATOMIC_RELAXED);
}
static void message_detach(struct kernel_msg_request *r, struct msg_message *m)
{
    struct msg_queue *q = r->queue;
    if (q->types) {
        int fifo_idle = !r->type && ++q->types->fifo_receives == MSG_TYPE_INDEX_FIFO_IDLE;
        if (q->count > MSG_TYPE_INDEX_STOP + 1 && !fifo_idle) {
            message_type_remove(q->types, m);
        } else {
            /* Release after unlocking. The request may still have a spare
             * block if a concurrent caller installed the index first. */
            if (r->type_blocks)
                r->type_blocks->older = q->types;
            else
                r->type_blocks = q->types;
            q->types = 0;
        }
    }
    if (m->previous)
        m->previous->next = m->next;
    else
        q->head = m->next;
    if (m->next)
        m->next->previous = m->previous;
    else
        q->tail = m->previous;
    m->previous = m->next = 0;
    q->count--;
    q->bytes -= m->size;
    __atomic_fetch_sub(&q->table->messages, 1, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&q->table->bytes, m->size, __ATOMIC_RELAXED);
}
static void message_publish(struct kernel_msg_request *sender)
{
    struct msg_queue *q = sender->queue;
    struct msg_message *m = sender->message;
    q->stime = msg_now();
    sender->displaced_pid = pid_set(&q->spid, sender->task, 0);
    struct kernel_msg_request *r = q->recv_head;
    while (r) {
        struct kernel_msg_request *next = r->next;
        if (matches(m, r->type, r->flags)) {
            if (r->size < m->size && !(r->flags & KERNEL_MSG_NOERROR))
                request_complete(r, -KERNEL_E2BIG);
            else {
                r->message = m;
                sender->message = 0;
                q->rtime = msg_now();
                r->displaced_pid = pid_set(&q->rpid, r->task, 1);
                request_complete(r, 0);
                return;
            }
        }
        r = next;
    }
    message_enqueue(q, m);
    sender->message = 0;
}
int64_t kernel_msg_send(struct kernel_task *task, struct kernel_mm *mm, int32_t id, uint64_t msgp,
                        uint64_t size, int32_t flags)
{
    size_t copied = 0;
    int64_t type;
    struct kernel_ipc_namespace *ns=message_namespace(task);
    struct kernel_msg_request request, *r = &request;
    int result = -KERNEL_EFAULT;
    /* A recycled buffer already exists before the first user access. The
     * request owns it through faults and abort. No prior payload or links
     * are published: the copy overwrites the entire new wire image. */
    if (id >= 0 && size <= 128 - sizeof(struct msg_message) &&
        size + sizeof(type) <= BOAROS_PAGE_SIZE - (msgp & BOAROS_PAGE_MASK) &&
        size <= kernel_ipc_limit(ns, KERNEL_MSG_LIMIT_MAX)) {
        struct kernel_msg_table *table = __atomic_load_n(&ns->msg, __ATOMIC_ACQUIRE);
        struct msg_message **slot = table ? &table->spare[message_storage(size) > 64] : NULL;
        struct msg_message *m = slot && __atomic_load_n(slot, __ATOMIC_RELAXED)
            ? __atomic_exchange_n(slot, NULL, __ATOMIC_ACQUIRE) : NULL;
        if (m) {
            request_begin(r, task, 1);
            r->message = m;
            r->size = size;
            *m = (struct msg_message){.references = 1, .size = (uint32_t)size};
            unsigned char *wire = (unsigned char *)m + offsetof(struct msg_message, type);
            if (kernel_copy_from_user(mm, wire, msgp, sizeof(type) + size, &copied)) {
                if (copied >= sizeof(type) && m->type < 1) result = -KERNEL_EINVAL;
                goto done;
            }
            if (m->type < 1) { result = -KERNEL_EINVAL; goto done; }
            goto imported;
        }
    }
    /* Native Linux reads the type even for invalid ID/size, then validates,
     * imports the complete immutable body, and only then looks up the queue. */
    if (kernel_copy_from_user(mm, &type, msgp, sizeof(type), &copied))
        return -KERNEL_EFAULT;
    if (id < 0 || size > kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MAX) || type < 1)
        return -KERNEL_EINVAL;
    request_begin(r, task, 1);
    result = -KERNEL_ENOMEM;
    r->message = message_create((uint32_t)size);
    if (!r->message)
        goto done;
    r->message->type = type;
    r->size = size;
    result = -KERNEL_EFAULT;
    if (size && kernel_copy_from_user(mm, r->message->data, msgp + 8, (size_t)size, &copied))
        goto done;
imported:
    result = -KERNEL_EINVAL;
    r->queue = queue_lookup_in(ns,id,0);
    if (!r->queue)
        goto done;
    struct kernel_task *leader = task->group_leader ? task->group_leader : task;
    if (!leader->tid) {
        result = -KERNEL_ESRCH;
        goto done;
    }
    for (;;) {
        {
            KERNEL_RAW_SCOPE(g, &r->queue->lock);
            if (r->queue->removed)
                result = -KERNEL_EIDRM;
            else if ((result = permission(r->queue, kernel_credentials_current(), 2))) {
            } else if (fits(r->queue, size)) {
                message_publish(r);
                result = 0;
            } else if (flags & KERNEL_IPC_NOWAIT)
                result = -KERNEL_EAGAIN;
            else {
                request_prepare(r);
                result = 1;
            }
        }
        if (result != 1)
            break;
        result = request_wait(r);
        if (result != 1)
            break;
    }
done:
    request_finish(r);
    return result;
}
int64_t kernel_msg_receive(struct kernel_task *task, struct kernel_mm *mm, int32_t id,
                           uint64_t msgp, uint64_t size, int64_t type, int32_t flags)
{
    if (id < 0 || size > INT64_MAX)
        return -KERNEL_EINVAL;
    if ((flags & KERNEL_MSG_COPY) && ((flags & KERNEL_MSG_EXCEPT) || !(flags & KERNEL_IPC_NOWAIT)))
        return -KERNEL_EINVAL;
    struct kernel_msg_request request, *r = &request;
    request_begin(r, task, 0);
    r->type = type;
    r->flags = flags;
    r->size = size;
    size_t copied;
    int64_t result = -KERNEL_ENOMEM;
    int type_allocation_failed = 0;
    struct kernel_ipc_namespace *ns=message_namespace(task);
    if (flags & KERNEL_MSG_COPY) {
        uint32_t max=(uint32_t)kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MAX);
        uint32_t n = size > max ? max : (uint32_t)size;
        r->copy = message_create(n);
        if (!r->copy)
            goto done;
        /* prepare_copy reads from the destination start, including its type.
         * This input read precedes queue lookup and read permission checks. */
        result = -KERNEL_EFAULT;
        if (n && kernel_copy_from_user(mm, r->copy->data, msgp, (size_t)n, &copied))
            goto done;
    }
    result = -KERNEL_EINVAL;
    r->queue = queue_lookup_in(ns,id,0);
    if (!r->queue)
        goto done;
    for (;;) {
        {
            KERNEL_RAW_SCOPE(g, &r->queue->lock);
            struct msg_queue *q = r->queue;
            if (q->removed)
                result = -KERNEL_EIDRM;
            else if ((result = permission(q, kernel_credentials_current(), 4))) {
            } else if (type && !(flags & KERNEL_MSG_COPY) &&
                       (type < 0 || !(flags & KERNEL_MSG_EXCEPT)) &&
                       (q->types || q->count >= MSG_TYPE_INDEX_START) &&
                       message_prepare_index(r, type_allocation_failed)) {
                result = MSG_RECEIVE_PREPARE_TYPE_BLOCK;
            } else {
                struct msg_message *m = message_find(q, type, flags);
                if (m) {
                    if (size < m->size && !(flags & KERNEL_MSG_NOERROR))
                        result = -KERNEL_E2BIG;
                    else if ((flags & KERNEL_MSG_COPY) && r->copy->size < m->size)
                        result = -KERNEL_EINVAL;
                    else {
                        if (flags & KERNEL_MSG_COPY)
                            message_get(m);
                        else {
                            message_detach(r, m);
                            q->rtime = msg_now();
                            r->displaced_pid = pid_set(&q->rpid, task, 0);
                            wake_senders(q);
                        }
                        r->message = m;
                        result = 0;
                    }
                } else if (flags & KERNEL_IPC_NOWAIT)
                    result = -KERNEL_ENOMSG;
                else {
                    request_prepare(r);
                    result = 1;
                }
            }
        }
        if (result == MSG_RECEIVE_PREPARE_TYPE_BLOCK) {
            /* A type block is optional. Under memory pressure select from
             * the indexed prefix and scan the remaining messages. */
            r->type_blocks = msg_allocate(sizeof(*r->type_blocks));
            type_allocation_failed = !r->type_blocks;
            continue;
        }
        if (result != 1)
            break;
        result = request_wait(r);
        if (result != 1)
            break;
    }
    if (!result) {
        struct msg_message *m = r->message;
        uint64_t n = size < m->size ? size : m->size;
#if ARCH_UACCESS_NATIVE || defined(__loongarch__)
        /* Within one base page the native and ready-page paths can copy
         * the immutable wire image in one operation. Crossing a page needs
         * separate checks so a body fault still leaves the delivered type. */
        size_t bytes = sizeof(m->type) + (size_t)n;
        if (bytes <= BOAROS_PAGE_SIZE-(msgp & BOAROS_PAGE_MASK)) {
            const unsigned char *payload=(const unsigned char *)m+offsetof(struct msg_message,type);
            result=kernel_copy_to_user(mm,msgp,payload,bytes,&copied) ? -KERNEL_EFAULT : (int64_t)n;
            goto done;
        }
#endif
        struct kernel_uaccess_write_cursor output = {0};
        /* A queued reference or detached ownership protects these immutable
         * bytes across faulting usercopy; EFAULT still consumes normal receives.
         * 两段分别校验范围，保留正文失败前已写入的类型；同页复用 pin。 */
        if (kernel_uaccess_write_cursor_copy(mm, &output, msgp, &m->type,
                                            sizeof(m->type), &copied) ||
            (n && kernel_uaccess_write_cursor_copy(mm, &output, msgp + 8, m->data,
                                                  (size_t)n, &copied)))
            result = -KERNEL_EFAULT;
        else
            result = (int64_t)n;
        kernel_uaccess_write_cursor_finish(&output);
    }
done:
    request_finish(r);
    return result;
}
static int queue_remove(struct msg_queue *q, const struct kernel_credentials *c)
{
    struct kernel_msg_table *table=q->table;
    struct msg_message *messages;
    struct msg_type_block *types;
    {
        KERNEL_RAW_SCOPE(index_guard, &table->lock);
        KERNEL_RAW_SCOPE(queue_guard, &q->lock);
        if (q->removed)
            return -KERNEL_EIDRM;
        if (c && !owner(q, c))
            return -KERNEL_EPERM;
        q->removed = 1;
        table->slots = kernel_avl_remove_node(table->slots, &q->slot_node);
        if (q->permission.key != KERNEL_IPC_PRIVATE)
            table->keys = kernel_avl_remove_node(table->keys, &q->key_node);
        table->queues--;
        table->sequence[q->slot_node.key]++;
        ipc_slot_release(&table->slot_bitmap, (uint32_t)q->slot_node.key);
        while (q->send_head)
            request_complete(q->send_head, -KERNEL_EIDRM);
        while (q->recv_head)
            request_complete(q->recv_head, -KERNEL_EIDRM);
        messages = q->head;
        q->head = q->tail = 0;
        types = q->types;
        q->types = 0;
        __atomic_fetch_sub(&q->table->messages, q->count, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&q->table->bytes, q->bytes, __ATOMIC_RELAXED);
        q->count = q->bytes = 0;
    }
    while (messages) {
        struct msg_message *m = messages;
        messages = m->next;
        message_put(m, NULL);
    }
    msg_type_blocks_release(types);
    queue_put(q);
    return 0;
}
static int32_t info_count(uint64_t n)
{
    return n > INT32_MAX ? INT32_MAX : (int32_t)n;
}
static int64_t msg_info(struct kernel_mm *mm, int32_t cmd, uint64_t arg)
{
    struct kernel_ipc_namespace *ns=kernel_ipc_namespace_state(kernel_task_ipc_namespace());
    struct kernel_msginfo i = {.msgpool = KERNEL_MSGMNI * KERNEL_MSGMNB / 1024,
                               .msgmap = KERNEL_MSGMNB,
                               .msgmax = (int32_t)kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MAX),
                               .msgmnb = (int32_t)kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MNB),
                               .msgmni = (int32_t)kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MNI),
                               .msgssz = 16,
                               .msgtql = KERNEL_MSGMNB,
                               .msgseg = 65535};
    int64_t last=0;
    size_t copied;
    struct kernel_msg_table *table=msg_namespace_table(&ns->base,0);
    if(cmd==KERNEL_MSG_INFO)i.msgpool=i.msgmap=i.msgtql=0;
    if(table) {
        KERNEL_RAW_SCOPE(g, &table->lock);
        struct kernel_avl_node *n = kernel_avl_last(table->slots);
        last = n ? (int64_t)n->key : 0;
        if (cmd == KERNEL_MSG_INFO)
            i.msgpool = (int32_t)table->queues;
    }
    if (cmd == KERNEL_MSG_INFO && table) {
        i.msgmap = info_count(__atomic_load_n(&table->messages, __ATOMIC_RELAXED));
        i.msgtql = info_count(__atomic_load_n(&table->bytes, __ATOMIC_RELAXED));
    }
    return kernel_copy_to_user(mm, arg, &i, sizeof(i), &copied) ? -KERNEL_EFAULT : last;
}
int64_t kernel_msg_ctl(struct kernel_task *task, struct kernel_mm *mm, int32_t id, int32_t cmd,
                       uint64_t arg)
{
    (void)task;
    if (id < 0)
        return -KERNEL_EINVAL;
    /* Native 64-bit msgctl passes the command unchanged, including IPC_64. */
    if (cmd == KERNEL_IPC_INFO || cmd == KERNEL_MSG_INFO)
        return msg_info(mm, cmd, arg);
    if (cmd != KERNEL_IPC_STAT && cmd != KERNEL_MSG_STAT && cmd != KERNEL_MSG_STAT_ANY &&
        cmd != KERNEL_IPC_SET && cmd != KERNEL_IPC_RMID)
        return -KERNEL_EINVAL;
    struct kernel_msqid64_ds d = {0};
    size_t copied;
    if (cmd == KERNEL_IPC_SET && kernel_copy_from_user(mm, &d, arg, sizeof(d), &copied))
        return -KERNEL_EFAULT;
    struct msg_queue *q = queue_lookup(id, cmd == KERNEL_MSG_STAT || cmd == KERNEL_MSG_STAT_ANY);
    if (!q)
        return -KERNEL_EINVAL;
    const struct kernel_credentials *c = kernel_credentials_current();
    struct kernel_ipc_namespace *ns=kernel_ipc_namespace_state(kernel_task_ipc_namespace());
    int64_t result = 0;
    if (cmd == KERNEL_IPC_RMID) {
        result = queue_remove(q, c);
        queue_put(q);
        return result;
    }
    {
        KERNEL_RAW_SCOPE(g, &q->lock);
        if (q->removed)
            result = -KERNEL_EIDRM;
        else if (cmd == KERNEL_IPC_SET) {
            if (c && !owner(q, c))
                result = -KERNEL_EPERM;
            else if ((uint32_t)d.msg_qbytes > kernel_ipc_limit(ns,KERNEL_MSG_LIMIT_MNB) &&
                     !kernel_credentials_capable(c, KERNEL_CAP_SYS_RESOURCE))
                result = -KERNEL_EPERM;
            else if (d.msg_perm.uid == UINT32_MAX || d.msg_perm.gid == UINT32_MAX)
                result = -KERNEL_EINVAL;
            else {
                q->permission.uid = d.msg_perm.uid;
                q->permission.gid = d.msg_perm.gid;
                q->permission.mode = d.msg_perm.mode & 0777;
                /* Linux msgctl_down receives qbytes through a signed int,
                 * then stores that value in the native unsigned long field. */
                q->limit = (uint64_t)(int64_t)(int32_t)d.msg_qbytes;
                q->ctime = msg_now();
                while (q->recv_head)
                    request_complete(q->recv_head, 1);
                wake_senders(q);
            }
        } else if (cmd != KERNEL_MSG_STAT_ANY && (result = permission(q, c, 4))) {
        } else {
            queue_descriptor(q, &d,NULL);
            result = cmd == KERNEL_IPC_STAT ? 0 : q->id;
        }
    }
    queue_put(q);
    if (result >= 0 && cmd != KERNEL_IPC_SET &&
        kernel_copy_to_user(mm, arg, &d, sizeof(d), &copied))
        return -KERNEL_EFAULT;
    return result;
}
void kernel_msg_abort(struct kernel_task *task)
{
    struct kernel_msg_request *r = task->msg_request;
    if (!r)
        return;
    if (r->queue) {
        KERNEL_RAW_SCOPE(g, &r->queue->lock);
        request_remove(r);
    }
    task->msg_request = 0;
    request_release(r, 0);
}

void kernel_msg_namespace_destroy(struct kernel_msg_table *table)
{
    if(!table)return;
    while(table->slots){
        struct msg_queue *q=slot_queue(kernel_avl_first(table->slots));
        if(queue_remove(q,0))__builtin_trap();
    }
    msg_table_put(table);
}
