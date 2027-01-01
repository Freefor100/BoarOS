#include "private.h"
#include "../open_file_internal.h"
#include <kernel/epoll.h>

#include <arch/context.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/heap.h>
#include <kernel/mm.h>
#include <kernel/open_file.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/signal_fd.h>
#include <kernel/socket.h>
#include <kernel/socket_control.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/personality.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

_Static_assert(sizeof(struct kernel_pollfd) == 8U,
               "Linux pollfd ABI size must remain 8 bytes");

struct kernel_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

_Static_assert(sizeof(struct kernel_timespec) == 16U,
               "Linux timespec ABI size must remain 16 bytes");

struct kernel_sigset_argpack {
    uint64_t sigmask_ptr;
    uint64_t sigsetsize;
};

_Static_assert(sizeof(struct kernel_sigset_argpack) == 16U,
               "Linux sigset_argpack ABI size must remain 16 bytes");

static int poll_compute_deadline(
    struct kernel_mm *mm,
    uint64_t user_timeout,
    int *out_has_timeout,
    int *out_immediate,
    uint64_t *out_target_monotonic_ns,
    int *out_zero_timeout)
{
    struct kernel_timespec ts;
    size_t copied = 0U;
    enum kernel_uaccess_status status;

    if (user_timeout == 0U) {
        *out_has_timeout = 0;
        *out_immediate = 0;
        *out_target_monotonic_ns = 0U;
        *out_zero_timeout = 0;
        return 0;
    }
    *out_has_timeout = 1;
    status = kernel_copy_from_user(mm, &ts, user_timeout, sizeof(ts), &copied);
    if (status == KERNEL_UACCESS_STATUS_FAULT) {
        return -KERNEL_EFAULT;
    }
    if (status != KERNEL_UACCESS_STATUS_OK || copied != sizeof(ts)) {
        return -KERNEL_EINVAL;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0 ||
        (uint64_t)ts.tv_nsec >= 1000000000ULL) {
        return -KERNEL_EINVAL;
    }
    if (ts.tv_sec == 0 && ts.tv_nsec == 0) {
        *out_immediate = 1;
        *out_target_monotonic_ns = 0U;
        *out_zero_timeout = 1;
        return 0;
    }
    *out_zero_timeout = 0;
    {
        unsigned __int128 requested =
            (unsigned __int128)(uint64_t)ts.tv_sec * 1000000000ULL +
            (uint64_t)ts.tv_nsec;
        uint64_t duration_ns =
            requested > (unsigned __int128)INT64_MAX ? (uint64_t)INT64_MAX
                                                     : (uint64_t)requested;
        *out_target_monotonic_ns = kernel_time_monotonic_after(duration_ns);
    }
    *out_immediate = 0;
    return 0;
}

static void poll_write_remaining_timeout(
    struct kernel_mm *mm,
    struct kernel_task *task,
    uint64_t user_timeout,
    int has_timeout,
    int zero_timeout,
    uint64_t target_monotonic_ns)
{
    if (user_timeout == 0U || !has_timeout || zero_timeout ||
        (task->personality & KERNEL_PERSONALITY_STICKY_TIMEOUTS)) {
        return;
    }
    struct kernel_timespec rem_ts = {0, 0};
    uint64_t now_ns = kernel_time_monotonic_ns();
    if (target_monotonic_ns > now_ns) {
        uint64_t diff_ns = target_monotonic_ns - now_ns;
        rem_ts.tv_sec = (int64_t)(diff_ns / 1000000000ULL);
        rem_ts.tv_nsec = (int64_t)(diff_ns % 1000000000ULL);
    }
    size_t copied = 0U;
    (void)kernel_copy_to_user(mm, user_timeout, &rem_ts, sizeof(rem_ts), &copied);
}

static int poll_setup_sigmask(
    struct kernel_mm *mm,
    struct kernel_task *task,
    uint64_t user_sigmask,
    size_t sigsetsize,
    uint64_t *saved_mask,
    int *mask_modified)
{
    uint64_t new_mask;
    size_t copied = 0U;
    enum kernel_uaccess_status status;

    if (user_sigmask == 0U) {
        *mask_modified = 0;
        return 0;
    }
    if (sigsetsize != sizeof(uint64_t)) {
        return -KERNEL_EINVAL;
    }
    status = kernel_copy_from_user(mm,
                                   &new_mask,
                                   user_sigmask,
                                   sizeof(new_mask),
                                   &copied);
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

static void poll_restore_sigmask(
    struct kernel_task *task,
    uint64_t saved_mask,
    int mask_modified,
    int interrupted)
{
    if (mask_modified != 0) {
        kernel_signal_restore_temporary_mask(task, saved_mask, interrupted);
    }
}

enum poll_query { POLL_QUERY_ALL, POLL_QUERY_WAIT, POLL_QUERY_EPOLL };

/* token存活时epoll只提供候选提示，真实刷新可能释放最后一个后端owner。
 * 其他FD已观察到的事件保留，不能因随后刷新epoll而覆盖整份结果。 */
static int poll_snapshot(struct poll_active *active, uint32_t count,
    enum poll_query query, int *epoll_pending)
{
    int ready = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct kernel_pollfd *pfd = &active[i].pfd;
        struct kernel_open_file_description *file = active[i].file;
        /* The snapshot already owns these open files, including their
         * attachments. Only the endpoint state needs to be resampled. */
        if (query != POLL_QUERY_EPOLL && file && file->kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
            struct kernel_socket_poll_entry batch[KERNEL_SOCKET_POLL_BATCH];
            unsigned n = 0;
            do {
                struct poll_active *entry = active + i + n;
                batch[n].socket = entry->file->socket;
                batch[n].mask = (uint16_t)entry->pfd.events | KERNEL_POLLERR | KERNEL_POLLHUP;
                ++n;
            } while (n < KERNEL_SOCKET_POLL_BATCH && i+n < count && active[i+n].file &&
                     active[i+n].file->kind == KERNEL_OPEN_FILE_KIND_SOCKET);
            kernel_socket_poll_batch(batch, n);
            for (unsigned j = 0; j < n; ++j) {
                active[i+j].pfd.revents = (int16_t)batch[j].ready;
                ready += batch[j].ready != 0;
            }
            i += n-1;
            continue;
        }
        uint32_t events = 0;
        if (!file) events = KERNEL_POLLNVAL;
        else {
            int epoll = file->kind == KERNEL_OPEN_FILE_KIND_EPOLL;
            if (query == POLL_QUERY_WAIT && epoll) {
                if ((pfd->events & (KERNEL_POLLIN | KERNEL_POLLRDNORM)) && kernel_epoll_wait_pending(file, 0))
                    *epoll_pending = 1;
            } else if (query == POLL_QUERY_EPOLL && !epoll) events = (uint16_t)pfd->revents;
            else {
                uint32_t interest = (uint16_t)pfd->events;
                events = kernel_open_file_poll(file, interest, NULL)
                    & (interest | KERNEL_POLLERR | KERNEL_POLLHUP | KERNEL_POLLNVAL);
            }
        }
        pfd->revents = (int16_t)events;
        ready += events != 0U;
    }
    return ready;
}

static int poll_run_socket(struct kernel_socket *socket, struct kernel_task *task,
    struct kernel_pollfd *pfd, uint64_t deadline, int immediate)
{
    uint32_t mask = (uint16_t)pfd->events | KERNEL_POLLERR | KERNEL_POLLHUP | KERNEL_POLLNVAL;
    int events;
    if (immediate) {
        events = (int)kernel_socket_poll_mask(socket, mask, NULL);
    } else {
        if (deadline) deadline = kernel_time_select_deadline(task, deadline);
        for (;;) {
            uintptr_t saved_intr = arch_interrupt_save();
            struct kernel_wait_token token = {0};
            enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
            /* Readiness and registration observe the same endpoint state. A
             * producer can notify this prepared token as soon as that lock drops. */
            events = kernel_socket_poll_prepare(socket, mask, deadline, &token);
            if (!events && kernel_wait_park(&token, &reason) != KERNEL_SCHEDULER_STATUS_OK)
                events = -KERNEL_EIO;
            if (token.task && kernel_wait_finish(&token) != KERNEL_SCHEDULER_STATUS_OK)
                __builtin_trap();
            arch_interrupt_restore(saved_intr);

            if (events > 0) break;
            if (events < 0) return events;
            if (reason == KERNEL_WAIT_SIGNALLED) return -KERNEL_EINTR;
            if (reason == KERNEL_WAIT_TIMEOUT) {
                events = (int)kernel_socket_poll_mask(socket, mask, NULL);
                break;
            }
        }
    }
    pfd->revents = (int16_t)events;
    return events != 0;
}

/* A successful non-final UNIX put can only dirty the rights graph.
 * Coalesce that notification across a bounded run. Never touch a file
 * after giving up its pin. A racing or final put uses the full close path. */
static void poll_release(struct kernel_files *files, struct poll_active *active, uint32_t count)
{
    unsigned changed = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct kernel_open_file_description *file = active[i].file;
        if (!file) continue;
        if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET && file->unix_socket) {
            uint32_t refs = __atomic_load_n(&file->references, __ATOMIC_RELAXED);
            if (refs > 1 && refs != UINT32_MAX &&
                __atomic_compare_exchange_n(&file->references, &refs, refs - 1, 1,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                active[i].file = NULL;
                if (++changed == KERNEL_SOCKET_POLL_BATCH) {
                    kernel_socket_rights_changed();
                    changed = 0;
                }
                continue;
            }
        }
        if (changed) {
            kernel_socket_rights_changed();
            changed = 0;
        }
        if (kernel_open_file_release(&active[i].file) ==
            KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED && active[i].file)
            kernel_files_queue_description(files, active[i].file);
    }
    if (changed) kernel_socket_rights_changed();
}

static int core_poll_run(
    struct kernel_files *files,
    struct kernel_task *task,
    struct kernel_pollfd *pfds,
    uint32_t nfds,
    uint64_t target_monotonic_ns,
    int immediate,
    int mask_modified,
    uint64_t saved_mask,
    struct poll_active *snapshot)
{
    KERNEL_SERVICE_SCOPE_IF(service, 0);
    struct poll_active stack_active[KERNEL_POLL_STACK_CAPACITY];
    struct kernel_wait_node stack_nodes[KERNEL_POLL_STACK_CAPACITY];
    struct poll_active *active = snapshot ? snapshot : stack_active;
    struct kernel_wait_node *nodes = stack_nodes;
    void *heap_active = NULL, *heap_nodes = NULL;
    int ready_count = 0;
    int error = 0;

    if (!snapshot && nfds > KERNEL_POLL_STACK_CAPACITY) {
        uint32_t needed = 0;
        for (uint32_t i = 0; i < nfds; i++) needed += pfds[i].fd >= 0;
        if (needed > KERNEL_POLL_STACK_CAPACITY) {
            if (kernel_heap_allocate(files->heap, needed * sizeof(*active), &heap_active) != KERNEL_HEAP_STATUS_OK) {
                poll_restore_sigmask(task, saved_mask, mask_modified, 0);
                return -KERNEL_ENOMEM;
            }
            active = heap_active;
        }
    }

    /* pselect supplies the compact list pinned during its bitmap scan. */
    uint32_t count = nfds;
    if (!snapshot) {
        count = 0;
        for (uint32_t i = 0; i < nfds; i++) {
            if (pfds[i].fd < 0) {
                pfds[i].revents = 0;
                continue;
            }
            active[count++] = (struct poll_active){.pfd = pfds[i]};
        }
        if (count) kernel_files_pin_poll(files, active, count);
    }
    if (count == 1 && active[0].file && kernel_open_file_kind(active[0].file) == KERNEL_OPEN_FILE_KIND_SOCKET) {
        int result = poll_run_socket(kernel_open_file_socket(active[0].file), task,
            &active[0].pfd, target_monotonic_ns, immediate);
        if (result < 0) error = result;
        else ready_count = result;
        goto finish;
    }
#if BOAROS_USER_SMP
    /* 先持有真实FD快照，再选择设备执行位置；prepared token期间不迁移。 */
    for (uint32_t i = 0; i < count; i++) if (active[i].file &&
            active[i].file->kind != KERNEL_OPEN_FILE_KIND_SOCKET &&
            kernel_open_file_poll_requires_cpu0(active[i].file)) {
        kernel_service_scope_begin(&service);
        break;
    }
#endif
    ready_count = poll_snapshot(active, count, POLL_QUERY_ALL, 0);
    if (!ready_count && !immediate) {
        if (count > KERNEL_POLL_STACK_CAPACITY) {
            if (kernel_heap_allocate(files->heap, count * sizeof(*nodes), &heap_nodes) != KERNEL_HEAP_STATUS_OK) {
                error = -KERNEL_ENOMEM;
                goto finish;
            }
            nodes = heap_nodes;
        }
        for (uint32_t i = 0; i < count; i++)
            if (active[i].file) kernel_wait_node_init(&nodes[i], task);
    }

    uint64_t effective = 0;
    if (!ready_count && !error && !immediate && target_monotonic_ns)
        effective = kernel_time_select_deadline(task, target_monotonic_ns);
    while (!ready_count && !error && !immediate) {
        /* 查询、绑定、复查共用短IRQ范围；不在已准备的token内等待其他锁。 */
        uintptr_t saved_intr = arch_interrupt_save();
        struct kernel_wait_token token;
        enum kernel_wait_wake_reason reason = KERNEL_WAIT_WOKEN;
        enum kernel_scheduler_status prepared=effective ?
            kernel_wait_prepare_monotonic(0,effective,1,&token) :
            kernel_wait_prepare(0,0,1,&token);
        if (prepared != KERNEL_SCHEDULER_STATUS_OK) {
            error = -KERNEL_EIO;
            arch_interrupt_restore(saved_intr);
            break;
        }
        for (uint32_t i = 0; i < count; i++) {
            struct kernel_open_file_description *file = active[i].file;
            if (!file) continue;
            struct kernel_wait_queue *queue = 0;
            uint32_t events = (uint16_t)active[i].pfd.events;
            enum kernel_open_file_kind kind = kernel_open_file_kind(file);
            if (kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
                queue=kernel_socket_wait_queue(kernel_open_file_socket(file));
                nodes[i].readiness_mask = events | KERNEL_POLLERR | KERNEL_POLLHUP;
            } else if (kind == KERNEL_OPEN_FILE_KIND_EPOLL)
                (void)kernel_epoll_wait_pending(file, &queue);
            else (void)kernel_open_file_poll(file, events, &queue);
            if (kind == KERNEL_OPEN_FILE_KIND_SIGNALFD)
                nodes[i].event_mask=kernel_signal_fd_mask(file);
            if (queue && kernel_wait_node_bind(queue, &nodes[i], &token) != KERNEL_SCHEDULER_STATUS_OK) {
                error = -KERNEL_EIO;
                break;
            }
        }
        int epoll_pending = 0;
        if (!error) ready_count = poll_snapshot(active, count, POLL_QUERY_WAIT, &epoll_pending);
        if (!ready_count && !epoll_pending && !error && kernel_wait_park(&token, &reason) != KERNEL_SCHEDULER_STATUS_OK)
            error = -KERNEL_EIO;
        if (kernel_wait_finish(&token) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
        arch_interrupt_restore(saved_intr);
        if (!error && epoll_pending)
            ready_count = poll_snapshot(active, count, POLL_QUERY_EPOLL, 0);
        if (error || ready_count) break;
        if (reason == KERNEL_WAIT_SIGNALLED) { error = -KERNEL_EINTR; break; }
        if (!epoll_pending) ready_count = poll_snapshot(active, count, POLL_QUERY_ALL, 0);
        if (reason == KERNEL_WAIT_TIMEOUT) break;
    }

finish:
    poll_restore_sigmask(task, saved_mask, mask_modified, error == -KERNEL_EINTR);

    if (!snapshot && !error) {
        for (uint32_t i = 0, j = 0; i < nfds; ++i)
            if (pfds[i].fd >= 0) pfds[i].revents = active[j++].pfd.revents;
    }
    poll_release(files, active, count);
    if (heap_nodes) kernel_heap_release(files->heap, heap_nodes);
    if (heap_active) kernel_heap_release(files->heap, heap_active);

    return error != 0 ? error : ready_count;
}

enum kernel_files_status kernel_files_ppoll(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    uint64_t user_fds,
    uint32_t nfds,
    uint64_t user_timeout,
    uint64_t user_sigmask,
    size_t sigsetsize,
    int64_t *linux_result)
{
    struct kernel_pollfd stack_pfds[KERNEL_POLL_STACK_CAPACITY];
    struct kernel_pollfd *pfds = stack_pfds;
    void *heap_pfds = 0;
    uint64_t target_monotonic_ns = 0U;
    int has_timeout = 0;
    int zero_timeout = 0;
    int immediate = 0;
    uint64_t saved_mask = 0U;
    int mask_modified = 0;
    int err, ret;

    if (files == 0 || mm == 0 || task == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }

    err = poll_compute_deadline(mm,
                                user_timeout,
                                &has_timeout,
                                &immediate,
                                &target_monotonic_ns,
                                &zero_timeout);
    if (err != 0) {
        *linux_result = err;
        return KERNEL_FILES_STATUS_OK;
    }

    err = poll_setup_sigmask(mm,
                             task,
                             user_sigmask,
                             sigsetsize,
                             &saved_mask,
                             &mask_modified);
    if (err != 0) {
        *linux_result = err;
        return KERNEL_FILES_STATUS_OK;
    }

    if (nfds > 0U) {
        /* The FD allocation snapshot can predate prlimit. Count all array
         * entries before importing any of them, even those with fd < 0. */
        uint64_t limit = task->limits ? __atomic_load_n(
            &task->limits->values[KERNEL_RLIMIT_NOFILE].current, __ATOMIC_RELAXED)
            : KERNEL_FILES_MAX_CAPACITY;
        if (nfds > limit) {
            ret = -KERNEL_EINVAL;
            goto finish;
        }
        if (nfds > KERNEL_POLL_STACK_CAPACITY) {
            enum kernel_heap_status hs = kernel_heap_allocate(
                files->heap, nfds * sizeof(*pfds), &heap_pfds);
            if (hs != KERNEL_HEAP_STATUS_OK) {
                ret = -KERNEL_ENOMEM;
                goto finish;
            }
            pfds = (struct kernel_pollfd *)heap_pfds;
        }
        size_t copied = 0U;
        enum kernel_uaccess_status ustatus =
            kernel_copy_from_user(mm,
                                  pfds,
                                  user_fds,
                                  nfds * sizeof(*pfds),
                                  &copied);
        if (ustatus != KERNEL_UACCESS_STATUS_OK ||
            copied != nfds * sizeof(*pfds)) {
            ret = ustatus == KERNEL_UACCESS_STATUS_FAULT ? -KERNEL_EFAULT : -KERNEL_EINVAL;
            goto finish;
        }
    }

    uint32_t completed = 0;
    ret = immediate ? kernel_files_poll_immediate(files, pfds, nfds, &completed) : 0;
    if (!immediate || completed < nfds) {
        int pending = core_poll_run(files, task, pfds + completed, nfds - completed,
                                    target_monotonic_ns, immediate, mask_modified, saved_mask, NULL);
        ret = pending < 0 ? pending : ret + pending;
        mask_modified = 0; /* core_poll_run owns restoration, including EINTR. */
    }

finish:
    poll_restore_sigmask(task, saved_mask, mask_modified, 0);
    if (ret >= 0 && nfds > 0U) {
        size_t copied = 0U;
        enum kernel_uaccess_status ustatus =
            kernel_copy_to_user(mm,
                                user_fds,
                                pfds,
                                nfds * sizeof(*pfds),
                                &copied);
        if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
            ret = -KERNEL_EFAULT;
        }
    }

    if (heap_pfds != 0) {
        kernel_heap_release(files->heap, heap_pfds);
    }

    poll_write_remaining_timeout(mm,
                                 task,
                                 user_timeout,
                                 has_timeout,
                                 zero_timeout,
                                 target_monotonic_ns);

    *linux_result = ret;
    return KERNEL_FILES_STATUS_OK;
}

static inline unsigned select_result(const struct kernel_pollfd *pfd, unsigned events,
    uint64_t *reads, uint64_t *writes, uint64_t *exceptions)
{
    unsigned word = (unsigned)pfd->fd / 64;
    uint64_t bit = UINT64_C(1) << ((unsigned)pfd->fd % 64);
    unsigned n = 0;
    if ((pfd->events & KERNEL_POLLIN) &&
        (events & (KERNEL_POLLIN | KERNEL_POLLRDNORM | KERNEL_POLLHUP | KERNEL_POLLERR | KERNEL_POLLNVAL))) {
        reads[word] |= bit;
        n++;
    }
    if ((pfd->events & KERNEL_POLLOUT) &&
        (events & (KERNEL_POLLOUT | KERNEL_POLLWRNORM | KERNEL_POLLERR | KERNEL_POLLNVAL))) {
        writes[word] |= bit;
        n++;
    }
    if ((pfd->events & KERNEL_POLLPRI) && (events & (KERNEL_POLLPRI | KERNEL_POLLNVAL))) {
        exceptions[word] |= bit;
        n++;
    }
    return n;
}

#if BOAROS_MAX_CPUS > 1
unsigned kernel_files_select_unix_ready(struct kernel_files *files,
    struct select_snapshot *snapshot, uint64_t *reads, uint64_t *writes, uint64_t *exceptions)
{
    unsigned ready = 0;
    for (unsigned first = 0; first < snapshot->count; first += KERNEL_SOCKET_POLL_BATCH) {
        struct kernel_socket_poll_entry batch[KERNEL_SOCKET_POLL_BATCH];
        unsigned count = snapshot->count - first;
        if (count > KERNEL_SOCKET_POLL_BATCH) count = KERNEL_SOCKET_POLL_BATCH;
        struct poll_active *items = snapshot->active + first;
        for (unsigned i = 0; i < count; ++i) {
            batch[i].socket = items[i].file->socket;
            batch[i].mask = items[i].pfd.events | KERNEL_POLLERR | KERNEL_POLLHUP;
        }
        kernel_socket_poll_batch(batch, count);
        for (unsigned i = 0; i < count; ++i) {
            if (snapshot->reads_only) {
                if (batch[i].ready) {
                    unsigned fd = items[i].pfd.fd;
                    reads[fd / 64] |= UINT64_C(1) << (fd % 64);
                    ready++;
                }
            } else {
                ready += select_result(&items[i].pfd, batch[i].ready, reads, writes, exceptions);
            }
        }
    }
    poll_release(files, snapshot->active, snapshot->count);
    snapshot->count = 0;
    return ready;
}
#endif

enum kernel_files_status kernel_files_pselect6(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_task *task,
    int64_t nfds,
    uint64_t user_readfds,
    uint64_t user_writefds,
    uint64_t user_exceptfds,
    uint64_t user_timeout,
    uint64_t user_sigdata,
    int64_t *linux_result)
{
    enum { inline_words = 8 };
    uint64_t stack_fds[6 * inline_words];
    uint64_t *in_rfds = &stack_fds[0];
    uint64_t *in_wfds = &stack_fds[1];
    uint64_t *in_efds = &stack_fds[2];
    uint64_t *out_rfds = &stack_fds[3];
    uint64_t *out_wfds = &stack_fds[4];
    uint64_t *out_efds = &stack_fds[5];
    void *heap_bitsets = 0;
    struct poll_active stack_active[KERNEL_SELECT_INLINE];
    struct select_snapshot snapshot = {.active = stack_active, .reads_only = !user_writefds && !user_exceptfds};
    uint64_t target_monotonic_ns = 0U;
    int has_timeout = 0;
    int zero_timeout = 0;
    int immediate = 0;
    uint64_t saved_mask = 0U;
    int mask_modified = 0;
    int sigmask_restored = 0;
    uint64_t user_sigmask = 0U;
    size_t sigsetsize = 0U;
    int err;

    if (files == 0 || mm == 0 || task == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (nfds < 0 || nfds > (int64_t)KERNEL_FILES_MAX_CAPACITY) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }

    /* Unpack sigset_argpack if provided */
    if (user_sigdata != 0U) {
        struct kernel_sigset_argpack argpack;
        size_t copied = 0U;
        enum kernel_uaccess_status ustatus =
            kernel_copy_from_user(mm,
                                  &argpack,
                                  user_sigdata,
                                  sizeof(argpack),
                                  &copied);
        if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
            *linux_result = -KERNEL_EFAULT;
            return KERNEL_FILES_STATUS_OK;
        }
        if (ustatus != KERNEL_UACCESS_STATUS_OK || copied != sizeof(argpack)) {
            *linux_result = -KERNEL_EINVAL;
            return KERNEL_FILES_STATUS_OK;
        }
        user_sigmask = argpack.sigmask_ptr;
        sigsetsize = (size_t)argpack.sigsetsize;
    }

    err = poll_compute_deadline(mm,
                                user_timeout,
                                &has_timeout,
                                &immediate,
                                &target_monotonic_ns,
                                &zero_timeout);
    if (err != 0) {
        *linux_result = err;
        return KERNEL_FILES_STATUS_OK;
    }

    err = poll_setup_sigmask(mm,
                             task,
                             user_sigmask,
                             sigsetsize,
                             &saved_mask,
                             &mask_modified);
    if (err != 0) {
        *linux_result = err;
        return KERNEL_FILES_STATUS_OK;
    }

    size_t words = ((size_t)nfds + 63U) / 64U;
    size_t bytes = words * sizeof(uint64_t);

    /* Keep the common one-word sets packed and clear only their six words. */
    if (words <= 1U) {
        for (unsigned i = 0; i < 6; ++i) stack_fds[i] = 0;
    } else {
        if (words <= inline_words) {
            __builtin_memset(stack_fds, 0, 6U * bytes);
        } else {
            enum kernel_heap_status hs = kernel_heap_allocate(
                files->heap, 6U * bytes, &heap_bitsets);
            if (hs != KERNEL_HEAP_STATUS_OK) {
                poll_restore_sigmask(task, saved_mask, mask_modified, 0);
                *linux_result = -KERNEL_ENOMEM;
                return KERNEL_FILES_STATUS_OK;
            }
            memset(heap_bitsets, 0, 6U * bytes);
            in_rfds = heap_bitsets;
        }
        in_wfds = in_rfds + words;
        in_efds = in_wfds + words;
        out_rfds = in_efds + words;
        out_wfds = out_rfds + words;
        out_efds = out_wfds + words;
    }

    int ret = 0;
    int total_bits = 0;
    if (bytes > 0U) {
        size_t copied = 0U;
        if (user_readfds != 0U) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_from_user(mm,
                                      in_rfds,
                                      user_readfds,
                                      bytes,
                                      &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
                goto cleanup;
            }
        }
        if (user_writefds != 0U) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_from_user(mm,
                                      in_wfds,
                                      user_writefds,
                                      bytes,
                                      &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
                goto cleanup;
            }
        }
        if (user_exceptfds != 0U) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_from_user(mm,
                                      in_efds,
                                      user_exceptfds,
                                      bytes,
                                      &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
                goto cleanup;
            }
        }
    }

    if (nfds % 64) {
        uint64_t mask=(UINT64_C(1)<<(nfds%64))-1;
        in_rfds[words-1]&=mask;
        in_wfds[words-1]&=mask;
        in_efds[words-1]&=mask;
    }
    ret = kernel_files_scan_select(files, (unsigned)nfds, in_rfds, in_wfds, in_efds,
        out_rfds, out_wfds, immediate, &snapshot);
    if (ret < 0) {
        poll_release(files, snapshot.active, snapshot.count);
        goto cleanup;
    }
    total_bits = ret;
    if (!snapshot.count && (total_bits || immediate)) {
        poll_restore_sigmask(task, saved_mask, mask_modified, 0);
        sigmask_restored = 1;
        goto copy_fds;
    }

    /* The scan already classified and pinned these endpoints. If there
     * is no reason to sleep, reuse them directly without a second service
     * selection pass or constructing the waiter's stack frame. */
#if BOAROS_MAX_CPUS > 1
    if ((immediate || total_bits) && !snapshot.other_sources) {
        total_bits += kernel_files_select_unix_ready(files, &snapshot, out_rfds, out_wfds, out_efds);
        poll_restore_sigmask(task, saved_mask, mask_modified, 0);
        sigmask_restored = 1;
        goto copy_fds;
    }
#endif
    ret = core_poll_run(files, task, NULL, snapshot.count, target_monotonic_ns,
                        immediate || total_bits, mask_modified, saved_mask, snapshot.active);
    sigmask_restored = 1;

    if (ret >= 0) {
        for (uint32_t i = 0; i < snapshot.count; i++) {
            const struct kernel_pollfd *pfd = &snapshot.active[i].pfd;
            total_bits += select_result(pfd, pfd->revents, out_rfds, out_wfds, out_efds);
        }
    }

copy_fds:
    if (ret >= 0) {
        size_t copied = 0U;
        if (user_readfds != 0U) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_to_user(mm,
                                    user_readfds,
                                    out_rfds,
                                    bytes,
                                    &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
            }
        }
        if (user_writefds != 0U && ret >= 0) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_to_user(mm,
                                    user_writefds,
                                    out_wfds,
                                    bytes,
                                    &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
            }
        }
        if (user_exceptfds != 0U && ret >= 0) {
            enum kernel_uaccess_status ustatus =
                kernel_copy_to_user(mm,
                                    user_exceptfds,
                                    out_efds,
                                    bytes,
                                    &copied);
            if (ustatus == KERNEL_UACCESS_STATUS_FAULT) {
                ret = -KERNEL_EFAULT;
            }
        }
        if (ret >= 0) {
            ret = total_bits;
        }
    }

cleanup:
    if (!sigmask_restored) {
        poll_restore_sigmask(task, saved_mask, mask_modified, 0);
    }
    if (snapshot.active != stack_active)
        kernel_heap_release(files->heap, snapshot.active);
    if (heap_bitsets != 0) {
        kernel_heap_release(files->heap, heap_bitsets);
    }

    poll_write_remaining_timeout(mm,
                                 task,
                                 user_timeout,
                                 has_timeout,
                                 zero_timeout,
                                 target_monotonic_ns);

    *linux_result = ret;
    return KERNEL_FILES_STATUS_OK;
}
