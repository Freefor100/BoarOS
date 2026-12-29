#include <kernel/personality.h>
#include <kernel/task_state.h>
#include <kernel/syscall.h>
#include <kernel/errno.h>
#include <assert.h>
#include <stdio.h>
#include "../../kernel/syscall/private.h"
#if defined(BOAROS_ARCH_AARCH64)
static int has_aarch32;
int aarch64_supports_aarch32_el0(void) { return has_aarch32; }
#endif
static int64_t invoke(struct kernel_task *task,uint64_t value)
{
    struct kernel_syscall_request request={.number=92,.arguments={value}};
    struct kernel_syscall_result result={0};
    assert(syscall_handle_personality(task,&request,&result)==KERNEL_SYSCALL_STATUS_OK);
    assert(result.action==KERNEL_SYSCALL_ACTION_RETURN);return result.value;
}
int main(void)
{
    struct kernel_task task={0},other={0};
    assert(invoke(&task,UINT32_MAX)==0);
    const uint32_t values[]={1,8,0x80000,0x100000,0x200000,0x800000,0x1000000,0x2000000,0x8000000,0x80000000,0x4100001};
    uint32_t previous=0;
    for(unsigned i=0;i<sizeof(values)/sizeof(*values);i++) {
#if defined(BOAROS_ARCH_AARCH64)
        if ((values[i]&255)==8) {
            assert(invoke(&task,values[i])==-KERNEL_EINVAL && task.personality==previous);
            has_aarch32=1;
        }
#endif
        assert(invoke(&task,values[i])==previous);
        assert(invoke(&task,UINT64_C(0x76543210ffffffff))==values[i]);
        previous=values[i];
    }
    assert(!other.personality && invoke(&other,UINT32_MAX)==0);
    assert(invoke(&task,UINT64_C(0xfedcba9800000000))==previous && !task.personality);
    const uint64_t trace_flags[]={0x2000,0x800000,0x802000};
    const uint64_t clone_types[]={17,0x10900};
    for(unsigned i=0;i<3;i++)for(unsigned j=0;j<2;j++) {
        struct kernel_syscall_request request={.number=220,.arguments={trace_flags[i]|clone_types[j]}};
        struct kernel_syscall_result result={0};
        syscall_decode_clone(&request,&result);
        assert(result.action==KERNEL_SYSCALL_ACTION_CLONE && result.value==0);
        assert(request.arguments[0]==(trace_flags[i]|clone_types[j]));
    }
    puts("personality actual handler: raw32/query/domain/flags/task isolation passed");
}
