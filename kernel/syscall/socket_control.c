#include <kernel/socket_call.h>
#include <kernel/socket.h>
#include <kernel/socket_task.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/heap.h>
#include <kernel/open_file.h>
#include <kernel/pid.h>
#include <kernel/task.h>
#include <kernel/tty_task.h>
#include <kernel/uaccess.h>
#include "../../fs/files/private.h"
#include "../../fs/uaccess_iov_internal.h"

#include <string.h>

#define SOL_IP 0
#define SOL_SOCKET 1
#define SCM_RIGHTS 1
#define SCM_CREDENTIALS 2
#define IP_TTL 2
#define IP_PKTINFO 8
#define IP_RECVERR 11
#define MSG_CTRUNC 8U
#define MSG_CMSG_CLOEXEC 0x40000000U
/* Fixed Linux initial net namespace optmem_max. Large ancillary imports have
 * the same bounded allocation and ENOBUFS boundary as sock_kmalloc. */
#define CONTROL_LIMIT (128U * 1024U)
struct control_header { uint64_t length; int32_t level, type; };
struct control_credentials { int32_t pid; uint32_t uid, gid; };
_Static_assert(sizeof(struct control_header)==16,"native cmsghdr");
_Static_assert(sizeof(struct control_credentials)==12,"native ucred");
_Static_assert(sizeof(struct kernel_socket_ipv4_pktinfo)==12,"native in_pktinfo");
_Static_assert(sizeof(struct kernel_socket_extended_error)==16,"native sock_extended_err");

int kernel_socket_call_begin(struct kernel_socket_call *call, struct kernel_files *files,
    struct kernel_open_file_description **owner)
{
    *call=(struct kernel_socket_call){.files=files,.heap=files->heap,.task=kernel_task_current(),.socket_owner=owner};
    if (kernel_task_socket_call_register(call->task,call)!=KERNEL_TASK_STATUS_OK) __builtin_trap();
    return 0;
}
void kernel_socket_call_message_end(struct kernel_socket_call *call)
{
    if (call->fd_reserved) {
        struct kernel_files_fd_reservation reservation={call->files,call->reserved_fd};
        kernel_files_cancel_reservation(&reservation);
        call->fd_reserved=0;
    }
    if (call->message.control) kernel_socket_control_release(&call->message.control);
    if (call->message.credentials) kernel_socket_control_release(&call->message.credentials);
    if (call->message.ipv4_error)
        kernel_heap_release(call->message.ipv4_error->heap,call->message.ipv4_error);
    if (call->import) { kernel_heap_release(call->heap,call->import); call->import=0; }
    if (call->iov_snapshot) {
        kernel_uaccess_iov_cleanup(call->iov_snapshot,call->heap);
        call->iov_snapshot=0;
    }
    if (call->address) {kernel_socket_address_release(call->address);call->address=0;}
    call->message=(struct kernel_socket_message){0};
}
static void socket_call_cleanup(struct kernel_socket_call *call, int aborting)
{
    kernel_socket_call_message_end(call);
    if (call->udp_batch_interface) {
        kernel_socket_datagram_flush(call->udp_batch_interface);
        call->udp_batch_interface=0;
    }
    if (aborting && call->socket_owner) {
        enum kernel_files_status status=kernel_files_release_uninstalled_description(call->files,call->socket_owner);
        if (status!=KERNEL_FILES_STATUS_OK && status!=KERNEL_FILES_STATUS_CLEANUP_REQUIRED) __builtin_trap();
        call->socket_owner=0;
    }
    if (call->task) {
        if (kernel_task_socket_call_clear(call->task,call)!=KERNEL_TASK_STATUS_OK) __builtin_trap();
        call->task=0;
    }
}
void kernel_socket_call_abort(struct kernel_socket_call *call)
{ socket_call_cleanup(call,1); }
void kernel_socket_call_end(struct kernel_socket_call *call)
{
    /* Keep the outer pin registered while cleanup may sleep. Only normal
     * return leaves it to release_socket, after the registration is removed. */
    socket_call_cleanup(call,0);
    call->socket_owner=0;
}

static int set_credentials(struct kernel_socket_control *control, const struct control_credentials *value)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    kernel_pid_t tgid=0;
    if (kernel_task_user_tgid(kernel_task_current(),&tgid)!=KERNEL_TASK_STATUS_OK) __builtin_trap();
    if (value->uid==UINT32_MAX || value->gid==UINT32_MAX) return -KERNEL_EINVAL;
    if ((value->pid!=tgid && !kernel_credentials_capable(cred,KERNEL_CAP_SYS_ADMIN)) ||
        ((value->uid!=cred->uid && value->uid!=cred->euid && value->uid!=cred->suid) &&
         !kernel_credentials_capable(cred,KERNEL_CAP_SETUID)) ||
        ((value->gid!=cred->gid && value->gid!=cred->egid && value->gid!=cred->sgid) &&
         !kernel_credentials_capable(cred,KERNEL_CAP_SETGID))) return -KERNEL_EPERM;
    struct kernel_pid *pid=0;
    /* The identity helper's zero selects self for automatic credentials; an
     * explicitly supplied zero follows find_get_pid(0), which has no owner. */
    if (!value->pid) return -KERNEL_ESRCH;
    int error=kernel_task_identity_get_user(value->pid,&pid);
    if (error) return error;
    if (control->pid) kernel_task_identity_put(control->pid);
    control->pid=pid; control->uid=value->uid; control->gid=value->gid;
    control->has_credentials=1;
    return 0;
}

int kernel_socket_control_copy(struct kernel_socket_call *call, struct kernel_mm *mm,
    uint64_t address, uint64_t length)
{
    if (!length) return 0;
    if (length>INT32_MAX || length>=CONTROL_LIMIT) return -KERNEL_ENOBUFS;
    if (kernel_heap_allocate(call->heap,(size_t)length,&call->import)!=KERNEL_HEAP_STATUS_OK)
        return -KERNEL_ENOBUFS;
    size_t copied=0;
    if (kernel_copy_from_user(mm,call->import,address,(size_t)length,&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=length)
        return -KERNEL_EFAULT;
    return 0;
}

int kernel_socket_control_parse(struct kernel_socket_call *call,uint64_t length)
{
    if (!length) return 0;
    if (!call->import) __builtin_trap();
    /* Size planning does not report parse errors: the actual pass preserves
     * the ordering of header, FD lookup and credential checks. */
    uint32_t capacity=0;
    for (uint64_t offset=0; length-offset>=sizeof(struct control_header);) {
        struct control_header header;
        memcpy(&header,(unsigned char *)call->import+offset,sizeof(header));
        if (header.length<sizeof(header) || header.length>length-offset) break;
        if (header.level==SOL_SOCKET && header.type==SCM_RIGHTS) {
            uint64_t count=(header.length-sizeof(header))/sizeof(int32_t);
            capacity=count>KERNEL_SOCKET_SCM_MAX_FD-capacity ? KERNEL_SOCKET_SCM_MAX_FD : capacity+(uint32_t)count;
        }
        uint64_t step=(header.length+7U)&~UINT64_C(7);
        if (step>length-offset) break;
        offset+=step;
    }
    for (uint64_t offset=0; length-offset>=sizeof(struct control_header);) {
        struct control_header header;
        unsigned char *data=(unsigned char *)call->import+offset;
        memcpy(&header,data,sizeof(header));
        if (header.length<sizeof(header) || header.length>length-offset) return -KERNEL_EINVAL;
        if (header.level==SOL_SOCKET) {
            if (header.type!=SCM_RIGHTS && header.type!=SCM_CREDENTIALS) return -KERNEL_EINVAL;
            if (!call->message.control) {
                int error=kernel_socket_control_allocate(call->heap,capacity,&call->message.control);
                if (error) return error;
            }
            struct kernel_socket_control *control=call->message.control;
            if (header.type==SCM_RIGHTS) {
                uint64_t count=(header.length-sizeof(header))/sizeof(int32_t);
                if (count>KERNEL_SOCKET_SCM_MAX_FD-control->count) return -KERNEL_EINVAL;
                for (uint64_t i=0;i<count;i++) {
                    int32_t fd; int64_t error=0;
                    memcpy(&fd,data+sizeof(header)+i*sizeof(fd),sizeof(fd));
                    enum kernel_files_status status=kernel_files_pin(call->files,fd,&control->files[control->count],&error);
                    if (status) __builtin_trap();
                    if (error) return (int)error;
                    control->count++;
                    if (kernel_open_file_kind(control->files[control->count-1]) ==
                        KERNEL_OPEN_FILE_KIND_IO_URING) return -KERNEL_EINVAL;
                }
            } else {
                if (header.length!=sizeof(header)+sizeof(struct control_credentials)) return -KERNEL_EINVAL;
                struct control_credentials credentials;
                memcpy(&credentials,data+sizeof(header),sizeof(credentials));
                int error=set_credentials(control,&credentials);
                if (error) return error;
            }
        }
        uint64_t step=(header.length+7U)&~UINT64_C(7);
        if (step>length-offset) break;
        offset+=step;
    }
    kernel_heap_release(call->heap,call->import); call->import=0;
    return 0;
}

/* TCP accepts the text alongside UNIX control headers without exporting them.
 * This also keeps descriptor lookup and Unix credential checks out of TCP. */
int kernel_socket_control_parse_tcp(struct kernel_socket_call *call, uint64_t length)
{
    for (uint64_t offset = 0; length - offset >= sizeof(struct control_header);) {
        struct control_header header;
        memcpy(&header, (unsigned char *)call->import + offset, sizeof(header));
        if (header.length < sizeof(header) || header.length > length - offset)
            return -KERNEL_EINVAL;
        if (header.level == SOL_SOCKET && header.type != SCM_RIGHTS &&
                header.type != SCM_CREDENTIALS)
            return -KERNEL_EOPNOTSUPP;
        uint64_t step = (header.length + 7U) & ~UINT64_C(7);
        if (step > length - offset) break;
        offset += step;
    }
    kernel_heap_release(call->heap, call->import);
    call->import = NULL;
    return 0;
}

int kernel_socket_control_parse_ipv4(struct kernel_socket_call *call, uint64_t length)
{
    for (uint64_t offset=0; length-offset>=sizeof(struct control_header);) {
        struct control_header header;
        const unsigned char *data=(const unsigned char *)call->import+offset;
        memcpy(&header,data,sizeof(header));
        if (header.length<sizeof(header) || header.length>length-offset) return -KERNEL_EINVAL;
        if (header.level==SOL_IP) {
            struct kernel_socket_ipv4_pktinfo info;
            if (header.type!=IP_PKTINFO || header.length!=sizeof(header)+sizeof(info))
                return -KERNEL_EINVAL;
            memcpy(&info,data+sizeof(header),sizeof(info));
            if (info.ifindex) call->message.ipv4.ifindex=info.ifindex;
            call->message.ipv4.local=info.local;
            call->message.ipv4_flags=KERNEL_SOCKET_IPV4_CONTROL_PKTINFO;
        } else if (header.level==SOL_SOCKET &&
                   header.type!=SCM_RIGHTS && header.type!=SCM_CREDENTIALS) return -KERNEL_EINVAL;
        uint64_t step=(header.length+7U)&~UINT64_C(7);
        if (step>length-offset) break;
        offset+=step;
    }
    kernel_heap_release(call->heap,call->import);
    call->import=NULL;
    return 0;
}

static int copy_output(struct kernel_mm *mm,uint64_t address,const void *data,size_t length)
{
    size_t copied=0;
    return kernel_copy_to_user(mm,address,data,length,&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=length;
}

/* Match put_cmsg's partial final header/data and native alignment. */
static uint64_t ipv4_control_put(struct kernel_mm *mm, uint64_t address, uint64_t capacity,
    int type, const void *payload, size_t size, uint32_t *flags)
{
    if (!address || capacity<sizeof(struct control_header)+size) *flags|=MSG_CTRUNC;
    if (!address || capacity<sizeof(struct control_header)) return 0;
    uint64_t length=sizeof(struct control_header)+size;
    if (length>capacity) length=capacity;
    struct control_header header={length,SOL_IP,type};
    if (copy_output(mm,address,&header,sizeof(header)) ||
        (length>sizeof(header) && copy_output(mm,address+sizeof(header),payload,length-sizeof(header))))
        return 0;
    uint64_t space=(length+7U)&~UINT64_C(7);
    return space>capacity?capacity:space;
}

void kernel_socket_control_export_ipv4(const struct kernel_socket_message *message,
    struct kernel_mm *mm, uint64_t address, uint64_t capacity, uint64_t *used, uint32_t *flags)
{
    const struct kernel_socket_ipv4_error *error=message->ipv4_error;
    const struct kernel_socket_ipv4_pktinfo *info=error?&error->pktinfo:&message->ipv4;
    unsigned options=error?error->control_flags:message->ipv4_flags;
    if (options & KERNEL_SOCKET_IPV4_CONTROL_PKTINFO)
        *used=ipv4_control_put(mm,address,capacity,IP_PKTINFO,info,sizeof(*info),flags);
    if (options & KERNEL_SOCKET_IPV4_CONTROL_TTL) {
        int32_t ttl=error?error->ttl:message->ipv4_ttl;
        *used+=ipv4_control_put(mm,address+*used,capacity-*used,IP_TTL,&ttl,sizeof(ttl),flags);
    }
    if (error) {
        struct {
            struct kernel_socket_extended_error extended;
            uint16_t family, port;
            uint32_t address;
            unsigned char zero[8];
        } record={.extended=error->extended};
        _Static_assert(sizeof(record)==32,"native IPv4 extended error and offender");
        if (error->extended.origin==KERNEL_SOCKET_IPV4_ERROR_ICMP) {
            record.family=KERNEL_SOCKET_AF_INET;
            record.address=error->offender;
        }
        *used+=ipv4_control_put(mm,address+*used,capacity-*used,IP_RECVERR,&record,sizeof(record),flags);
    }
}

void kernel_socket_control_export(struct kernel_socket_call *call,struct kernel_mm *mm,
    uint64_t address,uint64_t capacity,uint32_t flags,int passcred,uint64_t *used,uint32_t *output_flags)
{
    struct kernel_socket_control *control=call->message.control;
    uint32_t missing=call->message.receive_state==KERNEL_SOCKET_RECEIVE_STREAM_EMPTY?0U:65534U;
    struct kernel_socket_control defaults={.uid=missing,.gid=missing,.has_credentials=1};
    *used=0;
    if (call->message.receive_state==KERNEL_SOCKET_RECEIVE_EOF ||
        call->message.receive_state==KERNEL_SOCKET_RECEIVE_STREAM_INTERRUPTED) return;
    if (!control) { if (!passcred) return; control=&defaults; }
    if (!address) {
        if (passcred || (control->count && call->message.receive_state!=KERNEL_SOCKET_RECEIVE_STREAM_FAULT))
            *output_flags|=MSG_CTRUNC;
        return;
    }
    if (passcred) {
        struct {struct control_header header; struct control_credentials value;} record={
            .header={sizeof(struct control_header)+sizeof(struct control_credentials),SOL_SOCKET,SCM_CREDENTIALS},
            .value={control->has_credentials && control->pid?kernel_task_identity_user_number(control->pid):0,control->has_credentials?control->uid:65534,control->has_credentials?control->gid:65534}};
        uint64_t length=record.header.length;
        if (capacity<length) { length=capacity; *output_flags|=MSG_CTRUNC; }
        record.header.length=length;
        /* put_cmsg can copy a truncated record; output faults consume the
         * event and do not turn the payload result into an all-or-none copy. */
        if (capacity>=sizeof(struct control_header) && !copy_output(mm,address,&record,(size_t)length)) {
            uint64_t advance=(length+7U)&~UINT64_C(7);
            if (advance>capacity) advance=capacity;
            *used=advance;address+=advance;capacity-=advance;
        }
    }
    if (call->message.receive_state==KERNEL_SOCKET_RECEIVE_STREAM_FAULT) return;
    if (control->count) {
        uint64_t fitting=capacity>sizeof(struct control_header)?(capacity-sizeof(struct control_header))/4U:0;
        uint32_t maximum=fitting>control->count?control->count:(uint32_t)fitting;
        uint32_t delivered=0;
        for (;delivered<maximum;delivered++) {
            int error=kernel_files_receive_fd(call->files,mm,address+sizeof(struct control_header)+delivered*4U,
                (flags&MSG_CMSG_CLOEXEC)?1U:0U,&control->files[delivered],call);
            if (error) break;
        }
        if (delivered) {
            uint64_t length=sizeof(struct control_header)+delivered*4U;
            int32_t level=SOL_SOCKET,type=SCM_RIGHTS;
            if (!copy_output(mm,address+8,&level,4) && !copy_output(mm,address+12,&type,4) &&
                !copy_output(mm,address,&length,8)) {
                uint64_t advance=(length+7U)&~UINT64_C(7);
                *used+=advance>capacity?capacity:advance;
            }
        }
        if (delivered<control->count) *output_flags|=MSG_CTRUNC;
    }
}
