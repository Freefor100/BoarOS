#include "epoll_internal.h"
#include "epoll_state.h"
#include "private.h"
#include "../open_file_internal.h"
#include "../event_fd_internal.h"
#include "../../mm/uaccess_internal.h"

#include <arch/context.h>
#include <kernel/errno.h>
#include <kernel/credentials.h>
#include <kernel/cpu.h>
#include <kernel/epoll.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/heap.h>
#include <kernel/open_file.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/signal_fd.h>
#include <kernel/socket.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>
#include <kernel/files.h>

#include <stddef.h>
#include <stdint.h>

#define KERNEL_EPOLL_MAX_NESTS 4U
#define EPOLL_DIRECTIONS (KERNEL_EPOLLIN | KERNEL_EPOLLOUT)
#define EPOLL_EXCLUSIVE_ALLOWED (EPOLL_DIRECTIONS | KERNEL_EPOLLERR | KERNEL_EPOLLHUP | \
                                 KERNEL_EPOLLET | KERNEL_EPOLLWAKEUP | KERNEL_EPOLLEXCLUSIVE)
#define KERNEL_EPOLL_MAX_EVENTS ((int32_t)(INT32_MAX / sizeof(struct linux_epoll_event)))

/* Head and tail can be sampled as a hint before acquiring state. Only
 * the lock owner follows links, moves the boundary or consumes an item. */
static void epoll_ready_add(struct kernel_epoll *epoll, struct kernel_epoll_item *item,
    bool next_scan)
{
    if (!item->linked || item->oneshot_disarmed || item->on_ready_list) return;
    if (next_scan && !epoll->pending_head) epoll->pending_head = item;
    item->ready_next = 0;
    item->ready_prev = epoll->ready_tail;
    if (epoll->ready_tail) epoll->ready_tail->ready_next = item;
    else __atomic_store_n(&epoll->ready_head, item, __ATOMIC_RELAXED);
    __atomic_store_n(&epoll->ready_tail, item, __ATOMIC_RELAXED);
    item->on_ready_list = 1;
}

static int epoll_item_put_locked(struct kernel_epoll_item *item)
{
    if (!item->references) __builtin_trap();
    return !--item->references;
}

static void epoll_item_free(struct kernel_epoll_item *item, struct kernel_epoll *reuse)
{
    if (reuse) {
        struct kernel_epoll_item *empty = NULL;
        if (__atomic_compare_exchange_n(&reuse->socket_spare,&empty,item,0,
                                         __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return;
    }
    kernel_heap_release(item->heap, item);
}

static void epoll_item_put(struct kernel_epoll_item *item)
{
    EPOLL_STATE(irq);
    int release = epoll_item_put_locked(item);
    epoll_state_release(&irq);
    if (release) epoll_item_free(item, NULL);
}

static int epoll_begin_notification(struct kernel_epoll *epoll)
{
    /* Registration precedes the waiter's final ready check. With no observer
     * the ready list itself retains the event for later poll or delivery. */
    if (!kernel_wait_queue_registrations(&epoll->wait_queue)) return 0;
    uint64_t sequence = kernel_wait_notification_sequence();
    if (sequence && epoll->notification_sequence == sequence) return 0;
    epoll->notification_sequence = sequence;
    return 1;
}

static void epoll_notify(struct kernel_epoll *epoll)
{
    if (epoll_begin_notification(epoll)) epoll_state_notify(&epoll->wait_queue);
}

static void epoll_publish_ready_locked(struct kernel_epoll_item *item)
{
    struct kernel_epoll *epoll = item->epoll;
    if (!item->linked || item->oneshot_disarmed) return;
    item->notification_generation++;
    epoll_ready_add(epoll, item, epoll->scan_owner != NULL);
    epoll_notify(epoll);
}

/* A watch can change direction while a callback still borrows its node.
 * Use the common poll queue throughout. Serialize the mask and initial
 * count snapshot with changes to the counter, then publish after unlock. */
static void epoll_counter_interest(struct kernel_epoll_item *item, int add)
{
    struct kernel_event_fd *event = (struct kernel_event_fd *)item->target_file;
    uint32_t mask = item->events | KERNEL_POLLERR | KERNEL_POLLHUP;
    uint32_t ready;
    {
        KERNEL_RAW_SCOPE(counter, &event->lock);
        __atomic_store_n(&item->wait_node.readiness_mask, mask, __ATOMIC_RELEASE);
        if (add) kernel_wait_queue_add(&event->waiters, &item->wait_node);
        ready = counter_ready(event->count);
    }
    if (mask & ready) epoll_publish_ready_locked(item);
}

static int epoll_stream_snapshot(struct kernel_open_file_description *file,
    uint32_t interest, uint32_t *ready)
{
#if BOAROS_MAX_CPUS == 1
    if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET)
        return kernel_socket_stream_ready_snapshot(file->socket,
            interest | KERNEL_POLLERR | KERNEL_POLLHUP, ready);
#else
    (void)file; (void)interest; (void)ready;
#endif
    return 0;
}

static void kernel_epoll_wait_callback(struct kernel_wait_node *node, uint32_t reason,uint64_t event)
{
    if (!node || !node->context) return;
    EPOLL_STATE(irq);
    struct kernel_epoll_item *item = node->context;
    if (!item->linked) return;
    if(item->target_file->kind==KERNEL_OPEN_FILE_KIND_SIGNALFD)COST_ADD(SIGNAL_FD_CALLBACKS,1);
    if (reason==KERNEL_WAIT_POLL_FREE) {
        /* The callback owns a cursor borrow. Detach without waiting for
         * itself; DEL/close still drains this borrow before freeing item. */
        kernel_wait_queue_remove(node);
        return;
    }
    /* An event may have passed the queue filter before EPOLL_CTL_MOD
     * replaced its interest. Recheck under the same lock as the modification. */
    if (event && (item->target_file->kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
                  item->target_file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD) &&
        !(event & (item->events | KERNEL_POLLERR | KERNEL_POLLHUP))) return;
    epoll_publish_ready_locked(item);
    epoll_state_release(&irq);
}

/* Each source cursor owns its own claims. A passive epoll instance still
 * queues the event but does not take the wake meant for a blocked waiter.
 * Only epoll_pwait uses default task nodes on this queue; poll/select use
 * separate registrations and an outer epoll uses a callback. */
static unsigned epoll_exclusive_wake(struct kernel_wait_node *node, uint64_t event,
                                     unsigned claimed)
{
    EPOLL_STATE(irq);
    struct kernel_epoll_item *item = node->context;
    if (!item->linked) return 0;
    unsigned interest = item->events & EPOLL_DIRECTIONS;
    /* An unkeyed wake can cover different conditions on one wait queue.
     * Never let an output-only subscription suppress an input waiter. */
    unsigned group = 1U << interest;
    if (event && (item->target_file->kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
                  item->target_file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD)) {
        unsigned direction = event & EPOLL_DIRECTIONS;
        if (!(event & (interest | KERNEL_POLLERR | KERNEL_POLLHUP))) return 0;
        /* Like Linux, a single keyed direction can consume its own wake.
         * Combined directions can notify more than one subscriber. */
        if (!direction) group = 1U;
        else if (direction != EPOLL_DIRECTIONS && (direction & interest))
            group = 1U << direction;
        else group = 0;
    }
    if (claimed & group) return 0;
    struct kernel_epoll *epoll = item->epoll;
    item->notification_generation++;
    epoll_ready_add(epoll, item, epoll->scan_owner != NULL);
    /* Duplicate descriptors may share this epoll. Record each ready item,
     * but visit its observer list only once per source notification. */
    if (!epoll_begin_notification(epoll)) return 0;
    struct kernel_wait_cursor cursor;
    if (!kernel_wait_cursor_prepare(&epoll->wait_queue, &cursor)) return 0;

    /* A borrowed source node protects the subscription, and the captured
     * cursor protects the observer queue. Never call back under state. */
    uintptr_t saved = epoll_state_unlock_wait(&irq);
    int woke = kernel_wait_cursor_wake_one_owner(&cursor);
    arch_interrupt_restore(saved);
    return woke ? group : 0;
}

static void epoll_remove_from_ready_list(struct kernel_epoll *epoll, struct kernel_epoll_item *item)
{
    if (!item->on_ready_list) return;
    if (epoll->pending_head == item) epoll->pending_head = item->ready_next;
    if (item->ready_prev) item->ready_prev->ready_next = item->ready_next;
    else __atomic_store_n(&epoll->ready_head, item->ready_next, __ATOMIC_RELAXED);
    if (item->ready_next) item->ready_next->ready_prev = item->ready_prev;
    else __atomic_store_n(&epoll->ready_tail, item->ready_prev, __ATOMIC_RELAXED);
    item->ready_next = item->ready_prev = 0;
    item->on_ready_list = 0;
}
#if ARCH_UACCESS_NATIVE
/* Rotate a level-triggered prefix without relinking each entry. */
static void epoll_rotate_ready(struct kernel_epoll *epoll, struct kernel_epoll_item *last)
{
    struct kernel_epoll_item *next = last->ready_next;
    if (!next) return;
    next->ready_prev = NULL;
    last->ready_next = NULL;
    epoll->ready_head->ready_prev = epoll->ready_tail;
    epoll->ready_tail->ready_next = epoll->ready_head;
    __atomic_store_n(&epoll->ready_head, next, __ATOMIC_RELAXED);
    __atomic_store_n(&epoll->ready_tail, last, __ATOMIC_RELAXED);
}
#endif

static unsigned epoll_index_height(struct kernel_epoll_item *item)
{ return item ? item->index_height : 0; }
static void epoll_index_update(struct kernel_epoll_item *item)
{
    unsigned left = epoll_index_height(item->index_left), right = epoll_index_height(item->index_right);
    item->index_height = 1 + (left > right ? left : right);
}
static struct kernel_epoll_item *epoll_index_rotate(struct kernel_epoll *epoll,
    struct kernel_epoll_item *item, int left)
{
    struct kernel_epoll_item *pivot = left ? item->index_right : item->index_left;
    struct kernel_epoll_item *parent = item->index_parent;
    if (!parent) epoll->items_root = pivot;
    else if (parent->index_left == item) parent->index_left = pivot;
    else parent->index_right = pivot;
    pivot->index_parent = parent;
    if (left) {
        item->index_right = pivot->index_left;
        if (item->index_right) item->index_right->index_parent = item;
        pivot->index_left = item;
    } else {
        item->index_left = pivot->index_right;
        if (item->index_left) item->index_left->index_parent = item;
        pivot->index_right = item;
    }
    item->index_parent = pivot;
    epoll_index_update(item); epoll_index_update(pivot);
    return pivot;
}
static void epoll_index_balance(struct kernel_epoll *epoll, struct kernel_epoll_item *item)
{
    while (item) {
        epoll_index_update(item);
        int balance = (int)epoll_index_height(item->index_left) - (int)epoll_index_height(item->index_right);
        if (balance > 1) {
            if (epoll_index_height(item->index_left->index_right) > epoll_index_height(item->index_left->index_left))
                epoll_index_rotate(epoll, item->index_left, 1);
            item = epoll_index_rotate(epoll, item, 0);
        } else if (balance < -1) {
            if (epoll_index_height(item->index_right->index_left) > epoll_index_height(item->index_right->index_right))
                epoll_index_rotate(epoll, item->index_right, 0);
            item = epoll_index_rotate(epoll, item, 1);
        }
        item = item->index_parent;
    }
}
static int epoll_index_compare(int fd, struct kernel_open_file_description *file,
    const struct kernel_epoll_item *item)
{
    if (fd != item->target_fd) return fd < item->target_fd ? -1 : 1;
    return (uintptr_t)file < (uintptr_t)item->target_file ? -1 : (file != item->target_file);
}
static int epoll_index_insert(struct kernel_epoll *epoll, struct kernel_epoll_item *item)
{
    struct kernel_epoll_item **link = &epoll->items_root, *parent = 0;
    while (*link) {
        parent = *link;
        int order = epoll_index_compare(item->target_fd, item->target_file, parent);
        if (!order) return -KERNEL_EEXIST;
        link = order < 0 ? &parent->index_left : &parent->index_right;
    }
    *link = item; item->index_parent = parent; item->index_height = 1;
    epoll_index_balance(epoll, parent);
    return 0;
}
static void epoll_index_remove(struct kernel_epoll *epoll, struct kernel_epoll_item *item)
{
    /* 旋转对象本身而非复制key，扫描者和反向注册继续指向同一item。 */
    while (item->index_left || item->index_right)
        epoll_index_rotate(epoll, item, epoll_index_height(item->index_right) > epoll_index_height(item->index_left));
    struct kernel_epoll_item *parent = item->index_parent;
    if (!parent) epoll->items_root = 0;
    else if (parent->index_left == item) parent->index_left = 0;
    else parent->index_right = 0;
    item->index_parent = 0;
    epoll_index_balance(epoll, parent);
}
static void epoll_init(struct kernel_epoll *epoll, struct kernel_heap *heap)
{
    epoll->heap = heap;
    kernel_wait_queue_init(&epoll->wait_queue);
}

static void epoll_item_unlink_and_destroy(struct epoll_state_guard *irq,
    struct kernel_epoll_item *item, int target_pinned, struct kernel_epoll *reuse)
{
    kernel_wait_queue_remove(&item->wait_node);
    if (!target_pinned && kernel_wait_node_references(&item->wait_node)) {
        /* 关闭路径仍通过反向关联阻止目标释放等待队列。两个关闭者
         * 可以同时等旧游标，各自的临时引用覆盖锁外等待。 */
        item->references++;
        epoll_state_release(irq);
        if (kernel_wait_node_remove_sync(&item->wait_node) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
        epoll_state_acquire(irq);
        int release = epoll_item_put_locked(item);
        if (!item->linked) {
            epoll_state_release(irq);
            if (release) epoll_item_free(item, NULL);
            return;
        }
    }
    struct kernel_epoll *epoll = item->epoll;
    struct kernel_open_file_description *target_file = item->target_file;

#if BOAROS_MAX_CPUS > 1
    __atomic_add_fetch(&item->control_generation, 1, __ATOMIC_RELEASE);
#endif
    item->linked = 0;
    epoll_remove_from_ready_list(epoll, item);
    epoll_index_remove(epoll, item);
    if (target_file->kind == KERNEL_OPEN_FILE_KIND_EPOLL) {
        if (item->nested_prev) item->nested_prev->nested_next = item->nested_next;
        else epoll->nested_head = item->nested_next;
        if (item->nested_next) item->nested_next->nested_prev = item->nested_prev;
    }
    if (item->target_prev) item->target_prev->target_next = item->target_next;
    else __atomic_store_n(&target_file->ep_items, item->target_next, __ATOMIC_RELEASE);
    if (item->target_next) item->target_next->target_prev = item->target_prev;
    item->target_prev = item->target_next = 0;
    item->target_file = 0;
    item->epoll = 0;

    /* DEL持有目标文件，先发布撤销，再等待旧回调归还。 */
    if (target_pinned && kernel_wait_node_references(&item->wait_node)) {
        epoll_state_release(irq);
        if (kernel_wait_node_remove_sync(&item->wait_node) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
        epoll_state_acquire(irq);
    }
    int release = epoll_item_put_locked(item);
    epoll_state_release(irq);
    if (release) epoll_item_free(item, reuse);
}

enum kernel_files_status kernel_epoll_destroy(struct kernel_epoll *epoll)
{
    if (epoll == 0) {
        return KERNEL_FILES_STATUS_OK;
    }
    if (epoll->scan_owner) __builtin_trap();
    for (;;) {
        EPOLL_STATE(irq);
        struct kernel_epoll_item *item = epoll->items_root;
        if (!item) break;
        epoll_item_unlink_and_destroy(&irq, item, 0, NULL);
    }
    enum kernel_scheduler_status status = kernel_wait_queue_close(&epoll->wait_queue);
    if (status != KERNEL_SCHEDULER_STATUS_OK && status != KERNEL_SCHEDULER_STATUS_NOT_INITIALIZED)
        __builtin_trap();
    if (kernel_wait_queue_destroy(&epoll->wait_queue) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();

    if (epoll->socket_spare) kernel_heap_release(epoll->heap, epoll->socket_spare);
    return KERNEL_FILES_STATUS_OK;
}

void kernel_epoll_notify_file_release(
    struct kernel_open_file_description *file)
{
    if (file == 0) {
        return;
    }
    for (;;) {
        EPOLL_STATE(irq);
        struct kernel_epoll_item *item = file->ep_items;
        if (!item) break;
        int more = item->target_next != 0;
        epoll_item_unlink_and_destroy(&irq, item, 0, NULL);
        if (!more) break;
    }
}


enum kernel_files_status kernel_files_epoll_create1(
    struct kernel_files *files,
    uint32_t flags,
    int64_t *linux_result)
{
    /* The last description release drains all registrations and wait
     * cursors before returning this single allocation. */
    struct epoll_file {
        struct kernel_open_file_description file;
        struct kernel_epoll poll;
    } *storage = NULL;
    if (!kernel_files_is_live(files) || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if ((flags & ~KERNEL_EPOLL_CLOEXEC) != 0U) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_heap_allocate_zeroed(files->heap, 1, sizeof(*storage), (void **)&storage)) {
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_open_file_description *ofd = &storage->file;
    ofd->heap = files->heap;
    ofd->references = 1;
    ofd->kind = KERNEL_OPEN_FILE_KIND_EPOLL;
    ofd->open_flags = 2U | flags;
    ofd->credentials = kernel_credentials_get(kernel_credentials_current());
    kernel_mutex_init(&ofd->offset_lock, 10, (uintptr_t)ofd);
    epoll_init(&storage->poll, files->heap);
    storage->poll.file = ofd;
    ofd->epoll = &storage->poll;
    uint32_t fd_flags = (flags & KERNEL_EPOLL_CLOEXEC) ? KERNEL_FILES_FD_CLOEXEC : 0;
    enum kernel_files_status status = kernel_files_install_ready(files, fd_flags, &ofd, linux_result);
    if (ofd) (void)kernel_open_file_release(&ofd);
    return status;
}

static struct kernel_epoll_item *epoll_find_item(
    struct kernel_epoll *epoll,
    int fd,
    struct kernel_open_file_description *target_file)
{
    struct kernel_epoll_item *item = epoll->items_root;
    while (item) {
        int order = epoll_index_compare(fd, target_file, item);
        if (!order) return item;
        item = order < 0 ? item->index_left : item->index_right;
    }
    return 0;
}

/* A watched descriptor can be closed and its number reused while a dup
 * still owns the original target. The index orders equal numbers by file.
 * Return only an identity, never a dereferenceable loan across unlock. */
int kernel_epoll_target_identity(struct kernel_open_file_description *file,
    int fd, uint32_t offset, uintptr_t *identity)
{
    if (file->kind != KERNEL_OPEN_FILE_KIND_EPOLL) return -KERNEL_EINVAL;
    EPOLL_STATE(guard);
    struct kernel_epoll_item *item = NULL;
    for (struct kernel_epoll_item *p = file->epoll->items_root; p;) {
        if (p->target_fd < fd) p = p->index_right;
        else {
            if (p->target_fd == fd) item = p;
            p = p->index_left;
        }
    }
    while (item && item->target_fd == fd) {
        if (!offset) {
            *identity = (uintptr_t)item->target_file;
            return 0;
        }
        --offset;
        if (item->index_right) {
            item = item->index_right;
            while (item->index_left) item = item->index_left;
        } else {
            while (item->index_parent && item == item->index_parent->index_right)
                item = item->index_parent;
            item = item->index_parent;
        }
    }
    return -KERNEL_ENOENT;
}

struct epoll_down_frame {
    struct kernel_epoll_item *item;
    int depth;
};

static int epoll_check_downward(
    struct kernel_epoll *inserting_into,
    struct kernel_epoll *target_epoll,
    int *out_down_depth)
{
    struct epoll_down_frame stack[8];
    int top = 0;
    int max_depth = 0;

    stack[0].item = target_epoll->nested_head;
    stack[0].depth = 0;

    while (top >= 0) {
        struct kernel_epoll_item *item = stack[top].item;
        if (item == 0) {
            top--;
            continue;
        }
        stack[top].item = item->nested_next;
        struct kernel_epoll *child_ep = item->target_file->epoll;
        if (child_ep == inserting_into) return -KERNEL_ELOOP;
        int depth = stack[top].depth + 1;
        if (depth > (int)KERNEL_EPOLL_MAX_NESTS) return -KERNEL_ELOOP;
        if (depth > max_depth) max_depth = depth;
        top++;
        stack[top].item = child_ep->nested_head;
        stack[top].depth = depth;
    }
    *out_down_depth = max_depth;
    return 0;
}

struct epoll_up_frame {
    struct kernel_epoll_item *item;
    int depth;
};

static int epoll_check_upward(
    struct kernel_epoll *inserting_into,
    int *out_up_depth)
{
    struct epoll_up_frame stack[8];
    int top = 0;
    int max_depth = 0;

    if (inserting_into->file == 0) {
        *out_up_depth = 0;
        return 0;
    }

    stack[0].item = inserting_into->file->ep_items;
    stack[0].depth = 0;

    while (top >= 0) {
        struct kernel_epoll_item *item = stack[top].item;
        if (item == 0) {
            top--;
            continue;
        }
        stack[top].item = item->target_next;

        if (item->epoll != 0) {
            struct kernel_epoll *parent_ep = item->epoll;
            int d = stack[top].depth + 1;
            if (d > max_depth) {
                max_depth = d;
            }
            if (d > (int)KERNEL_EPOLL_MAX_NESTS) {
                return -KERNEL_ELOOP;
            }
            if (parent_ep->file != 0 && top + 1 < 8) {
                top++;
                stack[top].item = parent_ep->file->ep_items;
                stack[top].depth = d;
            }
        }
    }
    *out_up_depth = max_depth;
    return 0;
}

static int epoll_check_nesting(
    struct kernel_epoll *inserting_into,
    struct kernel_epoll *target_epoll)
{
    if (inserting_into == target_epoll) {
        return -KERNEL_EINVAL;
    }
    int down_depth = 0;
    int err = epoll_check_downward(inserting_into, target_epoll, &down_depth);
    if (err != 0) {
        return err;
    }
    int up_depth = 0;
    err = epoll_check_upward(inserting_into, &up_depth);
    if (err != 0) {
        return err;
    }
    if (down_depth + 1 + up_depth > (int)KERNEL_EPOLL_MAX_NESTS) {
        return -KERNEL_ELOOP;
    }
    return 0;
}

enum kernel_files_status kernel_files_epoll_ctl(
    struct kernel_files *files,
    int64_t epfd,
    int32_t op,
    int64_t fd,
    uint32_t events,
    uint64_t data,
    int64_t *linux_result)
{
    struct kernel_open_file_description *epoll_file = 0;
    struct kernel_open_file_description *target_file = 0;
    struct kernel_epoll *epoll;
    struct kernel_epoll_item *item;
    enum kernel_heap_status heap_status;
    struct kernel_wait_queue *target_queue;
    uint32_t current_revents;
    enum kernel_files_status pin_status;

    pin_status = kernel_files_pin_epoll_control(files, epfd, fd, &epoll_file, &target_file, linux_result);
    if (pin_status != KERNEL_FILES_STATUS_OK || *linux_result) {
        if (epoll_file) return kernel_files_release_io(files, &epoll_file, pin_status);
        return pin_status;
    }
    epoll = epoll_file->epoll;
    int nested = target_file->kind == KERNEL_OPEN_FILE_KIND_EPOLL;
    KERNEL_SERVICE_SCOPE_IF(service, (nested && op != KERNEL_EPOLL_CTL_MOD) ||
        (op != KERNEL_EPOLL_CTL_DEL && kernel_open_file_poll_requires_cpu0(target_file)));

    switch (op) {
    case KERNEL_EPOLL_CTL_ADD: {
        if ((events & KERNEL_EPOLLEXCLUSIVE) && (nested || (events & ~EPOLL_EXCLUSIVE_ALLOWED))) {
            *linux_result = -KERNEL_EINVAL;
            break;
        }
        /* 分配允许换任务；候选尚未发布，图与重复key必须在它之后检查。 */
        int socket_target = target_file->kind == KERNEL_OPEN_FILE_KIND_SOCKET;
        item = NULL;
        if (socket_target && __atomic_load_n(&epoll->socket_spare,__ATOMIC_RELAXED))
            item = __atomic_exchange_n(&epoll->socket_spare,NULL,__ATOMIC_ACQUIRE);
        if (item) *item = (struct kernel_epoll_item){0};
        else {
            heap_status = kernel_heap_allocate_zeroed(epoll->heap, 1U, sizeof(*item), (void **)&item);
            if (heap_status != KERNEL_HEAP_STATUS_OK) {
                *linux_result = -KERNEL_ENOMEM;
                break;
            }
        }
        item->heap = epoll->heap;
        item->references = 1;
        item->target_fd = (int)fd;
        item->target_file = target_file;
        item->epoll = epoll;
        item->events = events;
        item->data = data;
        kernel_wait_node_init_callback(&item->wait_node, kernel_epoll_wait_callback, item);
        item->wait_node.event_mask=kernel_signal_fd_mask(target_file);
        /* A signal queue can be shared by distinct masks and recipients.
         * Its filtered observers must not suppress each other's events. */
        if ((events & KERNEL_EPOLLEXCLUSIVE) && !item->wait_node.event_mask)
            item->wait_node.exclusive = epoll_exclusive_wake;
        if (socket_target)
            item->wait_node.readiness_mask = events | KERNEL_POLLERR | KERNEL_POLLHUP;
        int error = 0;
        if (nested) {
            /* 嵌套连接的增删和最终关闭都在 CPU0，暂停抢占直至发布。 */
            kernel_preempt_disable();
            error = epoll_check_nesting(epoll, target_file->epoll);
        }
        EPOLL_STATE(irq);
        if (!error) error = epoll_index_insert(epoll, item);
        if (error) {
            epoll_state_release(&irq);
            if (nested) kernel_preempt_enable();
            epoll_item_free(item, NULL);
            *linux_result = error;
            break;
        }
        item->linked = 1;
        if (nested) {
            item->nested_next = epoll->nested_head;
            if (item->nested_next) item->nested_next->nested_prev = item;
            epoll->nested_head = item;
        }
        item->target_next = target_file->ep_items;
        if (item->target_next) item->target_next->target_prev = item;
        __atomic_store_n(&target_file->ep_items, item, __ATOMIC_RELEASE);
        if (target_file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD) {
            epoll_counter_interest(item, 1);
            *linux_result = 0;
            break;
        }
        /* The pinned socket owns a fixed wait queue. Subscribe before the
         * first readiness query instead of polling to discover the source. */
        if (socket_target) {
            target_queue = kernel_socket_wait_queue(target_file->socket);
            kernel_wait_queue_add(target_queue, &item->wait_node);
            if (epoll_stream_snapshot(target_file, events, &current_revents)) {
                if (current_revents) epoll_publish_ready_locked(item);
                *linux_result = 0;
                break;
            }
            item->references++;
        } else {
            /* 跨目标查询保留登记存储，DEL可以先摘除。 */
            item->references++;
            epoll_state_release(&irq);
            if (nested) kernel_preempt_enable();
            target_queue = 0;
            (void)kernel_open_file_poll(target_file, events, &target_queue);
            if (nested) target_queue = &target_file->epoll->wait_queue;
            epoll_state_acquire(&irq);
            if (item->linked && target_queue) kernel_wait_queue_add(target_queue, &item->wait_node);
        }
        uint64_t control = item->control_generation;
        uint32_t interest = item->events;
        int linked = item->linked;
        epoll_state_release(&irq);
        if (linked) {
            current_revents = kernel_open_file_poll(target_file, interest, 0);
            epoll_state_acquire(&irq);
            if (item->linked && control == item->control_generation &&
                (current_revents & (item->events | KERNEL_POLLERR | KERNEL_POLLHUP)))
                epoll_publish_ready_locked(item);
            epoll_state_release(&irq);
        }
        epoll_item_put(item);
        *linux_result = 0;
        break;
    }
    case KERNEL_EPOLL_CTL_MOD: {
        if (events & KERNEL_EPOLLEXCLUSIVE) {
            *linux_result = -KERNEL_EINVAL;
            break;
        }
        EPOLL_STATE(irq);
        item = epoll_find_item(epoll, (int)fd, target_file);
        if (!item) {
            epoll_state_release(&irq);
            *linux_result = -KERNEL_ENOENT;
            break;
        }
        if (item->events & KERNEL_EPOLLEXCLUSIVE) {
            *linux_result = -KERNEL_EINVAL;
            break;
        }
        item->events = events;
        if (target_file->kind == KERNEL_OPEN_FILE_KIND_SOCKET)
            __atomic_store_n(&item->wait_node.readiness_mask,
                events | KERNEL_POLLERR | KERNEL_POLLHUP, __ATOMIC_RELAXED);
        item->data = data;
        item->oneshot_disarmed = 0;
#if BOAROS_MAX_CPUS > 1
        uint64_t control = __atomic_add_fetch(&item->control_generation, 1, __ATOMIC_RELEASE);
#else
        uint64_t control = ++item->control_generation;
#endif
        if (target_file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD) {
            epoll_counter_interest(item, 0);
            *linux_result = 0;
            break;
        }
        if (epoll_stream_snapshot(target_file, events, &current_revents)) {
            if (current_revents) epoll_publish_ready_locked(item);
            *linux_result = 0;
            break;
        } else {
            item->references++;
            epoll_state_release(&irq);
            current_revents = kernel_open_file_poll(target_file, events, 0);
            epoll_state_acquire(&irq);
            if (item->linked && control == item->control_generation &&
                (current_revents & (events | KERNEL_POLLERR | KERNEL_POLLHUP)))
                epoll_publish_ready_locked(item);
        }
        epoll_state_release(&irq);
        epoll_item_put(item);
        *linux_result = 0;
        break;
    }
    case KERNEL_EPOLL_CTL_DEL: {
        EPOLL_STATE(irq);
        item = epoll_find_item(epoll, (int)fd, target_file);
        *linux_result = item ? 0 : -KERNEL_ENOENT;
        if (item) epoll_item_unlink_and_destroy(&irq, item, 1,
            target_file->kind == KERNEL_OPEN_FILE_KIND_SOCKET ? epoll : NULL);
        break;
    }
    default:
        *linux_result = -KERNEL_EINVAL;
        break;
    }

    enum kernel_files_status status = kernel_files_release_io(files, &target_file,
        KERNEL_FILES_STATUS_OK);
    return kernel_files_release_io(files, &epoll_file, status);
}

static int epoll_setup_sigmask(
    struct kernel_mm *mm,
    struct kernel_task *task,
    uint64_t user_sigmask,
    size_t sigsetsize,
    uint64_t *saved_mask,
    int *mask_modified)
{
    uint64_t new_mask = 0U;
    size_t copied = 0U;
    enum kernel_uaccess_status status;

    *mask_modified = 0;
    if (user_sigmask == 0U) {
        return 0;
    }
    if (sigsetsize != sizeof(uint64_t)) {
        return -KERNEL_EINVAL;
    }
    status = kernel_copy_from_user(mm, &new_mask, user_sigmask, sizeof(new_mask), &copied);
    if (status == KERNEL_UACCESS_STATUS_FAULT) {
        return -KERNEL_EFAULT;
    }
    if (status != KERNEL_UACCESS_STATUS_OK || copied != sizeof(new_mask)) {
        return -KERNEL_EINVAL;
    }
    if (kernel_signal_set_temporary_mask(task, new_mask, saved_mask) !=
        KERNEL_SIGNAL_STATUS_OK) {
        return -KERNEL_EINVAL;
    }
    *mask_modified = 1;
    return 0;
}

static void epoll_end_scan_locked(struct kernel_epoll *epoll)
{
    /* The pending suffix is already linked behind unvisited entries. */
    epoll->pending_head = NULL;
    epoll->scan_owner = NULL;
    if (epoll->ready_head) epoll_notify(epoll);
}

static void epoll_scan_finish(struct kernel_epoll_wait_request *request)
{
    struct kernel_epoll *epoll = request->epoll;
    if (request->target && kernel_open_file_release(&request->target) != KERNEL_OPEN_FILE_STATUS_OK)
        __builtin_trap();
    if (request->observing) {
        struct kernel_epoll_item *item = request->current;
        request->current = 0;
        if (item) epoll_item_put(item);
        return;
    }
    if (!request->scanning) return;
    EPOLL_STATE(irq);
    struct kernel_epoll_item *release = NULL;
    request->scanning = 0;
    if (epoll->scan_owner == request) {
        /* 尚未交付的项目仍由扫描引用保活；DEL只撤销注册引用。 */
        if (request->current) {
            struct kernel_epoll_item *item = request->current;
            request->current = 0;
            item->in_scan = 0;
            /* Fault or cancellation interrupted this item before commit.
             * A callback may already have put it in the pending suffix.
             * Retry it before events that were delivered successfully. */
            epoll_remove_from_ready_list(epoll, item);
            if (item->linked && !item->oneshot_disarmed) {
                item->ready_prev = NULL;
                item->ready_next = epoll->ready_head;
                if (item->ready_next) item->ready_next->ready_prev = item;
                else __atomic_store_n(&epoll->ready_tail, item, __ATOMIC_RELAXED);
                __atomic_store_n(&epoll->ready_head, item, __ATOMIC_RELAXED);
                item->on_ready_list = 1;
            }
            if (epoll_item_put_locked(item)) release = item;
        }
        epoll_end_scan_locked(epoll);
    }
    epoll_state_release(&irq);
    if (release) kernel_heap_release(release->heap, release);
}

static void epoll_request_finish(struct kernel_epoll_wait_request *request)
{
    epoll_scan_finish(request);
    if (request->task) {
        if (kernel_task_epoll_clear(request->task, request, request->previous) != KERNEL_TASK_STATUS_OK) __builtin_trap();
        request->task = 0;
        request->previous = 0;
    }
    if (request->file && kernel_open_file_release(&request->file) != KERNEL_OPEN_FILE_STATUS_OK)
        __builtin_trap();
}

void kernel_epoll_abort_wait(struct kernel_epoll_wait_request *request)
{
    while (request) {
        struct kernel_epoll_wait_request *previous = request->previous;
        epoll_request_finish(request);
        request = previous;
    }
}

struct epoll_candidate {
    uint64_t control, notification;
    uint32_t interest;
    struct linux_epoll_event event;
};

enum epoll_candidate_status { EPOLL_CANDIDATE_EMPTY, EPOLL_CANDIDATE_READY,
    EPOLL_CANDIDATE_STALE, EPOLL_CANDIDATE_COPIED };

struct epoll_output {
    struct kernel_mm *mm;
    uint64_t address;
    size_t remaining;
};

#if ARCH_UACCESS_NATIVE
/* The association lock prevents final release from unlinking the target.
 * Only use readiness snapshots that cannot wait or take another object lock.
 * Limit the nonfaulting copy to one page and eight records per lock hold. */
static inline bool epoll_snapshot_locked(struct kernel_epoll_item *item,
    struct linux_epoll_event *event)
{
    struct kernel_open_file_description *target = item->target_file;
    if (!item->linked || item->oneshot_disarmed || !target ||
        !__atomic_load_n(&target->references, __ATOMIC_RELAXED)) return false;
    uint32_t ready;
    if (target->kind == KERNEL_OPEN_FILE_KIND_EVENTFD) {
        ready = kernel_event_counter_snapshot(target) &
            (item->events | KERNEL_POLLERR | KERNEL_POLLHUP);
    } else if (!epoll_stream_snapshot(target, item->events, &ready)) return false;
    if (!ready) return false;
    *event = (struct linux_epoll_event){.events=ready, .data=item->data};
    return true;
}

/* A single result can finish before releasing state. No candidate or
 * user translation survives the lock, so there is no pending scan to abort. */
static inline int epoll_try_one(struct kernel_epoll *epoll, struct kernel_mm *mm,
    uint64_t address, int maximum, int immediate)
{
    EPOLL_STATE(irq);
    struct kernel_epoll_item *item = epoll->ready_head;
    if (!item || epoll->scan_owner) return immediate ? 0 : -1;
    if (maximum > 1 && item->ready_next) return -1;
    struct linux_epoll_event event;
    if (!epoll_snapshot_locked(item, &event) ||
        (address & BOAROS_PAGE_MASK) > BOAROS_PAGE_SIZE - sizeof(event) ||
        kernel_copy_to_user_nofault_locked(mm, address, &event, sizeof(event)) != sizeof(event))
        return -1;
    if (item->events & (KERNEL_EPOLLONESHOT | KERNEL_EPOLLET)) {
        epoll_remove_from_ready_list(epoll, item);
        if (item->events & KERNEL_EPOLLONESHOT) item->oneshot_disarmed = 1;
    } else epoll_rotate_ready(epoll, item);
    if (epoll->ready_head) epoll_notify(epoll);
    return 1;
}

static unsigned epoll_copy_ready_locked(struct kernel_epoll *epoll, struct epoll_output *out)
{
    struct linux_epoll_event events[8];
    size_t n = 0, limit = (BOAROS_PAGE_SIZE - (out->address & BOAROS_PAGE_MASK)) / sizeof(*events);
    if (limit > out->remaining) limit = out->remaining;
    if (limit > sizeof(events)/sizeof(*events)) limit = sizeof(events)/sizeof(*events);
    struct kernel_epoll_item *last = NULL;
    uint32_t interests = 0;
    for (struct kernel_epoll_item *item = epoll->ready_head;
         item && item != epoll->pending_head && n < limit; item = item->ready_next) {
        if (!epoll_snapshot_locked(item, &events[n])) break;
        last = item;
        interests |= item->events;
        n++;
    }
    size_t length = n * sizeof(*events);
    if (!n) return 0;
    size_t bytes = kernel_copy_to_user_nofault_locked(out->mm,out->address,events,length);
    /* A short copy leaves the first incomplete record on the ready list.
     * The ordinary delivery path resolves any fault outside this lock. */
    unsigned delivered = bytes / sizeof(*events);
    if (delivered == n && !(interests & (KERNEL_EPOLLONESHOT | KERNEL_EPOLLET))) {
        if (!epoll->pending_head) epoll->pending_head = epoll->ready_head;
        epoll_rotate_ready(epoll, last);
        return delivered;
    }
    for (unsigned i = 0; i < delivered; ++i) {
        struct kernel_epoll_item *item = epoll->ready_head;
        epoll_remove_from_ready_list(epoll,item);
        if (item->events & KERNEL_EPOLLONESHOT) item->oneshot_disarmed = 1;
        else if (!(item->events & KERNEL_EPOLLET)) epoll_ready_add(epoll, item, true);
    }
    return delivered;
}
#endif

/* poll和wait共用候选刷新；只跨可能睡眠的目标query持有item/OFD借用。 */
static enum epoll_candidate_status epoll_candidate_refresh(
    struct kernel_epoll_wait_request *request, struct epoll_candidate *candidate,
    struct epoll_output *out)
{
    struct kernel_epoll *epoll = request->epoll;
    EPOLL_STATE(irq);
    struct kernel_epoll_item *item = request->observing ? request->current : epoll->ready_head;
    if (!item || (!request->observing && (item == epoll->pending_head ||
            (!request->scanning && epoll->scan_owner)))) {
        epoll_state_release(&irq);
        return EPOLL_CANDIDATE_EMPTY;
    }
    struct kernel_open_file_description *target = item->linked && !item->oneshot_disarmed
        ? item->target_file : NULL;
#if ARCH_UACCESS_NATIVE
    if (out && target && (target->kind == KERNEL_OPEN_FILE_KIND_EVENTFD ||
        (BOAROS_MAX_CPUS == 1 && target->kind == KERNEL_OPEN_FILE_KIND_SOCKET))) {
        unsigned copied = epoll_copy_ready_locked(epoll,out);
        if (copied) {
            epoll->scan_owner = request;
            request->scanning = 1;
            out->remaining -= copied;
            out->address += copied * sizeof(candidate->event);
            return EPOLL_CANDIDATE_COPIED;
        }
    }
#else
    (void)out;
#endif
#if BOAROS_MAX_CPUS == 1
    /* With IRQs disabled the epoll association and the stream readiness
     * snapshot stay valid through the removal of a stale ready item. */
    uint32_t stream_events;
    int stream_known = target && __atomic_load_n(&target->references, __ATOMIC_RELAXED) &&
        epoll_stream_snapshot(target, item->events, &stream_events);
    if (stream_known && !stream_events && !request->observing) {
        epoll_remove_from_ready_list(epoll, item);
        return epoll->ready_head ? EPOLL_CANDIDATE_STALE : EPOLL_CANDIDATE_EMPTY;
    }
#endif
    if (!request->observing) {
        /* The first candidate and the scan owner are claimed together. */
        if (!request->scanning) {
            epoll->scan_owner = request;
            request->scanning = 1;
        }
        epoll_remove_from_ready_list(epoll, item);
        if (item->references == UINT32_MAX || item->in_scan) __builtin_trap();
        item->references++;
        item->in_scan = 1;
        request->current = item;
    }
    *candidate = (struct epoll_candidate){.control = item->control_generation,
        .notification = item->notification_generation, .interest = item->events,
        .event.data = item->data};
#if BOAROS_MAX_CPUS == 1
    if (stream_known) {
        candidate->event.events = stream_events;
        return EPOLL_CANDIDATE_READY;
    }
#endif
    if (target) {
        if (kernel_open_file_acquire(target)==KERNEL_OPEN_FILE_STATUS_OK) request->target=target;
        else if (__atomic_load_n(&target->references,__ATOMIC_RELAXED)) __builtin_trap();
        /* 末引用可已归零；关闭者须取得此锁拆关联后才能释放存储。
         * 该窗口只跳过已退休目标，不复活OFD，也不查询其关闭中的后端。 */
    }
    epoll_state_release(&irq);
    if (!request->target) return EPOLL_CANDIDATE_READY;
    candidate->event.events = kernel_open_file_poll(request->target, candidate->interest, 0) &
        (candidate->interest | KERNEL_POLLERR | KERNEL_POLLHUP);
#if BOAROS_MAX_CPUS > 1
    if (!request->observing) {
        /* The scan holds the item and exclusively owns one-shot delivery.
         * MOD and unlink publish a generation change before releasing it. */
        if (candidate->control != __atomic_load_n(&item->control_generation, __ATOMIC_ACQUIRE))
            candidate->event.events = 0;
        return EPOLL_CANDIDATE_READY;
    }
#endif
    epoll_state_acquire(&irq);
    if (!item->linked || item->oneshot_disarmed || candidate->control != item->control_generation)
        candidate->event.events = 0;
    epoll_state_release(&irq);
    return EPOLL_CANDIDATE_READY;
}

static int epoll_candidate_finish(struct kernel_epoll_wait_request *request,
    const struct epoll_candidate *candidate, int delivered, int preserve)
{
    EPOLL_STATE(irq);
    struct kernel_epoll_item *item = request->current;
    struct kernel_epoll *epoll = request->epoll;
    int pruned = 0;
    if (request->observing) {
        if (!candidate->event.events && item->linked && !item->in_scan &&
            candidate->control == item->control_generation &&
            candidate->notification == item->notification_generation) {
            epoll_remove_from_ready_list(epoll, item);
            pruned = 1;
        }
    } else {
        if (item->linked && candidate->control == item->control_generation) {
            if (delivered && (candidate->interest & KERNEL_EPOLLONESHOT)) {
                item->oneshot_disarmed = 1;
                /* A callback may have requeued this item during usercopy. */
                epoll_remove_from_ready_list(epoll, item);
            } else if (preserve || (delivered && !(candidate->interest & KERNEL_EPOLLET)))
                epoll_ready_add(epoll, item, true);
        }
        if (item->linked && (candidate->control != item->control_generation ||
                            candidate->notification != item->notification_generation))
            epoll_ready_add(epoll, item, true);
    }
    request->current = 0;
    if (!request->observing) {
        item->in_scan = 0;
        /* End the scan with the last commit. A subsequent notification
         * belongs to the next scan even if releasing the target sleeps. */
        if (!epoll->ready_head || epoll->ready_head == epoll->pending_head) {
            request->scanning = 0;
            epoll_end_scan_locked(epoll);
        }
    }
    int release = epoll_item_put_locked(item);
    epoll_state_release(&irq);
    if (release) kernel_heap_release(item->heap, item);
    /* The target's final put can run backend code and reenter epoll. */
    if (request->target && kernel_open_file_release(&request->target) != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
    return pruned;
}

int kernel_epoll_wait_pending(struct kernel_open_file_description *file, struct kernel_wait_queue **out_queue)
{
    struct kernel_epoll *epoll = file->epoll;
    EPOLL_STATE(irq);
    if (out_queue) *out_queue = &epoll->wait_queue;
    int pending = !epoll->scan_owner && epoll->ready_head;
    epoll_state_release(&irq);
    return pending;
}

/* 纯查询不占交付游标。常见空结果直接摘ready头；并发交付或代次变化时，
 * 本次按key向前借用候选，不跨目标query保留AVL节点或另一调用者的扫描指针。 */
struct epoll_observe_cursor {
    int indexed, started, fd, skip_fd, skip;
    uintptr_t file, skip_file;
};
static void epoll_observe_indexed(struct epoll_observe_cursor *cursor)
{
    if (cursor->indexed) return;
    cursor->skip = cursor->started;
    cursor->skip_fd = cursor->fd;
    cursor->skip_file = cursor->file;
    cursor->indexed = 1;
    cursor->started = 0;
}
static int epoll_observe_next(struct kernel_epoll_wait_request *request,
    struct epoll_observe_cursor *cursor)
{
    struct kernel_epoll *epoll = request->epoll;
    for (;;) {
        EPOLL_STATE(irq);
        if (epoll->scan_owner || epoll->pending_head) epoll_observe_indexed(cursor);
        struct kernel_epoll_item *item = epoll->ready_head;
        if (cursor->indexed) {
            item = epoll->items_root;
            struct kernel_epoll_item *next = 0;
            while (item) {
                if (!cursor->started || epoll_index_compare(cursor->fd,
                    (struct kernel_open_file_description *)cursor->file, item) < 0) {
                    next = item; item = item->index_left;
                } else item = item->index_right;
            }
            item = next;
        }
        if (!item) { epoll_state_release(&irq); return 0; }
        cursor->fd = item->target_fd; cursor->file = (uintptr_t)item->target_file; cursor->started = 1;
        int candidate = !(cursor->skip && cursor->fd == cursor->skip_fd && cursor->file == cursor->skip_file) &&
            item->linked && !item->oneshot_disarmed &&
            (item->on_ready_list || item->in_scan);
        if (candidate) {
            if (item->references == UINT32_MAX) __builtin_trap();
            item->references++;
            request->current = item;
        }
        epoll_state_release(&irq);
        if (candidate) return 1;
        /* 非候选不借用指针，也不在一次IRQ段里遍历全部登记。 */
        epoll_observe_indexed(cursor);
    }
}

uint32_t kernel_epoll_poll(struct kernel_epoll *epoll, uint32_t requested_events,
    struct kernel_wait_queue **out_queue)
{
    if (out_queue) *out_queue = epoll ? &epoll->wait_queue : 0;
    if (!epoll) return KERNEL_POLLNVAL;
    struct kernel_epoll_wait_request request = {.epoll = epoll, .task = kernel_task_current(), .observing = 1};
    if (request.task) {
        request.file = epoll->file;
        if (request.file && kernel_open_file_acquire(request.file) != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
        if (kernel_task_epoll_register(request.task, &request, &request.previous) != KERNEL_TASK_STATUS_OK) __builtin_trap();
    }
    struct epoll_candidate candidate;
    uint32_t revents = 0;
    struct epoll_observe_cursor cursor = {0};
    while (epoll_observe_next(&request, &cursor)) {
        if (epoll_candidate_refresh(&request, &candidate, NULL) != EPOLL_CANDIDATE_READY) __builtin_trap();
        int ready = candidate.event.events != 0;
        int pruned = epoll_candidate_finish(&request, &candidate, 0, ready);
        if (ready) { revents = KERNEL_POLLIN | KERNEL_POLLRDNORM; break; }
        if (!pruned) epoll_observe_indexed(&cursor);
    }
    epoll_request_finish(&request);
    return revents & requested_events;
}

static int64_t epoll_deliver(struct kernel_epoll_wait_request *request,
    struct kernel_mm *mm, uint64_t user_events, size_t maximum)
{
    struct epoll_output out = {mm, user_events, maximum};
    struct epoll_candidate candidate;
    int error = 0;
    while (out.remaining) {
        enum epoll_candidate_status state = epoll_candidate_refresh(request, &candidate, &out);
        if (state == EPOLL_CANDIDATE_EMPTY) break;
        if (state != EPOLL_CANDIDATE_READY) continue;
        int copied_event = 0;
        if (candidate.event.events) {
            size_t copied = 0;
            enum kernel_uaccess_status status = kernel_copy_to_user(mm, out.address,
                &candidate.event, sizeof(candidate.event), &copied);
            if (status != KERNEL_UACCESS_STATUS_OK || copied != sizeof(candidate.event)) {
                if (status != KERNEL_UACCESS_STATUS_OK && status != KERNEL_UACCESS_STATUS_FAULT) __builtin_trap();
                if (out.remaining == maximum) error = -KERNEL_EFAULT;
                break;
            }
            out.remaining--;
            out.address += sizeof(candidate.event);
            copied_event = 1;
        }
        /* 只有完整用户复制提交ET/ONESHOT；旧控制代次不能覆盖MOD。 */
        epoll_candidate_finish(request, &candidate, copied_event, 0);
        if (!request->scanning) break;
    }
    epoll_scan_finish(request);
    return error ? error : (int64_t)(maximum - out.remaining);
}

static enum kernel_files_status epoll_pwait_deadline(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    int64_t epfd,
    uint64_t user_events,
    int32_t maxevents,
    int immediate, uint64_t target_ns,
    uint64_t user_sigmask,
    size_t sigsetsize,
    int64_t *linux_result)
{
    struct kernel_open_file_description *epoll_file = 0;
    struct kernel_epoll *epoll;
    struct kernel_epoll_wait_request request = {0};
    uint64_t saved_mask = 0U;
    int mask_modified = 0;
    int events_error = 0;
    enum kernel_files_status pin_status;

    if (!kernel_files_is_live(files) || mm == 0 || task == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    int sig_error = epoll_setup_sigmask(mm, task, user_sigmask, sigsetsize,
                                         &saved_mask, &mask_modified);
    if (sig_error != 0) {
        *linux_result = sig_error;
        return KERNEL_FILES_STATUS_OK;
    }

    /* Validate the whole span once for both nofault and ordinary copies.
     * Defer its error until after FD lookup: EBADF takes precedence. */
    if (maxevents <= 0 || maxevents > KERNEL_EPOLL_MAX_EVENTS)
        events_error = -KERNEL_EINVAL;
    else if (kernel_user_range_check(user_events, maxevents * sizeof(struct linux_epoll_event)))
        events_error = -KERNEL_EFAULT;

#if ARCH_UACCESS_NATIVE
    /* The current task alone can replace slots in its private table.
     * A shared table or any faultable continuation needs a real reference. */
    if (!events_error && !user_sigmask && files == &task->files && task == arch_current_thread_get() &&
        task->arch.user_mode == 1U &&
        __atomic_load_n(&files->record->references, __ATOMIC_ACQUIRE) == 1U &&
        (uint64_t)epfd < files->record->statistics.capacity) {
        struct kernel_open_file_description *file = files->record->slots[epfd].description;
        if (file && file->kind == KERNEL_OPEN_FILE_KIND_EPOLL && file->epoll) {
            struct kernel_epoll *instance = file->epoll;
            /* Only a hint. The lock protects the actual list and item. */
            if (maxevents == 1 || __atomic_load_n(&instance->ready_head, __ATOMIC_RELAXED) ==
                                  __atomic_load_n(&instance->ready_tail, __ATOMIC_RELAXED)) {
                int delivered = epoll_try_one(instance, mm, user_events, maxevents, immediate);
                if (delivered >= 0) {
                    *linux_result = delivered;
                    return KERNEL_FILES_STATUS_OK;
                }
            }
        }
    }
#endif
    pin_status = kernel_files_pin_data(files, epfd, &epoll_file, linux_result);
    if (pin_status != KERNEL_FILES_STATUS_OK || epoll_file == 0)
        goto finish;
    if (events_error || kernel_open_file_kind(epoll_file) != KERNEL_OPEN_FILE_KIND_EPOLL ||
        epoll_file->epoll == 0) {
        (void)kernel_open_file_release(&epoll_file);
        *linux_result = events_error ? events_error : -KERNEL_EINVAL;
        goto finish;
    }
    epoll = epoll_file->epoll;

    /* The file pin keeps the instance live. A zero-timeout query has no
     * waiter to publish and an empty list needs no abort registration. */
    if (immediate && !__atomic_load_n(&epoll->ready_head, __ATOMIC_ACQUIRE)) {
        *linux_result = 0;
        if (kernel_open_file_release(&epoll_file) != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
        goto finish;
    }
    request = (struct kernel_epoll_wait_request){.task = task, .epoll = epoll, .file = epoll_file};
    if (kernel_task_epoll_register(task, &request, &request.previous) != KERNEL_TASK_STATUS_OK) __builtin_trap();

    uint64_t effective = 0;
    for (;;) {
        int64_t delivered = epoll_deliver(&request, mm, user_events, (size_t)maxevents);
        if (delivered) {
            *linux_result = delivered;
            break;
        }

        if (immediate != 0) {
            *linux_result = 0;
            break;
        }

        if (!effective && target_ns) effective = kernel_time_select_deadline(task, target_ns);
        /* Block on epoll wait queue */
        {
            enum kernel_wait_wake_reason wake_reason = KERNEL_WAIT_WOKEN;
            EPOLL_STATE(saved_intr);
            if (!epoll->scan_owner && epoll->ready_head) continue;
            struct kernel_wait_token token;
            enum kernel_scheduler_status sched_status = effective ?
                kernel_wait_prepare_monotonic(&epoll->wait_queue,effective,1,&token) :
                kernel_wait_prepare(&epoll->wait_queue,0,1,&token);
            if (sched_status == KERNEL_SCHEDULER_STATUS_OK) {
                uintptr_t interrupts=epoll_state_unlock_wait(&saved_intr);
                sched_status = kernel_wait_park_and_finish(&token, &wake_reason);
                if (sched_status && kernel_wait_finish(&token) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
                arch_interrupt_restore(interrupts);
            }
            epoll_state_release(&saved_intr);
            if (sched_status != KERNEL_SCHEDULER_STATUS_OK) {
                *linux_result = -KERNEL_EIO;
                break;
            }
            if (wake_reason == KERNEL_WAIT_SIGNALLED) {
                *linux_result = -KERNEL_EINTR;
                break;
            }
            if (wake_reason == KERNEL_WAIT_TIMEOUT) {
                *linux_result = 0;
                break;
            }
        }
    }

finish:
    if (mask_modified) {
        int interrupted = pin_status == KERNEL_FILES_STATUS_OK && *linux_result == -KERNEL_EINTR;
        kernel_signal_restore_temporary_mask(task, saved_mask, interrupted);
    }
    if (request.task) epoll_request_finish(&request);
    return pin_status;
}

/* Both ABI forms reach the same scan/token/mask owner with one deadline. */
enum kernel_files_status kernel_files_epoll_pwait(struct kernel_files *files,
    struct kernel_mm *mm, struct kernel_task *task, int64_t epfd,
    uint64_t events, int32_t maxevents, int32_t timeout,
    uint64_t mask, size_t sigsetsize, int64_t *result)
{
    uint64_t target_ns=timeout>0 ? kernel_time_monotonic_after((uint64_t)timeout*1000000) : 0;
    return epoll_pwait_deadline(files,mm,task,epfd,events,maxevents,
        timeout==0,target_ns,mask,sigsetsize,result);
}

enum kernel_files_status kernel_files_epoll_pwait2(struct kernel_files *files,
    struct kernel_mm *mm, struct kernel_task *task, int64_t epfd,
    uint64_t events, int32_t maxevents, uint64_t user_timeout,
    uint64_t mask, size_t sigsetsize, int64_t *result)
{
    int immediate=0;uint64_t target_ns=0;
    if(user_timeout) {
        struct {int64_t sec,nsec;} timeout;
        size_t copied=0;
        if(kernel_copy_from_user(mm,&timeout,user_timeout,sizeof(timeout),&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=sizeof(timeout)) {
            *result=-KERNEL_EFAULT;return KERNEL_FILES_STATUS_OK;
        }
        if(timeout.sec<0 || timeout.nsec<0 || timeout.nsec>=1000000000) {
            *result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;
        }
        immediate=!timeout.sec && !timeout.nsec;
        if(!immediate) {
            uint64_t duration=(uint64_t)timeout.sec>((uint64_t)INT64_MAX-(uint64_t)timeout.nsec)/1000000000U
                ? (uint64_t)INT64_MAX : (uint64_t)timeout.sec*1000000000U+(uint64_t)timeout.nsec;
            target_ns=kernel_time_monotonic_after(duration);
        }
    }
    return epoll_pwait_deadline(files,mm,task,epfd,events,maxevents,
        immediate,target_ns,mask,sigsetsize,result);
}
