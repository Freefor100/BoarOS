#include <kernel/scheduler.h>
#include "private.h"
#include "../open_file_internal.h"
#include "../record_lock.h"
#include "../vfs_internal.h"

#include <arch/context.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/open_file.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/uaccess.h>

#include <stdint.h>

/* RV64 asm-generic struct flock, including its four-byte trailing padding. */
struct linux_flock {
    int16_t type, whence;
    int64_t start, length;
    int32_t pid;
};
_Static_assert(sizeof(struct linux_flock) == 32, "RV64 flock ABI");

/* The fixed Linux baseline bounds POSIX deadlock-chain traversal at ten.
 * Only stack-live traditional wait requests participate. An edge is used
 * only while its blocking lock still exists; releases can wake a waiter
 * before that task has resumed to remove the edge. */
struct lock_wait_edge {
    struct lock_wait_edge *next;
    struct kernel_record_lock_state *state;
    const void *owner, *blocker;
    int64_t start, end;
    int16_t type;
};

static struct lock_wait_edge *waiting_locks;
#if BOAROS_MAX_CPUS > 1
static struct kernel_raw_lock graph_lock = {
    .rank = KERNEL_RAW_RANK_RECORD_GRAPH, .initialized = KERNEL_RAW_INITIALIZED
};
#define GRAPH_SCOPE() KERNEL_RAW_SCOPE(graph_guard, &graph_lock)
#else
#define GRAPH_SCOPE() KERNEL_IRQ_SCOPE(graph_guard)
#endif

static int deadlocked(const void *owner, const void *requester, int depth)
{
    if (depth >= 10) return 0;
    for (struct lock_wait_edge *edge = waiting_locks; edge;
         edge = edge->next) {
        if (edge->owner != owner) continue;
        struct kernel_record_lock_conflict current;
        kernel_record_lock_get(edge->state, edge->owner, 0,
                               edge->start, edge->end, edge->type, &current);
        if (current.kind || current.owner != edge->blocker) continue;
        if (edge->blocker == requester ||
            deadlocked(edge->blocker, requester, depth + 1)) return 1;
    }
    return 0;
}

static void remove_wait_edge(struct lock_wait_edge *edge)
{
    GRAPH_SCOPE();
    struct lock_wait_edge **cursor = &waiting_locks;
    while (*cursor && *cursor != edge) cursor = &(*cursor)->next;
    if (!*cursor) __builtin_trap();
    *cursor = edge->next;
}

static enum kernel_files_status drop_pin(
    struct kernel_files *files,
    struct kernel_open_file_description **file)
{
    enum kernel_open_file_status status = kernel_open_file_release(file);
    if (status == KERNEL_OPEN_FILE_STATUS_OK) return KERNEL_FILES_STATUS_OK;
    if (status == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED && *file) {
        kernel_files_queue_description(files, *file);
        *file = 0;
        return KERNEL_FILES_STATUS_CLEANUP_REQUIRED;
    }
    return KERNEL_FILES_STATUS_STATE;
}

static int range_from_flock(const struct linux_flock *flock,
                            struct kernel_open_file_description *file,
                            int64_t *start, int64_t *end)
{
    int64_t base;
    if (flock->whence == 0) base = 0;
    else if (flock->whence == 1) {
        uint64_t offset = __atomic_load_n(&file->offset, __ATOMIC_RELAXED);
        if (offset > INT64_MAX) return -KERNEL_EOVERFLOW;
        base = (int64_t)offset;
    } else if (flock->whence == 2) {
        uint64_t size = kernel_open_file_size(file);
        if (size > INT64_MAX) return -KERNEL_EOVERFLOW;
        base = (int64_t)size;
    } else return -KERNEL_EINVAL;
    if (__builtin_add_overflow(base, flock->start, start))
        return -KERNEL_EOVERFLOW;
    if (*start < 0) return -KERNEL_EINVAL;
    if (flock->length > 0) {
        if (__builtin_add_overflow(*start, flock->length - 1, end))
            return -KERNEL_EOVERFLOW;
    } else if (flock->length < 0) {
        int64_t lower;
        if (__builtin_add_overflow(*start, flock->length, &lower) ||
            lower < 0) return -KERNEL_EINVAL;
        *end = *start - 1;
        *start = lower;
    } else *end = INT64_MAX;
    return 0;
}

enum kernel_files_status kernel_files_fcntl_lock(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_task *task, int64_t fd, uint64_t command,
    uint64_t user_flock, int64_t *linux_result)
{
    struct linux_flock flock;
    struct kernel_open_file_description *file = 0;
    struct kernel_vfs_node *node;
    struct kernel_record_lock_state *state;
    struct kernel_record_lock **owner_head;
    struct kernel_record_lock_conflict found;
    enum kernel_files_status status;
    enum kernel_uaccess_status access;
    kernel_pid_t tgid = 0;
    size_t copied = 0;
    int64_t start, end;
    int result;
    uint8_t kind = command >= KERNEL_FILES_F_OFD_GETLK ? 1U : 0U;
    int query = command == KERNEL_FILES_F_GETLK ||
                command == KERNEL_FILES_F_OFD_GETLK;
    int wait = command == KERNEL_FILES_F_SETLKW ||
               command == KERNEL_FILES_F_OFD_SETLKW;
    if (!kernel_files_is_live(files) || !mm || !task || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    status = kernel_files_pin_data(files, fd, &file, linux_result);
    if (status != KERNEL_FILES_STATUS_OK || !file) return status;
    access = kernel_copy_from_user(mm, &flock, user_flock,
                                    sizeof(flock), &copied);
    if (access == KERNEL_UACCESS_STATUS_FAULT) {
        *linux_result = -KERNEL_EFAULT;
        goto out;
    }
    if (access != KERNEL_UACCESS_STATUS_OK || copied != sizeof(flock)) {
        status = KERNEL_FILES_STATUS_STATE;
        goto out;
    }
    /* fd pin 先于复制；有效 fd 的坏 flock 不能被对象类型错误遮蔽。 */
    if (query && !kind && flock.type != 0 && flock.type != 1) {
        *linux_result = -KERNEL_EINVAL;
        goto out;
    }
    result = range_from_flock(&flock, file, &start, &end);
    if (result) { *linux_result = result; goto out; }
    if (flock.type < 0 || flock.type > 2) {
        *linux_result = -KERNEL_EINVAL;
        goto out;
    }
    if (!query && flock.type == 0 && !kernel_open_file_readable(file)) {
        *linux_result = -KERNEL_EBADF;
        goto out;
    }
    if (!query && flock.type == 1 && (kernel_open_file_flags(file) & 3U) == 0U) {
        *linux_result = -KERNEL_EBADF;
        goto out;
    }
    if (kind && flock.pid != 0) { *linux_result = -KERNEL_EINVAL; goto out; }
    node = kernel_open_file_node(file);
    if (!node) { *linux_result = -KERNEL_EBADF; goto out; }
    state = kernel_vfs_node_record_locks(node);
    owner_head = kind ? &file->record_locks : &files->record->record_locks;
    if (!query && !kind && flock.type != 2 && kernel_task_tgid(task, &tgid) != KERNEL_TASK_STATUS_OK) {
        status = KERNEL_FILES_STATUS_STATE;
        goto out;
    }
    const void *owner = kind ? (const void *)file : (const void *)files->record;
    struct kernel_raw_rwlock *owner_lock = kind ? NULL : &files->record->metadata_lock;
    if (query) {
        result = kernel_record_lock_get(state, owner, kind, start, end, flock.type, &found);
    } else {
        for (;;) {
            result = kernel_record_lock_set(state, owner_head, owner, kind,
                        (int32_t)tgid, start, end, flock.type, files->heap, owner_lock);
            if (result != -KERNEL_EAGAIN || !wait) break;
            struct lock_wait_edge edge = { .state = state, .owner = owner,
                .start = start, .end = end, .type = flock.type };
            KERNEL_IRQ_SCOPE(irq);
            if (!kind) {
                GRAPH_SCOPE();
                kernel_record_lock_get(state, owner, kind, start, end, flock.type, &found);
                if (!found.owner) continue;
                if (!found.kind && deadlocked(found.owner, owner, 0)) {
                    result = -KERNEL_EDEADLK;
                    break;
                }
                edge.blocker = found.owner;
                edge.next = waiting_locks;
                waiting_locks = &edge;
            }
            /* Rebuild a traditional edge if the blocker changed before
             * registration. Unlock publishes the tree before waking us. */
            enum kernel_wait_wake_reason reason;
            enum kernel_scheduler_status sleep_status =
                KERNEL_WAIT_RECHECK(&state->waiters, 0U, 1, &reason,
                    (kernel_record_lock_get(state, owner, kind, start, end, flock.type, &found),
                     found.owner && (kind || found.owner == edge.blocker)));
            if (!kind) remove_wait_edge(&edge);
            if (sleep_status != KERNEL_SCHEDULER_STATUS_OK) {
                status = KERNEL_FILES_STATUS_STATE;
                goto out;
            }
            if (reason == KERNEL_WAIT_SIGNALLED) {
                kernel_signal_note_syscall_restart(task);
                result = -KERNEL_ERESTARTSYS;
                break;
            }
            if (!kind && !kernel_files_fd_matches(files, fd, file)) {
                result = -KERNEL_EBADF;
                break;
            }
        }
        /* close可在首次锁发布前摘槽；接纳后重查实际OFD身份，
         * 关闭已经发生时撤销本inode的传统锁，不留下失去fd的owner。 */
        if (!result && !kind && flock.type!=2 && !kernel_files_fd_matches(files,fd,file)) {
            kernel_record_lock_release(state, owner_head, files->heap, owner_lock);
            result=-KERNEL_EBADF;
        }
    }
    if (result) { *linux_result = result; goto out; }
    if (query) {
        flock.type = found.type;
        if (found.type != 2) {
            flock.whence = 0;
            flock.start = found.start;
            flock.length = found.end == INT64_MAX
                         ? 0 : found.end - found.start + 1;
            flock.pid = kernel_task_lock_owner_user_number(found.pid);
        }
        copied = 0;
        access = kernel_copy_to_user(mm, user_flock, &flock,
                                      sizeof(flock), &copied);
        if (access == KERNEL_UACCESS_STATUS_FAULT)
            *linux_result = -KERNEL_EFAULT;
        else if (access != KERNEL_UACCESS_STATUS_OK ||
                 copied != sizeof(flock)) {
            status = KERNEL_FILES_STATUS_STATE;
            goto out;
        }
        else *linux_result = 0;
    } else *linux_result = 0;
out:
    {
        enum kernel_files_status release_status = drop_pin(files, &file);
        return status == KERNEL_FILES_STATUS_STATE ? status : release_status;
    }
}
