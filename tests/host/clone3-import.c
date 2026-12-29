#include <arch/task.h>
#include <kernel/task_state.h>
#include <kernel/syscall.h>
#include <kernel/uaccess.h>
#include <kernel/errno.h>
#include <kernel/namespace.h>
#include "../../kernel/syscall/private.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int32_t user_tids[] = {1, 17, 45};
static unsigned copies, creates;
static uint64_t args[11] = { [4]=17, [9]=3 };

enum kernel_task_status kernel_task_mm_borrow_mutable(struct kernel_task *task, struct kernel_mm **mm)
{ *mm=&task->mm; return KERNEL_TASK_STATUS_OK; }
enum kernel_uaccess_status kernel_user_range_check(uint64_t addr, size_t size)
{ (void)addr; (void)size; return KERNEL_UACCESS_STATUS_OK; }
int kernel_user_check_zero_tail(struct kernel_mm *mm,uint64_t address,size_t known,size_t supplied)
{
    (void)mm;
    assert(address==(uintptr_t)args && known>=supplied);
    return 0;
}
enum kernel_uaccess_status kernel_copy_from_user(struct kernel_mm *mm, void *dst, uint64_t src,
    size_t size, size_t *copied)
{
    (void)mm;
    assert(src==(uintptr_t)args || src==(uintptr_t)user_tids);
    memcpy(dst,(const void *)(uintptr_t)src,size); *copied=size;
    if(src==(uintptr_t)user_tids) {
        assert(size==sizeof(user_tids));
        copies++;
        /* User overwrites both the array and clone_args after import. */
        memset(user_tids,0,sizeof(user_tids)); memset(args,0,sizeof(args));
    }
    return KERNEL_UACCESS_STATUS_OK;
}
enum kernel_scheduler_status arch_process_clone_current(const struct arch_trap_frame *frame,
    uint64_t flags, uint64_t stack, uint64_t stack_size, uint64_t ptid, uint64_t tls, uint64_t ctid, uint64_t pidfd,
    const int32_t *tids, size_t count, int32_t cgroup, int64_t *result)
{
    (void)frame;
    assert(flags==(KERNEL_NS_NET|17) && stack==0x24000 && stack_size==0x4000);
    assert(!ptid && !tls && !ctid && !pidfd && cgroup==-1);
    assert(count==3 && tids[0]==1 && tids[1]==17 && tids[2]==45);
    creates++; *result=45;
    return KERNEL_SCHEDULER_STATUS_OK;
}
int main(void)
{
    struct kernel_task task={0};
    args[0]=KERNEL_NS_NET;
    args[5]=0x20000;
    args[6]=0x4000;
    args[8]=(uintptr_t)user_tids;
    const struct kernel_syscall_request req={.number=435,.arguments={(uintptr_t)args,sizeof(args)}};
    int64_t result=-1;
    assert(!kernel_clone3_current(NULL,&task,&req,&result));
    assert(result==45 && copies==1 && creates==1);
    struct kernel_syscall_result decoded={0};
    struct kernel_syscall_request legacy={.number=220,.arguments={0x8000|17}};
    syscall_decode_clone(&legacy,&decoded);
    assert(decoded.action==KERNEL_SYSCALL_ACTION_CLONE);
    legacy.arguments[0]=0x10000|0x800|0x100|17;
    syscall_decode_clone(&legacy,&decoded);
    assert(decoded.action==KERNEL_SYSCALL_ACTION_CLONE);
    args[4]=17;
    args[0]=0x8000;
    assert(!kernel_clone3_current(NULL,&task,&req,&result) && result==-KERNEL_EINVAL);
    args[0]=0x10000|0x800|0x100;
    assert(!kernel_clone3_current(NULL,&task,&req,&result) && result==-KERNEL_EINVAL);
    assert(creates==1);
    puts("clone3 import preserved one immutable array and argument snapshot");
}
