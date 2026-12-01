#include "seccomp_notify.h"
#include "../fs/char_device_internal.h"
#include "../fs/files/private.h"
#include "../fs/open_file_internal.h"
#include <arch/context.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/pid.h>
#include <kernel/task_state.h>
#include <string.h>

enum { NOTICE_NEW, NOTICE_SENT, NOTICE_ADD_AND_REPLY, NOTICE_DONE };
enum { ADDFD_SETFD=1U, ADDFD_SEND=2U };
enum {
    NOTIF_RECV=0xc0502100U, NOTIF_SEND=0xc0182101U, NOTIF_ID_VALID=0x40082102U,
    NOTIF_ID_VALID_OLD=0x80082102U,
};

struct seccomp_notice {
    uint64_t id;
    uint32_t pid, flags;
    struct kernel_seccomp_data data;
};
struct seccomp_response {
    uint64_t id;
    int64_t value;
    int32_t error;
    uint32_t flags;
};
struct seccomp_addfd_user {
    uint64_t id;
    uint32_t flags, source, target, target_flags;
};
_Static_assert(sizeof(struct seccomp_notice)==80 && sizeof(struct seccomp_response)==24 &&
    sizeof(struct seccomp_addfd_user)==24,"seccomp notification ABI");

struct seccomp_request;
struct seccomp_addfd {
    struct seccomp_addfd *next;
    struct seccomp_request *request;
    struct kernel_wait_queue ready;
    struct kernel_open_file_description *file;
    struct seccomp_addfd_user args;
    unsigned references;
    bool done;
    int result;
};
struct seccomp_request {
    struct seccomp_request *next;
    struct seccomp_listener *listener;
    struct kernel_pid *identity;
    struct kernel_wait_queue ready;
    struct seccomp_addfd *pending, *active;
    struct seccomp_notice notice;
    struct seccomp_response response;
    unsigned references,state;
};
struct seccomp_listener {
    struct kernel_heap *heap;
    struct kernel_raw_lock lock;
    struct kernel_wait_queue ready;
    struct seccomp_request *first, **tail;
    uint64_t last_id;
    unsigned references, closed;
    bool no_users, killable;
};
struct kernel_seccomp_call {
    struct seccomp_listener *listener;
    struct seccomp_request *target;
    struct seccomp_addfd *addfd;
    struct kernel_files *files;
    struct kernel_open_file_description *listener_file;
    uint64_t receiving;
};

static void wake(struct kernel_wait_queue *queue)
{
    if (!kernel_wait_queue_registrations(queue)) return;
    uintptr_t irq=arch_interrupt_save();
    if (kernel_wait_queue_wake_all(queue)) __builtin_trap();
    arch_interrupt_restore(irq);
}

static void listener_put(struct seccomp_listener *listener)
{
    if (__atomic_fetch_sub(&listener->references,1,__ATOMIC_ACQ_REL)!=1) return;
    if (listener->first || kernel_wait_queue_close(&listener->ready) ||
        kernel_wait_queue_destroy(&listener->ready)) __builtin_trap();
    kernel_heap_release(listener->heap,listener);
}

static void request_get(struct seccomp_request *request)
{ __atomic_add_fetch(&request->references,1,__ATOMIC_RELAXED); }

static void request_put(struct seccomp_request *request)
{
    if (__atomic_fetch_sub(&request->references,1,__ATOMIC_ACQ_REL)!=1) return;
    struct seccomp_listener *listener=request->listener;
    if (request->active || request->pending || kernel_wait_queue_close(&request->ready) ||
        kernel_wait_queue_destroy(&request->ready)) __builtin_trap();
    kernel_task_identity_put(request->identity);
    kernel_heap_release(listener->heap,request);
    listener_put(listener);
}

static void addfd_put(struct seccomp_addfd *add)
{
    if (__atomic_fetch_sub(&add->references,1,__ATOMIC_ACQ_REL)!=1) return;
    struct seccomp_request *request=add->request;
    if (add->file || kernel_wait_queue_close(&add->ready) ||
        kernel_wait_queue_destroy(&add->ready)) __builtin_trap();
    kernel_heap_release(request->listener->heap,add);
    request_put(request);
}

static struct seccomp_request *find(struct seccomp_listener *listener,uint64_t id)
{
    for (struct seccomp_request *request=listener->first;request;request=request->next)
        if (request->notice.id==id) return request;
    return NULL;
}

static void remove_request(struct seccomp_request *request,struct kernel_files *files)
{
    struct seccomp_listener *listener=request->listener;
    struct seccomp_addfd *adds;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        struct seccomp_request **slot=&listener->first;
        while (*slot!=request) slot=&(*slot)->next;
        *slot=request->next;
        if (!*slot) listener->tail=slot;
        adds=request->pending;
        request->pending=NULL;
        if (request->active) {
            request->active->next=adds;
            adds=request->active;
            request->active=NULL;
        }
        for (struct seccomp_addfd *add=adds;add;add=add->next) {
            add->result=-KERNEL_ESRCH;
            add->done=true;
        }
    }
    while (adds) {
        struct seccomp_addfd *add=adds;
        adds=add->next;
        if (add->file) (void)kernel_files_release_uninstalled_description(files,&add->file);
        wake(&add->ready);
        addfd_put(add);
    }
    wake(&listener->ready);
    request_put(request);
}

static void reset_receive(struct seccomp_listener *listener,uint64_t id)
{
    struct seccomp_request *request;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        request=find(listener,id);
        if (!request || request->state!=NOTICE_SENT || request->pending || request->active) return;
        request->state=NOTICE_NEW;
        request_get(request);
    }
    wake(&request->ready);
    wake(&listener->ready);
    request_put(request);
}

static void cancel_add(struct seccomp_addfd *add,struct kernel_files *files)
{
    struct seccomp_request *request=add->request;
    bool removed=false;
    {
        KERNEL_RAW_SCOPE(guard,&request->listener->lock);
        struct seccomp_addfd **slot=&request->pending;
        while (*slot && *slot!=add) slot=&(*slot)->next;
        if (*slot) {
            *slot=add->next;
            if (request->state==NOTICE_ADD_AND_REPLY) request->state=NOTICE_SENT;
            removed=true;
        }
    }
    if (removed) {
        if (add->file) (void)kernel_files_release_uninstalled_description(files,&add->file);
        addfd_put(add);
    }
}

void kernel_seccomp_abort(struct kernel_task *task)
{
    struct kernel_seccomp_call *call=task->seccomp_call;
    if (!call) return;
    task->seccomp_call=NULL;
    if (call->target) remove_request(call->target,call->files);
    if (call->receiving) reset_receive(call->listener,call->receiving);
    if (call->addfd) {
        cancel_add(call->addfd,call->files);
        addfd_put(call->addfd);
    }
    if (call->listener_file)
        (void)kernel_files_release_uninstalled_description(call->files,&call->listener_file);
}

static int wait_notification(struct kernel_wait_token *token)
{
    enum kernel_wait_wake_reason reason;
    enum kernel_scheduler_status status=kernel_wait_park(token,&reason);
    if (kernel_wait_finish(token) || status) return -KERNEL_EIO;
    return reason==KERNEL_WAIT_SIGNALLED ? -KERNEL_ERESTARTSYS : 0;
}

static void install_fd(struct seccomp_request *request,struct seccomp_addfd *add,struct kernel_files *files)
{
    uint32_t flags=add->args.target_flags ? KERNEL_FILES_FD_CLOEXEC : 0;
    int result;
    if (add->args.flags&ADDFD_SETFD)
        result=kernel_files_receive_replace(files,&add->file,add->args.target,flags);
    else {
        uint32_t fd;
        if (kernel_files_find_free_fd(files,&fd,&result)) result=-KERNEL_EIO;
        if (!result) {
            if (kernel_files_install_shared_acquired_at(files,fd,flags,&add->file)) __builtin_trap();
            result=(int)fd;
        }
    }
    if (add->file) (void)kernel_files_release_uninstalled_description(files,&add->file);
    struct seccomp_listener *listener=request->listener;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        request->active=NULL;
        add->done=true;
        add->result=result;
        if (request->state==NOTICE_ADD_AND_REPLY) {
            request->state=result<0 ? NOTICE_SENT : NOTICE_DONE;
            if (result>=0) request->response.value=result;
        }
    }
    wake(&add->ready);
    wake(&listener->ready);
    addfd_put(add);
}

int seccomp_notify_user(struct seccomp_listener *listener,struct kernel_task *task,
    const struct kernel_seccomp_data *data,int64_t *result)
{
    *result=-KERNEL_ENOSYS;
    if (!seccomp_listener_active(listener)) return 0;
    struct seccomp_request *request=NULL;
    if (kernel_heap_allocate_zeroed(listener->heap,1,sizeof(*request),(void **)&request)) {
        *result=-KERNEL_ENOMEM;
        return 0;
    }
    request->identity=task->identities[KERNEL_PID_TID].identity;
    kernel_task_identity_retain(request->identity);
    request->references=1;
    request->listener=listener;
    request->notice.data=*data;
    kernel_wait_queue_init(&request->ready);
    __atomic_add_fetch(&listener->references,1,__ATOMIC_RELAXED);
    struct kernel_seccomp_call call={.listener=listener,.target=request,.files=&task->files};
    bool admitted=false;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        if (!listener->closed) {
            if (++listener->last_id==0) ++listener->last_id;
            request->notice.id=listener->last_id;
            *listener->tail=request;
            listener->tail=&request->next;
            task->seccomp_call=&call;
            admitted=true;
        }
    }
    if (!admitted) {request_put(request);return 0;}
    wake(&listener->ready);
    bool proceed=false;
    for (;;) {
        struct kernel_wait_token token;
        struct seccomp_addfd *add;
        unsigned interruptible;
        {
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            if (listener->closed && request->state!=NOTICE_DONE) break;
            if (request->state==NOTICE_DONE) {
                proceed=!!request->response.flags;
                *result=request->response.error ? request->response.error : request->response.value;
                break;
            }
            add=request->pending;
            if (add) {
                request->pending=add->next;
                request->active=add;
            } else {
                interruptible=listener->killable && request->state!=NOTICE_NEW ? KERNEL_WAIT_KILLABLE : 1;
                if (kernel_wait_prepare(&request->ready,0,interruptible,&token)) {
                    *result=-KERNEL_EIO;
                    break;
                }
            }
        }
        if (add) {
            struct kernel_files *files;
            if (kernel_task_files_borrow(task,&files)) __builtin_trap();
            install_fd(request,add,files);
        } else {
            int status=wait_notification(&token);
            if (status) {
                KERNEL_RAW_SCOPE(guard,&listener->lock);
                if (status==-KERNEL_ERESTARTSYS && interruptible==1 && listener->killable &&
                    request->state!=NOTICE_NEW && !task->terminate_requested) continue;
                *result=status;
                break;
            }
        }
    }
    task->seccomp_call=NULL;
    remove_request(request,&task->files);
    return proceed;
}

static int copy_from(struct kernel_mm *mm,void *out,uint64_t from,size_t bytes)
{
    size_t done;
    return kernel_copy_from_user(mm,out,from,bytes,&done) || done!=bytes ? -KERNEL_EFAULT : 0;
}
static int copy_to(struct kernel_mm *mm,uint64_t out,const void *from,size_t bytes)
{
    size_t done;
    return kernel_copy_to_user(mm,out,from,bytes,&done) || done!=bytes ? -KERNEL_EFAULT : 0;
}

static int receive(struct kernel_seccomp_call *call,struct kernel_mm *mm,uint64_t address)
{
    struct seccomp_listener *listener=call->listener;
    struct seccomp_notice notice;
    int error=copy_from(mm,&notice,address,sizeof(notice));
    if (error) return error;
    for (size_t i=0;i<sizeof(notice);i++) if (((unsigned char *)&notice)[i]) return -KERNEL_EINVAL;
    for (;;) {
        struct kernel_wait_token token;
        struct seccomp_request *request=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            for (request=listener->first;request && request->state!=NOTICE_NEW;request=request->next) {}
            if (request) {
                request->state=NOTICE_SENT;
                notice=request->notice;
                call->receiving=notice.id;
                request_get(request);
            } else {
                if (listener->closed || listener->no_users) return -KERNEL_ENOENT;
                if (kernel_wait_prepare(&listener->ready,0,1,&token)) return -KERNEL_EIO;
            }
        }
        if (request) {
            notice.pid=kernel_task_identity_user_number(request->identity);
            wake(&request->ready);
            request_put(request);
            wake(&listener->ready);
            error=copy_to(mm,address,&notice,sizeof(notice));
            if (error) reset_receive(listener,call->receiving);
            call->receiving=0;
            return error;
        }
        error=wait_notification(&token);
        if (error) return error;
    }
}

static int send_response(struct seccomp_listener *listener,struct kernel_mm *mm,uint64_t address)
{
    struct seccomp_response reply;
    int error=copy_from(mm,&reply,address,sizeof(reply));
    if (error) return error;
    if ((reply.flags&~1U) || (reply.flags && (reply.value || reply.error))) return -KERNEL_EINVAL;
    struct seccomp_request *request;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        request=find(listener,reply.id);
        if (!request) return -KERNEL_ENOENT;
        if (request->state!=NOTICE_SENT) return -KERNEL_EINPROGRESS;
        request->response=reply;
        request->state=NOTICE_DONE;
        request_get(request);
    }
    wake(&request->ready);
    wake(&listener->ready);
    request_put(request);
    return 0;
}

static int addfd(struct kernel_seccomp_call *call,struct kernel_mm *mm,uint64_t address,size_t size)
{
    struct seccomp_listener *listener=call->listener;
    struct seccomp_addfd_user args;
    if (size<sizeof(args) || size>=BOAROS_PAGE_SIZE) return -KERNEL_EINVAL;
    int error=copy_from(mm,&args,address,sizeof(args));
    if (error) return error;
    for (size_t offset=sizeof(args);offset<size;) {
        unsigned char tail[64];
        size_t bytes=size-offset<sizeof(tail)?size-offset:sizeof(tail);
        error=copy_from(mm,tail,address+offset,bytes);
        if (error) return error;
        for (size_t i=0;i<bytes;i++) if (tail[i]) return -KERNEL_E2BIG;
        offset+=bytes;
    }
    if ((args.flags&~3U) || (args.target_flags&~KERNEL_FILES_O_CLOEXEC) ||
        (args.target && !(args.flags&ADDFD_SETFD))) return -KERNEL_EINVAL;
    struct seccomp_addfd *add=NULL;
    if (kernel_heap_allocate_zeroed(listener->heap,1,sizeof(*add),(void **)&add))
        return -KERNEL_ENOMEM;
    int64_t pin_result=0;
    if (kernel_files_pin(call->files,args.source,&add->file,&pin_result) || pin_result || !add->file ||
        kernel_open_file_kind(add->file)==KERNEL_OPEN_FILE_KIND_PATH) error=-KERNEL_EBADF;
    struct seccomp_request *request=NULL;
    if (!error) {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        request=find(listener,args.id);
        if (!request) error=-KERNEL_ENOENT;
        else if (request->state!=NOTICE_SENT) error=-KERNEL_EINPROGRESS;
        else if ((args.flags&ADDFD_SEND) && (request->pending || request->active)) error=-KERNEL_EBUSY;
        else {
            if (args.flags&ADDFD_SEND) request->state=NOTICE_ADD_AND_REPLY;
            add->args=args;
            add->references=2;
            add->request=request;
            kernel_wait_queue_init(&add->ready);
            request_get(request);
            add->next=request->pending;
            request->pending=add;
            call->addfd=add;
        }
    }
    if (error) {
        if (add->file) (void)kernel_files_release_uninstalled_description(call->files,&add->file);
        kernel_heap_release(listener->heap,add);
        return error;
    }
    wake(&request->ready);
    for (;;) {
        struct kernel_wait_token token;
        {
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            if (add->done) {error=add->result;break;}
            error=kernel_wait_prepare(&add->ready,0,1,&token) ? -KERNEL_EIO : 0;
        }
        if (!error) error=wait_notification(&token);
        if (error) {
            cancel_add(add,call->files);
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            if (add->done) error=add->result;
            break;
        }
    }
    call->addfd=NULL;
    addfd_put(add);
    return error;
}

static int listener_ioctl(void *object,struct kernel_task *task,
    struct kernel_files *files,struct kernel_open_file_description **owner,
    struct kernel_mm *mm,uint64_t command,uint64_t argument)
{
    struct seccomp_listener *listener=object;
    struct kernel_seccomp_call call={.listener=listener,.files=files,.listener_file=*owner};
    task->seccomp_call=&call;
    int result;
    if (command==NOTIF_RECV) result=receive(&call,mm,argument);
    else if (command==NOTIF_SEND) result=send_response(listener,mm,argument);
    else if (command==NOTIF_ID_VALID || command==NOTIF_ID_VALID_OLD) {
        uint64_t id;
        result=copy_from(mm,&id,argument,sizeof(id));
        if (!result) {
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            const struct seccomp_request *request=find(listener,id);
            if (!request || request->state!=NOTICE_SENT) result=-KERNEL_ENOENT;
        }
    } else if ((command&UINT64_C(0xffffc000ffff))==0x40002103U)
        result=addfd(&call,mm,argument,(command>>16)&0x3fffU);
    else result=-KERNEL_EINVAL;
    task->seccomp_call=NULL;
    return result;
}

static uint32_t listener_poll(void *object,uint32_t flags,uint32_t requested,struct kernel_wait_queue **queue)
{
    (void)flags;(void)requested;
    struct seccomp_listener *listener=object;
    if (queue) *queue=&listener->ready;
    KERNEL_RAW_SCOPE(guard,&listener->lock);
    uint32_t mask=listener->no_users?KERNEL_POLLHUP:0;
    for (struct seccomp_request *r=listener->first;r;r=r->next) {
        if (r->state==NOTICE_NEW) mask|=KERNEL_POLLIN|KERNEL_POLLRDNORM;
        else if (r->state==NOTICE_SENT) mask|=KERNEL_POLLOUT|KERNEL_POLLWRNORM;
    }
    return mask;
}

static void listener_release(void *object)
{
    struct seccomp_listener *listener=object;
    for (;;) {
        struct seccomp_request *request=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&listener->lock);
            __atomic_store_n(&listener->closed,1,__ATOMIC_RELEASE);
            for (request=listener->first;request;request=request->next) {
                if (request->state==NOTICE_DONE) continue;
                request->response.error=-KERNEL_ENOSYS;
                request->state=NOTICE_DONE;
                request_get(request);
                break;
            }
        }
        if (!request) break;
        wake(&request->ready);
        request_put(request);
    }
    wake(&listener->ready);
    listener_put(listener);
}

static const struct kernel_char_device listener_ops={
    .kind=KERNEL_OPEN_FILE_KIND_SECCOMP,.release=listener_release,.poll=listener_poll,.ioctl=listener_ioctl,
};

int seccomp_listener_prepare(struct kernel_task *task,unsigned flags,struct seccomp_listener_setup *setup)
{
    struct kernel_files *files;
    if (kernel_task_files_borrow(task,&files)) return -KERNEL_EIO;
    uint32_t fd;
    int error=0;
    if (kernel_files_find_free_fd(files,&fd,&error)) return -KERNEL_EIO;
    if (error) return error;
    struct kernel_files_fd_reservation reservation __attribute__((cleanup(kernel_files_cancel_reservation)))={files,fd};
    struct seccomp_listener *listener=NULL;
    struct kernel_open_file_description *file=NULL;
    if (kernel_heap_allocate_zeroed(files->heap,1,sizeof(*listener),(void **)&listener)) return -KERNEL_ENOMEM;
    if (kernel_heap_allocate_zeroed(files->heap,1,sizeof(*file),(void **)&file)) {
        kernel_heap_release(files->heap,listener);
        return -KERNEL_ENOMEM;
    }
    listener->heap=files->heap;
    listener->references=2;
    listener->tail=&listener->first;
    listener->killable=!!(flags&SECCOMP_WAIT_KILLABLE_RECV);
    kernel_raw_lock_init(&listener->lock,KERNEL_RAW_RANK_OBJECT);
    kernel_wait_queue_init(&listener->ready);
    file->heap=files->heap;
    file->references=1;
    file->open_flags=2;
    file->kind=KERNEL_OPEN_FILE_KIND_SECCOMP;
    file->credentials=kernel_credentials_get(kernel_credentials_current());
    file->device=&listener_ops;
    file->device_instance=listener;
    kernel_mutex_init(&file->offset_lock,10,(uintptr_t)file);
    *setup=(struct seccomp_listener_setup){files,file,listener,fd};
    reservation.files=NULL;
    return 0;
}

int seccomp_listener_finish(struct seccomp_listener_setup *setup,int64_t result)
{
    if (!setup->listener) return (int)result;
    if (result) {
        struct kernel_files_fd_reservation reservation={setup->files,setup->fd};
        kernel_files_cancel_reservation(&reservation);
        (void)kernel_files_release_uninstalled_description(setup->files,&setup->file);
        seccomp_listener_drop_filter(setup->listener);
        return (int)result;
    }
    if (kernel_files_install_new_owned_at(setup->files,setup->fd,KERNEL_FILES_FD_CLOEXEC,&setup->file))
        __builtin_trap();
    return (int)setup->fd;
}

int seccomp_listener_active(const struct seccomp_listener *listener)
{ return listener && !__atomic_load_n(&listener->closed,__ATOMIC_ACQUIRE); }

void seccomp_listener_drop_filter(struct seccomp_listener *listener)
{
    if (!listener) return;
    {
        KERNEL_RAW_SCOPE(guard,&listener->lock);
        listener->no_users=true;
    }
    wake(&listener->ready);
    listener_put(listener);
}

int seccomp_notif_sizes(struct kernel_task *task,uint64_t address)
{
    uint16_t sizes[]={sizeof(struct seccomp_notice),sizeof(struct seccomp_response),sizeof(struct kernel_seccomp_data)};
    return copy_to(&task->mm,address,sizes,sizeof(sizes));
}
