#ifndef BOAROS_SOCKET_STATE_H
#define BOAROS_SOCKET_STATE_H
#include <kernel/raw_lock.h>
#include <kernel/wait_internal.h>

static struct kernel_raw_lock socket_state_lock = {
    .rank=KERNEL_RAW_RANK_OBJECT, .initialized=KERNEL_RAW_INITIALIZED
};
struct socket_state_guard {
    kernel_irq_lock_guard raw;
    struct socket_state_guard *owner;
    struct kernel_wait_notification notifications[2];
    unsigned count;
    /* Real producers retain each event, independently of poll-wake dedup. */
    struct kernel_wait_cursor async_notifications[4];
    unsigned async_count;
    struct kernel_wait_cursor work;
    unsigned work_prepared;
};
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
/* UP 的嵌套 helper 共用 IRQ 保护内的栈 guard，沿用轻量 task/IRQ 原语。 */
static struct socket_state_guard *socket_state_active;
#endif
static void socket_state_acquire_lock(struct socket_state_guard *guard, struct kernel_raw_lock *lock)
{
    if(guard->owner)__builtin_trap();
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    uintptr_t interrupts=arch_interrupt_save();
    if(socket_state_active) {guard->owner=socket_state_active;return;}
    guard->raw.task.cpu=0;
    kernel_task_lock_acquire(lock,&guard->raw.task);
    guard->raw.interrupts=interrupts;socket_state_active=guard;
#else
    struct kernel_raw_guard *held=kernel_cpu_current()->raw_locks;
    if(held && held->lock==lock) {guard->owner=(void *)held;return;}
    guard->raw.lock=0;
    kernel_raw_lock_acquire(lock,&guard->raw);
#endif
    guard->owner=guard;
    guard->count=0;guard->async_count=0;guard->work.queue=0;guard->work_prepared=0;
}
static void socket_state_acquire(struct socket_state_guard *guard)
{ socket_state_acquire_lock(guard,&socket_state_lock); }
static inline void socket_state_unlock(struct socket_state_guard *guard)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag=guard->raw.cost;
    uint64_t wait=tag.epoch?guard->raw.wait_ticks:0;
    uint64_t held=tag.epoch?kernel_cost_clock()-guard->raw.hold_start:0;
#endif
    kernel_irq_lock_release(&guard->raw);
#if BOAROS_COST_DIAGNOSTICS
    if (tag.epoch) {
        kernel_cost_add_tag(tag,COST_NETWORK_STATE_WAIT_TICKS,wait);
        kernel_cost_add_tag(tag,COST_NETWORK_STATE_HOLD_TICKS,held);
    }
#endif
}
static void socket_state_release(struct socket_state_guard *guard)
{
    if(!guard->owner)return;
    int outer=guard->owner==guard;guard->owner=0;
    if(!outer)return;
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    socket_state_active=0;
#endif
    if(!guard->count && !guard->async_count && !guard->work.queue) {socket_state_unlock(guard);return;}
    uintptr_t interrupts=guard->raw.interrupts;guard->raw.interrupts=0;
    socket_state_unlock(guard);
    /* Captured task tokens or cursors keep their owners alive; callbacks run
     * without state locks. */
    for(unsigned i=0;i<guard->count;i++)kernel_wait_notification_wake(&guard->notifications[i]);
    for(unsigned i=0;i<guard->async_count;i++)kernel_wait_cursor_wake(&guard->async_notifications[i],1);
    if(guard->work.queue)kernel_wait_cursor_wake(&guard->work,1);
    arch_interrupt_restore(interrupts);
}
static uintptr_t socket_state_unlock_wait(struct socket_state_guard *guard)
{
    if(guard->owner!=guard)__builtin_trap();
    uintptr_t interrupts=guard->raw.interrupts;guard->raw.interrupts=0;
    socket_state_release(guard);return interrupts;
}
/* 嵌套借用不使用 raw/游标，避免每层都清零整份通知存储。 */
#define SOCKET_STATE(name) \
    struct socket_state_guard name __attribute__((cleanup(socket_state_release))); \
    name.owner=0; \
    socket_state_acquire(&name)
static struct socket_state_guard *socket_state_owner(struct kernel_raw_lock *lock)
{
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    (void)lock;
    if(!socket_state_active)__builtin_trap();
    return socket_state_active;
#else
    struct kernel_raw_guard *held=kernel_cpu_current()->raw_locks;
    if(!held || held->lock!=lock)__builtin_trap();
    return (struct socket_state_guard *)held;
#endif
}
static struct kernel_wait_notification *socket_state_notify_event(struct socket_state_guard *guard,
    struct kernel_wait_queue *queue, uint32_t events)
{
    for (unsigned i=0;i<guard->count;i++) {
        struct kernel_wait_notification *pending=&guard->notifications[i];
        if (pending->queue!=queue) continue;
        if (!pending->direct) {
            uint64_t previous = pending->cursor.event;
            pending->cursor.event = previous && events ? previous | events : 0;
        }
        return pending;
    }
    if(guard->count==2)__builtin_trap();
    struct kernel_wait_notification *notification=&guard->notifications[guard->count];
    if (!kernel_wait_notification_prepare(queue,notification,events)) return NULL;
    guard->count++;
    return notification;
}
static void socket_state_notify(struct socket_state_guard *guard,struct kernel_wait_queue *queue)
{ socket_state_notify_event(guard,queue,0); }
static void socket_state_async(struct socket_state_guard *guard,struct kernel_wait_queue *queue,unsigned reason)
{
    if (!kernel_wait_queue_registrations(queue)) return;
    /* A state transaction publishes at most one receive event and one event
     * for each of its two endpoints. Loops release state between transactions. */
    if (guard->async_count==4) __builtin_trap();
    if (kernel_wait_cursor_prepare_event(queue,&guard->async_notifications[guard->async_count],reason,NULL))
        guard->async_count++;
}
#endif
