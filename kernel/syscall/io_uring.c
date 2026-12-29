#include <kernel/io_uring_zcrx.h>
#include <kernel/bitops.h>
#include <kernel/io_uring.h>
#include <kernel/aio.h>
#include <kernel/avl.h>
#include <kernel/credentials.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/nvme.h>
#include <kernel/open_file.h>
#include <kernel/physical_page.h>
#include <kernel/page_cache.h>
#include <kernel/pid.h>
#include <kernel/signal.h>
#include <kernel/signal_fd.h>
#include <kernel/socket.h>
#include <kernel/socket_control.h>
#include <kernel/sync.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>
#include <kernel/wait_internal.h>
#include "../../fs/char_device_internal.h"
#include "../../fs/files/private.h"
#include "../../fs/open_file_internal.h"
#include "../../fs/uaccess_iov_internal.h"
#include "../../fs/vfs_notify.h"
#include "private.h"
#include <string.h>

/* Linux UAPI, pinned at references/sources.tsv. Offsets for the shared
 * words are supplied in setup's result, so the layout can be cache aligned. */
enum {
    URING_SETUP = 425, URING_ENTER, URING_REGISTER,
    URING_CQSIZE = 1U << 3, URING_CLAMP = 1U << 4,
    URING_DISABLED = 1U << 6, URING_SUBMIT_ALL = 1U << 7,
    URING_SQE128 = 1U << 10, URING_CQE32 = 1U << 11,
    URING_SINGLE_ISSUER = 1U << 12, URING_DEFER_TASKRUN = 1U << 13, URING_NO_MMAP = 1U << 14, URING_NO_SQARRAY = 1U << 16,
    URING_GETEVENTS = 1U, URING_EXT_ARG = 1U << 3, URING_ABS_TIMER = 1U << 5,
    URING_FIXED_FILE = 1U, URING_DRAIN = 2U, URING_LINK = 4U,
    URING_HARDLINK = 8U, URING_ASYNC = 16U,
    URING_SKIP_SUCCESS = 64U,
    URING_CQE_BUFFER = 1U, URING_MAX_BIDS = 65536U,
    URING_CQE_MORE = 2U, URING_SQ_TASKRUN = 4U, URING_CQ_OVERFLOW = 2U, URING_CQ_EVENTFD_DISABLED = 1U,
    URING_TIMEOUT_ABS = 1U, URING_TIMEOUT_UPDATE = 2U, URING_TIMEOUT_BOOT = 4U,
    URING_TIMEOUT_REAL = 8U, URING_TIMEOUT_ETIME_SUCCESS = 32U,
    URING_TIMEOUT_MULTISHOT = 64U, URING_TIMEOUT_IMMEDIATE_ARG = 128U,
    URING_CQE_SOCK_NONEMPTY = 4U,
    URING_FILE_BATCH = 8, URING_FILE_SPARES = 32, URING_ORDER_BATCH = 16,
    URING_MAX_SQ = 32768U, URING_MAX_CQ = 65536U,
    URING_ENFILE = 23, URING_EBADFD = 77, URING_ETIME = 62,
};
enum {
    URING_OP_NOP = 0, URING_OP_READV, URING_OP_WRITEV, URING_OP_FSYNC,
    URING_OP_READ_FIXED, URING_OP_WRITE_FIXED,
    URING_OP_POLL_ADD = 6, URING_OP_POLL_REMOVE = 7, URING_OP_SENDMSG = 9, URING_OP_TIMEOUT = 11,
    URING_OP_TIMEOUT_REMOVE = 12, URING_OP_ACCEPT, URING_OP_ASYNC_CANCEL, URING_OP_LINK_TIMEOUT,
    URING_OP_READ = 22, URING_OP_WRITE = 23,
    URING_OP_FADVISE = 24, URING_OP_MADVISE, URING_OP_RECV = 27, URING_OP_PROVIDE_BUFFERS = 31,
    URING_OP_REMOVE_BUFFERS, URING_OP_URING_CMD = 46,
    URING_OP_OPENAT = 18, URING_OP_CLOSE = 19, URING_OP_OPENAT2 = 28,
    URING_OP_SPLICE = 30, URING_OP_TEE = 33,
    URING_OP_FIXED_FD_INSTALL = 54, URING_OP_RECV_ZC = 58,
    URING_OP_LIMIT = 65,
};
enum {
    URING_REGISTER_BUFFERS = 0, URING_UNREGISTER_BUFFERS,
    URING_REGISTER_FILES = 2, URING_UNREGISTER_FILES,
    URING_REGISTER_EVENTFD, URING_UNREGISTER_EVENTFD,
    URING_REGISTER_FILES_UPDATE, URING_REGISTER_EVENTFD_ASYNC,
    URING_REGISTER_PROBE, URING_REGISTER_PERSONALITY, URING_UNREGISTER_PERSONALITY,
    URING_REGISTER_RESTRICTIONS, URING_ENABLE, URING_REGISTER_FILES2,
    URING_REGISTER_FILES_UPDATE2,
    URING_REGISTER_FILE_RANGE = 25, URING_REGISTER_ZCRX = 32, URING_REGISTER_ZCRX_CTRL = 36, URING_REGISTER_LIMIT = 38,
};
enum {
    URING_FEAT_SINGLE_MMAP = 1U << 0, URING_FEAT_NODROP = 1U << 1,
    URING_FEAT_SUBMIT_STABLE = 1U << 2, URING_FEAT_RW_CUR_POS = 1U << 3, URING_FEAT_EXT_ARG = 1U << 8,
    URING_FEAT_CQE_SKIP = 1U << 11,
};
#define URING_OFF_CQ_RING UINT64_C(0x8000000)
#define URING_OFF_SQES UINT64_C(0x10000000)

struct uring_sq_offsets {
    uint32_t head, tail, ring_mask, ring_entries, flags, dropped, array, reserved;
    uint64_t user_address;
};
struct uring_cq_offsets {
    uint32_t head, tail, ring_mask, ring_entries, overflow, cqes, flags, reserved;
    uint64_t user_address;
};
struct uring_params {
    uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle;
    uint32_t features, wq_fd, reserved[3];
    struct uring_sq_offsets sq;
    struct uring_cq_offsets cq;
};
struct uring_completion {
    uint64_t data;
    int32_t result;
    uint32_t flags;
    uint64_t extra[2];
};
struct uring_shared {
    _Alignas(64) uint32_t sq_head;
    uint32_t sq_tail, sq_mask, sq_entries, sq_flags, sq_dropped;
    _Alignas(64) uint32_t cq_head;
    uint32_t cq_tail, cq_mask, cq_entries, cq_flags, cq_overflow;
};
_Static_assert(sizeof(struct uring_params) == 120 && sizeof(struct uring_sqe) == 64 &&
    sizeof(struct uring_completion) == 32 && sizeof(struct uring_shared) == 128,
    "io_uring ABI and aligned shared layout");

struct uring_page { uint64_t physical; void *bytes; };
struct uring_overflow {
    struct uring_overflow *next;
    struct uring_completion event;
};
struct uring_file_table {
    unsigned count, start, end, next;
    struct kernel_open_file_description *files[];
};
struct uring_pending;
struct uring_file_batch;
struct uring_order {
    struct uring_order *next, **previous;
    uint64_t number;
    bool drain;
};
struct uring_personality {
    struct uring_personality *next;
    const struct kernel_credentials *credentials;
    uint16_t id;
};
struct uring_restrictions {
    uint64_t registers, operations[2];
    unsigned registers_restricted, operations_restricted, allowed, required;
};
struct uring_buffer_range {
    struct uring_buffer_range *next;
    uint64_t address;
    uint32_t length, first, count;
};
struct uring_buffer_group {
    struct kernel_avl_node node;
    struct uring_buffer_group *next;
    struct uring_buffer_range *head, **tail;
    uint32_t entries, borrowed;
};
struct uring_fixed_buffer {
    uint64_t address, length;
    size_t acquired;
    struct kernel_mm_long_pin pages[];
};
struct uring_fixed_buffers {
    struct kernel_heap *heap;
    struct kernel_uid_account *account;
    uint64_t charged;
    unsigned references, count;
    struct uring_fixed_buffer *slots[];
};
struct kernel_io_uring {
    struct kernel_heap *heap;
    struct physical_page_allocator *allocator;
    struct kernel_mutex submit_lock;
    struct kernel_raw_lock cq_lock;
    struct kernel_wait_queue ready, completions, work;
    uint32_t wait_tail, expired_timeouts;
    struct kernel_thread_join worker;
    struct kernel_wait_queue file_ready;
    struct kernel_thread_join file_worker;
    struct kernel_files file_context;
    struct uring_file_batch *file_batches, *last_file_batch;
    struct kernel_avl_node *blocked_sends;
    struct uring_file_batch *idle_batches;
    unsigned idle_items;
    unsigned file_worker_state, file_pending;
    struct uring_order *order, **order_tail, *drain;
    uint64_t order_number;
    bool drain_disabled;
    struct uring_pending *pending, *work_head, **work_tail, *zcrx_parked;
    struct kernel_avl_node *pending_by_data, *timers[2];
    struct kernel_open_file_description *retired;
    uint64_t work_generation, zcrx_generation;
    unsigned worker_state, stopping;
    struct kernel_open_file_description *eventfd;
    struct uring_file_table *files;
    struct uring_buffer_group *groups;
    struct kernel_avl_node *groups_by_id;
    struct uring_fixed_buffers *fixed_buffers;
    struct kernel_uid_account *memory_account;
    struct kernel_mm_long_pin *external_pages;
    struct kernel_io_uring_zcrx *zcrx;
    unsigned charged_pages;
    struct kernel_task *issuer;
    struct uring_personality *personalities;
    struct uring_restrictions restrictions;
    uint16_t next_personality;
    struct uring_overflow *overflow, **overflow_tail, *file_spares;
    unsigned spare_count, overflow_count;
    struct uring_shared *shared;
    uint32_t flags, sq_entries, cq_entries, sqe_size, cqe_size, sq_array;
    uint32_t sq_head, cq_head, cq_tail, cq_reserved, dropped;
    unsigned ring_pages, sqe_pages, allocated_pages;
    int eventfd_async;
    unsigned has_eventfd, has_overflow;
    struct uring_page pages[];
};

struct uring_submission;
struct kernel_io_uring_call {
    struct kernel_files *files;
    struct kernel_open_file_description *file, *preparing_file;
    struct kernel_io_uring *ring;
    struct uring_submission *batch;
    struct uring_fixed_buffers *preparing_buffers;
    struct kernel_io_uring *preparing_ring;
    struct kernel_io_uring_zcrx *preparing_zcrx;
    struct uring_file_batch *preparing_batch;
    struct kernel_files_fd_reservation *preparing_fd;
    unsigned first, submitted, staged_completions;
    bool allocated;
    const struct kernel_credentials *saved_credentials;
    bool overridden;
};

struct uring_pending {
    struct kernel_io_uring *ring;
    struct kernel_open_file_description *file;
    struct kernel_pid *signal_recipient;
    struct uring_overflow *spare;
    struct uring_pending *next, **previous, *work_next, *peer;
    struct uring_pending *zcrx_next, **zcrx_previous;
    struct kernel_avl_node deadline_node, data_node;
    struct uring_order order;
    struct kernel_wait_node watch;
    uint64_t data, interval;
    union { uint32_t events, repeats; };
    uint32_t zcrx_remaining;
    unsigned multishot_timer : 1, socket_work : 1;
    unsigned zcrx : 1, zcrx_bounded : 1;
    unsigned queued : 1, active : 1, canceled : 1, busy : 1, dirty : 1;
    unsigned realtime : 1, uses_realtime : 1, file_work : 1;
};
/* A submitter can exit while its socket waits for an unrelated process.
 * The link is protected by files_access, outside the ring's cq_lock. */
struct uring_socket_link {
    struct uring_pending *request;
    struct uring_socket_link *next, *previous;
};

static bool retry_datagram_locked(struct uring_pending *);
static void abort_file_batch_locked(struct uring_pending *);

struct uring_socket_request {
    struct uring_pending pending;
    struct uring_sqe sqe;
    struct kernel_task *task;
    struct kernel_files files;
    const struct kernel_credentials *credentials;
    struct uring_socket_link link;
    struct kernel_wait_token drain, quiesce;
    struct uring_buffer_range *recycle;
    bool try_first, nowait, paused;
};
static void stop_worker(struct kernel_io_uring *);
static int stop_file_worker(struct kernel_io_uring *);
static void release_preparing_batch(struct kernel_io_uring *, struct uring_file_batch *);
static void refill_zcrx(struct kernel_io_uring *);
static void destroy_waiters(struct kernel_wait_queue *);
static struct kernel_wait_queue wall_changed = KERNEL_WAIT_QUEUE_STATIC_INITIALIZER;
static uint32_t wall_generation;

static int copy_in(struct kernel_mm *mm, void *dst, uint64_t src, size_t size)
{
    size_t copied = 0;
    return kernel_copy_from_user(mm, dst, src, size, &copied) || copied != size ?
        -KERNEL_EFAULT : 0;
}
static int copy_out(struct kernel_mm *mm, uint64_t dst, const void *src, size_t size)
{
    size_t copied = 0;
    return kernel_copy_to_user(mm, dst, src, size, &copied) || copied != size ?
        -KERNEL_EFAULT : 0;
}
static int pin_file(struct kernel_files *files, unsigned fd,
    struct kernel_open_file_description **out)
{
    int64_t result = 0;
    if (kernel_files_pin(files, fd, out, &result)) return -KERNEL_EIO;
    return (int)result;
}
static int put_file(struct kernel_files *files, struct kernel_open_file_description **file)
{
    if (!*file) return 0;
    return kernel_files_release_io(files, file, KERNEL_FILES_STATUS_OK) ? -KERNEL_EIO : 0;
}
static struct kernel_io_uring *from_file(struct kernel_open_file_description *file)
{
    return file && file->kind == KERNEL_OPEN_FILE_KIND_IO_URING ? file->device_instance : NULL;
}
static void *page_address(const struct kernel_io_uring *ring, unsigned first, size_t offset)
{
    return (unsigned char *)ring->pages[first + (offset >> BOAROS_PAGE_SHIFT)].bytes +
        (offset & BOAROS_PAGE_MASK);
}
static uint32_t cq_ready(struct kernel_io_uring *ring)
{
    uint32_t head = __atomic_load_n(&ring->shared->cq_head, __ATOMIC_ACQUIRE);
    /* The mapped head is writable by userspace. Limit forward advances
     * to published entries and do not accept a backwards change. */
    if (head - ring->cq_head <= ring->cq_tail - ring->cq_head)
        ring->cq_head = head;
    return ring->cq_tail - ring->cq_head;
}
static void publish_locked(struct kernel_io_uring *ring, const struct uring_completion *cqe)
{
    size_t offset = sizeof(struct uring_shared) +
        (ring->cq_tail & (ring->cq_entries - 1U)) * ring->cqe_size;
    /* Both layouts start at a 16-byte boundary and fit in one page. */
    struct uring_completion *slot = page_address(ring, 0, offset);
    slot->data = cqe->data;
    slot->result = cqe->result;
    slot->flags = cqe->flags;
    if (ring->cqe_size == sizeof(*slot)) {
        slot->extra[0] = cqe->extra[0];
        slot->extra[1] = cqe->extra[1];
    }
    ring->cq_tail++;
}
static void wake_queue(struct kernel_wait_queue *queue)
{
    if (kernel_wait_queue_registrations(queue)) {
        KERNEL_IRQ_SCOPE(irq);
        if (kernel_wait_queue_wake_all(queue)) __builtin_trap();
    }
}
void kernel_io_uring_clock_changed(void)
{
    __atomic_add_fetch(&wall_generation, 1, __ATOMIC_RELEASE);
    wake_queue(&wall_changed);
}
static void notify_batch(struct kernel_io_uring *ring, int events, bool async, bool wake_waiters)
{
    if (!events) return;
    if (__atomic_load_n(&ring->has_eventfd, __ATOMIC_ACQUIRE)) {
        KERNEL_LOCK_SCOPE(submission);
        kernel_mutex_lock(&ring->submit_lock, &submission);
        if (ring->eventfd && (async || !ring->eventfd_async) &&
            !(__atomic_load_n(&ring->shared->cq_flags, __ATOMIC_RELAXED) & URING_CQ_EVENTFD_DISABLED))
            kernel_event_fd_signal(ring->eventfd);
    }
    wake_queue(&ring->ready);
    if (wake_waiters) wake_queue(&ring->completions);
}

static void flush_overflow(struct kernel_io_uring *ring)
{
    while (__atomic_load_n(&ring->has_overflow, __ATOMIC_ACQUIRE)) {
        struct uring_overflow *released = NULL;
        unsigned count = 0;
        {
            KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
            while (ring->overflow && count < 16 &&
                   cq_ready(ring) + ring->cq_reserved < ring->cq_entries) {
                struct uring_overflow *entry = ring->overflow;
                ring->overflow = entry->next;
                ring->overflow_count--;
                publish_locked(ring, &entry->event);
                entry->next = released;
                released = entry;
                count++;
            }
            if (!ring->overflow) {
                ring->overflow_tail = &ring->overflow;
                __atomic_store_n(&ring->has_overflow, 0, __ATOMIC_RELEASE);
                __atomic_fetch_and(&ring->shared->sq_flags, ~(URING_CQ_OVERFLOW | URING_SQ_TASKRUN), __ATOMIC_RELAXED);
            }
            if (count) __atomic_store_n(&ring->shared->cq_tail, ring->cq_tail, __ATOMIC_RELEASE);
        }
        while (released) {
            struct uring_overflow *next = released->next;
            kernel_heap_release(ring->heap, released);
            released = next;
        }
        if (count < 16) break;
    }
}

static void release_pages(struct kernel_io_uring *ring)
{
    if (ring->external_pages) {
        for (unsigned i = 0; i < ring->allocated_pages; i++)
            kernel_mm_long_pin_release(&ring->external_pages[i]);
        kernel_heap_release(ring->heap, ring->external_pages);
    } else {
        for (unsigned i = 0; i < ring->allocated_pages; i++)
            if (physical_page_release(ring->allocator, ring->pages[i].physical)) __builtin_trap();
    }
    if (ring->charged_pages)
        kernel_uid_account_pin_uncharge(ring->memory_account, ring->charged_pages);
    kernel_uid_account_put(ring->memory_account);
}
static void put_buffers(struct uring_fixed_buffers *table)
{
    if (!table || __atomic_fetch_sub(&table->references, 1, __ATOMIC_ACQ_REL) != 1) return;
    for (unsigned i = 0; i < table->count; i++) {
        struct uring_fixed_buffer *b = table->slots[i];
        if (!b) continue;
        for (size_t page = 0; page < b->acquired; page++)
            kernel_mm_long_pin_release(&b->pages[page]);
        kernel_heap_release(table->heap, b);
    }
    if (table->account) kernel_uid_account_pin_uncharge(table->account, table->charged);
    kernel_heap_release(table->heap, table);
}
int kernel_io_uring_release_file(struct kernel_open_file_description *file)
{
    struct kernel_io_uring *ring = from_file(file);
    if (!ring) return 0;
    if (stop_file_worker(ring)) return -KERNEL_EAGAIN;
    stop_worker(ring);
    if (kernel_io_uring_zcrx_release(&ring->zcrx)) return -KERNEL_EAGAIN;
    while (ring->retired) {
        struct kernel_open_file_description *file = ring->retired;
        struct kernel_open_file_description *next = file->cleanup_next;
        if (kernel_open_file_release(&file)) return -KERNEL_EIO;
        ring->retired = next;
    }
    int retry = 0;
    if (ring->files) {
        for (unsigned i = 0; i < ring->files->count; i++) {
            struct kernel_open_file_description **slot = &ring->files->files[i];
            if (*slot && kernel_open_file_release(slot)) retry = 1;
        }
        if (retry) return -KERNEL_EIO;
        kernel_heap_release(ring->heap, ring->files);
        ring->files = NULL;
    }
    if (ring->eventfd && kernel_open_file_release(&ring->eventfd)) return -KERNEL_EIO;
    put_buffers(ring->fixed_buffers);
    if (ring->issuer) kernel_task_storage_put(ring->issuer);
    while (ring->groups) {
        struct uring_buffer_group *group = ring->groups;
        ring->groups = group->next;
        while (group->head) {
            struct uring_buffer_range *range = group->head;
            group->head = range->next;
            kernel_heap_release(ring->heap, range);
        }
        kernel_heap_release(ring->heap, group);
    }
    while (ring->personalities) {
        struct uring_personality *entry = ring->personalities;
        ring->personalities = entry->next;
        kernel_credentials_put(entry->credentials);
        kernel_heap_release(ring->heap,entry);
    }
    destroy_waiters(&ring->ready);
    destroy_waiters(&ring->completions);
    destroy_waiters(&ring->work);
    destroy_waiters(&ring->file_ready);
    while (ring->file_spares) {
        struct uring_overflow *entry=ring->file_spares;
        ring->file_spares=entry->next;
        kernel_heap_release(ring->heap,entry);
    }
    while (ring->overflow) {
        struct uring_overflow *entry = ring->overflow;
        ring->overflow = entry->next;
        kernel_heap_release(ring->heap, entry);
    }
    release_pages(ring);
    kernel_heap_release(ring->heap, ring);
    file->device_instance = NULL;
    return 0;
}
static uint32_t poll_ring(void *instance, uint32_t flags, uint32_t requested,
    struct kernel_wait_queue **queue)
{
    struct kernel_io_uring *ring = instance;
    (void)flags;
    (void)requested;
    if (queue) *queue = &ring->ready;
    KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
    uint32_t mask = cq_ready(ring) || ring->overflow ? KERNEL_POLLIN|KERNEL_POLLRDNORM : 0;
    uint32_t sq_head = __atomic_load_n(&ring->shared->sq_head, __ATOMIC_RELAXED);
    uint32_t sq_tail = __atomic_load_n(&ring->shared->sq_tail, __ATOMIC_ACQUIRE);
    if (sq_tail - sq_head < ring->sq_entries) mask |= KERNEL_POLLOUT|KERNEL_POLLWRNORM;
    return mask;
}
static const struct kernel_char_device uring_operations = {
    .kind = KERNEL_OPEN_FILE_KIND_IO_URING, .stateless_io = 1, .poll = poll_ring,
};

int kernel_io_uring_mmap_begin(struct kernel_open_file_description *file, uint64_t offset,
    uint64_t length)
{
    struct kernel_io_uring *ring = from_file(file);
    if (!ring) return -KERNEL_ENODEV;
    if (offset == KERNEL_IO_URING_ZCRX_MMAP_OFFSET) return kernel_io_uring_zcrx_map(ring->zcrx, offset, length);
    if (ring->flags & URING_NO_MMAP) return -KERNEL_EINVAL;
    unsigned count;
    if (offset == URING_OFF_SQES) count = ring->sqe_pages;
    else if (!offset || offset == URING_OFF_CQ_RING) count = ring->ring_pages;
    else return -KERNEL_EINVAL;
    return !length || length > (uint64_t)count * BOAROS_PAGE_SIZE ? -KERNEL_EINVAL : 0;
}
int kernel_io_uring_mmap_page(struct kernel_open_file_description *file, uint64_t offset,
    int writable, uint64_t *physical)
{
    struct kernel_io_uring *ring = from_file(file);
    unsigned first = 0, count = ring->ring_pages;
    (void)writable;
    if (offset >= KERNEL_IO_URING_ZCRX_MMAP_OFFSET) return kernel_io_uring_zcrx_map_page(ring->zcrx, offset, physical);
    if (offset >= URING_OFF_SQES) {
        offset -= URING_OFF_SQES;
        first = ring->ring_pages;
        count = ring->sqe_pages;
    } else if (offset >= URING_OFF_CQ_RING) offset -= URING_OFF_CQ_RING;
    uint64_t page = offset >> BOAROS_PAGE_SHIFT;
    if (page >= count) return -KERNEL_EINVAL;
    *physical = ring->pages[first + page].physical;
    return physical_page_acquire(ring->allocator, *physical) ? -KERNEL_EIO : 0;
}
static uint32_t next_power(uint32_t value)
{
    if (value < 2) return 1U;
    value--;
    value |= value >> 1U;
    value |= value >> 2U;
    value |= value >> 4U;
    value |= value >> 8U;
    value |= value >> 16U;
    return value + 1U;
}
static __attribute__((noinline)) int setup_ring(struct kernel_io_uring_call *call, struct kernel_mm *mm, unsigned count,
    uint64_t user_params)
{
    struct kernel_files *files = call->files;
    struct uring_params params;
    int error = copy_in(mm, &params, user_params, sizeof(params));
    if (error) return error;
    unsigned flags = params.flags;
    const unsigned supported_flags = URING_CQSIZE|URING_CLAMP|URING_DISABLED|
        URING_SUBMIT_ALL|URING_SQE128|URING_CQE32|URING_SINGLE_ISSUER|URING_DEFER_TASKRUN|URING_NO_MMAP|URING_NO_SQARRAY;
    if (!count || params.reserved[0] || params.reserved[1] || params.reserved[2] ||
        (flags & ~supported_flags) ||
        ((flags & URING_DEFER_TASKRUN) && !(flags & URING_SINGLE_ISSUER))) return -KERNEL_EINVAL;
    if (count > URING_MAX_SQ) {
        if (!(flags & URING_CLAMP)) return -KERNEL_EINVAL;
        count = URING_MAX_SQ;
    }
    unsigned sq = next_power(count), cq = 2U * sq;
    if (flags & URING_CQSIZE) {
        cq = params.cq_entries;
        if (!cq) return -KERNEL_EINVAL;
        if (cq > URING_MAX_CQ) {
            if (!(flags & URING_CLAMP)) return -KERNEL_EINVAL;
            cq = URING_MAX_CQ;
        }
        cq = next_power(cq);
        if (cq < sq) return -KERNEL_EINVAL;
    }
    unsigned sqe_size = (flags & URING_SQE128) ? 128U : 64U;
    unsigned cqe_size = (flags & URING_CQE32) ? 32U : 16U;
    unsigned array = sizeof(struct uring_shared) + cq * cqe_size;
    size_t ring_size = array + ((flags & URING_NO_SQARRAY) ? 0 : sq * sizeof(uint32_t));
    unsigned ring_pages = (ring_size + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
    unsigned sqe_pages = (sq * sqe_size + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
    unsigned total_pages = ring_pages + sqe_pages;
    uint64_t user_ring = kernel_user_access_address(params.cq.user_address);
    uint64_t user_sqes = kernel_user_access_address(params.sq.user_address);
    if (flags & URING_NO_MMAP) {
        if (!user_ring || !user_sqes) return -KERNEL_EFAULT;
        if ((user_ring | user_sqes) & BOAROS_PAGE_MASK) return -KERNEL_EINVAL;
        if (user_ring > UINT64_MAX - (uint64_t)ring_pages * BOAROS_PAGE_SIZE ||
            user_sqes > UINT64_MAX - (uint64_t)sqe_pages * BOAROS_PAGE_SIZE)
            return -KERNEL_EOVERFLOW;
    } else user_ring = user_sqes = 0;
    uint32_t fd;
    if (kernel_files_find_free_fd(files, &fd, &error)) return -KERNEL_EIO;
    if (error) return error;
    KERNEL_FILES_RESERVATION_SCOPE(reservation);
    reservation = (struct kernel_files_fd_reservation){files, fd};
    call->preparing_fd = &reservation;
    struct kernel_io_uring *ring = NULL;
    struct kernel_open_file_description *file = NULL;
    if (kernel_heap_allocate_zeroed(files->heap, 1,
            sizeof(*ring) + total_pages * sizeof(struct uring_page), (void **)&ring)) {
        call->preparing_fd = NULL;
        return -KERNEL_ENOMEM;
    }
    ring->heap = files->heap;
    ring->allocator = mm->allocator;
    call->preparing_ring = ring;
    ring->flags = flags;
    ring->sq_entries = sq;
    ring->cq_entries = cq;
    ring->sqe_size = sqe_size;
    ring->cqe_size = cqe_size;
    ring->ring_pages = ring_pages;
    ring->sqe_pages = sqe_pages;
    ring->sq_array = array;
    ring->overflow_tail = &ring->overflow;
    kernel_raw_lock_init(&ring->cq_lock, KERNEL_RAW_RANK_OBJECT);
    kernel_mutex_init_shared(&ring->submit_lock, 4, (uintptr_t)ring, &ring->cq_lock);
    const struct kernel_credentials *credentials = kernel_credentials_current();
    if (!kernel_credentials_capable(credentials,KERNEL_CAP_IPC_LOCK)) {
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            ring->memory_account = kernel_uid_account_get_locked(credentials->account);
        }
        error = kernel_uid_account_pin_charge(ring->memory_account, total_pages,
            kernel_task_current_memlock_limit() >> BOAROS_PAGE_SHIFT);
        if (error) goto fail;
        ring->charged_pages = total_pages;
    }
    if (user_ring && kernel_heap_allocate_zeroed(ring->heap, total_pages,
            sizeof(ring->external_pages[0]), (void **)&ring->external_pages)) {
        error = -KERNEL_ENOMEM;
        goto fail;
    }
    for (unsigned i = 0; i < total_pages; i++) {
        struct uring_page *page = &ring->pages[i];
        if (user_ring) {
            uint64_t address = i < ring_pages ? user_ring + (uint64_t)i * BOAROS_PAGE_SIZE :
                user_sqes + (uint64_t)(i - ring_pages) * BOAROS_PAGE_SIZE;
            struct kernel_mm_long_pin *pin = &ring->external_pages[i];
            error = kernel_mm_long_pin_acquire(mm, address, pin);
            if (error) goto fail;
            page->physical = pin->physical;
            page->bytes = pin->page;
        } else if (physical_page_allocate(ring->allocator, &page->physical)) {
            error = -KERNEL_ENOMEM;
            goto fail;
        } else {
            if (physical_page_map_owned(ring->allocator, page->physical, &page->bytes)) __builtin_trap();
            memset(page->bytes, 0, BOAROS_PAGE_SIZE);
        }
        ring->allocated_pages++;
    }
    if (kernel_heap_allocate_zeroed(files->heap, 1, sizeof(*file), (void **)&file)) {
        error = -KERNEL_ENOMEM;
        goto fail;
    }
    call->preparing_file = file;
    ring->shared = ring->pages[0].bytes;
    if (user_ring) memset(ring->shared, 0, sizeof(*ring->shared));
    ring->shared->sq_mask = sq - 1U;
    ring->shared->cq_mask = cq - 1U;
    ring->shared->sq_entries = sq;
    ring->shared->cq_entries = cq;
    params.sq_entries = sq;
    params.cq_entries = cq;
    params.features = URING_FEAT_SINGLE_MMAP|URING_FEAT_NODROP|
        URING_FEAT_SUBMIT_STABLE|URING_FEAT_RW_CUR_POS|URING_FEAT_EXT_ARG|URING_FEAT_CQE_SKIP;
#define SHARED(field) offsetof(struct uring_shared, field)
    params.sq = (struct uring_sq_offsets){
        .head=SHARED(sq_head), .tail=SHARED(sq_tail), .ring_mask=SHARED(sq_mask),
        .ring_entries=SHARED(sq_entries), .flags=SHARED(sq_flags), .dropped=SHARED(sq_dropped),
        .array=(flags & URING_NO_SQARRAY) ? 0 : array,
        .user_address=user_sqes,
    };
    params.cq = (struct uring_cq_offsets){
        .head=SHARED(cq_head), .tail=SHARED(cq_tail), .ring_mask=SHARED(cq_mask),
        .ring_entries=SHARED(cq_entries), .overflow=SHARED(cq_overflow),
        .cqes=sizeof(struct uring_shared), .flags=SHARED(cq_flags),
        .user_address=user_ring,
    };
#undef SHARED
    error = copy_out(mm, user_params, &params, sizeof(params));
    if (error) goto fail;
    kernel_wait_queue_init(&ring->ready);
    kernel_wait_queue_init(&ring->completions);
    kernel_wait_queue_init(&ring->work);
    kernel_wait_queue_init(&ring->file_ready);
    ring->work_tail = &ring->work_head;
    ring->order_tail = &ring->order;
    if ((flags & (URING_SINGLE_ISSUER|URING_DISABLED)) == URING_SINGLE_ISSUER) {
        ring->issuer = kernel_task_current();
        kernel_task_storage_get(ring->issuer);
    }
    file->heap = files->heap;
    file->references = 1;
    file->kind = KERNEL_OPEN_FILE_KIND_IO_URING;
    file->open_flags = 2U;
    file->device = &uring_operations;
    file->device_instance = ring;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    call->preparing_ring = NULL;
    call->preparing_file = NULL;
    if (kernel_files_install_new_owned_at(files, fd, KERNEL_FILES_FD_CLOEXEC, &file)) {
        if (kernel_files_release_uninstalled_description(files, &file)) __builtin_trap();
        call->preparing_fd = NULL;
        return -KERNEL_EIO;
    }
    reservation.files = NULL;
    call->preparing_fd = NULL;
    return fd;

fail:
    call->preparing_fd = NULL;
    call->preparing_ring = NULL;
    call->preparing_file = NULL;
    if (file) kernel_heap_release(files->heap, file);
    release_pages(ring);
    kernel_heap_release(ring->heap, ring);
    return error;
}

static bool opcode_supported(unsigned opcode)
{
    switch (opcode) {
    case URING_OP_NOP:
    case URING_OP_READV:
    case URING_OP_WRITEV:
    case URING_OP_FSYNC:
    case URING_OP_READ_FIXED:
    case URING_OP_WRITE_FIXED:
    case URING_OP_READ:
    case URING_OP_WRITE:
    case URING_OP_POLL_ADD:
    case URING_OP_POLL_REMOVE:
    case URING_OP_TIMEOUT:
    case URING_OP_LINK_TIMEOUT:
    case URING_OP_TIMEOUT_REMOVE:
    case URING_OP_ASYNC_CANCEL:
    case URING_OP_FIXED_FD_INSTALL:
    case URING_OP_RECV_ZC:
    case URING_OP_SPLICE:
    case URING_OP_TEE:
    case URING_OP_FADVISE:
    case URING_OP_MADVISE:
    case URING_OP_PROVIDE_BUFFERS:
    case URING_OP_REMOVE_BUFFERS:
    case URING_OP_URING_CMD:
        return true;
    default:
        return kernel_io_uring_extra_supported(opcode);
    }
}
static bool needs_file(unsigned opcode)
{
    if (kernel_io_uring_extra_supported(opcode)) return kernel_io_uring_extra_needs_file(opcode);
    return opcode != URING_OP_NOP && opcode != URING_OP_MADVISE &&
        opcode != URING_OP_TIMEOUT && opcode != URING_OP_LINK_TIMEOUT &&
        opcode != URING_OP_TIMEOUT_REMOVE &&
        opcode != URING_OP_POLL_REMOVE && opcode != URING_OP_ASYNC_CANCEL &&
        opcode != URING_OP_PROVIDE_BUFFERS && opcode != URING_OP_REMOVE_BUFFERS;
}

/* Both indexes belong to the submission lock. Empty groups retain their ID. */
static struct uring_buffer_group *buffer_group(const struct kernel_io_uring *ring, uint16_t id)
{
    struct kernel_avl_node *node = ring->groups_by_id;
    while (node && node->key != id) node = id < node->key ? node->left : node->right;
    return (struct uring_buffer_group *)node;
}

static int provide_buffers(struct kernel_io_uring *ring, const struct uring_sqe *sqe)
{
    unsigned count = (unsigned)sqe->fd;
    uint64_t bytes = (uint64_t)sqe->length * count;
    uint64_t address = kernel_user_access_address(sqe->address);
    if (!count || count > URING_MAX_BIDS || sqe->offset > UINT16_MAX) return -KERNEL_E2BIG;
    if (!sqe->length || sqe->offset + count > URING_MAX_BIDS) return -KERNEL_EINVAL;
    if (address > UINT64_MAX - bytes) return -KERNEL_EOVERFLOW;
    if (kernel_user_range_check(address, bytes)) return -KERNEL_EFAULT;
    struct uring_buffer_range *range = NULL;
    if (kernel_heap_allocate(ring->heap, sizeof(*range), (void **)&range)) return -KERNEL_ENOMEM;
    *range = (struct uring_buffer_range){
        .address=address, .length=sqe->length, .first=(uint32_t)sqe->offset, .count=count,
    };
    int result = 0;
    {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&ring->submit_lock, &guard);
        struct uring_buffer_group *group = buffer_group(ring, sqe->buffer);
        if (!group) {
            if (kernel_heap_allocate_zeroed(ring->heap, 1, sizeof(*group), (void **)&group))
                result = -KERNEL_ENOMEM;
            else {
                group->node.key = sqe->buffer;
                group->node.height = 1;
                group->next = ring->groups;
                group->tail = &group->head;
                ring->groups = group;
                ring->groups_by_id = kernel_avl_insert_node(ring->groups_by_id, &group->node);
            }
        }
        if (!result) {
            if (count > URING_MAX_BIDS - group->entries - group->borrowed) result = -KERNEL_EOVERFLOW;
            else {
                *group->tail = range;
                group->tail = &range->next;
                group->entries += count;
                range = NULL;
            }
        }
    }
    if (range) kernel_heap_release(ring->heap, range);
    return result;
}

static void trim_buffer_range(struct uring_buffer_group *group, unsigned n)
{
    struct uring_buffer_range *range = group->head;
    range->address += (uint64_t)range->length * n;
    range->first += n;
    range->count -= n;
    group->entries -= n;
    if (!range->count) {
        group->head = range->next;
        if (!group->head) group->tail = &group->head;
    }
}

static int remove_buffers(struct kernel_io_uring *ring, const struct uring_sqe *sqe)
{
    unsigned count = (unsigned)sqe->fd, removed = 0;
    if (!count || count > URING_MAX_BIDS || sqe->address || sqe->length || sqe->offset)
        return -KERNEL_EINVAL;
    struct uring_buffer_range *retired = NULL;
    bool found;
    {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&ring->submit_lock, &guard);
        struct uring_buffer_group *group = buffer_group(ring, sqe->buffer);
        found = group != NULL;
        while (group && group->head && removed < count) {
            struct uring_buffer_range *range = group->head;
            unsigned n = range->count < count - removed ? range->count : count - removed;
            trim_buffer_range(group, n);
            if (!range->count) {
                range->next = retired;
                retired = range;
            }
            removed += n;
        }
    }
    while (retired) {
        struct uring_buffer_range *next = retired->next;
        kernel_heap_release(ring->heap, retired);
        retired = next;
    }
    return found ? (int)removed : -KERNEL_ENOENT;
}

static int select_buffer(struct kernel_io_uring *ring, uint16_t id, uint64_t *address,
    uint32_t *length, uint32_t *cqe_flags)
{
    struct uring_buffer_range *retired = NULL;
    {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&ring->submit_lock, &guard);
        struct uring_buffer_group *group = buffer_group(ring, id);
        if (!group || !group->head) return -KERNEL_ENOBUFS;
        struct uring_buffer_range *range = group->head;
        *address = range->address;
        if (!*length || *length > range->length) *length = range->length;
        *cqe_flags = URING_CQE_BUFFER | range->first << 16;
        trim_buffer_range(group, 1);
        if (!range->count) retired = range;
    }
    if (retired) kernel_heap_release(ring->heap, retired);
    return 0;
}

/* The worker must drop submit_lock before touching the socket or user pages.
 * A concurrent reader can consume readiness. Reserve room for returning this
 * exact buffer, including its original length, even if another task supplies
 * more buffers during the copy. Reuse the split record across successful shots. */
static int borrow_recv_buffer(struct uring_socket_request *op, struct uring_sqe *sqe,
    struct uring_buffer_group **claimed)
{
    struct kernel_io_uring *ring = op->pending.ring;
    struct uring_buffer_range *retired = NULL;
    {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&ring->submit_lock, &guard);
        struct uring_buffer_group *group = buffer_group(ring, sqe->buffer);
        if (!group || !group->head) return -KERNEL_ENOBUFS;
        struct uring_buffer_range *range = group->head;
        if (range->count == 1) {
            group->head = range->next;
            if (!group->head) group->tail = &group->head;
            group->entries--;
            retired = op->recycle;
            op->recycle = range;
        } else {
            if (!op->recycle && kernel_heap_allocate(ring->heap, sizeof(*range),
                    (void **)&op->recycle)) return -KERNEL_ENOMEM;
            *op->recycle = *range;
            op->recycle->count = 1;
            trim_buffer_range(group, 1);
        }
        group->borrowed++;
        *claimed = group;
    }
    if (retired) kernel_heap_release(ring->heap, retired);
    sqe->address = op->recycle->address;
    if (!sqe->length || sqe->length > op->recycle->length) sqe->length = op->recycle->length;
    return 0;
}

static void finish_recv_buffer(struct uring_socket_request *op,
    struct uring_buffer_group *group, int result, struct uring_completion *cqe)
{
    struct uring_buffer_range *range = op->recycle;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&op->pending.ring->submit_lock, &guard);
    group->borrowed--;
    if (result > 0) cqe->flags = URING_CQE_BUFFER | range->first << 16;
    else {
        range->next = group->head;
        if (!group->head) group->tail = &range->next;
        group->head = range;
        group->entries++;
        op->recycle = NULL;
    }
}
static int pin_operand_fd(struct kernel_io_uring *ring, struct kernel_files *files,
    unsigned slot, int fixed_file, struct kernel_open_file_description **file)
{
    if (!fixed_file) return pin_file(files, slot, file);
    struct kernel_open_file_description *fixed;
    if (!ring->files || slot >= ring->files->count || !(fixed = ring->files->files[slot]))
        return -KERNEL_EBADF;
    if (kernel_open_file_acquire(fixed)) return -KERNEL_EIO;
    *file = fixed;
    return 0;
}

static int pin_operands(struct kernel_io_uring *ring, struct kernel_files *files,
    const struct uring_sqe *sqe, struct kernel_open_file_description **file,
    struct kernel_open_file_description **file_in)
{
    int result = pin_operand_fd(ring, files, (unsigned)sqe->fd, sqe->flags & URING_FIXED_FILE, file);
    if (!result && (sqe->opcode == URING_OP_SPLICE || sqe->opcode == URING_OP_TEE))
        result = pin_operand_fd(ring, files, sqe->file_index, sqe->op_flags >> 31, file_in);
    return result;
}

static uint64_t *file_slots_used(struct uring_file_table *table)
{
    return (uint64_t *)(table->files + table->count);
}

static void set_file_slot(struct uring_file_table *table, unsigned slot,
    struct kernel_open_file_description *file)
{
    uint64_t mask = UINT64_C(1) << (slot % 64);
    uint64_t *bitmap = file_slots_used(table);
    if (file) bitmap[slot / 64] |= mask;
    else bitmap[slot / 64] &= ~mask;
    table->files[slot] = file;
}

static unsigned find_file_slot(struct uring_file_table *table, unsigned start, unsigned end)
{
    uint64_t *bitmap = file_slots_used(table);
    while (start < end) {
        uint64_t free = ~bitmap[start / 64] & (UINT64_MAX << (start % 64));
        if (free) {
            unsigned slot = (start & ~63U) + kernel_first_set_u64(free);
            return slot < end ? slot : end;
        }
        start = (start & ~63U) + 64;
    }
    return end;
}

static int direct_slot(struct kernel_io_uring *ring, struct kernel_files *files,
    unsigned index, struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *old = NULL;
    int result = 0;
    {
        KERNEL_LOCK_SCOPE(submission);
        kernel_mutex_lock(&ring->submit_lock, &submission);
        struct uring_file_table *table = ring->files;
        if (!table) return -KERNEL_ENXIO;
        unsigned slot = index - 1U;
        if (owner && index == UINT32_MAX) {
            slot = find_file_slot(table, table->next, table->end);
            if (slot == table->end) {
                slot = find_file_slot(table, table->start, table->next);
                if (slot == table->next) return -URING_ENFILE;
            }
            table->next = slot + 1 == table->end ? table->start : slot + 1;
            result = (int)slot;
        } else if (slot >= table->count) {
            return -KERNEL_EINVAL;
        }
        old = table->files[slot];
        if (!owner && !old) return -KERNEL_EBADF;
        set_file_slot(table, slot, owner ? *owner : NULL);
        if (owner) *owner = NULL;
    }
    (void)put_file(files, &old);
    return result;
}

static int install_fixed_fd(struct kernel_files *files,
    const struct uring_sqe *sqe, struct kernel_open_file_description **owner)
{
    struct kernel_files_fd_reservation reservation
        __attribute__((cleanup(kernel_files_cancel_reservation))) = {0};
    uint32_t fd;
    int result;
    if (kernel_files_find_free_fd(files, &fd, &result)) return -KERNEL_EIO;
    if (result) return result;
    reservation = (struct kernel_files_fd_reservation){files, fd};
    unsigned flags = sqe->op_flags & 1U ? 0 : KERNEL_FILES_FD_CLOEXEC;
    if (kernel_files_install_shared_acquired_at(files, fd, flags, owner)) return -KERNEL_EIO;
    reservation.files = NULL;
    return (int)fd;
}

static int64_t dispatch_sqe(struct kernel_io_uring *ring, struct kernel_files *files, struct kernel_mm *mm,
    const struct uring_sqe *sqe, struct kernel_open_file_description **file,
    struct kernel_open_file_description **file_in,
    const unsigned char *extension, struct uring_fixed_buffers *buffers, struct uring_completion *cqe)
{
    switch (sqe->opcode) {
    case URING_OP_NOP:
        return sqe->op_flags & 1U ? (int32_t)sqe->length : 0;
    case URING_OP_LINK_TIMEOUT:
        return -KERNEL_EINVAL;
    case URING_OP_FIXED_FD_INSTALL:
        return install_fixed_fd(files, sqe, file);
    case URING_OP_SPLICE: case URING_OP_TEE:
        return kernel_files_uring_splice(files, sqe->opcode == URING_OP_TEE, file_in,
            (int64_t)sqe->address, file, (int64_t)sqe->offset, sqe->length,
            sqe->op_flags & ~(UINT32_C(1) << 31));
    case URING_OP_CLOSE:
        if (sqe->file_index) return direct_slot(ring, files, sqe->file_index, NULL);
        break;
    case URING_OP_OPENAT: case URING_OP_OPENAT2:
        if (sqe->file_index) {
            int64_t result = kernel_io_uring_extra_execute(files, mm, sqe, file);
            if (result < 0) return result;
            if (from_file(*file)) return -KERNEL_EBADF;
            return direct_slot(ring, files, sqe->file_index, file);
        }
        break;
    case URING_OP_FSYNC: {
        uint64_t end = sqe->offset + sqe->length;
        if (!end || end > INT64_MAX) end = INT64_MAX;
        return kernel_files_fsync_range_owned(*file, sqe->offset, end + 1,
            sqe->op_flags & 1U);
    }
    case URING_OP_READ_FIXED:
    case URING_OP_WRITE_FIXED: {
        const struct uring_fixed_buffer *buffer = buffers->slots[sqe->buffer];
        size_t first = sqe->address - (buffer->address & ~BOAROS_PAGE_MASK);
        return kernel_files_uring_fixed_rw(files, *file, sqe->opcode == URING_OP_WRITE_FIXED,
            buffer->pages + (first >> BOAROS_PAGE_SHIFT), first & BOAROS_PAGE_MASK,
            sqe->length, (int64_t)sqe->offset, sqe->op_flags);
    }
    case URING_OP_FADVISE:
        return kernel_open_file_advise(*file, (int64_t)sqe->offset,
            sqe->extra[0] ? (int64_t)sqe->extra[0] : sqe->length, sqe->op_flags, 0);
    case URING_OP_MADVISE:
        return kernel_mm_madvise(mm, arch_mmu_untag_address(sqe->address),
            sqe->extra[0] ? sqe->extra[0] : sqe->length, sqe->op_flags);
    case URING_OP_PROVIDE_BUFFERS:
        return provide_buffers(ring, sqe);
    case URING_OP_REMOVE_BUFFERS:
        return remove_buffers(ring, sqe);
    case URING_OP_URING_CMD: {
        unsigned char payload[80];
        memcpy(payload, sqe->extra, sizeof(sqe->extra));
        memcpy(payload + sizeof(sqe->extra), extension, 64);
        return kernel_nvme_uring_command(*file, mm, kernel_credentials_current(),
            (uint32_t)sqe->offset, payload, &cqe->extra[0]);
    }
    default:
        break;
    }
    if (kernel_io_uring_extra_supported(sqe->opcode))
        return kernel_io_uring_extra_execute(files,mm,sqe,file);
    unsigned op = sqe->opcode == URING_OP_READV ? 7 : sqe->opcode == URING_OP_WRITEV ? 8 :
        sqe->opcode == URING_OP_READ ? 0 : 1;
    uint64_t address = sqe->address;
    uint32_t length = sqe->length;
    if (sqe->flags & URING_BUFFER_SELECT) {
        int result = select_buffer(ring, sqe->buffer, &address, &length, &cqe->flags);
        if (result) return result;
    }
    return kernel_files_uring_rw(files, mm, file, op, address, length,
        (int64_t)sqe->offset, sqe->op_flags);
}
static int validate_sqe(const struct kernel_io_uring *ring, const struct uring_sqe *sqe)
{
    const unsigned known = URING_FIXED_FILE|URING_LINK|URING_HARDLINK|URING_BUFFER_SELECT|
        URING_SKIP_SUCCESS|URING_DRAIN|URING_ASYNC;
    if (!opcode_supported(sqe->opcode) || (sqe->flags & ~known) ||
        (sqe->flags & (URING_LINK|URING_HARDLINK)) == (URING_LINK|URING_HARDLINK))
        return -KERNEL_EINVAL;
    if ((sqe->flags & URING_BUFFER_SELECT) && sqe->opcode != URING_OP_READ &&
        sqe->opcode != URING_OP_RECV)
        return -KERNEL_EOPNOTSUPP;
    const struct uring_restrictions *res = &ring->restrictions;
    if (res->operations_restricted &&
        (!(res->operations[sqe->opcode / 64] & (UINT64_C(1) << (sqe->opcode % 64))) ||
         (sqe->flags & res->required) != res->required ||
         (sqe->flags & ~(res->allowed|res->required)))) return -KERNEL_EACCES;
    if (kernel_io_uring_extra_supported(sqe->opcode))
        return kernel_io_uring_extra_validate(sqe);
    if (sqe->opcode == URING_OP_SPLICE || sqe->opcode == URING_OP_TEE) {
        if (sqe->op_flags & ~UINT32_C(0x8000000f)) return -KERNEL_EINVAL;
        return sqe->opcode == URING_OP_TEE && (sqe->address || sqe->offset) ? -KERNEL_EINVAL : 0;
    }
    if (sqe->opcode == URING_OP_FSYNC &&
        (sqe->address || (int64_t)sqe->offset < 0 || (sqe->op_flags & ~1U)))
        return -KERNEL_EINVAL;
    if (sqe->opcode == URING_OP_RECV_ZC) {
        if (!ring->zcrx || !(sqe->ioprio & 2U) || (sqe->ioprio & ~3U) || sqe->offset ||
            sqe->address || sqe->extra[0] || sqe->op_flags || sqe->file_index || sqe->buffer)
            return -KERNEL_EINVAL;
        return 0;
    }
    if (sqe->opcode == URING_OP_FIXED_FD_INSTALL) {
        if (!(sqe->flags & URING_FIXED_FILE)) return -KERNEL_EBADF;
        if (sqe->personality) return -KERNEL_EPERM;
        if (sqe->offset || sqe->address || sqe->length || sqe->buffer ||
            sqe->file_index || sqe->extra[0] || (sqe->op_flags & ~1U)) return -KERNEL_EINVAL;
        return 0;
    }
    if (sqe->opcode == URING_OP_PROVIDE_BUFFERS || sqe->opcode == URING_OP_REMOVE_BUFFERS)
        return sqe->op_flags || sqe->file_index || sqe->ioprio ||
            (sqe->flags & URING_FIXED_FILE) ? -KERNEL_EINVAL : 0;
    if (!needs_file(sqe->opcode)) {
        if ((sqe->opcode == URING_OP_NOP && (sqe->op_flags & ~1U)) ||
            sqe->ioprio || sqe->buffer || sqe->file_index ||
            (sqe->flags & URING_FIXED_FILE)) return -KERNEL_EINVAL;
    } else if ((sqe->buffer && !(sqe->flags & URING_BUFFER_SELECT) &&
            sqe->opcode != URING_OP_READ_FIXED && sqe->opcode != URING_OP_WRITE_FIXED) ||
        sqe->ioprio || sqe->file_index) return -KERNEL_EINVAL;
    if (sqe->opcode == URING_OP_URING_CMD &&
        ((ring->flags & (URING_SQE128|URING_CQE32)) != (URING_SQE128|URING_CQE32) ||
        sqe->op_flags || sqe->offset >> 32)) return -KERNEL_EINVAL;
    return 0;
}

/* Reserve either a slot in the mapped CQ or an overflow record before
 * consuming a submission. The backing file can block with no ring lock held. */
static int completion_reserve_overflow(struct kernel_io_uring *ring, struct uring_overflow **spare)
{
    return kernel_heap_allocate(ring->heap, sizeof(**spare), (void **)spare) ?
        -KERNEL_EAGAIN : 0;
}

static void completion_stage(struct kernel_io_uring *ring, struct kernel_io_uring_call *call,
    unsigned remaining)
{
    KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
    unsigned used=cq_ready(ring)+ring->cq_reserved;
    if (ring->overflow || used>=ring->cq_entries) return;
    unsigned count=ring->cq_entries-used;
    if (count>remaining) count=remaining;
    if (count>16) count=16;
    ring->cq_reserved+=count;
    call->staged_completions=count;
}

static void completion_unstage(struct kernel_io_uring *ring, struct kernel_io_uring_call *call)
{
    if (!call->staged_completions) return;
    bool overflow;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        ring->cq_reserved-=call->staged_completions;
        call->staged_completions=0;
        overflow=ring->overflow!=NULL;
    }
    if (overflow) wake_queue(&ring->completions);
}
static void order_transfer_locked(struct kernel_io_uring *ring,struct uring_order *from,
    struct uring_order *to)
{
    *to=*from;
    *to->previous=to;
    if (to->next) to->next->previous=&to->next;
    else ring->order_tail=&to->next;
    if (ring->drain==from) ring->drain=to;
    from->previous=NULL;
}

static bool order_remove_locked(struct kernel_io_uring *ring,struct uring_order *order)
{
    if (!order || !order->previous) return false;
    bool wake=ring->drain && ring->order==order;
    *order->previous=order->next;
    if (order->next) order->next->previous=order->previous;
    else ring->order_tail=order->previous;
    if (ring->drain==order) {
        struct uring_order *next=order->next;
        while (next && !next->drain) next=next->next;
        ring->drain=next;
        wake=true;
    }
    order->previous=NULL;
    return wake;
}

static bool order_blocked_locked(const struct kernel_io_uring *ring,const struct uring_order *order)
{
    return ring->drain && (order->number>ring->drain->number ||
        (ring->drain==order && ring->order!=order));
}

/* The caller holds cq_lock. A spare is consumed only by overflow. */
static struct uring_overflow *publish_completion_locked(struct kernel_io_uring *ring,
    const struct uring_completion *cqe, struct uring_overflow *spare, bool from_worker)
{
    bool deferred = from_worker && (ring->flags & URING_DEFER_TASKRUN);
    if (!spare) ring->cq_reserved--;
    if (cqe && (!spare || (!deferred && !ring->overflow &&
        cq_ready(ring) + ring->cq_reserved < ring->cq_entries))) {
        publish_locked(ring, cqe);
        __atomic_store_n(&ring->shared->cq_tail, ring->cq_tail, __ATOMIC_RELEASE);
    } else if (cqe) {
        spare->event = *cqe;
        spare->next = NULL;
        *ring->overflow_tail = spare;
        ring->overflow_tail = &spare->next;
        ring->overflow_count++;
        __atomic_store_n(&ring->has_overflow, 1, __ATOMIC_RELEASE);
        spare = NULL;
        __atomic_fetch_or(&ring->shared->sq_flags, deferred ? URING_SQ_TASKRUN : URING_CQ_OVERFLOW,
            __ATOMIC_RELAXED);
    }
    return spare;
}

enum completion_source { CQ_SUBMITTER, CQ_WORKER, CQ_TIMEOUT };
static void complete_sqe(struct kernel_io_uring *ring, const struct uring_completion *cqe,
    struct uring_overflow *spare, enum completion_source source,struct uring_order *order)
{
    bool wake_files, unreserved;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        /* A skipped success can free the last slot needed by an earlier
         * overflow. No new completion will be published to wake its waiter. */
        unreserved=!spare && !cqe && ring->overflow;
        spare = publish_completion_locked(ring, cqe, spare, source!=CQ_SUBMITTER);
        if (source==CQ_TIMEOUT) ring->expired_timeouts++;
        wake_files=order_remove_locked(ring,order);
    }
    if (spare) kernel_heap_release(ring->heap, spare);
    if (unreserved) wake_queue(&ring->completions);
    if (wake_files) wake_queue(&ring->file_ready);
}
static void destroy_waiters(struct kernel_wait_queue *queue)
{
    if (kernel_wait_queue_close(queue)) __builtin_trap();
    for (;;) {
        enum kernel_scheduler_status status = kernel_wait_queue_destroy(queue);
        if (!status) return;
        if (status != KERNEL_SCHEDULER_STATUS_BUSY) __builtin_trap();
        kernel_wait_backend_quiesce();
    }
}

static void unpark_zcrx_locked(struct uring_pending *request)
{
    if (!request->zcrx_previous) return;
    *request->zcrx_previous = request->zcrx_next;
    if (request->zcrx_next)
        request->zcrx_next->zcrx_previous = request->zcrx_previous;
    request->zcrx_previous = NULL;
    request->zcrx_next = NULL;
}

static void queue_work_locked(struct uring_pending *request)
{
    struct kernel_io_uring *ring = request->ring;
    request->dirty = 1;
    if (!request->active || request->queued || request->busy) return;
    unpark_zcrx_locked(request);
    request->queued = 1;
    *ring->work_tail = request;
    ring->work_tail = &request->work_next;
    ring->work_generation++;
}

static void poll_wake(struct kernel_wait_node *watch, uint32_t reason, uint64_t event)
{
    struct uring_pending *request = watch->context;
    struct kernel_io_uring *ring = request->ring;
    (void)event;
    if (reason == KERNEL_WAIT_POLL_FREE) kernel_wait_queue_remove(watch);
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        if (reason == KERNEL_WAIT_POLL_FREE) request->canceled = 1;
        queue_work_locked(request);
    }
    wake_queue(&ring->work);
}

static void attach_pending_locked(struct kernel_io_uring *ring, struct uring_pending *request)
{
    request->next = ring->pending;
    if (request->next) request->next->previous = &request->next;
    ring->pending = request;
    request->previous = &ring->pending;
    request->active = 1;
    request->data_node = (struct kernel_avl_node){.key=request->data, .height=1};
    ring->pending_by_data = kernel_avl_insert_node(ring->pending_by_data, &request->data_node);
    if (!request->file && !request->file_work) {
        request->deadline_node.height = 1;
        struct kernel_avl_node **timers = &ring->timers[request->realtime];
        *timers = kernel_avl_insert_node(*timers, &request->deadline_node);
        ring->work_generation++;
    } else if (!request->file_work) queue_work_locked(request);
}

static void detach_pending_locked(struct uring_pending *request)
{
    unpark_zcrx_locked(request);
    struct kernel_io_uring *ring = request->ring;
    *request->previous = request->next;
    if (request->next) request->next->previous = request->previous;
    if (!request->file && !request->file_work) {
        struct kernel_avl_node **timers = &ring->timers[request->realtime];
        *timers = kernel_avl_remove_node(*timers, &request->deadline_node);
    }
    ring->pending_by_data = kernel_avl_remove_node(ring->pending_by_data, &request->data_node);
    request->active = 0;
}

static struct uring_pending *timer_from_node(struct kernel_avl_node *node)
{
    return (void *)((char *)node - offsetof(struct uring_pending, deadline_node));
}

static void retire_operand(struct kernel_io_uring *ring, struct kernel_open_file_description **file)
{
    if (!*file || !kernel_open_file_release(file)) return;
    KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
    (*file)->cleanup_next = ring->retired;
    __atomic_store_n(&ring->retired, *file, __ATOMIC_RELEASE);
    *file = NULL;
}

static void drain_operands(struct kernel_io_uring *ring, struct kernel_files *files)
{
    if (!__atomic_load_n(&ring->retired, __ATOMIC_ACQUIRE)) return;
    struct kernel_open_file_description *pending;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        pending = ring->retired;
        __atomic_store_n(&ring->retired, NULL, __ATOMIC_RELAXED);
    }
    while (pending) {
        struct kernel_open_file_description *file = pending;
        pending = file->cleanup_next;
        file->cleanup_next = NULL;
        (void)put_file(files, &file);
    }
}

static struct uring_pending *next_work_locked(struct kernel_io_uring *ring, uint64_t now,
    uint64_t wall, struct kernel_avl_node *current, struct kernel_avl_node *absolute,
    bool after_socket)
{
    /* A permanently readable socket can requeue on every shot. Give a due
     * timer a turn before draining more work, but never bypass cancellation
     * of a timer which is already linked into the work queue. */
    struct uring_pending *due = current && current->key <= now ? timer_from_node(current) :
        absolute && absolute->key <= wall ? timer_from_node(absolute) : NULL;
    struct uring_pending *request = ring->work_head;
    if (after_socket && due && !due->queued && !ring->stopping) request = due;
    else if (request) {
        ring->work_head = request->work_next;
        if (!ring->work_head) ring->work_tail = &ring->work_head;
        request->work_next = NULL;
        request->queued = 0;
    } else if (ring->stopping) {
        request=ring->pending;
        while (request && request->file_work) request=request->next;
    }
    else request = due;
    if (request) {
        request->busy = 1;
        request->dirty = 0;
    }
    return request;
}

static void run_zcrx(struct uring_pending *request)
{
    struct kernel_io_uring *ring = request->ring;
    uint64_t generation;
    int result, canceled;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        canceled = request->canceled || ring->stopping;
        generation = ring->zcrx_generation;
    }
    struct uring_overflow *spare = NULL, *completed = request->spare;
    struct uring_completion cqe = {.data = request->data};
    if (canceled) result = -KERNEL_ECANCELED;
    else if (!(kernel_open_file_poll(request->file, request->events, NULL) & request->events))
        result = -KERNEL_EAGAIN;
    else if (completion_reserve_overflow(ring, &spare)) result = -KERNEL_ENOMEM;
    else {
        unsigned count = request->zcrx_bounded ? request->zcrx_remaining : UINT32_MAX;
        result = count ? kernel_socket_zcrx_receive(&request->file, ring->zcrx, count,
            &cqe.extra[0]) : 0;
    }

    bool finished = false, publish = false;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        request->busy = 0;
        canceled = request->canceled || ring->stopping;
        if (result > 0) {
            if (request->zcrx_bounded) request->zcrx_remaining -= result;
            request->spare = spare;
            spare = NULL;
            cqe.flags = URING_CQE_MORE;
            publish = true;
            queue_work_locked(request);
        } else {
            if (canceled) result = -KERNEL_ECANCELED;
            if (result == -KERNEL_EAGAIN || result == -KERNEL_ENOBUFS) {
                if (result == -KERNEL_ENOBUFS) {
                    if (generation != ring->zcrx_generation) queue_work_locked(request);
                    else {
                        request->zcrx_next = ring->zcrx_parked;
                        request->zcrx_previous = &ring->zcrx_parked;
                        if (request->zcrx_next)
                            request->zcrx_next->zcrx_previous = &request->zcrx_next;
                        ring->zcrx_parked = request;
                    }
                } else if (request->dirty) queue_work_locked(request);
            } else {
                detach_pending_locked(request);
                finished = publish = true;
            }
        }
    }
    if (spare) kernel_heap_release(ring->heap, spare);
    if (finished) {
        if (kernel_wait_node_remove_sync(&request->watch)) __builtin_trap();
        retire_operand(ring, &request->file);
    }
    if (publish) {
        cqe.result = result;
        complete_sqe(ring,&cqe,completed,CQ_WORKER,finished?&request->order:NULL);
        notify_batch(ring, 1, true, true);
    }
    if (finished) kernel_heap_release(ring->heap,request);
}

/* A multishot event needs an actual slot. Keep the request's single overflow
 * record for its final completion. With DEFER_TASKRUN, account for the slots
 * already promised to deferred results before appending another one. */
static bool post_more_locked(struct uring_pending *request,
    const struct uring_completion *event, struct uring_overflow **extra)
{
    struct kernel_io_uring *ring = request->ring;
    unsigned used = cq_ready(ring) + ring->cq_reserved;
    if (used >= ring->cq_entries || ring->overflow_count >= ring->cq_entries - used) return false;
    bool deferred = ring->flags & URING_DEFER_TASKRUN;
    if (deferred ? !*extra : ring->overflow != NULL) return false;
    struct uring_completion cqe = *event;
    cqe.flags |= URING_CQE_MORE;
    if (deferred) *extra = publish_completion_locked(ring, &cqe, *extra, true);
    else {
        publish_locked(ring, &cqe);
        __atomic_store_n(&ring->shared->cq_tail, ring->cq_tail, __ATOMIC_RELEASE);
    }
    return true;
}

static void link_socket(struct kernel_task *task, struct uring_socket_link *link,
    struct uring_pending *request)
{
    KERNEL_RAW_SCOPE(access, &task->files_access);
    link->request = request;
    link->next = task->uring_sockets;
    if (link->next) link->next->previous = link;
    __atomic_store_n(&task->uring_sockets, link, __ATOMIC_RELEASE);
}

static void unlink_socket_locked(struct kernel_task *task, struct uring_socket_link *link)
{
    if (link->previous) link->previous->next = link->next;
    else __atomic_store_n(&task->uring_sockets, link->next, __ATOMIC_RELEASE);
    if (link->next) link->next->previous = link->previous;
    link->request = NULL;
}

/* A task cannot move its address space or descriptor table until the last
 * worker has returned its borrow. No permanent MM reference can pin a ring
 * through its own mapping. files_access nests outside cq_lock. */
void kernel_io_uring_cancel_sockets(struct kernel_task *task)
{
    KERNEL_IRQ_SCOPE(irq);
    for (;;) {
        struct kernel_wait_token token;
        {
            KERNEL_RAW_SCOPE(access, &task->files_access);
            struct uring_socket_link *link = task->uring_sockets;
            if (!link) return;
            struct uring_pending *request = link->request;
            struct kernel_io_uring *ring = request->ring;
            if (request->file_work) {
                /* File batches already own an MM and identity snapshot.
                 * Cancel their wait without waiting behind an earlier drain. */
                {
                    KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
                    abort_file_batch_locked(request);
                }
                unlink_socket_locked(task,link);
                wake_queue(&ring->file_ready);
                continue;
            }
            struct uring_socket_request *op = (void *)request;
            if (kernel_wait_prepare(NULL, 0, 0, &token)) __builtin_trap();
            op->drain = token;
            {
                KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
                op->pending.canceled = 1;
                queue_work_locked(&op->pending);
            }
            wake_queue(&ring->work);
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park_and_finish(&token, &reason)) __builtin_trap();
    }
}

static void release_socket_request(struct uring_socket_request *op)
{
    struct kernel_task *task = op->task;
    struct kernel_wait_token token;
    if (op->recycle) kernel_heap_release(op->pending.ring->heap, op->recycle);
    kernel_credentials_put(op->credentials);
    /* The task still owns the same table, so this is never the final put. */
    if (kernel_files_release(&op->files)) __builtin_trap();
    {
        KERNEL_RAW_SCOPE(access, &task->files_access);
        unlink_socket_locked(task, &op->link);
        token = op->drain;
    }
    if (token.task && kernel_wait_notify(&token, KERNEL_WAIT_WOKEN)) __builtin_trap();
}

/* Keep the original accept requests intact until file-table replacement
 * succeeds. files_access pins each list entry, cq_lock serializes pause
 * against the worker's decision to start a descriptor installation. */
void kernel_io_uring_pause_accepts(struct kernel_task *task, bool pause)
{
    KERNEL_IRQ_SCOPE(irq);
    for (;;) {
        struct kernel_wait_token token = {0};
        {
            KERNEL_RAW_SCOPE(access, &task->files_access);
            for (struct uring_socket_link *link = task->uring_sockets; link; link = link->next) {
                if (link->request->file_work) continue;
                struct uring_socket_request *op = (void *)link->request;
                if (op->sqe.opcode != URING_OP_ACCEPT) continue;
                struct uring_pending *request = &op->pending;
                struct kernel_io_uring *ring = request->ring;
                {
                    KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
                    if (!request->active || op->paused == pause) continue;
                    op->paused = pause;
                    if (!pause) queue_work_locked(request);
                    else if (request->busy) {
                        if (kernel_wait_prepare(NULL, 0, 0, &token)) __builtin_trap();
                        op->quiesce = token;
                        break;
                    }
                }
                if (!pause) wake_queue(&ring->work);
            }
        }
        if (!token.task) return;
        /* Revisit the live list after sleeping. A request can finish and
         * unlink itself before this task runs again. */
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park_and_finish(&token, &reason)) __builtin_trap();
    }
}

static void socket_shot_done_locked(struct uring_socket_request *op)
{
    op->pending.busy = 0;
    if (op->quiesce.task) {
        if (kernel_wait_notify(&op->quiesce, KERNEL_WAIT_WOKEN)) __builtin_trap();
        op->quiesce = (struct kernel_wait_token){0};
    }
}

static int issue_socket_shot(struct uring_socket_request *op, struct uring_completion *event)
{
    struct uring_sqe sqe = op->sqe;
    struct uring_buffer_group *claimed = NULL;
    if (sqe.opcode == URING_OP_RECV) {
        int error = borrow_recv_buffer(op, &sqe, &claimed);
        if (error) return error;
    }
    const struct kernel_credentials *saved = kernel_credentials_override(op->credentials);
    struct kernel_io_context *io = kernel_io_context_current();
    io->account_task = op->task;
    int result = (int)kernel_io_uring_socket_execute(&op->files, &op->task->mm, &sqe, &op->pending.file);
    io->account_task = NULL;
    kernel_credentials_override(saved);
    if (claimed) finish_recv_buffer(op, claimed, result, event);
    return result;
}

static void run_socket_shot(struct uring_socket_request *op)
{
    struct uring_pending *request = &op->pending;
    struct kernel_io_uring *ring = request->ring;
    struct uring_completion event = {.data=request->data};
    struct uring_overflow *extra = NULL;
    bool accept = op->sqe.opcode == URING_OP_ACCEPT;
    bool canceled;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        canceled = request->canceled || ring->stopping;
        if (op->paused && !canceled) {
            socket_shot_done_locked(op);
            return;
        }
    }
    bool ready = !canceled && (op->try_first ||
        (kernel_open_file_poll(request->file, request->events, NULL) & request->events));
    int result = ready ? issue_socket_shot(op, &event) : -KERNEL_EAGAIN;
    op->try_first = false;
    bool success = accept ? result >= 0 : result > 0;
    bool more = success;
    uint32_t pending = 0;
    if (success) {
        /* For RECV optlen is a cumulative limit. Linux checks it after
         * each transfer, including an indivisible final datagram. */
        if (!accept && op->sqe.file_index) {
            if ((unsigned)result >= op->sqe.file_index) more = false;
            else op->sqe.file_index -= result;
        }
        pending = kernel_open_file_poll(request->file, request->events, NULL) & request->events;
        if ((pending & KERNEL_POLLIN) && (accept ||
            (kernel_socket_is_stream(kernel_open_file_socket(request->file)) &&
             kernel_socket_readable_bytes(kernel_open_file_socket(request->file)) > 0)))
            event.flags |= URING_CQE_SOCK_NONEMPTY;
        if (more && (ring->flags & URING_DEFER_TASKRUN))
            (void)completion_reserve_overflow(ring, &extra);
    }
    bool finished = false;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        socket_shot_done_locked(op);
        canceled = request->canceled || ring->stopping;
        if (!success && canceled) result = -KERNEL_ECANCELED;
        if (result == -KERNEL_EAGAIN && !op->nowait) {
            if (request->dirty) queue_work_locked(request);
            return;
        }
        event.result = result;
        if (more && post_more_locked(request, &event, &extra)) {
            /* Requeue at the tail for fairness. An in-flight success still
             * belongs to userspace if cancellation raced with its copyout. */
            if (pending || op->nowait || canceled || request->dirty) queue_work_locked(request);
        } else {
            detach_pending_locked(request);
            finished = true;
        }
    }
    if (extra) kernel_heap_release(ring->heap, extra);
    if (finished) {
        if (kernel_wait_node_remove_sync(&request->watch)) __builtin_trap();
        retire_operand(ring, &request->file);
        release_socket_request(op);
        complete_sqe(ring, &event, request->spare, CQ_WORKER, &request->order);
        kernel_heap_release(ring->heap, op);
    }
    notify_batch(ring, 1, true, true);
}

static bool repeat_timer(struct uring_pending *request)
{
    struct kernel_io_uring *ring = request->ring;
    struct uring_completion event = {.data=request->data, .result=-URING_ETIME};
    struct uring_overflow *extra = NULL;
    if (ring->flags & URING_DEFER_TASKRUN) (void)completion_reserve_overflow(ring, &extra);
    bool repeat;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        repeat = !ring->stopping && !request->canceled &&
            post_more_locked(request, &event, &extra);
        if (repeat) {
            if (request->repeats) request->repeats--;
            struct kernel_avl_node **timers = &ring->timers[request->realtime];
            *timers = kernel_avl_remove_node(*timers, &request->deadline_node);
            request->realtime = 0;
            request->deadline_node = (struct kernel_avl_node){
                .key=kernel_time_monotonic_after(request->interval), .height=1};
            ring->timers[0] = kernel_avl_insert_node(ring->timers[0], &request->deadline_node);
            request->busy = 0;
            ring->expired_timeouts++;
        }
    }
    if (extra) kernel_heap_release(ring->heap, extra);
    if (repeat) notify_batch(ring, 1, true, true);
    return repeat;
}

static void run_pending(struct uring_pending *request)
{
    if (request->socket_work) {
        run_socket_shot((void *)request);
        return;
    }
    if (request->multishot_timer && request->repeats != 1 && repeat_timer(request)) return;
    if (request->zcrx) {
        run_zcrx(request);
        return;
    }
    struct kernel_io_uring *ring = request->ring;
    enum completion_source source=CQ_WORKER;
    int result;
    if (request->signal_recipient) {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        struct kernel_pid_member *member = request->signal_recipient->members[KERNEL_PID_TID];
        uint64_t mask = __atomic_load_n(kernel_signal_fd_mask(request->file), __ATOMIC_ACQUIRE);
        result = member && kernel_signal_fd_pending_locked(member->task, mask) ?
            (int)(KERNEL_POLLIN & request->events) : 0;
    } else if (request->file)
        result = (int)(kernel_open_file_poll(request->file, request->events, NULL) & request->events);
    else result = -URING_ETIME;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        request->busy = 0;
        if (request->canceled || ring->stopping) result = -KERNEL_ECANCELED;
        if (!result) {
            if (request->dirty) queue_work_locked(request);
            return;
        }
        if (!request->peer && result==-URING_ETIME) source=CQ_TIMEOUT;
        if (request->peer) {
            struct uring_pending *peer = request->peer;
            peer->peer = request->peer = NULL;
            peer->canceled = 1;
            queue_work_locked(peer);
        }
        detach_pending_locked(request);
    }
    if (request->file && kernel_wait_node_remove_sync(&request->watch)) __builtin_trap();
    if (request->signal_recipient) kernel_task_identity_put(request->signal_recipient);
    retire_operand(ring,&request->file);
    struct uring_completion cqe = {.data=request->data, .result=result};
    complete_sqe(ring,&cqe,request->spare,source,&request->order);
    kernel_heap_release(ring->heap,request);
    notify_batch(ring,1,true,true);
}

static void ring_worker(void *context)
{
    struct kernel_io_uring *ring = context;
    bool after_socket = false;
    for (;;) {
        uint64_t now = kernel_time_monotonic_ns();
        uint64_t deadline = 0, observed;
        bool is_wall = false, have_wall;
        unsigned observed_wall = __atomic_load_n(&wall_generation, __ATOMIC_ACQUIRE);
        struct uring_pending *request;
        {
            KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
            struct kernel_avl_node *current = kernel_avl_first(ring->timers[0]);
            struct kernel_avl_node *absolute = kernel_avl_first(ring->timers[1]);
            uint64_t wall = absolute ? kernel_time_realtime_ns() : 0;
            have_wall = absolute != NULL;
            request = next_work_locked(ring, now, wall, current, absolute, after_socket);
            after_socket = request && request->socket_work;
            if (!request && ring->stopping) return;
            if (!request && absolute && (!current || absolute->key - wall < current->key - now)) {
                deadline = absolute->key;
                is_wall = true;
            } else if (current) deadline = current->key;
            observed = ring->work_generation;
        }
        if (request) {
            run_pending(request);
            continue;
        }
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason;
        enum kernel_scheduler_status status = !deadline ? kernel_wait_prepare(&ring->work, 0, 0, &token) :
            is_wall ? kernel_wait_prepare_realtime(&ring->work, deadline, 0, &token) :
            kernel_wait_prepare_monotonic(&ring->work, deadline, 0, &token);
        if (status) __builtin_trap();
        struct kernel_wait_node clock_node;
        if (have_wall) {
            kernel_wait_node_init(&clock_node, kernel_task_current());
            if (kernel_wait_node_bind(&wall_changed, &clock_node, &token)) __builtin_trap();
        }
        int wait;
        {
            KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
            wait = !ring->stopping && observed == ring->work_generation &&
                (!have_wall || observed_wall == __atomic_load_n(&wall_generation, __ATOMIC_ACQUIRE));
        }
        if (wait && kernel_wait_park(&token,&reason)) __builtin_trap();
        if (kernel_wait_finish(&token)) __builtin_trap();
    }
}

static int ensure_worker(struct kernel_io_uring *ring)
{
    unsigned state = __atomic_load_n(&ring->worker_state,__ATOMIC_ACQUIRE);
    if (state == 2) return 0;
    if (state || !__atomic_compare_exchange_n(&ring->worker_state,&state,1,0,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -KERNEL_EAGAIN;
#if BOAROS_MAX_CPUS > 1
    unsigned cpu = kernel_cpu_current()->logical_id;
#endif
    KERNEL_SERVICE_SCOPE(service);
#if BOAROS_MAX_CPUS > 1
    int error = kernel_thread_create_joinable_worker(ring_worker,ring,&ring->worker,cpu);
#else
    int error = kernel_thread_create_joinable(ring_worker,ring,&ring->worker);
#endif
    __atomic_store_n(&ring->worker_state,error?0:2,__ATOMIC_RELEASE);
    return error ? -KERNEL_EAGAIN : 0;
}

static void stop_worker(struct kernel_io_uring *ring)
{
    if (!ring->worker_state) return;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        ring->stopping = 1;
    }
    wake_queue(&ring->work);
    KERNEL_SERVICE_SCOPE(service);
    kernel_thread_join(&ring->worker);
    ring->worker_state = 0;
}

static bool socket_multishot(const struct uring_sqe *sqe)
{
    return (sqe->opcode == URING_OP_ACCEPT && (sqe->ioprio & URING_ACCEPT_MULTISHOT)) ||
        (sqe->opcode == URING_OP_RECV && (sqe->ioprio & URING_RECV_MULTISHOT));
}

static bool is_deferred(const struct uring_sqe *sqe)
{
    return sqe->opcode == URING_OP_POLL_ADD || sqe->opcode == URING_OP_TIMEOUT ||
        sqe->opcode == URING_OP_RECV_ZC || socket_multishot(sqe);
}

static int import_timeout(struct kernel_mm *mm, uint64_t argument, unsigned flags, uint64_t *value)
{
    if (flags & URING_TIMEOUT_IMMEDIATE_ARG) {
        if (argument > INT64_MAX) return -KERNEL_EINVAL;
        *value = argument;
        return 0;
    }
    struct { int64_t sec, nsec; } ts;
    int error = copy_in(mm, &ts, argument, sizeof(ts));
    if (error) return error;
    if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) return -KERNEL_EINVAL;
    *value = (uint64_t)ts.sec > (INT64_MAX - (uint64_t)ts.nsec) / 1000000000 ?
        INT64_MAX : (uint64_t)ts.sec * 1000000000 + ts.nsec;
    return 0;
}

static int prepare_timeout(struct kernel_mm *mm, const struct uring_sqe *sqe, uint64_t *value)
{
    unsigned flags = sqe->op_flags;
    bool multi = flags & URING_TIMEOUT_MULTISHOT;
    if (sqe->length != 1 || (!multi && sqe->offset) || sqe->extra[0] || sqe->extra[1] ||
        (multi && ((flags & URING_TIMEOUT_ABS) || sqe->opcode != URING_OP_TIMEOUT)) ||
        (flags & ~(URING_TIMEOUT_ABS | URING_TIMEOUT_BOOT | URING_TIMEOUT_REAL |
                    URING_TIMEOUT_ETIME_SUCCESS | URING_TIMEOUT_MULTISHOT | URING_TIMEOUT_IMMEDIATE_ARG)) ||
        (flags & (URING_TIMEOUT_BOOT | URING_TIMEOUT_REAL)) ==
            (URING_TIMEOUT_BOOT | URING_TIMEOUT_REAL)) return -KERNEL_EINVAL;
    int error = import_timeout(mm, sqe->address, flags, value);
    if (!error && !(flags & (URING_TIMEOUT_ABS | URING_TIMEOUT_MULTISHOT)))
        *value = kernel_time_monotonic_after(*value);
    return error;
}

static void initialize_timer(struct uring_pending *request, struct kernel_io_uring *ring,
    const struct uring_sqe *sqe, struct uring_overflow *spare, uint64_t deadline)
{
    request->ring = ring;
    request->data = sqe->data;
    request->spare = spare;
    if (sqe->opcode != URING_OP_TIMEOUT && sqe->opcode != URING_OP_LINK_TIMEOUT) return;
    request->multishot_timer = !!(sqe->op_flags & URING_TIMEOUT_MULTISHOT);
    request->repeats = (uint32_t)sqe->offset;
    if (request->multishot_timer) {
        request->interval = deadline;
        deadline = kernel_time_monotonic_after(deadline);
    }
    request->deadline_node.key = deadline;
    request->uses_realtime = !!(sqe->op_flags & URING_TIMEOUT_REAL);
    request->realtime = request->uses_realtime && (sqe->op_flags & URING_TIMEOUT_ABS);
}

/* Return one only if the request and reserved completion were transferred. */
static int defer_sqe(struct kernel_io_uring *ring, struct kernel_mm *mm,
    const struct uring_sqe *sqe, struct kernel_open_file_description **file,
    struct uring_overflow *spare, int64_t *result, const struct uring_sqe *linked,
    struct uring_overflow *linked_spare,struct uring_order *order,struct uring_order *linked_order)
{
    struct kernel_wait_queue *queue = NULL;
    uint32_t events = 0;
    uint64_t deadline = 0, linked_deadline = 0;
    if ((sqe->flags & URING_SKIP_SUCCESS) ||
        ((sqe->flags & (URING_LINK|URING_HARDLINK)) && !linked)) {
        *result = -KERNEL_EOPNOTSUPP;
        return 0;
    }
    if (linked) {
        *result = prepare_timeout(mm, linked, &linked_deadline);
        if (*result) return 0;
    }
    bool socket_work = socket_multishot(sqe), poll_first = false, nowait = false;
    if (socket_work || sqe->opcode == URING_OP_RECV_ZC) {
        if (socket_work) {
            if (!kernel_open_file_socket(*file)) {
                *result = -KERNEL_ENOTSOCK;
                return 0;
            }
            bool accept = sqe->opcode == URING_OP_ACCEPT;
            poll_first = sqe->ioprio & (accept ? URING_ACCEPT_POLL_FIRST : URING_RECV_POLL_FIRST);
            nowait = accept ? (sqe->ioprio & URING_ACCEPT_DONTWAIT) :
                (sqe->op_flags & KERNEL_SOCKET_MSG_DONTWAIT);
            /* POLL_FIRST skips even an immediately available transfer. Linux
             * returns EAGAIN instead of arming poll if NOWAIT forbids retry. */
            if (poll_first && nowait) {
                *result = -KERNEL_EAGAIN;
                return 0;
            }
        }
        events = KERNEL_POLLIN | KERNEL_POLLERR | KERNEL_POLLHUP;
        kernel_open_file_poll(*file, events, &queue);
        if (!queue) { *result = -KERNEL_ENOTSOCK; return 0; }
    } else if (sqe->opcode == URING_OP_POLL_ADD) {
        if (sqe->length || sqe->offset || from_file(*file)) {
            *result = -KERNEL_EINVAL;
            return 0;
        }
        events = sqe->op_flags|KERNEL_POLLERR|KERNEL_POLLHUP;
        *result = kernel_open_file_poll(*file,events,&queue) & events;
        if (*result) return 0;
        if (!queue) {
            *result = -KERNEL_EINVAL;
            return 0;
        }
    } else {
        *result = prepare_timeout(mm, sqe, &deadline);
        if (*result) return 0;
    }
    *result = ensure_worker(ring);
    if (*result) return 0;
    KERNEL_NO_RECLAIM_IO;
    struct uring_pending *pending = NULL;
    size_t bytes = socket_work ? sizeof(struct uring_socket_request) : sizeof(*pending);
    if (kernel_heap_allocate_zeroed(ring->heap,1,bytes,(void **)&pending)) {
        *result = -KERNEL_ENOMEM;
        return 0;
    }
    initialize_timer(pending, ring, sqe, spare, deadline);
    if (linked) {
        struct uring_pending *timer = NULL;
        if (kernel_heap_allocate_zeroed(ring->heap, 1, sizeof(*timer), (void **)&timer)) {
            kernel_heap_release(ring->heap, pending);
            *result = -KERNEL_ENOMEM;
            return 0;
        }
        initialize_timer(timer, ring, linked, linked_spare, linked_deadline);
        timer->peer = pending;
        pending->peer = timer;
    }
    if (socket_work) {
        struct uring_socket_request *op = (void *)pending;
        struct kernel_task *task = kernel_task_current();
        if (kernel_files_acquire(&op->files, &task->files)) {
            kernel_heap_release(ring->heap, pending);
            *result = -KERNEL_EIO;
            return 0;
        }
        op->task = task;
        op->sqe = *sqe;
        op->credentials = kernel_credentials_get(kernel_credentials_current());
        op->try_first = !poll_first;
        op->nowait = nowait;
        pending->socket_work = 1;
        link_socket(task,&op->link,pending);
    }
    pending->file = *file;
    if (queue) pending->events = events;
    pending->zcrx = sqe->opcode == URING_OP_RECV_ZC;
    pending->zcrx_remaining = sqe->length;
    pending->zcrx_bounded = sqe->length != 0;
    if (queue) {
        if (kernel_open_file_kind(*file) == KERNEL_OPEN_FILE_KIND_SIGNALFD) {
            kernel_pid_t tid;
            if (kernel_task_user_tid(kernel_task_current(), &tid) ||
                kernel_task_identity_get_user(tid, &pending->signal_recipient)) {
                if (pending->peer) kernel_heap_release(ring->heap, pending->peer);
                kernel_heap_release(ring->heap, pending);
                *result = -KERNEL_ESRCH;
                return 0;
            }
        }
        kernel_wait_node_init_callback(&pending->watch,poll_wake,pending);
        pending->watch.event_mask = kernel_signal_fd_mask(*file);
        if (socket_work) pending->watch.readiness_mask = events;
        kernel_wait_queue_add(queue,&pending->watch);
    }
    *file = NULL;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        order_transfer_locked(ring,order,&pending->order);
        attach_pending_locked(ring,pending);
        if (pending->peer) {
            order_transfer_locked(ring,linked_order,&pending->peer->order);
            attach_pending_locked(ring,pending->peer);
        }
    }
    wake_queue(&ring->work);
    return 1;
}

static int cancel_pending(struct kernel_io_uring *ring, struct kernel_mm *mm, const struct uring_sqe *sqe)
{
    unsigned flags = sqe->op_flags;
    bool update = sqe->opcode == URING_OP_TIMEOUT_REMOVE && (flags & URING_TIMEOUT_UPDATE);
    if (sqe->length || (!update && (flags || sqe->offset)) ||
        (update && (flags & ~(URING_TIMEOUT_ABS | URING_TIMEOUT_UPDATE | URING_TIMEOUT_IMMEDIATE_ARG))))
        return -KERNEL_EINVAL;
    uint64_t replacement = 0, interval = 0;
    if (update) {
        int error = import_timeout(mm, sqe->offset, flags, &replacement);
        if (error) return error;
        interval = replacement;
        if (!(flags & URING_TIMEOUT_ABS)) replacement = kernel_time_monotonic_after(replacement);
    }
    int result = -KERNEL_ENOENT;
    bool file_work=false;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        struct kernel_avl_node *first = NULL;
        for (struct kernel_avl_node *node = ring->pending_by_data; node;) {
            if (node->key >= sqe->address) { first = node; node = node->left; }
            else node = node->right;
        }
        for (struct kernel_avl_node *node = first; node && node->key == sqe->address;
             node = kernel_avl_next(ring->pending_by_data, node)) {
            struct uring_pending *request = (void *)((char *)node - offsetof(struct uring_pending, data_node));
            if (request->canceled || (request->file_work && sqe->opcode!=URING_OP_ASYNC_CANCEL) ||
                (sqe->opcode == URING_OP_POLL_REMOVE && (!request->file || request->socket_work)) ||
                (sqe->opcode == URING_OP_TIMEOUT_REMOVE && request->file)) continue;
            if (update) {
                if (request->busy) return -KERNEL_EALREADY;
                struct kernel_avl_node **old = &ring->timers[request->realtime];
                *old = kernel_avl_remove_node(*old, &request->deadline_node);
                request->realtime = request->uses_realtime && (flags & URING_TIMEOUT_ABS);
                /* A Linux timeout update clears off, removing the repeat bound. */
                request->repeats = 0;
                request->interval = interval;
                request->deadline_node = (struct kernel_avl_node){.key=replacement, .height=1};
                struct kernel_avl_node **timers = &ring->timers[request->realtime];
                *timers = kernel_avl_insert_node(*timers, &request->deadline_node);
                ring->work_generation++;
            } else {
                if (request->file_work && request->busy) return -KERNEL_EALREADY;
                request->canceled = 1;
                file_work=request->file_work;
                if (file_work) retry_datagram_locked(request);
                else queue_work_locked(request);
            }
            result = 0;
            break;
        }
    }
    if (!result) wake_queue(file_work?&ring->file_ready:&ring->work);
    return result;
}

static struct uring_personality **personality_slot(struct kernel_io_uring *ring, uint16_t id)
{
    struct uring_personality **slot = &ring->personalities;
    while (*slot && (*slot)->id != id) slot = &(*slot)->next;
    return slot;
}
static int register_personality(struct kernel_io_uring *ring)
{
    uint16_t next = ring->next_personality;
    for (unsigned i = 0; i < UINT16_MAX; i++) {
        next++;
        if (!next) next = 1;
        if (*personality_slot(ring,next)) continue;
        struct uring_personality *entry = NULL;
        if (kernel_heap_allocate(ring->heap,sizeof(*entry),(void **)&entry)) return -KERNEL_ENOMEM;
        entry->id = next;
        entry->credentials = kernel_credentials_get(kernel_credentials_current());
        entry->next = ring->personalities;
        ring->personalities = entry;
        ring->next_personality = next;
        return next;
    }
    return -KERNEL_ENOSPC;
}
static int unregister_personality(struct kernel_io_uring *ring, unsigned id)
{
    if (!id || id > UINT16_MAX) return -KERNEL_EINVAL;
    struct uring_personality **slot = personality_slot(ring,(uint16_t)id);
    if (!*slot) return -KERNEL_EINVAL;
    struct uring_personality *entry = *slot;
    *slot = entry->next;
    kernel_credentials_put(entry->credentials);
    kernel_heap_release(ring->heap,entry);
    return 0;
}
struct uring_restriction { uint16_t type; uint8_t value, reserved; uint32_t extra[3]; };
static int register_restrictions(struct kernel_io_uring *ring, struct kernel_mm *mm,
    uint64_t address, unsigned count)
{
    if (!(ring->flags & URING_DISABLED)) return -URING_EBADFD;
    if (ring->restrictions.registers_restricted || ring->restrictions.operations_restricted)
        return -KERNEL_EBUSY;
    if (!address || count > (4 + URING_REGISTER_LIMIT + URING_OP_LIMIT)) return -KERNEL_EINVAL;
    struct uring_restrictions allowed = {0};
    if (!count) allowed.registers_restricted = allowed.operations_restricted = 1;
    for (unsigned i = 0; i < count; i++) {
        struct uring_restriction row;
        int error = copy_in(mm,&row,address+i*sizeof(row),sizeof(row));
        if (error) return error;
        switch (row.type) {
        case 0:
            if (row.value >= URING_REGISTER_LIMIT) return -KERNEL_EINVAL;
            allowed.registers |= UINT64_C(1) << row.value;
            allowed.registers_restricted = 1;
            break;
        case 1:
            if (row.value >= URING_OP_LIMIT) return -KERNEL_EINVAL;
            allowed.operations[row.value / 64] |= UINT64_C(1) << (row.value % 64);
            allowed.operations_restricted = 1;
            break;
        case 2:
            allowed.allowed = row.value;
            allowed.operations_restricted = 1;
            break;
        case 3:
            allowed.required = row.value;
            allowed.operations_restricted = 1;
            break;
        default:
            return -KERNEL_EINVAL;
        }
    }
    ring->restrictions = allowed;
    return 0;
}

struct uring_submission {
    struct uring_sqe sqe;
    struct uring_order order;
    struct kernel_open_file_description *file;
    struct kernel_open_file_description *file_in;
    struct uring_overflow *spare;
    const unsigned char *extension;
    const struct kernel_credentials *credentials;
    struct uring_fixed_buffers *buffers;
    int error;
    bool linked_file, may_wait_for_drain;
};

/* The submission mutex excludes other producers while capturing SQEs.
 * Publish the prefix at each drain so later non-file operations can see
 * it. A previous drain may retire while the next prefix is assembled. */
static void append_orders(struct kernel_io_uring *ring,
    struct uring_submission *entries,unsigned count)
{
    KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
    for (unsigned i=0;i<count;i++) {
        struct uring_order *order=&entries[i].order;
        order->previous=ring->order_tail;
        order->next=NULL;
        order->number=++ring->order_number;
        *order->previous=order;
        ring->order_tail=&order->next;
        if (order->drain && !ring->drain) ring->drain=order;
        entries[i].may_wait_for_drain=ring->drain!=NULL;
    }
}

/* Allocated only for deferred datagrams, in the same block as the vector. */
struct uring_datagram {
    struct kernel_uaccess_iov_snapshot iov;
    struct kernel_fs_paths paths;
    struct uring_file_batch *batch;
    uint64_t deadline;
    bool parked, expired;
    struct kernel_socket_message message;
    struct kernel_socket_send_wait wait;
    struct kernel_wait_node shutdown;
    struct kernel_socket_address destination;
    unsigned char name[108];
};

struct uring_file_item {
    struct uring_pending pending;
    struct uring_sqe sqe;
    struct kernel_uaccess_iov_snapshot *iov;
    const struct kernel_credentials *credentials;
    struct uring_fixed_buffers *buffers;
    int error;
    bool new_spare;
    uint16_t copied;
};

struct uring_file_batch {
    struct uring_file_batch *next;
    struct kernel_heap *heap;
    struct kernel_mm mm;
    struct kernel_file_io_actor actor;
    const struct kernel_credentials *submitter;
    unsigned count, first;
    bool cancel_next, reusable, exit_watch, aborting;
    uint16_t copy_count, copy_bytes;
    struct uring_socket_link link;
    struct uring_file_item items[];
};

static struct uring_file_batch *retired_mm;

int kernel_io_uring_mm_cleanup_pending(void)
{ return __atomic_load_n(&retired_mm,__ATOMIC_ACQUIRE)!=NULL; }

static void queue_mm_cleanup(struct uring_file_batch *batch)
{
    struct uring_file_batch *first=__atomic_load_n(&retired_mm,__ATOMIC_RELAXED);
    do {batch->next=first;} while (!__atomic_compare_exchange_n(&retired_mm,&first,batch,1,
        __ATOMIC_RELEASE,__ATOMIC_RELAXED));
    kernel_scheduler_notify_cleanup();
}

int kernel_io_uring_mm_cleanup(void)
{
    struct uring_file_batch *batch=__atomic_exchange_n(&retired_mm,NULL,__ATOMIC_ACQUIRE);
    int error=0;
    while (batch) {
        struct uring_file_batch *next=batch->next;
        if (kernel_mm_release(&batch->mm)) {
            queue_mm_cleanup(batch);
            error=-KERNEL_EIO;
        } else kernel_heap_release(batch->heap,batch);
        batch=next;
    }
    return error;
}

static void release_file_batch(struct kernel_io_uring *ring,struct uring_file_batch *batch)
{
    if (batch->exit_watch) {
        struct kernel_task *task=batch->actor.task;
        KERNEL_RAW_SCOPE(access,&task->files_access);
        if (batch->link.request) unlink_socket_locked(task,&batch->link);
    }
    if (batch->submitter) kernel_credentials_put(batch->submitter);
    if (batch->actor.pid) kernel_task_identity_put(batch->actor.pid);
    if (batch->actor.tid) kernel_task_identity_put(batch->actor.tid);
    if (batch->actor.task) kernel_task_storage_put(batch->actor.task);
    if (batch->mm.state==KERNEL_MM_LIVE && !kernel_mm_try_release_shared(&batch->mm)) {
        /* Final MM teardown can release a mapping of this very ring. */
        queue_mm_cleanup(batch);
        return;
    }
    /* Keep up to one batch per eight SQ slots, bounded by the same
     * number of items as the spare completion records. No live operand
     * or address-space reference survives recycling. */
    if (ring && batch->reusable) {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        if (ring->idle_items<URING_FILE_SPARES && ring->idle_items+batch->count<=ring->sq_entries) {
            batch->next=ring->idle_batches;
            ring->idle_batches=batch;
            ring->idle_items+=batch->count;
            return;
        }
    }
    kernel_heap_release(batch->heap,batch);
}

static void release_file_vector(struct uring_file_item *item,struct kernel_heap *heap)
{
    if (!item->iov) return;
    if (item->sqe.opcode==URING_OP_SENDMSG) {
        struct uring_datagram *msg=(void *)item->iov;
        kernel_socket_finish_send_wait(&msg->wait);
        kernel_socket_control_release(&msg->message.control);
        kernel_socket_control_release(&msg->message.credentials);
        kernel_fs_paths_release(&msg->paths);
    }
    kernel_uaccess_iov_cleanup(item->iov,heap);
}

static void release_preparing_batch(struct kernel_io_uring *ring,struct uring_file_batch *batch)
{
    if (!batch) return;
    for (unsigned i=0;i<batch->count;i++) {
        struct uring_file_item *item=&batch->items[i];
        release_file_vector(item,ring->heap);
        if (item->new_spare) kernel_heap_release(ring->heap,item->pending.spare);
    }
    release_file_batch(NULL,batch);
}

static bool file_opcode(unsigned opcode)
{
    return opcode==URING_OP_READ || opcode==URING_OP_WRITE ||
        opcode==URING_OP_READV || opcode==URING_OP_WRITEV ||
        opcode==URING_OP_READ_FIXED || opcode==URING_OP_WRITE_FIXED || opcode==URING_OP_FSYNC;
}

static bool worker_opcode(unsigned opcode)
{
    return opcode==URING_OP_NOP || opcode==URING_OP_SENDMSG || file_opcode(opcode);
}

static bool file_operation(const struct uring_submission *entry)
{
    if (entry->sqe.opcode==URING_OP_SENDMSG) {
        if (entry->may_wait_for_drain || (entry->sqe.flags&(URING_ASYNC|URING_DRAIN))) return true;
        if (!entry->file || entry->error || (entry->sqe.op_flags & ~KERNEL_SOCKET_MSG_NOSIGNAL) ||
            (kernel_open_file_flags(entry->file)&KERNEL_FILES_O_NONBLOCK)) return false;
        struct kernel_socket *socket=kernel_open_file_socket(entry->file);
        return socket && kernel_socket_is_unix(socket) && !kernel_socket_is_stream(socket) &&
            !kernel_socket_is_seqpacket(socket);
    }
    return entry->sqe.opcode==URING_OP_NOP || (file_opcode(entry->sqe.opcode) &&
        !(entry->sqe.flags&URING_BUFFER_SELECT) &&
        (entry->error || !entry->file || entry->file->kind==KERNEL_OPEN_FILE_KIND_REGULAR));
}

/* Group independent scalar writes after a miss, or reads explicitly
 * assigned to the worker. Links and drains retain their own boundaries. */
static bool independent_file_work(const struct uring_submission *entry)
{
    const struct uring_sqe *sqe=&entry->sqe;
    return (sqe->opcode==URING_OP_WRITE ||
            (sqe->opcode==URING_OP_READ && (sqe->flags&URING_ASYNC))) &&
        !(sqe->flags&(URING_LINK|URING_HARDLINK|URING_DRAIN|URING_BUFFER_SELECT)) &&
        !entry->may_wait_for_drain && !entry->linked_file && !entry->error &&
        entry->file && entry->file->kind==KERNEL_OPEN_FILE_KIND_REGULAR;
}

static bool file_vector(unsigned opcode)
{
    return opcode==URING_OP_READV || opcode==URING_OP_WRITEV;
}

static int import_file_iov(struct uring_file_item *item,struct uring_file_batch *batch)
{
    unsigned operation=item->sqe.opcode;
    if (item->iov) {
        if (item->sqe.length>1024) return -KERNEL_EINVAL;
        int64_t result=0;
        int status=kernel_uaccess_iov_import(item->iov,batch->heap,&batch->mm,
            item->sqe.address,item->sqe.length,&result);
        return status?-KERNEL_EIO:(int)result;
    }
    if (operation==URING_OP_READ || operation==URING_OP_WRITE) {
        uint64_t count=item->sqe.length;
        if (count>KERNEL_FILES_MAX_RW_COUNT) count=KERNEL_FILES_MAX_RW_COUNT;
        uint64_t address = kernel_user_access_address(item->sqe.address);
        if (kernel_user_range_check(address,count)) return -KERNEL_EFAULT;
        item->sqe.address=address;
        item->sqe.length=(uint32_t)count;
    }
    return 0;
}

static int file_item_result(struct uring_file_item *item,struct uring_file_batch *batch,
    struct kernel_io_uring *ring,struct uring_completion *completion)
{
    const struct uring_sqe *sqe=&item->sqe;
    if (item->error) return item->error;
    if (sqe->opcode==URING_OP_SENDMSG) {
        struct uring_datagram *msg=(struct uring_datagram *)item->iov;
        if (msg->wait.space && !msg->deadline) {
            uint64_t timeout=kernel_socket_send_timeout(kernel_open_file_socket(item->pending.file));
            msg->deadline=timeout ? kernel_time_monotonic_after(timeout) : UINT64_MAX;
        }
        batch->actor.paths=&msg->paths;
        int result=kernel_socket_write_datagram(&item->pending.file,&batch->mm,
            msg->iov.view,msg->iov.count,msg->iov.total,
            KERNEL_SOCKET_MSG_DONTWAIT|KERNEL_SOCKET_MSG_NOSIGNAL,
            msg->destination.family ? &msg->destination : NULL,&msg->message);
        batch->actor.paths=NULL;
        return result;
    }
    if (item->iov || sqe->opcode==URING_OP_READ || sqe->opcode==URING_OP_WRITE) {
        struct kernel_uaccess_iovec scalar={sqe->address,sqe->length};
        const struct kernel_uaccess_iov_snapshot *iov=item->iov;
        return (int)kernel_files_uring_regular_rw(&ring->file_context,&batch->mm,&item->pending.file,
            iov ? iov->view : &scalar, iov ? iov->count : 1, iov ? iov->total : scalar.length,
            (int64_t)sqe->offset,sqe->op_flags,
            sqe->opcode==URING_OP_WRITE || sqe->opcode==URING_OP_WRITEV,
            sqe->flags&URING_ASYNC ? KERNEL_URING_WORKER : KERNEL_URING_RETRY);
    }
    /* For fixed buffers, operand capture keeps the buffer table referenced
     * alongside the real file description. */
    return (int)dispatch_sqe(ring,&ring->file_context,&batch->mm,sqe,&item->pending.file,
        NULL,NULL,item->buffers,completion);
}

static void enqueue_file_batch_locked(struct kernel_io_uring *ring,struct uring_file_batch *batch)
{
    uint64_t order=batch->items[batch->first].pending.order.number;
    struct uring_file_batch *last=ring->last_file_batch;
    if (!last || last->aborting || last->items[last->first].pending.order.number<order) {
        batch->next=NULL;
        if (last) last->next=batch;
        else ring->file_batches=batch;
        ring->last_file_batch=batch;
        return;
    }
    struct uring_file_batch **at=&ring->file_batches;
    while (*at && ((*at)->aborting || (*at)->items[(*at)->first].pending.order.number<order))
        at=&(*at)->next;
    batch->next=*at;
    *at=batch;
}

/* Only a batch whose current item has stopped for space leaves the ready
 * list. Keep its original order number: a drain behind it must still wait. */
static bool retry_datagram_locked(struct uring_pending *request)
{
    struct uring_file_item *item=(void *)request;
    if (request->busy || item->sqe.opcode!=URING_OP_SENDMSG || !item->iov) return false;
    struct uring_datagram *msg=(void *)item->iov;
    if (!msg->parked) return false;
    msg->parked=false;
    struct kernel_io_uring *ring=request->ring;
    ring->blocked_sends=kernel_avl_remove_node(ring->blocked_sends,&request->deadline_node);
    enqueue_file_batch_locked(request->ring,msg->batch);
    return true;
}

/* A ring mapping holds the ring file, which otherwise could wait forever
 * for a poll while its own drain retains the exiting address space. Put
 * canceled batches ahead of drains; only the worker releases operands. */
static void abort_file_batch_locked(struct uring_pending *first)
{
    struct kernel_io_uring *ring=first->ring;
    struct uring_file_batch *batch=(void *)((char *)first - offsetof(struct uring_file_batch,items));
    batch->aborting=true;
    if (batch->first==batch->count) return;
    struct uring_pending *current=&batch->items[batch->first].pending;
    if (current->busy) return;
    retry_datagram_locked(current);
    struct uring_file_batch *previous=NULL;
    for (struct uring_file_batch *at=ring->file_batches;at;at=at->next) {
        if (at==batch) {
            if (previous) {
                previous->next=at->next;
                if (ring->last_file_batch==at) ring->last_file_batch=previous;
                at->next=ring->file_batches;
                ring->file_batches=at;
            }
            break;
        }
        previous=at;
    }
}

static void datagram_wake(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    (void)reason;
    (void)event;
    struct uring_pending *request=node->context;
    struct kernel_io_uring *ring=request->ring;
    kernel_wait_queue_remove(node);
    bool wake;
    {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        /* The receiver may free a slot before the sending worker has
         * returned from admission. In that case the worker retries itself. */
        if (request->busy) request->dirty=1;
        wake=retry_datagram_locked(request);
    }
    if (wake) wake_queue(&ring->file_ready);
}

static void park_datagram(struct uring_file_batch *batch,struct uring_file_item *item)
{
    struct uring_datagram *msg=(void *)item->iov;
    struct kernel_io_uring *ring=item->pending.ring;
    KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
    item->pending.busy=0;
    if (batch->aborting) {
        batch->next=ring->file_batches;
        if (!batch->next) ring->last_file_batch=batch;
        ring->file_batches=batch;
    } else if (item->pending.dirty || item->pending.canceled || ring->stopping) {
        enqueue_file_batch_locked(ring,batch);
    } else {
        msg->parked=true;
        item->pending.deadline_node=(struct kernel_avl_node){.key=msg->deadline,.height=1};
        ring->blocked_sends=kernel_avl_insert_node(ring->blocked_sends,&item->pending.deadline_node);
    }
}

static bool file_worker_waiting(struct kernel_io_uring *ring)
{
    KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
    struct uring_file_batch *batch=ring->file_batches;
    return !ring->stopping && (!batch || (!batch->aborting &&
        order_blocked_locked(ring,&batch->items[batch->first].pending.order)));
}

/* Claim an adjacent, independent prefix together. Only a nonblocking
 * copy may use that claim. Return every untouched request to the cancel
 * set before the first request can wait or resolve a fault. */
static void copy_file_run(struct kernel_io_uring *ring,struct uring_file_batch *batch)
{
    struct uring_file_item *item=batch->items;
    struct kernel_uaccess_iovec iov={item->sqe.address,batch->copy_bytes};
    int64_t copied=kernel_files_uring_regular_rw(&ring->file_context,&batch->mm,
        &item->pending.file,&iov,1,iov.length,(int64_t)item->sqe.offset,
        0,item->sqe.opcode==URING_OP_WRITE,KERNEL_URING_WORKER_RESIDENT);
    unsigned i=0;
    while (i<batch->copy_count && copied>0) {
        item[i].copied=copied<item[i].sqe.length ? copied : item[i].sqe.length;
        copied-=item[i].copied;
        i++;
    }
    if (i<batch->copy_count) {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        for (unsigned j=i ? i : 1;j<batch->copy_count;j++) item[j].pending.busy=0;
    }
    batch->copy_count=0;
}

static bool file_events_active(void)
{
#if defined(__riscv) || defined(__aarch64__) || defined(__loongarch__)
    return __atomic_load_n(&kernel_vfs_notify_active_instances,__ATOMIC_ACQUIRE)!=0;
#else
    return true;
#endif
}

static void file_worker(void *context)
{
    struct kernel_io_uring *ring=context;
    struct uring_file_batch *batch=NULL;
    struct uring_file_item *item=NULL;
    bool canceled=false;
    for (;;) {
        uint64_t deadline=0;
        if (!item) {
            KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
            if (ring->blocked_sends) {
                struct kernel_avl_node *first=kernel_avl_first(ring->blocked_sends);
                if (ring->stopping || (first->key!=UINT64_MAX &&
                    kernel_time_deadline_from_monotonic(first->key,&deadline)==KERNEL_TIME_STATUS_DEADLINE_PASSED)) {
                    struct uring_pending *pending=timer_from_node(first);
                    struct uring_file_item *expired=(void *)pending;
                    ((struct uring_datagram *)expired->iov)->expired=true;
                    if (!retry_datagram_locked(pending)) __builtin_trap();
                }
            }
            batch=ring->file_batches;
            if (!batch && ring->stopping) return;
            if (batch) {
                item=&batch->items[batch->first];
                canceled=ring->stopping || batch->aborting || item->pending.canceled || batch->cancel_next;
                if (!ring->stopping && !batch->aborting && order_blocked_locked(ring,&item->pending.order))
                    item=NULL;
                if (item) {
                    ring->file_batches=batch->next;
                    if (!ring->file_batches) ring->last_file_batch=NULL;
                    item->pending.busy=1;
                    if (canceled || item->error || (batch->copy_count && file_events_active()))
                        batch->copy_count=0;
                    for (unsigned j=1;j<batch->copy_count;j++) {
                        if (item[j].pending.canceled || item[j].error) {
                            batch->copy_count=0;
                            break;
                        }
                    }
                    for (unsigned j=1;j<batch->copy_count;j++) item[j].pending.busy=1;
                }
            }
        }
        if (!item) {
            enum kernel_wait_wake_reason reason;
            if (KERNEL_WAIT_RECHECK(&ring->file_ready,deadline,0,&reason,file_worker_waiting(ring)))
                __builtin_trap();
            continue;
        }
        struct uring_completion completion={.data=item->sqe.data};
        int result=item->copied;
        if (item->sqe.opcode==URING_OP_SENDMSG && item->iov) {
            struct uring_datagram *msg=(void *)item->iov;
            if (msg->wait.peer) {
                kernel_socket_finish_send_wait(&msg->wait);
                KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
                item->pending.dirty=0;
                canceled |= item->pending.canceled || ring->stopping || batch->aborting;
                if (!canceled && (msg->expired || (msg->deadline!=UINT64_MAX &&
                    kernel_time_monotonic_ns()>=msg->deadline))) result=-KERNEL_EAGAIN;
            }
        }
        if (!result && canceled) result=-KERNEL_ECANCELED;
        if (!result) {
            const struct kernel_credentials *old=kernel_credentials_override(
                item->credentials ? item->credentials : batch->submitter);
            struct kernel_io_context *io=kernel_io_context_current();
            io->file_actor=&batch->actor;
            io->account_task=batch->actor.task;
            if (batch->copy_count) copy_file_run(ring,batch);
            result=item->copied ? item->copied : file_item_result(item,batch,ring,&completion);
            if (result==-KERNEL_ERESTARTSYS && __atomic_load_n(&ring->stopping,__ATOMIC_ACQUIRE))
                result=-KERNEL_ECANCELED;
            io->account_task=NULL;
            io->file_actor=NULL;
            kernel_credentials_override(old);
        }
        if (result==-KERNEL_EAGAIN && item->sqe.opcode==URING_OP_SENDMSG && item->iov &&
            ((struct uring_datagram *)item->iov)->wait.peer) {
            park_datagram(batch,item);
            item=NULL;
            continue;
        }
        if (item->credentials) kernel_credentials_put(item->credentials);
        unsigned opcode=item->sqe.opcode;
        bool short_io=result>=0 && (item->iov ? (uint64_t)result<item->iov->total :
            (opcode==URING_OP_READ || opcode==URING_OP_WRITE ||
             opcode==URING_OP_READ_FIXED || opcode==URING_OP_WRITE_FIXED) &&
                (uint32_t)result<item->sqe.length);
        release_file_vector(item,ring->heap);
        put_buffers(item->buffers);
        retire_operand(ring,&item->pending.file);
        batch->cancel_next=!!(item->sqe.flags&(URING_LINK|URING_HARDLINK)) &&
            (batch->cancel_next || item->error ||
             ((item->sqe.flags&URING_LINK) && (result<0 || short_io)));
        completion.result=result;
        bool publish=!(item->sqe.flags&URING_SKIP_SUCCESS) || result<0;
        struct uring_overflow *spare;
        bool more, wake_waiters;
        {
            /* Cancellation, order and publication use the same lock. The
             * only consumer of file_ready is this worker, already running. */
            KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
            detach_pending_locked(&item->pending);
            ring->file_pending--;
            spare = publish_completion_locked(ring, publish ? &completion : NULL,
                item->pending.spare, true);
            if (spare && ring->spare_count<URING_FILE_SPARES && ring->spare_count<ring->sq_entries) {
                spare->next=ring->file_spares;
                ring->file_spares=spare;
                ring->spare_count++;
                spare=NULL;
            }
            order_remove_locked(ring, &item->pending.order);
            wake_waiters = ring->overflow || (int32_t)(ring->cq_tail - ring->wait_tail)>=0;
            more = ++batch->first < batch->count;
            item=NULL;
            if (more) {
                /* Claim only the next item. Concurrent submits can insert
                 * an older batch while this one is outside the lock. */
                struct uring_file_item *next=&batch->items[batch->first];
                struct uring_file_batch *head=ring->file_batches;
                if (batch->aborting || ((!head || (!head->aborting &&
                    head->items[head->first].pending.order.number>next->pending.order.number)) &&
                    (ring->stopping || !order_blocked_locked(ring,&next->pending.order)))) {
                    item=next;
                    canceled=ring->stopping || batch->aborting || next->pending.canceled || batch->cancel_next;
                    next->pending.busy=1;
                } else enqueue_file_batch_locked(ring,batch);
            }
        }
        if (spare) kernel_heap_release(ring->heap, spare);
        notify_batch(ring,publish,true,wake_waiters);
        if (!more) release_file_batch(ring,batch);
    }
}

static int ensure_file_worker(struct kernel_io_uring *ring)
{
    if (__atomic_load_n(&ring->file_worker_state,__ATOMIC_ACQUIRE)==2) return 0;
    unsigned idle=0;
    if (!__atomic_compare_exchange_n(&ring->file_worker_state,&idle,1,0,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -KERNEL_EAGAIN;
    if (kernel_files_create(&ring->file_context,ring->heap)) {
        __atomic_store_n(&ring->file_worker_state,0,__ATOMIC_RELEASE);
        return -KERNEL_ENOMEM;
    }
#if BOAROS_MAX_CPUS > 1
    unsigned cpu=kernel_cpu_current()->logical_id;
#endif
    KERNEL_SERVICE_SCOPE(service);
#if BOAROS_MAX_CPUS > 1
    int status=kernel_thread_create_joinable_worker(file_worker,ring,&ring->file_worker,cpu);
#else
    int status=kernel_thread_create_joinable(file_worker,ring,&ring->file_worker);
#endif
    if (status) {
        if (kernel_files_release(&ring->file_context)) __builtin_trap();
        ring->file_context=(struct kernel_files){0};
    }
    __atomic_store_n(&ring->file_worker_state,status?0:2,__ATOMIC_RELEASE);
    return status ? -KERNEL_EAGAIN : 0;
}

static int stop_file_worker(struct kernel_io_uring *ring)
{
    if (ring->file_worker_state==2) {
        {
            KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
            __atomic_store_n(&ring->stopping,1,__ATOMIC_RELEASE);
        }
        wake_queue(&ring->file_ready);
        wake_queue(&ring->work);
        kernel_thread_interrupt_joinable_wait(&ring->file_worker);
        KERNEL_SERVICE_SCOPE(service);
        kernel_thread_join(&ring->file_worker);
        ring->file_worker_state=3;
    }
    if (ring->file_worker_state==3) {
        while (ring->idle_batches) {
            struct uring_file_batch *batch=ring->idle_batches;
            ring->idle_batches=batch->next;
            kernel_heap_release(ring->heap,batch);
        }
        if (kernel_files_release(&ring->file_context)) return -KERNEL_EIO;
        ring->file_worker_state=0;
    }
    return 0;
}

/* Independent positional requests can share a fault-free resident copy.
 * An observable access, a different open file or a drain ends the run.
 * Larger worker copies must split exactly between requests. */
static size_t resident_run(const struct uring_submission *entry,unsigned available,
    uint64_t address,bool worker,unsigned *items)
{
    const struct uring_sqe *sqe=&entry->sqe;
    size_t length=sqe->length;
    *items=1;
    if (available<2 || (sqe->flags&~URING_ASYNC) ||
        entry->error || entry->credentials || entry->linked_file || entry->may_wait_for_drain ||
        !entry->file || sqe->op_flags || !length ||
        (int64_t)sqe->offset<0 || entry->file->file.notify_access_perm ||
        file_events_active()) return length;
    size_t limit=BOAROS_PAGE_SIZE-(sqe->offset&BOAROS_PAGE_MASK);
    size_t span=BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK);
    if (limit>span) limit=span;
    const size_t step=KERNEL_PAGE_CACHE_WORKER_COPY;
    if (limit>step) limit=step;
#if BOAROS_MAX_CPUS > 1
    /* The worker may cross a page boundary only between complete items.
     * A miss in the next window leaves every later item cancelable. */
    bool stepped=worker && length<=step && !(length&(length-1)) &&
        !((sqe->offset|address)&(step-1));
    if (stepped) limit=URING_FILE_BATCH*step;
#if defined(__riscv)
    /* Aligned reads can use the existing all-or-nothing page-vector
     * operation. A miss returns to the original single submission. */
    if (!worker && sqe->opcode==URING_OP_READ &&
        !((address|sqe->offset|length)&BOAROS_PAGE_MASK) &&
        !kernel_user_range_check(address,URING_FILE_BATCH*BOAROS_PAGE_SIZE)) {
        stepped=true;
        limit=URING_FILE_BATCH*BOAROS_PAGE_SIZE;
    }
#endif
#else
    (void)worker;
    bool stepped=false;
    /* A subpage write holds interrupts off through the resident copy. */
    if (sqe->opcode==URING_OP_WRITE && limit>1024) limit=1024;
#endif
    if (limit>INT64_MAX-sqe->offset) return length;
    for (unsigned j=1;j<available && j<URING_FILE_BATCH && length<limit;j++) {
        const struct uring_submission *next=entry+j;
        if (next->sqe.opcode!=sqe->opcode || next->file!=entry->file ||
            next->sqe.flags!=sqe->flags || next->sqe.op_flags || next->error || next->credentials ||
            next->linked_file || next->may_wait_for_drain ||
            next->sqe.offset!=sqe->offset+length || next->sqe.address!=sqe->address+length ||
            !next->sqe.length || (stepped && next->sqe.length!=sqe->length) ||
            next->sqe.length>limit-length) break;
        length+=next->sqe.length;
        (*items)++;
    }
    return length;
}

/* A fully copied, independent run has no links, drains or skipped results.
 * Only publish together if every request already owns a completion slot.
 * Drop the file references before taking the completion lock. */
static bool complete_resident_run(struct kernel_io_uring *ring,struct kernel_files *files,
    struct uring_submission *entries,unsigned count)
{
    for (unsigned i=0;i<count;i++)
        if (entries[i].spare) return false;
    for (unsigned i=0;i<count;i++)
        if (put_file(files,&entries[i].file)) entries[i].error=-KERNEL_EIO;
    bool wake=false;
    {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        ring->cq_reserved-=count;
        for (unsigned i=0;i<count;i++) {
            struct uring_submission *entry=&entries[i];
            struct uring_completion cqe={.data=entry->sqe.data,
                .result=entry->error ? entry->error : (int32_t)entry->sqe.length};
            publish_locked(ring,&cqe);
            wake|=order_remove_locked(ring,&entry->order);
        }
        __atomic_store_n(&ring->shared->cq_tail,ring->cq_tail,__ATOMIC_RELEASE);
    }
    if (wake) wake_queue(&ring->file_ready);
    return true;
}

static int queue_file_batch(struct kernel_io_uring *ring,struct kernel_io_uring_call *call,
    struct kernel_mm *mm,struct uring_submission *entries,unsigned count,
    const struct kernel_uaccess_iov_snapshot *ready_iov)
{
    int error=ensure_file_worker(ring);
    if (error) return error;
    struct uring_file_batch *batch=NULL;
    /* Scalar operands already fit in the SQE. Only vectors need a
     * snapshot, stored after the items in this same allocation. */
    size_t bytes=sizeof(*batch)+count*sizeof(*batch->items);
    for (unsigned i=0;i<count;i++) {
        if (file_vector(entries[i].sqe.opcode)) bytes+=sizeof(struct kernel_uaccess_iov_snapshot);
        else if (entries[i].sqe.opcode==URING_OP_SENDMSG) bytes+=sizeof(struct uring_datagram);
    }
    bool reusable=count==URING_FILE_BATCH && bytes==sizeof(*batch)+URING_FILE_BATCH*sizeof(*batch->items);
    if (reusable) {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        batch=ring->idle_batches;
        if (batch) {
            ring->idle_batches=batch->next;
            ring->idle_items-=count;
        }
    }
    if (batch) memset(batch,0,bytes);
    else if (kernel_heap_allocate_zeroed(ring->heap,1,bytes,(void **)&batch)) return -KERNEL_ENOMEM;
    batch->reusable=reusable;
    unsigned char *vectors=(void *)(batch->items+count);
    batch->heap=ring->heap;
    batch->count=count;
    call->preparing_batch=batch;
    if (kernel_mm_acquire(&batch->mm,mm)) {
        error=-KERNEL_EIO;
        goto Fail;
    }
    batch->actor=(struct kernel_file_io_actor){
        .task=kernel_task_current(),.fsize_limit=kernel_task_current_fsize_limit(),.stopping=&ring->stopping};
    kernel_task_identity_get_current_pair(&batch->actor.pid,&batch->actor.tid);
    kernel_task_storage_get(batch->actor.task);
    /* Workers must give back their CQ reservations before a potentially
     * blocking operation. Retain unused overflow records for the next run. */
    if (count<=URING_FILE_BATCH) {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        for (unsigned i=0;ring->file_spares && i<count;i++) {
            if (entries[i].spare) continue;
            struct uring_file_item *item=&batch->items[i];
            item->pending.spare=ring->file_spares;
            item->new_spare=true;
            ring->file_spares=ring->file_spares->next;
            ring->spare_count--;
        }
    }
    bool overflow=false;
    for (unsigned i=0;i<count;i++) {
        struct uring_submission *entry=&entries[i];
        struct uring_file_item *item=&batch->items[i];
        item->sqe=entry->sqe;
        batch->exit_watch |= entry->may_wait_for_drain;
        item->pending.ring=ring;
        item->pending.file_work=1;
        item->pending.data=entry->sqe.data;
        if (!entry->spare && !item->new_spare) {
            error=completion_reserve_overflow(ring,&item->pending.spare);
            if (error) goto Fail;
            item->new_spare=true;
        }
        if (!entry->error && entry->linked_file && !entry->file) {
            KERNEL_LOCK_SCOPE(submission);
            kernel_mutex_lock(&ring->submit_lock,&submission);
            entry->error=pin_operands(ring,call->files,&entry->sqe,&entry->file,&entry->file_in);
        }
        item->error=entry->error;
        if (!item->error && !file_operation(entry)) item->error=-KERNEL_EOPNOTSUPP;
        if (!item->error && item->sqe.opcode==URING_OP_SENDMSG) {
            struct uring_datagram *msg=(void *)vectors;
            vectors+=sizeof(*msg);
            item->iov=&msg->iov;
            msg->batch=batch;
            msg->message.deferred=&msg->wait;
            if (entry->credentials) {
                call->saved_credentials=kernel_credentials_override(entry->credentials);
                call->overridden=true;
            }
            item->error=kernel_io_uring_import_datagram(call->files,mm,&item->sqe,
                entry->file,item->iov,&msg->destination,msg->name,&msg->message);
            if (entry->credentials) {
                kernel_credentials_override(call->saved_credentials);
                call->overridden=false;
            }
            if (!item->error && !(item->sqe.op_flags & KERNEL_SOCKET_MSG_DONTWAIT) &&
                !(kernel_open_file_flags(entry->file)&KERNEL_FILES_O_NONBLOCK)) {
                msg->wait.space=&item->pending.watch;
                msg->wait.shutdown=&msg->shutdown;
                kernel_wait_node_init_callback(msg->wait.space,datagram_wake,&item->pending);
                kernel_wait_node_init_callback(msg->wait.shutdown,datagram_wake,&item->pending);
                batch->exit_watch=true;
            }
            if (!item->error && msg->destination.family && msg->name[0]) {
                const struct kernel_fs_context *fs;
                if (kernel_task_fs_context_borrow(batch->actor.task,&fs))
                    item->error=-KERNEL_EIO;
                else msg->paths=kernel_fs_context_snapshot(fs);
            }
        } else if (!item->error) {
            if (file_vector(item->sqe.opcode)) {
                item->iov=(void *)vectors;
                vectors+=sizeof(*item->iov);
            }
            if (!i && ready_iov) {
                item->iov->view=item->iov->local;
                item->iov->count=ready_iov->count;
                item->iov->total=ready_iov->total;
                memcpy(item->iov->local,ready_iov->local,ready_iov->count*sizeof(ready_iov->local[0]));
            } else item->error=import_file_iov(item,batch);
        }
        item->credentials=entry->credentials;
        if (!item->credentials && !batch->submitter)
            batch->submitter=kernel_credentials_get(kernel_credentials_current());
    }
    if (count>1 && count<=URING_FILE_BATCH &&
        (entries->sqe.opcode==URING_OP_READ || entries->sqe.opcode==URING_OP_WRITE) &&
        entries->sqe.flags==URING_ASYNC) {
        unsigned n;
        size_t length=resident_run(entries,count,batch->items[0].sqe.address,true,&n);
        if (n>1) {
            batch->copy_count=n;
            batch->copy_bytes=(uint16_t)length;
        }
    }
    if (batch->exit_watch) link_socket(batch->actor.task,&batch->link,&batch->items[0].pending);
    {
        KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
        if (count>ring->sq_entries-ring->file_pending) error=-KERNEL_EAGAIN;
        if (!error) {
            for (unsigned i=0;i<count;i++) {
                struct uring_submission *entry=&entries[i];
                struct uring_file_item *item=&batch->items[i];
                item->pending.file=entry->file;
                entry->file=NULL;
                item->buffers=entry->buffers;
                entry->buffers=NULL;
                entry->credentials=NULL;
                if (item->new_spare) {
                    ring->cq_reserved--;
                    overflow |= ring->overflow!=NULL;
                }
                else item->pending.spare=entry->spare;
                order_transfer_locked(ring,&entry->order,&item->pending.order);
                attach_pending_locked(ring,&item->pending);
            }
            ring->file_pending+=count;
            enqueue_file_batch_locked(ring,batch);
            call->preparing_batch=NULL;
            call->first+=count;
        }
    }
    if (!error) {
        if (overflow) wake_queue(&ring->completions);
        wake_queue(&ring->file_ready);
        return 0;
    }
Fail:
    call->preparing_batch=NULL;
    release_preparing_batch(ring,batch);
    return error;
}

int kernel_io_uring_abort(struct kernel_task *task)
{
    struct kernel_io_uring_call *call = task->io_uring_call;
    if (!call) return 0;
    if (call->preparing_fd) kernel_files_cancel_reservation(call->preparing_fd);
    if (call->preparing_file) kernel_heap_release(call->files->heap, call->preparing_file);
    if (call->preparing_ring) {
        struct kernel_io_uring *prepared = call->preparing_ring;
        release_pages(prepared);
        kernel_heap_release(prepared->heap, prepared);
    }
    call->preparing_fd = NULL;
    call->preparing_file = NULL;
    call->preparing_ring = NULL;
    struct kernel_io_uring *ring = call->ring;
    release_preparing_batch(ring,call->preparing_batch);
    call->preparing_batch=NULL;
    completion_unstage(ring, call);
    if (call->overridden) {
        task->credentials_override = call->saved_credentials;
        call->overridden = false;
    }
    while (call->first < call->submitted) {
        struct uring_submission *entry = &call->batch[call->first];
        if (put_file(call->files, &entry->file)) return -KERNEL_EIO;
        if (put_file(call->files, &entry->file_in)) return -KERNEL_EIO;
        if (entry->credentials) kernel_credentials_put(entry->credentials);
        put_buffers(entry->buffers);
        struct uring_completion canceled = {.data=entry->sqe.data, .result=-KERNEL_ECANCELED};
        complete_sqe(ring, &canceled, entry->spare, CQ_SUBMITTER,&entry->order);
        call->first++;
    }
    if (call->allocated) kernel_heap_release(ring->heap, call->batch);
    call->allocated = false;
    if (ring && call->submitted) {
        wake_queue(&ring->ready);
        wake_queue(&ring->completions);
    }
    call->submitted = call->first = 0;
    if (kernel_io_uring_zcrx_release(&call->preparing_zcrx)) return -KERNEL_EIO;
    put_buffers(call->preparing_buffers);
    call->preparing_buffers = NULL;
    if (put_file(call->files, &call->file)) return -KERNEL_EIO;
    task->io_uring_call = NULL;
    return 0;
}

static const struct uring_sqe *sqe_at(const struct kernel_io_uring *ring)
{
    unsigned index = ring->sq_head & (ring->sq_entries - 1U);
    if (!(ring->flags & URING_NO_SQARRAY)) {
        uint32_t *slot = page_address(ring, 0, ring->sq_array + index * sizeof(*slot));
        index = __atomic_load_n(slot, __ATOMIC_RELAXED);
        if (index >= ring->sq_entries) return NULL;
    }
    return page_address(ring, ring->ring_pages, index * ring->sqe_size);
}

/* The submission mutex serializes producers. Its metadata guard also
 * protects the completion ring, so a bounded immediate prefix can publish
 * under the same acquisition. Drop the raw guard at least every 16 entries. */
static unsigned submit_nops(struct kernel_io_uring *ring, unsigned count, unsigned *ready,
    struct kernel_raw_guard *guard)
{
    unsigned completed = 0;
    if (ring->restrictions.operations_restricted) return 0;
    while (completed < count && !ring->overflow && !ring->drain) {
        unsigned space = ring->cq_entries - cq_ready(ring) - ring->cq_reserved;
        if (space > count - completed) space = count - completed;
        if (space > 16) space = 16;
        unsigned i = 0;
        for (; i < space; i++) {
            const struct uring_sqe *user = sqe_at(ring);
            if (!user || __atomic_load_n(&user->opcode, __ATOMIC_RELAXED) != URING_OP_NOP ||
                __atomic_load_n(&user->flags, __ATOMIC_RELAXED) ||
                __atomic_load_n(&user->op_flags, __ATOMIC_RELAXED) ||
                __atomic_load_n(&user->ioprio, __ATOMIC_RELAXED) ||
                __atomic_load_n(&user->buffer, __ATOMIC_RELAXED) ||
                __atomic_load_n(&user->personality, __ATOMIC_RELAXED) ||
                __atomic_load_n(&user->file_index, __ATOMIC_RELAXED)) break;
            struct uring_completion cqe = {.data = __atomic_load_n(&user->data, __ATOMIC_RELAXED)};
            publish_locked(ring,&cqe);
            ring->sq_head++;
        }
        if (!i) break;
        completed += i;
        __atomic_store_n(&ring->shared->cq_tail, ring->cq_tail, __ATOMIC_RELEASE);
        *ready = cq_ready(ring);
        if (i < space || completed == count) break;
        kernel_raw_lock_release(guard);
        kernel_raw_lock_acquire(&ring->cq_lock,guard);
    }
    return completed;
}

#if BOAROS_MAX_CPUS == 1 || defined(__riscv)
static bool capture_ready_readv(struct kernel_mm *mm,const struct uring_sqe *sqe,
    struct kernel_uaccess_iov_snapshot *snapshot,int64_t *error)
{
    unsigned count=sqe->length;
    if (count>sizeof(snapshot->local)/sizeof(snapshot->local[0])) return false;
    size_t remaining=count*sizeof(snapshot->local[0]);
    uint64_t address=kernel_user_access_address(sqe->address);
    if (remaining && kernel_user_range_check(address,remaining)) return false;
#if BOAROS_MAX_CPUS > 1
    if (remaining && kernel_copy_from_user_nofault(mm,snapshot->local,address,remaining)!=remaining)
        return false;
#else
    {
        KERNEL_IRQ_SCOPE(irq);
        unsigned char *output=(unsigned char *)snapshot->local;
        while (remaining) {
            size_t part=BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK);
            if (part>remaining) part=remaining;
            const void *source=kernel_mm_ready_cache_address(mm,address,KERNEL_MM_READ,UINT64_MAX);
            if (!source) return false;
            memcpy(output,source,part);
            output+=part;
            address+=part;
            remaining-=part;
        }
    }
#endif
    snapshot->view=snapshot->local;
    snapshot->count=count;
    snapshot->total=0;
    *error=kernel_uaccess_iov_validate(snapshot,snapshot->local,count);
    return true;
}
#endif

static int submit(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, unsigned requested, unsigned *ready, struct kernel_io_uring_call *call)
{
    struct uring_submission inline_batch[1];
    struct uring_submission *batch = inline_batch;
    unsigned fast = 0, submitted = 0;
    int resource_error = 0;
    {
        KERNEL_LOCK_SCOPE(submission);
        struct kernel_raw_guard metadata = {0};
#if BOAROS_COST_DIAGNOSTICS
        kernel_mutex_lock(&ring->submit_lock, &submission);
        kernel_raw_lock_acquire(&ring->cq_lock, &metadata);
#else
        kernel_mutex_lock_metadata(&ring->submit_lock, &submission, &metadata);
#endif
        uint32_t pending = __atomic_load_n(&ring->shared->sq_tail, __ATOMIC_ACQUIRE) - ring->sq_head;
        if (pending > ring->sq_entries) pending = ring->sq_entries;
        if (pending > requested) pending = requested;
        fast = submit_nops(ring,pending,ready,&metadata);
        pending -= fast;
        if (pending) *ready = 0;
        if (fast && !pending) {
            __atomic_store_n(&ring->shared->sq_head, ring->sq_head, __ATOMIC_RELEASE);
#if !BOAROS_COST_DIAGNOSTICS
            (void)kernel_mutex_try_release_metadata(&submission, &metadata);
#endif
            kernel_raw_lock_release(&metadata);
            kernel_lock_scope_release(&submission);
            notify_batch(ring, 1, false, true);
            return (int)fast;
        }
        kernel_raw_lock_release(&metadata);
        bool wide = ring->sqe_size == 128;
        if (pending && (wide || pending > sizeof(inline_batch) / sizeof(inline_batch[0])) &&
            kernel_heap_allocate(ring->heap, pending * (sizeof(*batch) + (wide ? 64 : 0)),
                (void **)&batch)) {
            resource_error = -KERNEL_EAGAIN;
            pending = 0;
            batch = inline_batch;
        }
        call->batch = batch;
        call->allocated = batch != inline_batch;
        unsigned char *wide_entries = (unsigned char *)(batch + pending);
        bool linked = false;
        unsigned ordered_prefix=0;
        for (; submitted < pending; submitted++) {
            const unsigned char *slot = (const unsigned char *)sqe_at(ring);
            if (!slot) {
                ring->sq_head++;
                __atomic_store_n(&ring->shared->sq_dropped, ++ring->dropped, __ATOMIC_RELAXED);
                break;
            }
            struct uring_submission *entry = &batch[submitted];
            entry->file = NULL;
            entry->file_in = NULL;
            entry->spare = NULL;
            entry->credentials = NULL;
            entry->buffers = NULL;
            memcpy(&entry->sqe, slot, sizeof(entry->sqe));
            if (!worker_opcode(entry->sqe.opcode)) {
                KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
                if (ring->drain) {
                    resource_error=-KERNEL_EAGAIN;
                    break;
                }
            }
            bool deferred=is_deferred(&entry->sqe) || entry->sqe.opcode==URING_OP_LINK_TIMEOUT;
            if (deferred)
                completion_unstage(ring, call);
            else if (!call->staged_completions)
                completion_stage(ring, call, pending-submitted);
            if (!deferred && call->staged_completions)
                call->staged_completions--;
            else resource_error=completion_reserve_overflow(ring, &entry->spare);
            if (resource_error) break;
            entry->extension = NULL;
            if (wide && entry->sqe.opcode == URING_OP_URING_CMD) {
                unsigned char *extension = wide_entries + submitted * 64;
                memcpy(extension, slot + sizeof(entry->sqe), 64);
                entry->extension = extension;
            }
            ring->sq_head++;
            call->submitted++;
            entry->error = validate_sqe(ring, &entry->sqe);
            if (!entry->error && (entry->sqe.flags&URING_SKIP_SUCCESS))
                ring->drain_disabled=true;
            if (!entry->error && (entry->sqe.flags&URING_DRAIN) && ring->drain_disabled)
                entry->error=-KERNEL_EOPNOTSUPP;
            if (!entry->error && (entry->sqe.flags&(URING_ASYNC|URING_DRAIN)) &&
                !worker_opcode(entry->sqe.opcode) &&
                ((entry->sqe.flags & URING_DRAIN) || !socket_multishot(&entry->sqe)))
                entry->error=-KERNEL_EOPNOTSUPP;
            entry->order.previous=NULL;
            entry->order.drain=(entry->sqe.flags & URING_DRAIN) && !entry->error;
            unsigned span=submitted+1-ordered_prefix;
            if (entry->order.drain || span==URING_ORDER_BATCH) {
                append_orders(ring,batch+ordered_prefix,span);
                ordered_prefix=submitted+1;
            }
            if (!entry->error && entry->sqe.personality) {
                struct uring_personality *personality = *personality_slot(ring,entry->sqe.personality);
                if (!personality) entry->error = -KERNEL_EINVAL;
                else entry->credentials = kernel_credentials_get(personality->credentials);
            }
            entry->linked_file = linked && needs_file(entry->sqe.opcode);
            linked = (entry->sqe.flags & (URING_LINK | URING_HARDLINK)) != 0;
            if (!entry->error && !entry->linked_file && needs_file(entry->sqe.opcode))
                entry->error = pin_operands(ring, files, &entry->sqe, &entry->file, &entry->file_in);
            if (!entry->error && (entry->sqe.opcode == URING_OP_READ_FIXED ||
                    entry->sqe.opcode == URING_OP_WRITE_FIXED)) {
                struct uring_fixed_buffers *table = ring->fixed_buffers;
                const struct uring_fixed_buffer *buffer = table && entry->sqe.buffer < table->count ?
                    table->slots[entry->sqe.buffer] : NULL;
                uint64_t address = entry->sqe.address;
                if (!buffer || address < buffer->address ||
                    address - buffer->address > buffer->length ||
                    entry->sqe.length > buffer->length - (address - buffer->address))
                    entry->error = -KERNEL_EFAULT;
                else {
                    __atomic_fetch_add(&table->references, 1, __ATOMIC_RELAXED);
                    entry->buffers = table;
                }
            }
            if (entry->error && !(ring->flags & URING_SUBMIT_ALL) &&
                !(entry->sqe.flags & (URING_LINK|URING_HARDLINK))) {
                submitted++;
                break;
            }
        }
        if (submitted>ordered_prefix)
            append_orders(ring,batch+ordered_prefix,submitted-ordered_prefix);
        completion_unstage(ring, call);
        __atomic_store_n(&ring->shared->sq_head, ring->sq_head, __ATOMIC_RELEASE);
    }
    int events = fast != 0, cancel_next = 0;
    size_t copied_prefix=0;
    for (unsigned i = 0; i < submitted; i++) {
        struct uring_submission *entry = &batch[i];
        bool gated = false;
        if (entry->may_wait_for_drain) {
            KERNEL_RAW_SCOPE(guard,&ring->cq_lock);
            gated=order_blocked_locked(ring,&entry->order);
        }
        bool ordered=gated || ((entry->sqe.flags&(URING_ASYNC|URING_DRAIN)) &&
            !socket_multishot(&entry->sqe));
        bool file_io=file_opcode(entry->sqe.opcode);
        bool eligible=file_operation(entry);
        unsigned chain=1;
        while (i+chain<submitted &&
               (batch[i+chain-1].sqe.flags&(URING_LINK|URING_HARDLINK))) {
            if (!file_operation(&batch[i+chain])) {eligible=false;break;}
            chain++;
        }
        int64_t inline_result=-KERNEL_EAGAIN;
        bool inline_io=file_io && eligible && chain==1 && !ordered && !entry->error &&
            !cancel_next && !entry->credentials && !entry->linked_file;
        const struct kernel_uaccess_iov_snapshot *ready_iov=NULL;
#if BOAROS_MAX_CPUS == 1 || defined(__riscv)
        struct kernel_uaccess_iov_snapshot snapshot;
        if (inline_io && entry->sqe.opcode==URING_OP_READV && !entry->sqe.op_flags &&
            !(entry->sqe.flags&(URING_LINK|URING_HARDLINK)) &&
            capture_ready_readv(mm,&entry->sqe,&snapshot,&inline_result)) {
            if (!inline_result) {
                ready_iov=&snapshot;
                inline_result=kernel_files_uring_regular_rw(files,mm,&entry->file,snapshot.view,
                    snapshot.count,snapshot.total,(int64_t)entry->sqe.offset,0,false,KERNEL_URING_INLINE);
            }
        }
#endif
        /* Ready datagrams still complete on the submitting thread. Only
         * backpressure, explicit async dispatch or ordering needs a worker. */
        if (entry->sqe.opcode==URING_OP_SENDMSG && eligible && !ordered && chain==1 &&
            !cancel_next && !entry->error && !entry->credentials && !entry->linked_file)
            inline_result=kernel_io_uring_socket_execute(files,mm,&entry->sqe,&entry->file);
        bool plain_write=entry->sqe.opcode==URING_OP_WRITE && !entry->sqe.op_flags &&
            !(entry->sqe.flags&(URING_LINK|URING_HARDLINK));
        if (copied_prefix) {
            inline_result=copied_prefix<entry->sqe.length ? copied_prefix : entry->sqe.length;
            copied_prefix-=(size_t)inline_result;
        } else if (inline_io && (entry->sqe.opcode==URING_OP_READ || plain_write)) {
            const struct uring_sqe *sqe=&entry->sqe;
            struct kernel_uaccess_iovec iov={kernel_user_access_address(sqe->address),sqe->length};
            unsigned items;
            iov.length=resident_run(entry,submitted-i,iov.base,false,&items);
            if (sqe->length<=KERNEL_FILES_MAX_RW_COUNT && !kernel_user_range_check(iov.base,iov.length))
                inline_result=kernel_files_uring_regular_rw(files,mm,&entry->file,&iov,1,iov.length,
                    (int64_t)sqe->offset,sqe->op_flags,sqe->opcode==URING_OP_WRITE,
                    sqe->op_flags&KERNEL_RWF_NOWAIT ? KERNEL_URING_WORKER : KERNEL_URING_INLINE);
            else inline_result=-KERNEL_EFAULT;
            if (items>1 && inline_result==(int64_t)iov.length &&
                complete_resident_run(ring,files,entry,items)) {
                events=1;
                call->first+=items;
                i+=items-1;
                continue;
            }
        }
        if (inline_result>(int64_t)entry->sqe.length && (plain_write || entry->sqe.opcode==URING_OP_READ)) {
            copied_prefix=inline_result-entry->sqe.length;
            inline_result=entry->sqe.length;
        }
        bool inline_done=inline_result!=-KERNEL_EAGAIN ||
            (inline_io && entry->sqe.opcode==URING_OP_READ &&
             (entry->sqe.op_flags&KERNEL_RWF_NOWAIT));
        if (eligible && (file_io || ordered || entry->sqe.opcode==URING_OP_SENDMSG) &&
            !inline_done && !cancel_next && !entry->error) {
            unsigned span=chain;
            if (chain==1 && independent_file_work(entry)) {
                /* Limit the number of pending-index insertions per lock hold. */
                while (span<URING_FILE_BATCH && i+span<submitted && independent_file_work(&entry[span])) span++;
            }
            if (span>chain && !queue_file_batch(ring,call,mm,entry,span,NULL)) {
                i+=span-1;
                continue;
            }
            /* A speculative group may exceed the remaining queue capacity
             * or allocation size. Its failure transferred no ownership. */
            int queued=queue_file_batch(ring,call,mm,entry,chain,ready_iov);
            if (!queued) { i+=chain-1;continue; }
            entry->error=queued;
        } else if (!eligible && ordered && !entry->error) entry->error=-KERNEL_EOPNOTSUPP;
        struct uring_submission *linked = NULL;
        if (i + 1 < submitted && (entry->sqe.flags & (URING_LINK|URING_HARDLINK)) &&
            batch[i+1].sqe.opcode == URING_OP_LINK_TIMEOUT && !batch[i+1].error &&
            !(batch[i+1].sqe.flags & (URING_LINK|URING_HARDLINK|URING_SKIP_SUCCESS)))
            linked = &batch[i+1];
        struct uring_completion cqe = {.data=entry->sqe.data};
        int64_t result = cancel_next ? -KERNEL_ECANCELED : entry->error;
        bool deferred = false;
        if (!result && entry->linked_file) {
            KERNEL_LOCK_SCOPE(submission);
            kernel_mutex_lock(&ring->submit_lock, &submission);
            result = pin_operands(ring, files, &entry->sqe, &entry->file, &entry->file_in);
        }
        if (!result && inline_done) result=inline_result;
        else if (!result) {
            if (entry->credentials) {
                call->saved_credentials = kernel_credentials_override(entry->credentials);
                call->overridden = true;
            }
            if (linked && entry->sqe.opcode == URING_OP_NOP) {
                uint64_t unused;
                linked->error = prepare_timeout(mm, &linked->sqe, &unused);
                if (!linked->error) linked->error = -KERNEL_ECANCELED;
                result = dispatch_sqe(ring, files, mm, &entry->sqe, &entry->file,
                    &entry->file_in, entry->extension, entry->buffers, &cqe);
            } else if (linked && entry->sqe.opcode != URING_OP_POLL_ADD) {
                result = -KERNEL_EOPNOTSUPP;
            } else if (is_deferred(&entry->sqe))
                deferred = defer_sqe(ring, mm, &entry->sqe, &entry->file, entry->spare, &result,
                    linked ? &linked->sqe : NULL, linked ? linked->spare : NULL,
                    &entry->order,linked?&linked->order:NULL);
            else if (entry->sqe.opcode == URING_OP_POLL_REMOVE ||
                     entry->sqe.opcode == URING_OP_TIMEOUT_REMOVE ||
                     entry->sqe.opcode == URING_OP_ASYNC_CANCEL)
                result = cancel_pending(ring, mm, &entry->sqe);
            else result = dispatch_sqe(ring, files, mm, &entry->sqe, &entry->file, &entry->file_in,
                entry->extension, entry->buffers, &cqe);
            if (call->overridden) {
                kernel_credentials_override(call->saved_credentials);
                call->overridden = false;
            }
        }
        if (entry->credentials) {
            kernel_credentials_put(entry->credentials);
            entry->credentials = NULL;
        }
        put_buffers(entry->buffers);
        entry->buffers = NULL;
        if (deferred) {
            call->first++;
            if (linked) {
                if (linked->credentials) kernel_credentials_put(linked->credentials);
                call->first++;
                i++;
            }
            continue;
        }
        if (linked && !linked->error) linked->error = -KERNEL_ECANCELED;
        if (put_file(files, &entry->file) && result >= 0) result = -KERNEL_EIO;
        if (put_file(files, &entry->file_in) && result >= 0) result = -KERNEL_EIO;
        if (entry->sqe.flags & URING_HARDLINK) {
            if (entry->error) cancel_next = 1;
        } else cancel_next = (entry->sqe.flags & URING_LINK) && (entry->error || result < 0);
        cqe.result = (int32_t)result;
        int publish = !(entry->sqe.flags & URING_SKIP_SUCCESS) || result < 0;
        complete_sqe(ring, publish ? &cqe : NULL, entry->spare, CQ_SUBMITTER,&entry->order);
        call->first++;
        events |= publish;
    }
    if (call->allocated) kernel_heap_release(ring->heap, batch);
    call->allocated = false;
    call->submitted = call->first = 0;
    notify_batch(ring, events, false, true);
    return fast || submitted ? (int)(fast + submitted) : resource_error;
}
struct uring_getevents_arg {
    uint64_t sigmask;
    uint32_t sigmask_size, min_wait_us;
    uint64_t timespec;
};
static int import_wait(struct kernel_mm *mm, const uint64_t *args, uint64_t *deadline,
    int *immediate, uint64_t *mask, int *have_mask)
{
    unsigned flags = (unsigned)args[3];
    size_t size = args[5];
    uint64_t sigmask = args[4];
    if (flags & URING_EXT_ARG) {
        struct uring_getevents_arg arg;
        if (size != sizeof(arg)) return -KERNEL_EINVAL;
        int error = copy_in(mm, &arg, args[4], sizeof(arg));
        if (error) return error;
        if (arg.min_wait_us) return -KERNEL_EINVAL;
        sigmask = arg.sigmask;
        size = arg.sigmask_size;
        if (arg.timespec) {
            struct { int64_t seconds, nanoseconds; } ts;
            error = copy_in(mm, &ts, arg.timespec, sizeof(ts));
            if (error) return error;
            if (ts.seconds < 0 || ts.nanoseconds < 0 || ts.nanoseconds >= 1000000000 ||
                (uint64_t)ts.seconds > (UINT64_MAX - ts.nanoseconds) / 1000000000)
                return -KERNEL_EINVAL;
            uint64_t target = (uint64_t)ts.seconds * 1000000000 + ts.nanoseconds;
            if (!(flags & URING_ABS_TIMER)) {
                uint64_t now = kernel_time_monotonic_ns();
                target = target > UINT64_MAX - now ? UINT64_MAX : now + target;
            }
            enum kernel_time_status status = kernel_time_deadline_from_monotonic(target, deadline);
            if (status == KERNEL_TIME_STATUS_DEADLINE_PASSED) *immediate = 1;
            else if (status) return -KERNEL_EINVAL;
        }
    }
    if (!sigmask) return 0;
    if (size != sizeof(*mask)) return -KERNEL_EINVAL;
    int error = copy_in(mm, mask, sigmask, size);
    if (!error) *have_mask = 1;
    return error;
}
static int wait_cq(struct kernel_io_uring *ring, struct kernel_task *task,
    struct kernel_mm *mm, const uint64_t *args)
{
    uint64_t deadline = 0, mask = 0, saved = 0;
    int immediate = 0, have_mask = 0;
    int error = import_wait(mm, args, &deadline, &immediate, &mask, &have_mask);
    if (error) return error;
    if (have_mask && kernel_signal_set_temporary_mask(task, mask, &saved)) __builtin_trap();
    unsigned min = (unsigned)args[2];
    if (min > ring->cq_entries) min = ring->cq_entries;
    uint32_t target=0, timeouts=0;
    bool started=false;
    for (;;) {
        flush_overflow(ring);
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
        {
            KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
            unsigned ready = cq_ready(ring);
            /* Another consumer can advance the mapped head while we wait.
             * The original completion target must not move with that head. */
            if (!started) {
                target=ring->cq_head+min;
                timeouts=ring->expired_timeouts;
                started=true;
            }
            if ((int32_t)(ring->cq_tail-target)>=0) break;
            /* A worker can append a deferred timeout after flush_overflow().
             * Publish it before treating the timeout count as a wakeup. */
            if (ring->overflow && ready + ring->cq_reserved < ring->cq_entries) continue;
            if (timeouts!=ring->expired_timeouts) break;
            if (immediate || kernel_signal_has_pending(task)) {
                error = cq_ready(ring) ? 0 : immediate ? -URING_ETIME : -KERNEL_EINTR;
                break;
            }
            /* Poll observers need the first event. GETEVENTS waiters only
             * need the lowest pending threshold. A departing waiter may leave
             * a low hint, which costs a recheck until the queue empties. */
            if (!kernel_wait_queue_registrations(&ring->completions) ||
                (int32_t)(target-ring->wait_tail)<0)
                ring->wait_tail=target;
            if (kernel_wait_prepare(&ring->completions, deadline, KERNEL_WAIT_INTERRUPTIBLE, &token))
                __builtin_trap();
        }
        if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
        if (reason == KERNEL_WAIT_TIMEOUT) immediate = 1;
    }
    if (have_mask) kernel_signal_restore_temporary_mask(task, saved, error == -KERNEL_EINTR);
    return error;
}

struct uring_probe { uint8_t last, length; uint16_t reserved; uint32_t reserved2[3]; };
struct uring_probe_op { uint8_t op, reserved; uint16_t flags; uint32_t reserved2; };
static __attribute__((noinline)) int register_probe(struct kernel_mm *mm, uint64_t address, unsigned max)
{
    if (max > 256) return -KERNEL_EINVAL;
    if (max > URING_OP_LIMIT) max = URING_OP_LIMIT;
    struct {
        struct uring_probe probe;
        struct uring_probe_op ops[URING_OP_LIMIT];
    } output;
    size_t size = sizeof(output.probe) + max * sizeof(output.ops[0]);
    int error = copy_in(mm, &output, address, size);
    if (error) return error;
    for (size_t i = 0; i < size; i++)
        if (((unsigned char *)&output)[i]) return -KERNEL_EINVAL;
    output.probe.last = URING_OP_LIMIT - 1U;
    output.probe.length = max;
    for (unsigned i = 0; i < max; i++) {
        output.ops[i].op = i;
        output.ops[i].flags = opcode_supported(i);
    }
    return copy_out(mm, address, &output, size);
}
static int import_slot(struct kernel_files *files, struct kernel_mm *mm, uint64_t address,
    struct kernel_open_file_description **out, bool updating)
{
    int32_t fd;
    int error = copy_in(mm, &fd, address, sizeof(fd));
    if (error || fd == -1) return error;
    if (fd == -2 && updating) return 1;
    error = pin_file(files, (unsigned)fd, out);
    if (!error && from_file(*out)) {
        (void)put_file(files, out);
        return -KERNEL_EBADF;
    }
    return error;
}
static void release_file_table(struct kernel_heap *heap, struct kernel_files *files,
    struct uring_file_table *table)
{
    for (unsigned i = 0; i < table->count; i++) (void)put_file(files, &table->files[i]);
    kernel_heap_release(heap, table);
}
static int register_buffers(struct kernel_io_uring *ring, struct kernel_mm *mm,
    uint64_t address, unsigned count)
{
    if (!address) return -KERNEL_EFAULT;
    if (!count || count > 16384) return -KERNEL_EINVAL;
    struct kernel_io_uring_call *call = kernel_task_current()->io_uring_call;
    struct uring_fixed_buffers *table = NULL;
    if (kernel_heap_allocate_zeroed(ring->heap, 1, sizeof(*table) +
            count * sizeof(table->slots[0]), (void **)&table)) return -KERNEL_ENOMEM;
    table->heap = ring->heap;
    table->references = 1;
    table->count = count;
    call->preparing_buffers = table;
    int error = 0;
    uint64_t pages = 0, limit = ring->memory_account ?
        kernel_task_current_memlock_limit() >> BOAROS_PAGE_SHIFT : UINT64_MAX;
    for (unsigned i = 0; i < count; i++) {
        struct { uint64_t address, length; } iov;
        error = copy_in(mm, &iov, address + i * sizeof(iov), sizeof(iov));
        if (error) break;
        if (!iov.address && !iov.length) continue;
        uint64_t canonical = kernel_user_access_address(iov.address);
        if (!canonical || !iov.length || kernel_user_range_check(canonical, iov.length)) {
            error = -KERNEL_EFAULT;
            break;
        }
        if (iov.length > (UINT64_C(1) << 40)) {
            error = -KERNEL_EINVAL;
            break;
        }
        size_t span = ((iov.address & BOAROS_PAGE_MASK) + iov.length + BOAROS_PAGE_MASK) >>
            BOAROS_PAGE_SHIFT;
        if (span > limit - pages || span > ring->allocator->total_pages ||
            span > (SIZE_MAX - sizeof(struct uring_fixed_buffer)) / sizeof(struct kernel_mm_long_pin)) {
            error = -KERNEL_ENOMEM;
            break;
        }
        struct uring_fixed_buffer *buffer = NULL;
        if (kernel_heap_allocate_zeroed(ring->heap, 1, sizeof(*buffer) +
                span * sizeof(buffer->pages[0]), (void **)&buffer)) {
            error = -KERNEL_ENOMEM;
            break;
        }
        buffer->address = iov.address;
        buffer->length = iov.length;
        table->slots[i] = buffer;
        pages += span;
    }
    if (!error && pages && ring->memory_account) {
        error = kernel_uid_account_pin_charge(ring->memory_account, pages, limit);
        if (!error) {
            table->charged = pages;
            table->account = ring->memory_account;
        }
    }
    for (unsigned i = 0; !error && i < count; i++) {
        struct uring_fixed_buffer *buffer = table->slots[i];
        if (!buffer) continue;
        /* Keep the original address for fixed-buffer offsets, as Linux
         * does. The pinned range is resolved using the canonical address. */
        uint64_t canonical = kernel_user_access_address(buffer->address);
        uint64_t end = canonical + buffer->length;
        for (uint64_t page = canonical & ~BOAROS_PAGE_MASK; page < end; page += BOAROS_PAGE_SIZE) {
            error = kernel_mm_long_pin_acquire(mm, page, &buffer->pages[buffer->acquired]);
            if (error) break;
            buffer->acquired++;
        }
    }
    if (!error) {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&ring->submit_lock, &guard);
        if (ring->fixed_buffers) error = -KERNEL_EBUSY;
        else {
            ring->fixed_buffers = table;
            call->preparing_buffers = NULL;
            return 0;
        }
    }
    put_buffers(table);
    call->preparing_buffers = NULL;
    return error;
}

static int register_files(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, uint64_t address, unsigned count, bool sparse)
{
    if (ring->files) return -KERNEL_EBUSY;
    if (!count || count > URING_MAX_SQ) return -KERNEL_EINVAL;
    if (!sparse && (!address || address > UINT64_MAX - (uint64_t)count * sizeof(int32_t)))
        return -KERNEL_EFAULT;
    struct uring_file_table *table = NULL;
    size_t size = sizeof(*table) + count * sizeof(table->files[0]) +
        ((count + 63U) / 64) * sizeof(uint64_t);
    if (kernel_heap_allocate_zeroed(ring->heap, 1, size, (void **)&table))
        return -KERNEL_ENOMEM;
    table->count = table->end = count;
    for (unsigned i = 0; !sparse && i < count; i++) {
        struct kernel_open_file_description *file = NULL;
        int error = import_slot(files, mm, address + i * sizeof(int32_t), &file, false);
        if (error) {
            release_file_table(ring->heap, files, table);
            return error;
        }
        if (file) set_file_slot(table, i, file);
    }
    ring->files = table;
    return 0;
}
static int update_file_slots(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, uint64_t data, uint64_t tags, unsigned count, unsigned first)
{
    if (!ring->files) return -KERNEL_ENXIO;
    if (!count || first >= ring->files->count || count > ring->files->count - first)
        return -KERNEL_EINVAL;
    if (data > UINT64_MAX - (uint64_t)count * sizeof(int32_t) ||
        (tags && tags > UINT64_MAX - (uint64_t)count * sizeof(uint64_t)))
        return -KERNEL_EFAULT;
    int error = 0;
    unsigned i = 0;
    for (; i < count; i++) {
        if (tags) {
            uint64_t tag;
            error = copy_in(mm, &tag, tags + i * sizeof(tag), sizeof(tag));
            if (!error && tag) error = -KERNEL_EOPNOTSUPP;
            if (error) break;
        }
        struct kernel_open_file_description *file = NULL;
        error = import_slot(files, mm, data + i * sizeof(int32_t), &file, true);
        if (error < 0) break;
        if (!error) {
            struct kernel_open_file_description *old = ring->files->files[first + i];
            set_file_slot(ring->files, first + i, file);
            (void)put_file(files, &old);
        }
    }
    return i ? (int)i : error;
}
static int register_files2(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, uint64_t address, unsigned size)
{
    struct { uint32_t count, flags; uint64_t reserved, data, tags; } request;
    if (size != sizeof(request)) return -KERNEL_EINVAL;
    int error = copy_in(mm, &request, address, size);
    if (error) return error;
    if ((request.flags & ~1U) || request.reserved || (request.flags && request.data))
        return -KERNEL_EINVAL;
    if (!request.count || request.count > URING_MAX_SQ) return -KERNEL_EINVAL;
    if (request.tags) {
        if (request.tags > UINT64_MAX - (uint64_t)request.count * sizeof(uint64_t))
            return -KERNEL_EFAULT;
        for (unsigned i = 0; i < request.count; i++) {
            uint64_t tag;
            error = copy_in(mm, &tag, request.tags + i * sizeof(tag), sizeof(tag));
            if (error) return error;
            if (tag) return -KERNEL_EOPNOTSUPP;
        }
    }
    return register_files(ring, files, mm, request.data, request.count, request.flags != 0);
}
static int register_eventfd(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, uint64_t address, bool async)
{
    if (ring->eventfd) return -KERNEL_EBUSY;
    int32_t fd;
    int error = copy_in(mm, &fd, address, sizeof(fd));
    if (error) return error;
    struct kernel_open_file_description *file = NULL;
    error = pin_file(files, (unsigned)fd, &file);
    if (error) return error;
    if (file->kind != KERNEL_OPEN_FILE_KIND_EVENTFD) {
        (void)put_file(files, &file);
        return -KERNEL_EINVAL;
    }
    ring->eventfd_async = async;
    ring->eventfd = file;
    __atomic_store_n(&ring->has_eventfd, 1, __ATOMIC_RELEASE);
    return 0;
}
static __attribute__((noinline)) int ring_register(struct kernel_io_uring *ring, struct kernel_files *files,
    struct kernel_mm *mm, const uint64_t *args)
{
    KERNEL_LOCK_SCOPE(submission);
    kernel_mutex_lock(&ring->submit_lock, &submission);
    uint64_t address = args[2];
    unsigned count = (unsigned)args[3];
    unsigned opcode = (unsigned)args[1];
    if (ring->issuer && ring->issuer != kernel_task_current()) return -KERNEL_EEXIST;
    if (ring->restrictions.registers_restricted && !(ring->flags & URING_DISABLED) &&
        (opcode >= URING_REGISTER_LIMIT ||
            !(ring->restrictions.registers & (UINT64_C(1) << opcode)))) return -KERNEL_EACCES;
    switch (opcode) {
    case URING_REGISTER_BUFFERS:
        if (ring->fixed_buffers) return -KERNEL_EBUSY;
        kernel_lock_release(&submission);
        return register_buffers(ring, mm, address, count);
    case URING_UNREGISTER_BUFFERS: {
        if (address || count) return -KERNEL_EINVAL;
        struct uring_fixed_buffers *table = ring->fixed_buffers;
        if (!table) return -KERNEL_ENXIO;
        ring->fixed_buffers = NULL;
        kernel_lock_release(&submission);
        put_buffers(table);
        return 0;
    }
    case URING_REGISTER_ZCRX: {
        if (count != 1 || !(ring->flags & URING_DEFER_TASKRUN) ||
            !(ring->flags & URING_CQE32)) return -KERNEL_EINVAL;
        if (ring->zcrx) return -KERNEL_EBUSY;
        struct kernel_io_uring_call *call = kernel_task_current()->io_uring_call;
        int error = kernel_io_uring_zcrx_register(ring->heap, mm, ring->memory_account,
            address, &call->preparing_zcrx);
        if (!error) {
            __atomic_store_n(&ring->zcrx, call->preparing_zcrx, __ATOMIC_RELEASE);
            call->preparing_zcrx = NULL;
        }
        return error;
    }
    case URING_REGISTER_ZCRX_CTRL: {
        struct { uint32_t id, op; uint64_t reserved[2], data[6]; } control;
        if (count) return -KERNEL_EINVAL;
        int error = copy_in(mm, &control, address, sizeof(control));
        if (error) return error;
        if (control.reserved[0] || control.reserved[1]) return -KERNEL_EFAULT;
        if (control.id || !ring->zcrx) return -KERNEL_ENXIO;
        if (control.op) return -KERNEL_EOPNOTSUPP;
        for (unsigned i = 0; i < 6; i++) if (control.data[i]) return -KERNEL_EINVAL;
        kernel_lock_release(&submission);
        refill_zcrx(ring);
        return 0;
    }
    case URING_REGISTER_FILES:
        return register_files(ring, files, mm, address, count, false);
    case URING_REGISTER_FILES2:
        return register_files2(ring, files, mm, address, count);
    case URING_UNREGISTER_FILES:
        if (address || count) return -KERNEL_EINVAL;
        if (!ring->files) return -KERNEL_ENXIO;
        {
            struct uring_file_table *table = ring->files;
            ring->files = NULL;
            kernel_lock_release(&submission);
            release_file_table(ring->heap, files, table);
            return 0;
        }
    case URING_REGISTER_FILES_UPDATE: {
        struct { uint32_t offset, reserved; uint64_t data; } update;
        if (!count) return -KERNEL_EINVAL;
        int error = copy_in(mm, &update, address, sizeof(update));
        if (error) return error;
        if (update.reserved) return -KERNEL_EINVAL;
        return update_file_slots(ring, files, mm, update.data, 0, count, update.offset);
    }
    case URING_REGISTER_FILES_UPDATE2: {
        struct { uint32_t offset, reserved; uint64_t data, tags; uint32_t count, reserved2; } update;
        if (count != sizeof(update)) return -KERNEL_EINVAL;
        int error = copy_in(mm, &update, address, sizeof(update));
        if (error) return error;
        if (update.reserved || update.reserved2) return -KERNEL_EINVAL;
        return update_file_slots(ring, files, mm, update.data, update.tags,
            update.count, update.offset);
    }
    case URING_REGISTER_FILE_RANGE: {
        struct { uint32_t start, count; uint64_t reserved; } range;
        if (count != 0) return -KERNEL_EINVAL;
        int error = copy_in(mm, &range, address, sizeof(range));
        if (error) return error;
        struct uring_file_table *table = ring->files;
        if (!table || range.reserved || range.start > table->count ||
            range.count > table->count - range.start) return -KERNEL_EINVAL;
        table->next = table->start = range.start;
        table->end = range.start + range.count;
        return 0;
    }
    case URING_REGISTER_EVENTFD:
    case URING_REGISTER_EVENTFD_ASYNC:
        if (count != 1) return -KERNEL_EINVAL;
        return register_eventfd(ring, files, mm, address, args[1] == URING_REGISTER_EVENTFD_ASYNC);
    case URING_UNREGISTER_EVENTFD:
        if (address || count) return -KERNEL_EINVAL;
        if (!ring->eventfd) return -KERNEL_ENXIO;
        __atomic_store_n(&ring->has_eventfd, 0, __ATOMIC_RELEASE);
        return put_file(files, &ring->eventfd);
    case URING_REGISTER_PROBE:
        return register_probe(mm, address, count);
    case URING_REGISTER_PERSONALITY:
        if (address || count) return -KERNEL_EINVAL;
        return register_personality(ring);
    case URING_UNREGISTER_PERSONALITY:
        if (address) return -KERNEL_EINVAL;
        return unregister_personality(ring,count);
    case URING_REGISTER_RESTRICTIONS:
        return register_restrictions(ring, mm, address, count);
    case URING_ENABLE:
        if (address || count) return -KERNEL_EINVAL;
        if (!(ring->flags & URING_DISABLED)) return -URING_EBADFD;
        if (ring->flags & URING_SINGLE_ISSUER) {
            ring->issuer = kernel_task_current();
            kernel_task_storage_get(ring->issuer);
        }
        __atomic_fetch_and(&ring->flags, ~URING_DISABLED, __ATOMIC_RELEASE);
        return 0;
    default:
        return -KERNEL_EINVAL;
    }
}

static void refill_zcrx(struct kernel_io_uring *ring)
{
    struct kernel_io_uring_zcrx *area = __atomic_load_n(&ring->zcrx, __ATOMIC_ACQUIRE);
    if (!area || !kernel_io_uring_zcrx_refill(area)) return;
    bool wake = false;
    {
        KERNEL_RAW_SCOPE(guard, &ring->cq_lock);
        ring->zcrx_generation++;
        wake = ring->zcrx_parked != NULL;
        while (ring->zcrx_parked) queue_work_locked(ring->zcrx_parked);
    }
    if (wake) wake_queue(&ring->work);
}

static __attribute__((noinline)) int ring_enter(struct kernel_io_uring *ring, struct kernel_task *caller,
    struct kernel_files *files, struct kernel_mm *mm, const uint64_t *args)
{
    unsigned flags = (unsigned)args[3], requested = (unsigned)args[1];
    if (flags & ~(URING_GETEVENTS|URING_EXT_ARG|URING_ABS_TIMER)) return -KERNEL_EINVAL;
    if (__atomic_load_n(&ring->flags, __ATOMIC_ACQUIRE) & URING_DISABLED) return -URING_EBADFD;
    if ((requested || (ring->flags & URING_DEFER_TASKRUN)) &&
        ring->issuer && ring->issuer != caller) return -KERNEL_EEXIST;
    if (ring->flags & URING_DEFER_TASKRUN) refill_zcrx(ring);
    int count = 0;
    unsigned ready = 0;
    drain_operands(ring,files);
    if ((flags & URING_GETEVENTS) || !(ring->flags & URING_DEFER_TASKRUN)) flush_overflow(ring);
    if (requested) {
        count = submit(ring, files, mm, requested, &ready, caller->io_uring_call);
        if (count != (int)requested) return count;
    }
    if ((flags & URING_GETEVENTS) &&
        ((flags & URING_EXT_ARG) || args[4] || ready < (unsigned)args[2])) {
        int error = wait_cq(ring, caller, mm, args);
        if (!count && error) return error;
    }
    return count;
}

enum kernel_syscall_status syscall_handle_io_uring(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    const uint64_t *args = request->arguments;
    bool enter = request->number == URING_ENTER;
    /* Enter may install descriptors through e.g. OPENAT and ACCEPT. */
    const struct kernel_fs_context *fs;
#if BOAROS_MAX_CPUS > 1
    if (!caller->arch.user_mode) {
        if (kernel_task_mm_borrow_mutable(caller, &mm) || kernel_task_files_borrow(caller, &files))
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else
#endif
    if (kernel_task_file_path_borrow(caller, &files, &fs, &mm, true))
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    struct kernel_io_uring_call call = {.files=files};
    caller->io_uring_call = &call;
    int result;
    if (request->number == URING_SETUP) result = setup_ring(&call, mm, (unsigned)args[0], args[1]);
    else {
        unsigned fd = (unsigned)args[0];
        struct kernel_open_file_description *file;
        /* An unshared table pins its ring for this entire syscall. CLOSE
         * submissions cannot remove a ring and workers install only in free
         * slots. A shared table needs a separate reference across waits. */
        if (enter && caller->arch.user_mode &&
            __atomic_load_n(&files->record->references, __ATOMIC_ACQUIRE) == 1) {
            file = fd < files->record->statistics.capacity ? files->record->slots[fd].description : NULL;
            result = file ? 0 : -KERNEL_EBADF;
        } else {
            result = pin_file(files, fd, &call.file);
            file = call.file;
        }
        if (!result) {
            call.ring = from_file(file);
            result = !call.ring ? -KERNEL_EOPNOTSUPP : enter ?
                ring_enter(call.ring, caller, files, mm, args) : ring_register(call.ring, files, mm, args);
        }
    }
    if (enter) {
        /* submit() has either completed or transferred every captured
         * request. Task teardown still aborts an interrupted submission. */
        if (put_file(files, &call.file) && result >= 0) result = -KERNEL_EIO;
        caller->io_uring_call = NULL;
    } else if (kernel_io_uring_abort(caller) && result >= 0) result = -KERNEL_EIO;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = result;
    return KERNEL_SYSCALL_STATUS_OK;
}
