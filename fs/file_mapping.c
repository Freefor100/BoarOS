#include "vfs_objects.h"
#include <kernel/file_mapping.h>
#include <kernel/errno.h>
#include <arch/context.h>

/* inode 独占状态，仅在首次映射/来源准备时创建；现有 inode owner
 * 覆盖其寿命，最终 inode 释放才销毁，不增加第二层引用。 */
struct kernel_file_mapping_state {
    struct kernel_raw_lock metadata;
    struct kernel_wait_queue changed;
    struct kernel_file_mapping *mappings;
    uint64_t epoch;
    uint32_t borrows;
    uint32_t backend_reads;
};

#define FILE_MAPPING_CLOSED (UINT64_C(1) << 63)
#define FILE_READ_CLOSED (UINT32_C(1) << 31)

static struct kernel_file_mapping_state *state(struct kernel_vfs_node *node)
{ return __atomic_load_n(&node->mapping_state, __ATOMIC_ACQUIRE); }

void kernel_file_mapping_init(struct kernel_vfs_node *node)
{ node->mapping_state = 0; }

int kernel_file_mapping_prepare(struct kernel_vfs_node *node)
{
    if (!node || !__atomic_load_n(&node->references,__ATOMIC_ACQUIRE) || !node->instance) return -KERNEL_EINVAL;
    if (state(node)) return 0;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node, &io, 0);
    if (state(node)) return 0;
    struct kernel_file_mapping_state *candidate;
    enum kernel_heap_status status = kernel_heap_allocate_zeroed(
        node->instance->heap, 1, sizeof(*candidate), (void **)&candidate);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    /* 最后 inode 归还在 VFS 索引保护内核对映射；映射通知在本锁外回调。 */
    kernel_raw_lock_init(&candidate->metadata, KERNEL_RAW_RANK_FILE_MAPPING);
    kernel_wait_queue_init(&candidate->changed);
    candidate->epoch = 1;
    /* I/O 读资格排除无状态截断，真实 inode 引用保证指针发布后不会回收。
     * 并发读者只为首次发布竞争一次，不再借用 I/O 锁自己的队列保护。 */
    struct kernel_file_mapping_state *expected = NULL;
    if (!__atomic_compare_exchange_n(&node->mapping_state, &expected, candidate, 0,
            __ATOMIC_RELEASE, __ATOMIC_RELAXED))
        kernel_heap_release(node->instance->heap, candidate);
    return 0;
}

int kernel_file_mapping_empty(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) return 1;
    KERNEL_RAW_SCOPE(guard, &s->metadata);
    if (__atomic_load_n(&s->backend_reads,__ATOMIC_ACQUIRE)&~FILE_READ_CLOSED) return 0;
    return !s->mappings && !s->borrows;
}

int kernel_file_mapping_has_mappings(const struct kernel_vfs_node *node)
{
    const struct kernel_file_mapping_state *s = __atomic_load_n(&node->mapping_state, __ATOMIC_ACQUIRE);
    if (!s) return 0;
    return __atomic_load_n(&s->mappings, __ATOMIC_ACQUIRE) != NULL ||
           __atomic_load_n(&s->borrows, __ATOMIC_ACQUIRE) != 0U;
}

void kernel_file_mapping_destroy(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) return;
    if (!kernel_file_mapping_empty(node) || (s->epoch & FILE_MAPPING_CLOSED) ||
        __atomic_load_n(&s->changed.registrations,__ATOMIC_ACQUIRE) || s->changed.borrows) __builtin_trap();
    node->mapping_state = 0;
    kernel_heap_release(node->instance->heap, s);
}

static void borrow(struct kernel_file_mapping_state *s, struct kernel_file_mapping *mapping)
{
    if (!mapping) return;
    if (mapping->node->mapping_state != s || mapping->borrows == UINT32_MAX || s->borrows == UINT32_MAX)
        __builtin_trap();
    mapping->borrows++;
    __atomic_store_n(&s->borrows, s->borrows + 1U, __ATOMIC_RELEASE);
}

static void changed(struct kernel_file_mapping_state *s)
{
    uintptr_t irq = arch_interrupt_save();
    enum kernel_scheduler_status status = kernel_wait_queue_wake_all(&s->changed);
    /* 非调度fixture/bootstrap还没有等待者；不能为其伪造scheduler就绪。
     * 已有登记或借用时必须真的完成通知。 */
    if (status != KERNEL_SCHEDULER_STATUS_OK &&
        !(status == KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED &&
          !__atomic_load_n(&s->changed.registrations,__ATOMIC_ACQUIRE) && !s->changed.borrows))
        __builtin_trap();
    arch_interrupt_restore(irq);
}

struct kernel_file_mapping_state *kernel_file_mapping_try_read(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) return NULL;
    uint32_t current=__atomic_load_n(&s->backend_reads,__ATOMIC_RELAXED);
    /* A successful acquisition either precedes close and is counted, or
     * observes an open epoch published after the previous mutation. */
    while (current<FILE_READ_CLOSED-1)
        if (__atomic_compare_exchange_n(&s->backend_reads,&current,current+1,1,
                __ATOMIC_ACQUIRE,__ATOMIC_RELAXED)) return s;
    return NULL;
}

void kernel_file_mapping_return_read(struct kernel_file_mapping_state *s)
{
    uint32_t previous=__atomic_fetch_sub(&s->backend_reads,1,__ATOMIC_ACQ_REL);
    if (previous==FILE_READ_CLOSED+1) changed(s);
}

static void drain_backend_reads(struct kernel_file_mapping_state *s)
{
    if (__atomic_load_n(&s->backend_reads,__ATOMIC_ACQUIRE)==FILE_READ_CLOSED) return;
    uintptr_t irq = arch_interrupt_save();
    while (__atomic_load_n(&s->backend_reads,__ATOMIC_ACQUIRE)!=FILE_READ_CLOSED) {
        enum kernel_wait_wake_reason reason;
        /* Order the linked waiter against the final return on the same
         * word. If the return wins, this recheck sees zero readers. */
        if (KERNEL_WAIT_RECHECK(&s->changed,0,0,&reason,
            __atomic_fetch_or(&s->backend_reads,FILE_READ_CLOSED,__ATOMIC_ACQ_REL)!=FILE_READ_CLOSED))
            __builtin_trap();
    }
    arch_interrupt_restore(irq);
}

/* Retired successor references can form a long chain. Drop at most 16 per
 * raw segment; the returned continuation itself still holds a real borrow. */
static struct kernel_file_mapping *put_segment(struct kernel_file_mapping_state *s, struct kernel_file_mapping *m)
{
    for (unsigned count = 0; m && count < 16; count++) {
        if (m->node->mapping_state != s || !m->borrows || !s->borrows) __builtin_trap();
        __atomic_store_n(&s->borrows, s->borrows - 1U, __ATOMIC_RELEASE);
        if (--m->borrows || m->previous) return 0;
        struct kernel_file_mapping *next = m->retired_next;
        m->retired_next = 0;
        m->next = 0;
        m = next;
    }
    return m;
}

static void put(struct kernel_file_mapping_state *s, struct kernel_file_mapping *m)
{
    do {
        { KERNEL_RAW_SCOPE(guard, &s->metadata); m = put_segment(s, m); }
        changed(s);
    } while (m);
}

int kernel_file_mapping_register(struct kernel_file_mapping *mapping)
{
    if (!mapping || !mapping->node || !mapping->owner ||
        !mapping->truncate || mapping->previous || mapping->borrows || mapping->retired_next)
        __builtin_trap();
    struct kernel_file_mapping_state *s = state(mapping->node);
    if (!s) __builtin_trap();
    KERNEL_RAW_SCOPE(guard, &s->metadata);
    if (__atomic_load_n(&s->epoch, __ATOMIC_RELAXED) & FILE_MAPPING_CLOSED)
        return -KERNEL_EBUSY;
    mapping->next = s->mappings;
    mapping->previous = &s->mappings;
    if (mapping->next) mapping->next->previous = &mapping->next;
    __atomic_store_n(&s->mappings, mapping, __ATOMIC_RELEASE);
    return 0;
}

void kernel_file_mapping_stop(struct kernel_file_mapping *mapping)
{
    struct kernel_file_mapping_state *s = state(mapping->node);
    KERNEL_RAW_SCOPE(guard, &s->metadata);
    if (!mapping->previous) return;
    if (*mapping->previous != mapping || mapping->retired_next ||
        (mapping->next && (mapping->next->node != mapping->node ||
                          mapping->next->previous != &mapping->next))) __builtin_trap();
    if (mapping->previous == &s->mappings)
        __atomic_store_n(&s->mappings, mapping->next, __ATOMIC_RELEASE);
    else
        *mapping->previous = mapping->next;
    if (mapping->next) mapping->next->previous = mapping->previous;
    mapping->previous = 0;
    if (mapping->borrows) {
        mapping->retired_next = mapping->next;
        borrow(s, mapping->retired_next);
    } else mapping->next = 0;
}

void kernel_file_mapping_drain(struct kernel_file_mapping *mapping)
{
    struct kernel_vfs_node *node = mapping->node;
    struct kernel_file_mapping_state *s = state(node);
    if (kernel_lock_held(&node->io_lock, 0) || kernel_cpu_current()->raw_locks)
        __builtin_trap();
    uintptr_t irq = arch_interrupt_save();
    for (;;) {
        { KERNEL_RAW_SCOPE(guard, &s->metadata);
          if (mapping->previous) __builtin_trap();
          if (!mapping->borrows) break; }
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_prepare(&s->changed, 0, 0, &token)) __builtin_trap();
        int busy;
        {
            KERNEL_RAW_SCOPE(guard, &s->metadata);
            if (mapping->previous) __builtin_trap();
            busy = mapping->borrows != 0;
        }
        if (busy && kernel_wait_park(&token, &reason)) __builtin_trap();
        if (kernel_wait_finish(&token)) __builtin_trap();
        if (!busy) break;
    }
    arch_interrupt_restore(irq);
}

void kernel_file_mapping_unregister(struct kernel_file_mapping *mapping)
{
    kernel_file_mapping_stop(mapping);
    kernel_file_mapping_drain(mapping);
}

static void notify(struct kernel_vfs_node *node, uint64_t size,
    uint64_t end, int range)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) return;
    struct kernel_file_mapping *mapping;
    { KERNEL_RAW_SCOPE(guard, &s->metadata);
      mapping = s->mappings; borrow(s, mapping); }
    while (mapping) {
        int active;
        { KERNEL_RAW_SCOPE(guard, &s->metadata); active = mapping->previous != 0; }
        if (active) {
            if (!range) mapping->truncate(mapping->owner, node, size);
            else if (mapping->invalidate_range)
                mapping->invalidate_range(mapping->owner, node, size, end);
        }
        struct kernel_file_mapping *next;
        { KERNEL_RAW_SCOPE(guard, &s->metadata);
          next = mapping->previous ? mapping->next : mapping->retired_next; borrow(s, next); }
        put(s, mapping);
        mapping = next;
    }
}

void kernel_file_mapping_notify(struct kernel_vfs_node *node, uint64_t size)
{ notify(node, size, 0, 0); }

void kernel_file_mapping_invalidate_range(struct kernel_vfs_node *node,
    uint64_t start, uint64_t end)
{ notify(node, start, end, 1); }

void kernel_file_mapping_close(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!kernel_lock_held(&node->io_lock, 1)) __builtin_trap();
    {
        KERNEL_RAW_SCOPE(guard, &s->metadata);
        uint64_t epoch = __atomic_load_n(&s->epoch, __ATOMIC_RELAXED);
        if (epoch >= FILE_MAPPING_CLOSED - 1) __builtin_trap();
        __atomic_fetch_or(&s->backend_reads,FILE_READ_CLOSED,__ATOMIC_ACQ_REL);
        __atomic_store_n(&s->epoch, (epoch + 1) | FILE_MAPPING_CLOSED, __ATOMIC_RELEASE);
    }
    drain_backend_reads(s);
}

void kernel_file_mapping_open(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!kernel_lock_held(&node->io_lock, 1)) __builtin_trap();
    { KERNEL_RAW_SCOPE(guard, &s->metadata);
      uint64_t epoch = __atomic_load_n(&s->epoch, __ATOMIC_RELAXED);
      if (!(epoch & FILE_MAPPING_CLOSED)) __builtin_trap();
      __atomic_store_n(&s->epoch, epoch & ~FILE_MAPPING_CLOSED, __ATOMIC_RELEASE);
      __atomic_store_n(&s->backend_reads,0,__ATOMIC_RELEASE);
    }
    changed(s);
}

int kernel_file_mapping_epoch(struct kernel_vfs_node *node, uint64_t *epoch)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) { *epoch = 0; return 0; }
    /* Close/open and registration still synchronize under metadata. Readers
     * only need the value and admission bit from the same publication. */
    uint64_t snapshot = __atomic_load_n(&s->epoch, __ATOMIC_ACQUIRE);
    *epoch = snapshot & ~FILE_MAPPING_CLOSED;
    return snapshot & FILE_MAPPING_CLOSED ? -KERNEL_EBUSY : 0;
}

void kernel_file_mapping_wait(struct kernel_vfs_node *node)
{
    struct kernel_file_mapping_state *s = state(node);
    if (!s) return;
    if (kernel_lock_held(&node->io_lock, 0) || kernel_cpu_current()->raw_locks)
        __builtin_trap();
    uintptr_t irq = arch_interrupt_save();
    for (;;) {
        struct kernel_wait_token wait;
        {
            KERNEL_RAW_SCOPE(guard,&s->metadata);
            if (!(__atomic_load_n(&s->epoch,__ATOMIC_RELAXED)&FILE_MAPPING_CLOSED)) break;
            if (kernel_wait_prepare(&s->changed,0,0,&wait)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&wait,&reason) || kernel_wait_finish(&wait)) __builtin_trap();
    }
    arch_interrupt_restore(irq);
}
