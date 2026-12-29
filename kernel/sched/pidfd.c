#include "private.h"
#include <kernel/pidfd.h>
#include <kernel/credentials.h>
#include <kernel/procfs.h>
#include <kernel/errno.h>
#include <kernel/socket_task.h>
#include <kernel/tty_task.h>
#include "../../fs/open_file_internal.h"
#include "../../fs/files/private.h"

#define PIDFD_THREAD 0200U
#define PIDFD_NONBLOCK 04000U
#define PIDFD_BUCKETS 64U
struct pidfd_observer {
    struct kernel_flock_identity flock_identity;
    struct pidfd_observer *next;
    struct kernel_pid *identity;
    struct kernel_heap *heap;
    struct kernel_wait_queue changed;
    uint32_t references;
};
struct pidfd_file {
    struct kernel_open_file_description file;
    struct pidfd_observer *observer;
};
struct kernel_flock_identity *kernel_pidfd_flock_identity(struct kernel_open_file_description *file)
{ return &((struct pidfd_file *)file)->observer->flock_identity; }
/* Entries exist only while actual pidfd OFDs or an in-flight notification own
 * them. The PID stays in its original 64-byte allocation class. */
static struct pidfd_observer *observers[PIDFD_BUCKETS];
static unsigned observer_bucket(const struct kernel_pid *id)
{ return (unsigned)((uintptr_t)id >> 6) & (PIDFD_BUCKETS - 1U); }
static struct pidfd_observer *observer_find(const struct kernel_pid *id)
{
    for (struct pidfd_observer *o=observers[observer_bucket(id)];o;o=o->next)
        if(o->identity==id)return o;
    return 0;
}
static void observer_put(struct pidfd_observer *o)
{
    int last;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(!o->references)__builtin_trap();
        last=!--o->references;
        if(last) {
            struct pidfd_observer **at=&observers[observer_bucket(o->identity)];
            while(*at && *at!=o)at=&(*at)->next;
            if(!*at)__builtin_trap();
            *at=o->next;
        }
    }
    if(!last)return;
    kernel_flock_destroy(&o->flock_identity);
    if(kernel_wait_queue_close(&o->changed))__builtin_trap();
    kernel_task_identity_put(o->identity);
    kernel_heap_release(o->heap,o);
}
static void notify_identity(struct kernel_pid *id)
{
    struct pidfd_observer *o;
    struct kernel_wait_cursor cursor={0};
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        o=observer_find(id);
        if(!o)return;
        if(o->references==UINT32_MAX)__builtin_trap();
        o->references++;
        (void)kernel_wait_cursor_prepare(&o->changed,&cursor);
    }
    if(cursor.queue)kernel_wait_cursor_wake(&cursor,1);
    observer_put(o);
}
struct kernel_pid *kernel_pidfd_exit_identity(struct kernel_task *task)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_pid *id=process_identity(task,KERNEL_PID_TID);
    if(id)kernel_pid_get(id);
    return id;
}
struct kernel_pid *kernel_pidfd_pin_observed_locked(struct kernel_task *task)
{
    struct kernel_pid *id = process_identity(task, KERNEL_PID_TID);
    if (!id || !observer_find(id)) return NULL;
    kernel_pid_get(id);
    return id;
}
void kernel_pidfd_notification_end(struct kernel_pid **id)
{
    if(!*id)return;
    notify_identity(*id);
    kernel_task_identity_put(*id);
    *id=0;
}
static int install(struct kernel_files *files,struct kernel_open_file_description **owner)
{
    uint32_t fd; int error=0;
    enum kernel_files_status status=kernel_files_find_free_fd(files,&fd,&error);
    if(status) {
        if(status!=KERNEL_FILES_STATUS_NO_MEMORY)__builtin_trap();
        return -KERNEL_ENOMEM;
    }
    if(error)return error;
    KERNEL_FILES_RESERVATION_SCOPE(reservation);
    reservation=(struct kernel_files_fd_reservation){files,fd};
    if(kernel_files_install_shared_acquired_at(files,fd,KERNEL_FILES_FD_CLOEXEC,owner))
        __builtin_trap();
    reservation.files=0;
    return (int)fd;
}
static int pidfd_prepare(struct kernel_files *files, struct kernel_pid *id, uint32_t flags,
                         bool event, struct kernel_pidfd_prepared *prepared)
{
    uint32_t slot; int fd_error=0;
    enum kernel_files_status reserved=kernel_files_find_free_fd(files,&slot,&fd_error);
    if (reserved) {
        if(reserved!=KERNEL_FILES_STATUS_NO_MEMORY)__builtin_trap();
        return -KERNEL_ENOMEM;
    }
    if(fd_error)return fd_error;
    prepared->files=files;prepared->fd=slot;
    struct pidfd_file *file=0; struct pidfd_observer *candidate=0;
    struct kernel_heap *heap=files->heap;
    enum kernel_heap_status allocated = event ?
        kernel_heap_allocate_zeroed_nosleep(heap, 1, sizeof(*file), (void **)&file) :
        kernel_heap_allocate_zeroed(heap, 1, sizeof(*file), (void **)&file);
    if(allocated) {
        if(allocated!=KERNEL_HEAP_STATUS_EMPTY)__builtin_trap();
        return -KERNEL_ENOMEM;
    }
    allocated = event ?
        kernel_heap_allocate_zeroed_nosleep(heap, 1, sizeof(*candidate), (void **)&candidate) :
        kernel_heap_allocate_zeroed(heap, 1, sizeof(*candidate), (void **)&candidate);
    if(allocated) {
        if(allocated!=KERNEL_HEAP_STATUS_EMPTY)__builtin_trap();
        kernel_heap_release(heap,file);return -KERNEL_ENOMEM;
    }
    candidate->heap=heap;kernel_wait_queue_init(&candidate->changed);
    int gone=0;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct pidfd_observer *o=observer_find(id);
        gone=!id->members[KERNEL_PID_TID];
        if(!gone && !o) {
            o=candidate;candidate=0;o->identity=id;kernel_pid_get(id);
            unsigned bucket=observer_bucket(id);o->next=observers[bucket];observers[bucket]=o;
        }
        if(!gone) {
            if(o->references==UINT32_MAX)__builtin_trap();
            o->references++;file->observer=o;
        }
    }
    if(candidate)kernel_heap_release(heap,candidate);
    if(gone){kernel_heap_release(heap,file);return -KERNEL_ESRCH;}
    file->file.heap=heap;file->file.references=1;file->file.kind=KERNEL_OPEN_FILE_KIND_PIDFD;
    file->file.open_flags=2U|flags;
    file->file.credentials=kernel_credentials_get(kernel_credentials_current());
    kernel_mutex_init(&file->file.offset_lock,10,(uintptr_t)file);
    prepared->file=&file->file;
    return 0;
}
int kernel_pidfd_prepare_clone(struct kernel_task *caller, struct kernel_pid *id,
                               int thread, struct kernel_pidfd_prepared *prepared)
{
    struct kernel_files *files;
    if (kernel_task_files_borrow(caller, &files) != KERNEL_TASK_STATUS_OK) __builtin_trap();
    return pidfd_prepare(files, id, thread ? PIDFD_THREAD : 0U, false, prepared);
}
int kernel_pidfd_prepare_event(struct kernel_files *files, struct kernel_pid *id,
                               struct kernel_pidfd_prepared *prepared)
{
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        if (!id->members[KERNEL_PID_TGID]) return -KERNEL_ESRCH;
    }
    return pidfd_prepare(files, id, 0U, true, prepared);
}
void kernel_pidfd_cancel_prepared(struct kernel_pidfd_prepared *prepared)
{
    if(prepared->file && kernel_open_file_release(&prepared->file)!=KERNEL_OPEN_FILE_STATUS_OK)
        __builtin_trap();
    if(prepared->files) {
        struct kernel_files_fd_reservation reservation={prepared->files,prepared->fd};
        kernel_files_cancel_reservation(&reservation);prepared->files=0;
    }
}
static void pidfd_install_prepared(struct kernel_pidfd_prepared *prepared)
{
    if(kernel_files_install_new_owned_at(prepared->files,prepared->fd,KERNEL_FILES_FD_CLOEXEC,&prepared->file))
        __builtin_trap();
    prepared->files=0;
}
struct kernel_raw_lock *kernel_pidfd_clone_files_lock(struct kernel_pidfd_prepared *prepared)
{ return &prepared->files->record->metadata_lock; }
void kernel_pidfd_install_prepared_locked(struct kernel_pidfd_prepared *prepared)
{
    if(kernel_files_install_owned_locked(prepared->files,prepared->fd,KERNEL_FILES_FD_CLOEXEC,&prepared->file))
        __builtin_trap();
    prepared->files=0;
}
int64_t kernel_pidfd_open(struct kernel_task *caller,int32_t number,uint32_t flags)
{
    if(flags & ~(PIDFD_THREAD|PIDFD_NONBLOCK))return -KERNEL_EINVAL;
    if(number<=0)return -KERNEL_EINVAL;
    struct kernel_pid *id __attribute__((cleanup(kernel_task_identity_end)))=0;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        id=kernel_pid_find(process_pid_active(caller),number);
        if(!id || !id->members[KERNEL_PID_TID]) { id=0;return -KERNEL_ESRCH; }
        kernel_pid_get(id);
        if(!(flags&PIDFD_THREAD) && !id->members[KERNEL_PID_TGID])return -KERNEL_ENOENT;
    }
    struct kernel_files *files;
    if (kernel_task_files_borrow(caller, &files) != KERNEL_TASK_STATUS_OK) __builtin_trap();
    struct kernel_pidfd_prepared prepared __attribute__((cleanup(kernel_pidfd_cancel_prepared)))={0};
    int error=pidfd_prepare(files,id,flags,false,&prepared);
    if(error)return error;
    uint32_t slot=prepared.fd;
    pidfd_install_prepared(&prepared);
    return slot;
}
void kernel_pidfd_close(struct kernel_open_file_description *file)
{
    struct pidfd_file *p=(void *)file;
    observer_put(p->observer);p->observer=0;
}
uint32_t kernel_pidfd_poll(struct kernel_open_file_description *file,struct kernel_wait_queue **queue)
{
    struct pidfd_observer *o=((struct pidfd_file *)file)->observer;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if(queue)*queue=&o->changed;
    struct kernel_pid_member *member=o->identity->members[KERNEL_PID_TID];
    if(!member)return KERNEL_POLLIN|KERNEL_POLLRDNORM|KERNEL_POLLHUP;
    struct kernel_task *task=member->task;
    if(task->state==KERNEL_THREAD_STATE_ZOMBIE && task->group_members<=1U)
        return KERNEL_POLLIN|KERNEL_POLLRDNORM;
    return 0;
}
int32_t kernel_pidfd_number(const struct kernel_open_file_description *file)
{
    const struct kernel_pid *id=((const struct pidfd_file *)file)->observer->identity;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    return id->members[KERNEL_PID_TID]?id->number:-1;
}
uint64_t kernel_pidfd_inode(const struct kernel_open_file_description *file)
{ return ((const struct pidfd_file *)file)->observer->identity->generation; }
int kernel_pidfd_wait_target(struct kernel_files *files,int32_t fd,struct kernel_pid **owner,int *nonblock)
{
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
    if(!file || file->kind!=KERNEL_OPEN_FILE_KIND_PIDFD)return -KERNEL_EBADF;
    *owner=kernel_pidfd_identity_ref(file);
    *nonblock=!!(kernel_open_file_flags(file)&PIDFD_NONBLOCK);
    return 0;
}

/* pidfd_get_task resolves ordinary descriptors via their thread-group
 * identity. Keep that identity through the MM and FS-credential check,
 * including for transferred descriptors with no local numeric PID. */
int kernel_pidfd_mm_acquire(struct kernel_task *caller,int32_t fd,struct kernel_mm *owner)
{
    struct kernel_pid *id __attribute__((cleanup(kernel_task_identity_end)))=NULL;
    if(fd==-10000 || (fd==-10001 && caller==caller->group_leader)) {
        if(kernel_mm_acquire(owner,&caller->mm))__builtin_trap();
        return 0;
    }
    if(fd==-10001) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        id=process_identity(caller,KERNEL_PID_TGID);
        kernel_pid_get(id);
    } else {
        int unused;
        int error=kernel_pidfd_wait_target(&caller->files,fd,&id,&unused);
        if(error)return error;
    }
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_pid_member *member=id->members[KERNEL_PID_TGID];
    if(!member)return -KERNEL_ESRCH;
    struct kernel_task *target=member->task;
    if(!target->accounted || target->retirement || target->proc_exiting ||
       target->mm.state!=KERNEL_MM_LIVE)return -KERNEL_ESRCH;
    if(target->mm.record!=caller->mm.record &&
       !kernel_credentials_may_access_locked(caller,target,1) &&
       !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_PERFMON) &&
       !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))
        return -KERNEL_EACCES;
    if(kernel_mm_acquire(owner,&target->mm))__builtin_trap();
    return 0;
}
struct kernel_pid *kernel_pidfd_identity_ref(const struct kernel_open_file_description *file)
{
    if (!file || file->kind!=KERNEL_OPEN_FILE_KIND_PIDFD) return NULL;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_pid *id=((const struct pidfd_file *)file)->observer->identity;
    kernel_pid_get(id);
    return id;
}
int kernel_pidfd_signal_target(struct kernel_task *caller,int32_t fd,uint32_t flags,
    struct kernel_pid **owner,unsigned *selected_scope)
{
    if((flags&~7U) || (flags && (flags&(flags-1U))))return -KERNEL_EINVAL;
    struct kernel_pid *id=0;
    KERNEL_FILES_PIN_SCOPE(pin);
    unsigned scope=1;
    if(fd==-10000 || fd==-10001) {
        scope=fd==-10000?0:1;
    } else {
        struct kernel_open_file_description *file=kernel_files_hold_fd(&caller->files,fd,&pin);
        if(!file)return -KERNEL_EBADF;
        if(file->kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
            scope=!!(file->open_flags&PIDFD_THREAD)?0:1;
            id=((struct pidfd_file *)file)->observer->identity;
        } else if(file->kind==KERNEL_OPEN_FILE_KIND_DIRECTORY)
            id=kernel_procfs_process_identity(&file->file);
        if(!id)return -KERNEL_EBADF;
    }
    /* A transferred FD preserves identity but does not grant permission to
     * signal an ancestor or sibling PID namespace (Linux access_pidfd_pidns). */
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if (!id) id=process_identity(caller,scope?KERNEL_PID_TGID:KERNEL_PID_TID);
        if (!kernel_pid_number_in(id,process_pid_active(caller))) return -KERNEL_EINVAL;
        kernel_pid_get(id);
    }
    if(flags)scope=flags==1?0:flags==2?1:2;
    *owner=id;*selected_scope=scope;return 0;
}
int64_t kernel_pidfd_send(struct kernel_task *caller,struct kernel_pid *id,unsigned scope,
    uint32_t signal,const struct kernel_signal_wait_info *info)
{
    if(info && (info->signal!=signal))return -KERNEL_EINVAL;
    if(info && (info->code>=0 || info->code==-6)) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(scope==2 || id!=process_identity(caller,KERNEL_PID_TID))return -KERNEL_EPERM;
    }
    return kernel_signal_send_identity(id,scope,signal,info);
}
int64_t kernel_pidfd_getfd(struct kernel_task *caller,int32_t fd,int32_t targetfd,uint32_t flags)
{
    if(flags)return -KERNEL_EINVAL;
    struct kernel_pid *id __attribute__((cleanup(kernel_task_identity_end)))=0;
    int unused=0,error=kernel_pidfd_wait_target(&caller->files,fd,&id,&unused);
    if(error)return error;
    SCHEDULER_TASK_BORROW(target,0);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_pid_member *member=id->members[KERNEL_PID_TID];
        if(!member)return -KERNEL_ESRCH;
        target=member->task;scheduler_task_get_locked(target);
    }
    const struct kernel_credentials *credentials=0;
    struct kernel_exec_security *security=0; struct kernel_mm_record *mm=0;
    struct kernel_files_record *files_record=0;
    struct kernel_open_file_description *owner=0;int64_t result=0;
    {
        /* task借用只保容器；files_access保原任务的真实表句柄和存储。
         * FD锁仍在调度域外取得，临时读者不增加整表cleanup owner。 */
        KERNEL_RAW_SCOPE(access,&target->files_access);
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            struct kernel_pid_member *member=id->members[KERNEL_PID_TID];
            if(!member || member->task!=target)result=-KERNEL_ESRCH;
            else if(!kernel_credentials_may_access_locked(caller,target,0))result=-KERNEL_EPERM;
            else if(target->proc_exiting || !kernel_files_is_live(&target->files))result=-KERNEL_ESRCH;
            else {
                credentials=kernel_credentials_get(kernel_credentials_task_locked(target));
                security=kernel_exec_security_get(target->exec_security);mm=target->mm.record;
                files_record=target->files.record;
            }
        }
        if(!result) {
            enum kernel_files_status status=kernel_files_pin(&target->files,targetfd,&owner,&result);
            if(status)__builtin_trap();
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            struct kernel_pid_member *member=id->members[KERNEL_PID_TID];
            if(target->mm.record!=mm || target->exec_security!=security ||
                kernel_credentials_task_locked(target)!=credentials ||
                !kernel_credentials_may_access_locked(caller,target,0))result=-KERNEL_EPERM;
            else if(!member || member->task!=target || target->proc_exiting ||
                target->files.record!=files_record)result=-KERNEL_ESRCH;
        }
    }
    kernel_credentials_put(credentials);kernel_exec_security_put(security);
    if(!result) {
        struct kernel_files *files;
        if(kernel_task_files_borrow(caller,&files)!=KERNEL_TASK_STATUS_OK)__builtin_trap();
        result=install(files,&owner);
    }
    if(owner) {
        enum kernel_open_file_status released=kernel_open_file_release(&owner);
        if(released==KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED)kernel_files_queue_description(&caller->files,owner);
        else if(released)__builtin_trap();
    }
    return result;
}
