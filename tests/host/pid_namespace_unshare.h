#include <kernel/uts.h>
#include <kernel/ipc_namespace.h>
#include <kernel/net_namespace.h>
#include <kernel/credentials.h>

/* Use real UTS, IPC and PID owners, and model network and file-system creation. */
static unsigned undo_exits,shared_fs,mount_copies;
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *heap,size_t n,void **p)
{return kernel_heap_allocate_zeroed(heap,1,n,p);}
void kernel_nproc_credentials_changed_locked(struct kernel_task *task,
    const struct kernel_credentials *old,const struct kernel_credentials *next)
{(void)task;assert(old->account==next->account);}
struct kernel_fs_mounts kernel_fs_context_mounts_snapshot(const struct kernel_fs_context *fs)
{(void)fs;return (struct kernel_fs_mounts){0};}
void kernel_fs_mounts_release(struct kernel_fs_mounts *mounts)
{assert(!mounts->namespace && !mounts->root && !mounts->top);}
struct kernel_namespace *kernel_mount_namespace_base(struct kernel_mount_namespace *ns)
{return (struct kernel_namespace *)ns;}
void scheduler_dl_exit_locked(struct kernel_task *task)
{(void)task;assert(0);}
int kernel_files_is_shared(const struct kernel_files *files)
{(void)files;assert(0);}
enum kernel_files_status kernel_files_release_for_task(struct kernel_files *files,struct kernel_task *task)
{(void)files;(void)task;assert(0);}
enum kernel_files_status kernel_files_fork(struct kernel_files *to,const struct kernel_files *from)
{(void)to;(void)from;assert(0);}
enum kernel_files_status kernel_files_fork_except(struct kernel_files *to,const struct kernel_files *from,
    uint32_t first,uint32_t last)
{(void)to;(void)from;(void)first;(void)last;assert(0);}
void kernel_sem_exit(struct kernel_task *task) { assert(task==cpu.current);undo_exits++; }
void kernel_sem_namespace_destroy(struct kernel_sem_table *p){assert(!p);}
void kernel_msg_namespace_destroy(struct kernel_msg_table *p){assert(!p);}
void kernel_shm_namespace_destroy(struct kernel_shm_table *p){assert(!p);}
void kernel_mqueue_namespace_destroy(struct kernel_mqueue_tree *p){assert(!p);}
static void destroy_net_namespace(struct kernel_namespace *ns)
{kernel_heap_release(ns->heap,ns);}
int kernel_netns_create(struct kernel_heap *heap,struct kernel_net_namespace **out)
{
    struct kernel_namespace *ns;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*ns),(void **)&ns))return -KERNEL_ENOMEM;
    kernel_namespace_init(ns,KERNEL_NS_NET,heap,destroy_net_namespace);
    *out=(struct kernel_net_namespace *)ns;
    return 0;
}
int kernel_cgroup_namespace_create(struct kernel_heap *heap,struct kernel_namespace *user,struct kernel_namespace **out)
{
    struct kernel_namespace *ns;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*ns),(void **)&ns))return -KERNEL_ENOMEM;
    kernel_namespace_init(ns,KERNEL_NS_CGROUP,heap,destroy_net_namespace);
    ns->user_owner=kernel_namespace_get(user);
    *out=ns;return 0;
}
void kernel_cgroup_namespace_set_root(struct kernel_namespace *ns,struct kernel_cgroup *group)
{assert(ns->type==KERNEL_NS_CGROUP && !group);}
struct kernel_namespace *kernel_cgroup_namespace_initial(void)
{
    static struct kernel_namespace initial={.references=1,.type=KERNEL_NS_CGROUP,.id=4026531835};
    return &initial;
}
enum kernel_fs_context_status kernel_fs_context_fork(struct kernel_fs_context *to,const struct kernel_fs_context *from)
{
    assert(from==&cpu.current->fs);
    void *record=NULL;
    if(kernel_heap_allocate_zeroed(&scheduler.identity_heap,1,1,&record))return KERNEL_FS_CONTEXT_STATUS_NO_MEMORY;
    to->record=record;to->state=KERNEL_FS_CONTEXT_LIVE;return 0;
}
int kernel_fs_context_prepare_unshare(struct kernel_fs_context *to,const struct kernel_fs_context *from,int mount,struct kernel_namespace *user_owner)
{
    (void)user_owner;
    if(mount)mount_copies++;
    else if(!shared_fs)return 0;
    return kernel_fs_context_fork(to,from)?-KERNEL_ENOMEM:0;
}
void kernel_fs_context_exchange(struct kernel_fs_context *to,struct kernel_fs_context *from,struct kernel_fs_context *old)
{*old=*to;*to=*from;*from=(struct kernel_fs_context){0};}
void kernel_fs_context_exchange_paths_namespace(struct kernel_fs_context *to,struct kernel_fs_context *from,struct kernel_fs_context *old)
{(void)to;(void)from;(void)old;assert(0);}
enum kernel_fs_context_status kernel_fs_context_release(struct kernel_fs_context *fs)
{assert(fs->record);kernel_heap_release(&scheduler.identity_heap,fs->record);*fs=(struct kernel_fs_context){0};return 0;}
static void unshare_case(struct kernel_task *parent)
{
    const uint64_t flags=KERNEL_NS_ALL&~KERNEL_NS_USER;
    unsigned live=allocations,refs=scheduler.identities.references;
    struct kernel_credentials denied={0};
    scheduler.initialized=KERNEL_SCHEDULER_INITIALIZED;
    kernel_raw_lock_init(&parent->files_access,KERNEL_RAW_RANK_TASK_FILES);
    parent->files.heap=&scheduler.identity_heap;
    parent->uts_namespace=kernel_namespace_get(kernel_uts_initial());
    parent->ipc_namespace=kernel_namespace_get(kernel_ipc_initial());
    parent->credentials=&denied;parent->group_members=2;
    assert(kernel_task_unshare_namespaces(parent,0x10000)==-KERNEL_EINVAL);
    assert(kernel_task_unshare_namespaces(parent,flags|0x10000)==-KERNEL_EINVAL);
    assert(kernel_task_unshare_namespaces(parent,flags)==-KERNEL_EPERM);
    assert(!mount_copies && allocations==live);
    const uint64_t copy_flags[]={flags,KERNEL_NS_PID|0x200,KERNEL_NS_MNT,KERNEL_NS_UTS|0x200};
    for(shared_fs=0;shared_fs<=1;shared_fs++) for(unsigned i=0;i<sizeof(copy_flags)/sizeof(copy_flags[0]);i++) {
        fail_allocation=1;
        if((copy_flags[i]&KERNEL_NS_MNT) || shared_fs)
            assert(kernel_task_unshare_namespaces(parent,copy_flags[i])==-KERNEL_ENOMEM && !fail_allocation);
        else {
            assert(kernel_task_unshare_namespaces(parent,copy_flags[i])==-KERNEL_EPERM && fail_allocation==1);
            fail_allocation=0;
        }
        assert(kernel_task_unshare_namespaces(parent,copy_flags[i])==-KERNEL_EPERM);
        assert(!mount_copies && !undo_exits && !parent->fs.record && !parent->pid_for_children &&
            parent->uts_namespace==kernel_uts_initial() && parent->ipc_namespace==kernel_ipc_initial() &&
            !parent->net_namespace && !parent->cgroup_namespace && allocations==live && scheduler.identities.references==refs);
    }
    shared_fs=0;
    parent->credentials=NULL;
    for(unsigned fail=1;fail<=6;fail++) {
        fail_allocation=fail;
        assert(kernel_task_unshare_namespaces(parent,flags)==-KERNEL_ENOMEM);
        assert(!parent->fs.record && parent->uts_namespace==kernel_uts_initial() &&
            parent->ipc_namespace==kernel_ipc_initial() && !parent->pid_for_children &&
            !parent->net_namespace && !parent->cgroup_namespace);
        assert(!undo_exits && allocations==live && scheduler.identities.references==refs);
    }
    assert(!kernel_task_unshare_namespaces(parent,flags));
    struct kernel_pid_registry *target=parent->pid_for_children;
    assert(target && target->parent==&scheduler.identities && !target->child_reaper &&
        process_pid_active(parent)==&scheduler.identities && parent->fs.record &&
        parent->uts_namespace!=kernel_uts_initial() && parent->ipc_namespace!=kernel_ipc_initial() &&
        parent->net_namespace && kernel_netns_base(parent->net_namespace)->type==KERNEL_NS_NET &&
        parent->cgroup_namespace && parent->cgroup_namespace->type==KERNEL_NS_CGROUP && undo_exits==1);
    struct kernel_task child={0};
    unsigned after=allocations;
    struct kernel_namespace *uts=parent->uts_namespace,*ipc=parent->ipc_namespace;
    struct kernel_net_namespace *net=parent->net_namespace;
    struct kernel_fs_context_record *paths=parent->fs.record;
    assert(kernel_task_unshare_namespaces(parent,flags)==-KERNEL_EINVAL);
    assert(parent->pid_for_children==target && parent->uts_namespace==uts &&
        parent->ipc_namespace==ipc && parent->net_namespace==net && parent->fs.record==paths && undo_exits==1 &&
        allocations==after && target->references==1);
    publish(&child,parent);
    assert(process_pid_active(&child)==target && process_identity(&child,KERNEL_PID_TID)->number==1);
    release(&child);
    {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
     assert(!process_pid_children_install_locked(parent,&scheduler.identities));}
    process_identity_collect();
    kernel_fs_context_release(&parent->fs);
    kernel_task_namespaces_release(parent);
    parent->group_members=1;
    scheduler.initialized=0;
    assert(allocations==live && scheduler.identities.references==refs);
}
