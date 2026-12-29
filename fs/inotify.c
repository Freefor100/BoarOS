#include <kernel/inotify.h>
#include <kernel/async_io.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/fs_context.h>
#include <kernel/task.h>
#include <kernel/wait_internal.h>
#include "char_device_internal.h"
#include "files/private.h"
#include "notify_fdinfo.h"
#include "open_file_internal.h"
#include "uaccess_iov_internal.h"
#include "vfs_objects.h"
#include "vfs_notify.h"
#include "../third_party/lwext4/include/misc/tree.h"
#include <string.h>

#define IN_NONBLOCK 04000U
#define IN_CLOEXEC 02000000U
#define IN_ONLYDIR 0x01000000U
#define IN_DONT_FOLLOW 0x02000000U
#define IN_EXCL_UNLINK 0x04000000U
#define IN_MASK_CREATE 0x10000000U
#define IN_MASK_ADD 0x20000000U
#define IN_ONESHOT 0x80000000U
#define IN_Q_OVERFLOW 0x4000U
#define IN_IGNORED 0x8000U
#define IN_EVENTS 0xfffU
#define IN_ALLOWED (IN_EVENTS|VFS_NOTIFY_UNMOUNT|IN_Q_OVERFLOW|IN_IGNORED|VFS_NOTIFY_ISDIR| \
    IN_ONLYDIR|IN_DONT_FOLLOW|IN_EXCL_UNLINK|IN_MASK_CREATE|IN_MASK_ADD|IN_ONESHOT)
#define IN_BUCKETS 256U
#define IN_WD_BUCKETS 256U
#define IN_WD_MAX_CHAIN 16U

struct notify_event { int32_t wd; uint32_t mask, cookie, len; };
struct event_block {
    struct event_block *next;
    unsigned head, end;
    unsigned char data[4080];
};

static unsigned inotify_limits[KERNEL_INOTIFY_LIMIT_COUNT]={
    [KERNEL_INOTIFY_MAX_INSTANCES]=128,
    [KERNEL_INOTIFY_MAX_WATCHES]=65536,
    [KERNEL_INOTIFY_MAX_EVENTS]=16384
};
unsigned kernel_inotify_limit_get(enum kernel_inotify_limit which)
{ return __atomic_load_n(&inotify_limits[which],__ATOMIC_RELAXED); }
void kernel_inotify_limit_set(enum kernel_inotify_limit which,unsigned value)
{ __atomic_store_n(&inotify_limits[which],value,__ATOMIC_RELAXED); }

struct inotify_group;
RB_HEAD(inotify_descriptors,inotify_mark);
struct inotify_mark {
    struct inotify_group *group;
    struct kernel_heap *heap;
    struct kernel_vfs_instance *instance;
    struct inotify_mark *next, **previous, *group_next, **group_previous;
    struct inotify_mark *retired_next,*dispose_next;
    unsigned references, wd_overflow;
    uint64_t inode;
    int wd;
    uint32_t mask, generation;
    union {
        struct {
            struct inotify_mark *wd_next, **wd_previous;
        };
        RB_ENTRY(inotify_mark) wd_link;
    };
};
struct inotify_fdinfo_cursor {
    struct inotify_fdinfo_cursor *next, **previous;
    struct inotify_mark *mark;
};
struct inotify_group {
    struct kernel_heap *heap;
    struct kernel_uid_account *account;
    struct kernel_wait_queue queue;
    struct kernel_wait_queue async_events;
    struct kernel_wait_cursor notification;
    struct inotify_group *pending;
    struct inotify_mark *marks;
    struct inotify_fdinfo_cursor *fdinfo;
    unsigned mark_count;
    unsigned references, queued, limit, last, next_wd, overflow, pending_wake;
    size_t used;
    /* The descriptor index and the inode and group lists are published together
     * under notify_lock. Cap hash chains even when active descriptors are sparse. */
    struct inotify_mark *descriptors[IN_WD_BUCKETS];
    uint8_t descriptor_counts[IN_WD_BUCKETS];
    struct inotify_descriptors overflow_descriptors;
    struct event_block *first,*tail;
};
static struct kernel_raw_lock notify_lock = {
    .rank=KERNEL_RAW_RANK_OBJECT, .initialized=KERNEL_RAW_INITIALIZED
};
static struct inotify_mark *buckets[IN_BUCKETS];
static struct inotify_group *notifications;

static const struct kernel_vfs_notify_ops inotify_ops;
static const struct kernel_char_device inotify_file_ops;

static struct inotify_mark **bucket(struct kernel_vfs_instance *instance,uint64_t inode)
{
    uintptr_t key=((uintptr_t)instance>>4) ^ inode ^ (inode>>32);
    key ^= key>>8;
    return &buckets[key & (IN_BUCKETS-1)];
}

static int descriptor_compare(const struct inotify_mark *a,const struct inotify_mark *b)
{ return (a->wd>b->wd)-(a->wd<b->wd); }
RB_GENERATE_INTERNAL(inotify_descriptors,inotify_mark,wd_link,descriptor_compare,static inline)

static unsigned descriptor_slot(int wd)
{
    return (unsigned)wd&(IN_WD_BUCKETS-1);
}

static void descriptor_insert(struct inotify_mark *mark)
{
    struct inotify_group *group=mark->group;
    unsigned slot=descriptor_slot(mark->wd);
    mark->wd_overflow=group->descriptor_counts[slot]==IN_WD_MAX_CHAIN;
    if (mark->wd_overflow) {
        if (RB_INSERT(inotify_descriptors,&group->overflow_descriptors,mark)) __builtin_trap();
        return;
    }
    struct inotify_mark **head=&group->descriptors[slot];
    mark->wd_next=*head;
    mark->wd_previous=head;
    if (*head) (*head)->wd_previous=&mark->wd_next;
    *head=mark;
    group->descriptor_counts[slot]++;
}

static void descriptor_remove(struct inotify_mark *mark)
{
    struct inotify_group *group=mark->group;
    if (mark->wd_overflow) {
        RB_REMOVE(inotify_descriptors,&group->overflow_descriptors,mark);
        return;
    }
    *mark->wd_previous=mark->wd_next;
    if (mark->wd_next) mark->wd_next->wd_previous=mark->wd_previous;
    group->descriptor_counts[descriptor_slot(mark->wd)]--;
}

/* A pinned mark or open file owns the group. Allocate only at a block
 * boundary and recheck mark membership after reacquiring notify_lock. */
static struct event_block *prepare_events(struct inotify_group *group,
    struct kernel_raw_guard *guard,unsigned bytes)
{
    struct event_block *block=NULL;
    if (group->queued<group->limit &&
        sizeof(group->tail->data)-group->tail->end<bytes+sizeof(struct notify_event)) {
        kernel_raw_lock_release(guard);
        (void)kernel_heap_allocate_nosleep(group->heap,sizeof(*block),(void **)&block);
        kernel_raw_lock_acquire(&notify_lock,guard);
    }
    return block;
}
static void group_put(struct inotify_group *group)
{
    unsigned last;
    {
        KERNEL_RAW_SCOPE(guard,&notify_lock);
        if (!group->references) __builtin_trap();
        last=!--group->references;
        if (last) group->account->inotify_groups--;
    }
    if (last) {
        if (kernel_wait_queue_destroy(&group->queue)) __builtin_trap();
        if (kernel_wait_queue_destroy(&group->async_events)) __builtin_trap();
        kernel_uid_account_put(group->account);
        while (group->first) {
            struct event_block *block=group->first;
            group->first=block->next;
            kernel_heap_release(group->heap,block);
        }
        kernel_heap_release(group->heap,group);
    }
}

/* Poll subscriptions and sleeping readers are borrowed before publication
 * leaves the lock. The group survives even if the last OFD is closed meanwhile. */
static void notify_readers(struct inotify_group *group)
{
    if (group->pending_wake ||
        !kernel_wait_cursor_prepare(&group->queue,&group->notification)) return;
    group->pending_wake=1;
    group->references++;
    group->pending=notifications;
    notifications=group;
}
static void drain_notifications(void)
{
    for (;;) {
        struct inotify_group *group;
        struct kernel_wait_cursor cursor;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            group=notifications;
            if (!group) return;
            notifications=group->pending;
            cursor=group->notification;
            group->notification=(struct kernel_wait_cursor){0};
            group->pending_wake=0;
        }
        kernel_wait_cursor_wake(&cursor,1);
        group_put(group);
    }
}

static int enqueue(struct inotify_group *group,int wd,uint32_t mask,uint32_t cookie,
    const char *name,unsigned length,struct kernel_wait_cursor *async,struct event_block **spare)
{
    struct notify_event event={wd,mask,cookie,(length+15U)&~15U};
    struct event_block *tail=group->tail;
    if (group->queued && group->queued<group->limit) {
        struct notify_event last;
        memcpy(&last,tail->data+group->last,sizeof(last));
        if (last.wd==wd && last.mask==mask && last.cookie==cookie && last.len==event.len &&
            (!length || !memcmp(tail->data+group->last+sizeof(last),name,length))) return 0;
    }
    /* One header remains available even when the next allocation fails. */
    int full=tail->end+2*sizeof(event)+event.len>sizeof(tail->data);
    if (group->queued>=group->limit || (full && !*spare)) {
        if (group->overflow) return 0;
        event=(struct notify_event){-1,IN_Q_OVERFLOW,0,0};
        length=0;
        group->overflow=1;
    } else if (full) {
        group->tail=tail->next=*spare;
        tail=*spare;
        *spare=NULL;
        tail->next=NULL;
        tail->head=tail->end=0;
    }
    group->last=tail->end;
    memcpy(tail->data+tail->end,&event,sizeof(event));
    tail->end+=sizeof(event);
    if (length) {
        memcpy(tail->data+tail->end,name,length);
        memset(tail->data+tail->end+length,0,event.len-length);
        tail->end+=event.len;
    }
    group->queued++;
    group->used+=sizeof(event)+event.len;
    notify_readers(group);
    if (async && kernel_wait_cursor_prepare_event(&group->async_events,async,KERNEL_ASYNC_POLL_IN,NULL))
        group->references++;
    return 1;
}

static void mark_get_locked(struct inotify_mark *mark)
{
    if (!mark->references || mark->references==UINT32_MAX || mark->group->references==UINT32_MAX)
        __builtin_trap();
    mark->references++;mark->group->references++;
}
static void remove_mark(struct inotify_mark *mark,struct inotify_mark **retired,
    struct kernel_wait_cursor *async,struct event_block **spare)
{
    if (async) enqueue(mark->group,mark->wd,IN_IGNORED,0,NULL,0,async,spare);
    /* A borrowed removed mark retains its traversal successor. The dispose
     * chain is separate, so concurrent removals never overwrite a walker. */
    mark->retired_next=NULL;
    if (mark->references>1 && mark->next) {
        mark_get_locked(mark->next);mark->retired_next=mark->next;
    }
    *mark->previous=mark->next;
    if (mark->next) mark->next->previous=mark->previous;
    *mark->group_previous=mark->group_next;
    if (mark->group_next) mark->group_next->group_previous=mark->group_previous;
    for (struct inotify_fdinfo_cursor *cursor = mark->group->fdinfo; cursor; cursor = cursor->next)
        if (cursor->mark == mark) cursor->mark = mark->group_next;
    mark->group->mark_count--;
    descriptor_remove(mark);
    if (!--mark->instance->notify_marks) {
        __atomic_store_n(&mark->instance->notify_ops,NULL,__ATOMIC_RELEASE);
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
        __atomic_fetch_sub(&kernel_vfs_notify_active_instances,1U,__ATOMIC_RELEASE);
#endif
    }
    mark->group->account->inotify_marks--;
    mark->previous=NULL;mark->group_previous=NULL;
    if (!--mark->references) {mark->dispose_next=*retired;*retired=mark;}
}
static void dispose_marks(struct inotify_mark *list)
{
    while (list) {
        struct inotify_mark *next=list->dispose_next;
        kernel_heap_release(list->heap,list);
        list=next;
    }
}
static void mark_put(struct inotify_mark *mark)
{
    while (mark) {
        struct inotify_mark *next=NULL;
        struct inotify_group *group=mark->group;
        int release;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            if (!mark->references) __builtin_trap();
            release=!--mark->references;
            if (release) {if (mark->previous) __builtin_trap();next=mark->retired_next;}
        }
        if (release) kernel_heap_release(mark->heap,mark);
        group_put(group);
        mark=next;
    }
}
static void deliver_async(struct inotify_group *group,struct kernel_wait_cursor *cursor)
{
    if (!cursor->queue) return;
    kernel_wait_cursor_wake(cursor,1);group_put(group);
}
static void emit(struct kernel_vfs_instance *instance,uint64_t inode,uint32_t mask,
    uint32_t cookie,const char *name,int detached)
{
    struct inotify_mark *m;
    {KERNEL_RAW_SCOPE(guard,&notify_lock);m=*bucket(instance,inode);if (m) mark_get_locked(m);}
    if (!m) return;
    unsigned length=name?(unsigned)strlen(name)+1:0;
    if (length>256) __builtin_trap();
    unsigned bytes=sizeof(struct notify_event)+((length+15U)&~15U);
    while (m) {
        struct inotify_mark *next,*retired=NULL;
        struct inotify_group *group=m->group;
        struct kernel_wait_cursor async[2]={{0},{0}};
        struct event_block *spare=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            if (m->previous && m->instance==instance && m->inode==inode &&
                ((m->mask&mask&IN_EVENTS) || (mask&VFS_NOTIFY_DELETE_SELF)))
                spare=prepare_events(group,&guard,bytes+
                    ((m->mask&IN_ONESHOT || mask&VFS_NOTIFY_DELETE_SELF)?sizeof(struct notify_event):0));
            next=m->previous?m->next:m->retired_next;
            if (next) mark_get_locked(next);
            if (m->previous && m->instance==instance && m->inode==inode) {
                if ((m->mask&mask&IN_EVENTS) && !(detached && (m->mask&IN_EXCL_UNLINK))) {
                    enqueue(group,m->wd,mask,cookie,name,length,&async[0],&spare);
                    if (m->mask&IN_ONESHOT) remove_mark(m,&retired,&async[1],&spare);
                }
                if (m->previous && (mask&VFS_NOTIFY_DELETE_SELF)) remove_mark(m,&retired,&async[1],&spare);
            }
        }
        if (spare) kernel_heap_release(group->heap,spare);
        deliver_async(group,&async[0]);deliver_async(group,&async[1]);
        dispose_marks(retired);mark_put(m);m=next;
    }
    drain_notifications();
}
static void unmount(struct kernel_vfs_instance *instance)
{
    /* Last-view retirement excludes new marks. Return each bucket's storage
     * without holding the lock across the full filesystem teardown. */
    for (unsigned i=0;i<IN_BUCKETS;i++) {
        struct inotify_mark *m;
        {KERNEL_RAW_SCOPE(guard,&notify_lock);m=buckets[i];if (m)mark_get_locked(m);}
        while (m) {
            struct inotify_mark *next,*retired=NULL;
            struct inotify_group *group=m->group;
            struct kernel_wait_cursor async[2]={{0},{0}};
            struct event_block *spare=NULL;
            {
                KERNEL_RAW_SCOPE(guard,&notify_lock);
                if (m->previous && m->instance==instance)
                    spare=prepare_events(group,&guard,2*sizeof(struct notify_event));
                next=m->previous?m->next:m->retired_next;
                if (next)mark_get_locked(next);
                if (m->previous && m->instance==instance) {
                    enqueue(group,m->wd,VFS_NOTIFY_UNMOUNT,0,NULL,0,&async[0],&spare);
                    remove_mark(m,&retired,&async[1],&spare);
                }
            }
            if (spare) kernel_heap_release(group->heap,spare);
            deliver_async(group,&async[0]);deliver_async(group,&async[1]);
            dispose_marks(retired);mark_put(m);m=next;
        }
    }
    drain_notifications();
}
static const struct kernel_vfs_notify_ops inotify_ops={emit,unmount};

static void release_group(void *object)
{
    struct inotify_group *group=object;
    for (;;) {
        struct inotify_mark *retired=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            if (!group->marks) break;
            for (unsigned i=0;i<32 && group->marks;i++)
                remove_mark(group->marks,&retired,NULL,NULL);
        }
        dispose_marks(retired);
    }
    if (kernel_wait_queue_close(&group->queue)) __builtin_trap();
    if (kernel_wait_queue_close(&group->async_events)) __builtin_trap();
    group_put(group);
}

static int64_t read_events(struct inotify_group *group,struct kernel_mm *mm,
    struct kernel_uaccess_iov_cursor *cursor,uint64_t count,uint32_t flags)
{
    uint64_t done=0;
    for (;;) {
        struct kernel_wait_token token;
        unsigned char record[sizeof(struct notify_event)+256];
        unsigned size=0;
        struct event_block *retired=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            if (group->used) {
                struct event_block *block=group->first;
                struct notify_event event;
                memcpy(&event,block->data+block->head,sizeof(event));
                size=sizeof(event)+event.len;
                if (size>count-done) return done?(int64_t)done:-KERNEL_EINVAL;
                memcpy(record,block->data+block->head,size);
                block->head+=size;
                if (block->head==block->end) {
                    if (block->next) {
                        group->first=block->next;
                        retired=block;
                    } else block->head=block->end=0;
                }
                group->queued--;
                group->used-=size;
                if (event.mask==IN_Q_OVERFLOW) group->overflow=0;
            } else if (done || (flags&IN_NONBLOCK)) {
                return done?(int64_t)done:-KERNEL_EAGAIN;
            } else if (kernel_wait_prepare(&group->queue,0,1,&token)) {
                return -KERNEL_EIO;
            }
        }
        if (retired) kernel_heap_release(group->heap,retired);
        if (size) {
            size_t copied=0;
            if (kernel_copy_to_user_iov(mm,cursor,record,size,&copied) || copied!=size)
                return -KERNEL_EFAULT;
            done+=size;
        } else {
            enum kernel_wait_wake_reason reason;
            enum kernel_scheduler_status status=kernel_wait_park(&token,&reason);
            if (kernel_wait_finish(&token) || status) return -KERNEL_EIO;
            if (reason==KERNEL_WAIT_SIGNALLED) return -KERNEL_ERESTARTSYS;
        }
    }
}
static enum kernel_files_status inotify_readv(void *object,struct kernel_task *task,
    struct kernel_files *files,struct kernel_open_file_description **owner,void **iov_owner,
    struct kernel_mm *mm,const struct kernel_uaccess_iovec *iov,size_t count,
    uint64_t bytes,uint32_t flags,int64_t *result)
{
    (void)task;(void)files;(void)owner;(void)iov_owner;
    *result=0;
    /* Linux's readv adapter invokes the scalar reader per nonempty segment.
     * A record must fit in a single segment and is never split between two. */
    for (size_t i=0;i<count;i++) {
        uint64_t length=iov[i].length;
        if (length>bytes) length=bytes;
        if (!length && iov_owner) continue;
        struct kernel_uaccess_iov_cursor cursor={iov+i,1,0,0};
        int64_t got=read_events(object,mm,&cursor,length,flags);
        if (got<0) {
            if (!*result) *result=got;
            break;
        }
        *result+=got;
        bytes-=got;
        if ((uint64_t)got!=length || !bytes) break;
    }
    return KERNEL_FILES_STATUS_OK;
}
static uint32_t inotify_poll(void *object,uint32_t flags,uint32_t requested,
    struct kernel_wait_queue **queue)
{
    (void)flags;(void)requested;
    struct inotify_group *group=object;
    KERNEL_RAW_SCOPE(guard,&notify_lock);
    if (queue) *queue=&group->queue;
    return group->used?KERNEL_POLLIN|KERNEL_POLLRDNORM:0;
}
static struct kernel_wait_queue *inotify_async_source(void *object)
{return &((struct inotify_group *)object)->async_events;}
static int inotify_ioctl(void *object,struct kernel_task *task,struct kernel_files *files,
    struct kernel_open_file_description **owner,struct kernel_mm *mm,uint64_t cmd,uint64_t arg)
{
    (void)task;(void)files;(void)owner;
    if (cmd!=0x541b) return -KERNEL_ENOTTY; /* FIONREAD */
    struct inotify_group *group=object;
    uint32_t bytes;
    { KERNEL_RAW_SCOPE(guard,&notify_lock);bytes=group->used; }
    size_t copied=0;
    return kernel_copy_to_user(mm,arg,&bytes,sizeof(bytes),&copied) ||
        copied!=sizeof(bytes)?-KERNEL_EFAULT:0;
}
static const struct kernel_char_device inotify_file_ops={
    .kind=KERNEL_OPEN_FILE_KIND_INOTIFY, .release=release_group,
    .readv=inotify_readv, .poll=inotify_poll, .ioctl=inotify_ioctl,.async_source=inotify_async_source
};

struct inotify_fdinfo_row {
    struct kernel_vfs_handle handle;
    uint64_t device;
    uint32_t wd, mask, handle_type;
};

/* The OFD keeps the group alive. Allocate before linking the cursor so that
 * the bounded mark snapshots and formatting cannot block with a live cursor. */
int kernel_inotify_fdinfo(const struct kernel_open_file_description *file,
                         struct kernel_heap *heap, char **buffer, size_t *length)
{
    const size_t line_capacity =
        sizeof("inotify wd: ino: sdev: mask: ignored_mask:0 fhandle-bytes: fhandle-type: f_handle:\n") - 1 +
        2 * (4 * sizeof(uint32_t) + sizeof(uint64_t) + sizeof(size_t) + sizeof(struct kernel_vfs_handle));
    struct inotify_group *group = file->device_instance;
    struct inotify_fdinfo_cursor cursor;
    char *text;
    size_t capacity = 0;
    for (;;) {
        {
            KERNEL_RAW_SCOPE(guard, &notify_lock);
            if (!group->mark_count) return 0;
            capacity = group->mark_count;
        }
        enum kernel_heap_status allocation = kernel_heap_allocate(
            heap, *length + capacity * line_capacity + 1, (void **)&text);
        if (allocation) return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        {
            KERNEL_RAW_SCOPE(guard, &notify_lock);
            if (group->mark_count <= capacity) {
                cursor = (struct inotify_fdinfo_cursor){group->fdinfo, &group->fdinfo, group->marks};
                if (cursor.next) cursor.next->previous = &cursor.next;
                group->fdinfo = &cursor;
                break;
            }
        }
        kernel_heap_release(heap, text);
    }

    memcpy(text, *buffer, *length);
    char *out = text + *length;
    for (;;) {
        struct inotify_fdinfo_row rows[4];
        size_t count = 0;
        {
            KERNEL_RAW_SCOPE(guard, &notify_lock);
            while (count < sizeof(rows) / sizeof(rows[0]) && cursor.mark) {
                const struct inotify_mark *mark = cursor.mark;
                const struct kernel_vfs_export_ops *export = mark->instance->ops->export;
                struct inotify_fdinfo_row *row = &rows[count++];
                *row = (struct inotify_fdinfo_row){
                    .handle = {.inode = mark->inode, .generation = mark->generation},
                    .device = mark->instance->device_id, .wd = (uint32_t)mark->wd, .mask = mark->mask,
                };
                if (export) {
                    row->handle_type = export->type;
                    export->filesystem(mark->instance, row->handle.filesystem);
                }
                cursor.mark = mark->group_next;
            }
            if (!count) {
                *cursor.previous = cursor.next;
                if (cursor.next) cursor.next->previous = cursor.previous;
            }
        }
        if (!count) break;
        for (size_t i = 0; i < count; i++) {
            const struct inotify_fdinfo_row *row = &rows[i];
            out = notify_fdinfo_field(out, "inotify wd:", row->wd);
            out = notify_fdinfo_field(out, " ino:", row->handle.inode);
            out = notify_fdinfo_field(out, " sdev:", notify_fdinfo_device(row->device));
            out = notify_fdinfo_field(out, " mask:", row->mask);
            out = notify_fdinfo_field(out, " ignored_mask:", 0);
            if (row->handle_type)
                out = notify_fdinfo_handle(out, &row->handle, row->handle_type);
            *out++ = '\n';
        }
    }
    *out = 0;
    kernel_heap_release(heap, *buffer);
    *buffer = text;
    *length = (size_t)(out - text);
    return 0;
}

static int reserve_instance(struct kernel_uid_account *account)
{
    KERNEL_RAW_SCOPE(guard,&notify_lock);
    if (account->inotify_groups>=kernel_inotify_limit_get(KERNEL_INOTIFY_MAX_INSTANCES))
        return -KERNEL_EMFILE;
    account->inotify_groups++;
    return 0;
}

static enum kernel_files_status create(struct kernel_files *files,uint32_t flags,int64_t *result)
{
    if (flags&~(IN_CLOEXEC|IN_NONBLOCK)) {*result=-KERNEL_EINVAL;return 0;}
    unsigned fd;int error=0;
    enum kernel_files_status status=kernel_files_find_free_fd(files,&fd,&error);
    if (status || error) {*result=error;return status;}
    KERNEL_FILES_RESERVATION_SCOPE(reservation);
    reservation.files=files;reservation.fd=fd;
    struct inotify_group *group=NULL;
    struct kernel_open_file_description *file=NULL;
    const struct kernel_credentials *cred=kernel_credentials_current();
    struct kernel_uid_account *account=kernel_uid_account_get(files->heap,cred->euid);
    if (!account) {*result=-KERNEL_ENOMEM;return 0;}
    error=reserve_instance(account);
    if (error) {
        kernel_uid_account_put(account);*result=error;return 0;
    }
    if (kernel_heap_allocate_zeroed(files->heap,1,sizeof(*group),(void **)&group) ||
        kernel_heap_allocate_zeroed(files->heap,1,sizeof(*file),(void **)&file)) {
        if (group) kernel_heap_release(files->heap,group);
        {KERNEL_RAW_SCOPE(guard,&notify_lock);account->inotify_groups--;}
        kernel_uid_account_put(account);
        *result=-KERNEL_ENOMEM;return 0;
    }
    group->heap=files->heap;group->references=1;group->account=account;
    group->limit=kernel_inotify_limit_get(KERNEL_INOTIFY_MAX_EVENTS);
    kernel_wait_queue_init(&group->queue);
    kernel_wait_queue_init(&group->async_events);
    file->heap=files->heap;file->references=1;file->kind=KERNEL_OPEN_FILE_KIND_INOTIFY;
    file->open_flags=flags&IN_NONBLOCK;file->device=&inotify_file_ops;file->device_instance=group;
    file->credentials=kernel_credentials_get(cred);
    kernel_mutex_init(&file->offset_lock,10,(uintptr_t)file);
    status=kernel_files_install_new_owned_at(files,fd,
        flags&IN_CLOEXEC?KERNEL_FILES_FD_CLOEXEC:0,&file);
    if (status) {
        if (kernel_open_file_release(&file)) __builtin_trap();
        return status;
    }
    reservation.files=NULL;*result=fd;return 0;
}

static int watch_install(struct inotify_group *group,struct kernel_vfs_instance *instance,
    uint64_t inode,uint32_t mask,struct inotify_mark *candidate,struct event_block **first)
{
    struct inotify_mark **head=bucket(instance,inode);
    for (struct inotify_mark *m=*head;m;m=m->next) {
        if (m->group!=group || m->instance!=instance || m->inode!=inode) continue;
        if (mask&IN_MASK_CREATE) return -KERNEL_EEXIST;
        uint32_t bits=mask&(IN_EVENTS|IN_ONESHOT|IN_EXCL_UNLINK);
        m->mask=(mask&IN_MASK_ADD)?m->mask|bits:bits;
        return m->wd;
    }
    if (group->account->inotify_marks>=kernel_inotify_limit_get(KERNEL_INOTIFY_MAX_WATCHES) ||
        group->next_wd==INT32_MAX) return -KERNEL_ENOSPC;
    if (!candidate) return -KERNEL_ENOMEM;
    /* Publish the first mark and its event storage together. Each producer
     * writes the header, name and padding before increasing used. */
    if (!group->first) {
        if (!*first) return -KERNEL_ENOMEM;
        group->first=group->tail=*first;
        group->first->next=NULL;
        group->first->head=group->first->end=0;
        *first=NULL;
    }
    candidate->group=group;candidate->instance=instance;candidate->inode=inode;
    candidate->mask=mask&(IN_EVENTS|IN_ONESHOT|IN_EXCL_UNLINK);
    candidate->wd=(int)++group->next_wd;
    candidate->next=*head;candidate->previous=head;
    if (*head) (*head)->previous=&candidate->next;
    *head=candidate;
    candidate->references=1;candidate->retired_next=NULL;candidate->dispose_next=NULL;
    candidate->group_next=group->marks;candidate->group_previous=&group->marks;
    if (group->marks) group->marks->group_previous=&candidate->group_next;
    group->marks=candidate;
    group->mark_count++;
    descriptor_insert(candidate);
    if (!instance->notify_marks++) {
        __atomic_store_n(&instance->notify_ops,&inotify_ops,__ATOMIC_RELEASE);
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
        __atomic_fetch_add(&kernel_vfs_notify_active_instances,1U,__ATOMIC_RELEASE);
#endif
    }
    group->account->inotify_marks++;
    return candidate->wd;
}
static int watch_add(struct inotify_group *group,const struct kernel_fs_context *fs,
    struct kernel_mm *mm,uint64_t user_path,uint32_t mask)
{
    struct kernel_vfs_path *path=NULL;
    int error;
    {
        struct kernel_task_io_buffer name
            __attribute__((cleanup(kernel_files_path_buffer_release))) = {0};
        if (kernel_files_copy_user_path(mm,user_path,&name,&error)) return -KERNEL_EFAULT;
        if (error) return error;
        if (!*(const char *)name.data) return -KERNEL_ENOENT;
        KERNEL_FS_PATHS(paths,fs);
        error=kernel_vfs_path_resolve(paths.cwd,paths.root,name.data,!(mask&IN_DONT_FOLLOW),&path);
    }
    if (error) return error;
    struct kernel_vfs_node *node=path->file.private_data;
    if ((mask&IN_ONLYDIR) && (node->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR)
        error=-KERNEL_ENOTDIR;
    else error=kernel_vfs_path_permission(path,KERNEL_VFS_MAY_READ);
    if (!error) {
        bool need_block;
        {
            KERNEL_RAW_SCOPE(guard,&notify_lock);
            need_block=!group->first;
            error=watch_install(group,node->instance,node->inode,mask,NULL,NULL);
        }
        if (error==-KERNEL_ENOMEM) {
            struct inotify_mark *candidate=NULL;
            if (!kernel_heap_allocate(group->heap,sizeof(*candidate),(void **)&candidate)) {
                struct event_block *first=NULL;
                if (need_block) (void)kernel_heap_allocate(group->heap,sizeof(*first),(void **)&first);
                candidate->heap=group->heap;
                const struct kernel_vfs_export_ops *export = node->instance->ops->export;
                candidate->generation = export ? export->generation(node) : 0;
                {
                    KERNEL_RAW_SCOPE(guard,&notify_lock);
                    error=watch_install(group,node->instance,node->inode,mask,candidate,&first);
                    if (candidate==group->marks) candidate=NULL;
                }
                if (first) kernel_heap_release(group->heap,first);
                if (candidate) kernel_heap_release(group->heap,candidate);
            }
        }
    }
    if (kernel_vfs_path_release(&path)) __builtin_trap();
    return error;
}

static int watch_remove(struct inotify_group *group,int wd)
{
    struct inotify_mark *retired=NULL;
    struct kernel_wait_cursor async={0};
    struct event_block *spare=NULL;
    int result=-KERNEL_EINVAL;
    {
        KERNEL_RAW_SCOPE(guard,&notify_lock);
        if (group->first) spare=prepare_events(group,&guard,sizeof(struct notify_event));
        struct inotify_mark *m=group->descriptors[descriptor_slot(wd)];
        while (m && m->wd!=wd) m=m->wd_next;
        if (!m && !RB_EMPTY(&group->overflow_descriptors)) {
            struct inotify_mark key={.wd=wd};
            m=RB_FIND(inotify_descriptors,&group->overflow_descriptors,&key);
        }
        if (m) {
            remove_mark(m,&retired,&async,&spare);
            result=0;
        }
    }
    if (spare) kernel_heap_release(group->heap,spare);
    deliver_async(group,&async);dispose_marks(retired);drain_notifications();
    return result;
}

enum kernel_files_status kernel_files_inotify(struct kernel_files *files,
    const struct kernel_fs_context *fs,struct kernel_mm *mm,unsigned syscall,
    int fd,uint64_t path_or_watch,uint32_t mask,int64_t *result)
{
    if (syscall==26) return create(files,(uint32_t)fd,result);
    if (syscall==27 && (!(mask&IN_ALLOWED) || (mask&~IN_ALLOWED))) {
        *result=-KERNEL_EINVAL;return 0;
    }
    struct kernel_open_file_description *file=NULL;
    enum kernel_files_status status=kernel_files_pin(files,fd,&file,result);
    if (status || *result) return status;
    if (file->kind!=KERNEL_OPEN_FILE_KIND_INOTIFY) *result=-KERNEL_EINVAL;
    else if (syscall==27) {
        *result=(mask&IN_MASK_CREATE) && (mask&IN_MASK_ADD)?-KERNEL_EINVAL:
            watch_add(file->device_instance,fs,mm,path_or_watch,mask);
    } else {
        *result=watch_remove(file->device_instance,(int32_t)path_or_watch);
    }
    if (kernel_open_file_release(&file)) {
        if (!file) __builtin_trap();
        kernel_files_queue_description(files,file);
    }
    return 0;
}
