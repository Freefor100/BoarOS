#include "private.h"
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include "../../fs/cgroup_internal.h"
#include "../../fs/files/private.h"

/* Only groups with local policy allocate an array. A permission check pins
 * the selected arrays under the membership lock and runs them after unlock. */
enum { DEVICE_MAX=64, ALLOW_OVERRIDE=1, ALLOW_MULTI=2, REPLACE=4, QUERY_EFFECTIVE=1 };
struct bpf_device_set {
    struct kernel_heap *heap;
    uint32_t refs, flags, count;
    struct kernel_bpf_program *program[DEVICE_MAX];
};
uint32_t kernel_bpf_device_groups;

static void put_set(struct bpf_device_set *set)
{
    if (!set || __atomic_fetch_sub(&set->refs,1,__ATOMIC_ACQ_REL)!=1) return;
    for (unsigned i=0;i<set->count;i++) kernel_bpf_program_put(set->program[i]);
    kernel_heap_release(set->heap,set);
}

static void set_local_locked(struct kernel_cgroup *g,struct bpf_device_set *set)
{
    bool active=g->devices!=NULL;
    g->devices=set;
    if (set && !active) __atomic_fetch_add(&kernel_bpf_device_groups,1,__ATOMIC_RELEASE);
    if (!set && active) __atomic_fetch_sub(&kernel_bpf_device_groups,1,__ATOMIC_RELEASE);
}

void kernel_bpf_device_release(struct kernel_cgroup *g)
{
    struct bpf_device_set *old;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        old=g->devices;
        set_local_locked(g,NULL);
    }
    put_set(old);
}

struct device_chain {
    struct bpf_device_set *local[4], **sets;
    struct kernel_heap *heap;
    uint64_t revision;
    uint32_t used, count, flags;
};

static void drop_chain(struct device_chain *chain)
{
    for (unsigned i=0;i<chain->used;i++) put_set(chain->sets[i]);
    if (chain->heap) kernel_heap_release(chain->heap,chain->sets);
}

/* For a local lookup use the selected group. An access check snapshots
 * membership and all applicable ancestors in the same critical section.
 * Single programs yield to a nearer descendant, multi programs accumulate. */
static int snapshot(struct device_chain *chain,struct kernel_task *task,
    struct kernel_cgroup *target,bool effective)
{
    unsigned capacity=sizeof(chain->local)/sizeof(chain->local[0]);
    chain->sets=chain->local;
    for (;;) {
        struct kernel_heap *heap=NULL;
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            struct kernel_cgroup *g=target ? target :
                (task && task->cgroup ? task->cgroup : kernel_cgroup_root());
            if (!g->linked) return -KERNEL_ENOENT;
            chain->flags=!effective && g->devices ? g->devices->flags : 0;
            chain->revision=effective ? 0 : g->device_revision;
            for (;g;g=effective?g->parent:NULL) {
                struct bpf_device_set *set=g->devices;
                if (!set || (chain->used && !(set->flags&ALLOW_MULTI))) continue;
                if (chain->used==capacity) {
                    heap=set->heap;
                    break;
                }
                __atomic_fetch_add(&set->refs,1,__ATOMIC_RELAXED);
                chain->sets[chain->used++]=set;
                chain->count+=set->count;
            }
        }
        if (!heap) return 0;
        drop_chain(chain);
        *chain=(struct device_chain){0};
        capacity*=2;
        if (kernel_heap_allocate(heap,capacity*sizeof(*chain->sets),(void **)&chain->sets))
            return -KERNEL_ENOMEM;
        chain->heap=heap;
    }
}

int kernel_bpf_device_check(unsigned type,uint64_t device,unsigned access)
{
    struct kernel_task *task=kernel_task_current();
    struct device_chain chain __attribute__((cleanup(drop_chain)))={0};
    int result=snapshot(&chain,task,NULL,true);
    if (result) return result;
    struct { uint32_t access_type,major,minor; } context={
        (access<<16)|type, ((device>>8)&0xfff)|((device>>32)&0xfffff000),
        (device&0xff)|((device>>12)&0xffffff00)
    };
    for (unsigned i=0;i<chain.used;i++) {
        const struct bpf_device_set *set=chain.sets[i];
        for (unsigned j=0;j<set->count;j++)
            if (!bpf_runtime_run(set->program[j],task,&context,sizeof(context),NULL,0))
                result=-KERNEL_EPERM;
    }
    return result;
}

static int query(struct kernel_mm *mm,struct kernel_cgroup *g,const union bpf_attribute *a,
    uint64_t address,uint32_t size)
{
    struct device_chain chain __attribute__((cleanup(drop_chain)))={0};
    int error=snapshot(&chain,NULL,g,a->query.flags&QUERY_EFFECTIVE);
    if (error) return error;
    if (bpf_user_copy(mm,address+offsetof(union bpf_attribute,query.attach_flags),&chain.flags,4,0) ||
        bpf_user_copy(mm,address+offsetof(union bpf_attribute,query.count),&chain.count,4,0) ||
        (size>=BPF_END(union bpf_attribute,query.revision) &&
         bpf_user_copy(mm,address+offsetof(union bpf_attribute,query.revision),&chain.revision,8,0)))
        return -KERNEL_EFAULT;
    if (!a->query.ids || !a->query.count) return 0;
    uint32_t values[DEVICE_MAX];
    unsigned offset=0;
    for (unsigned i=0;i<chain.used && offset<a->query.count;i++) {
        struct bpf_device_set *set=chain.sets[i];
        unsigned count=set->count;
        if (count>a->query.count-offset) count=a->query.count-offset;
        for (unsigned j=0;j<count;j++) values[j]=set->program[j]->object.id;
        if (bpf_user_copy(mm,a->query.ids+offset*4U,values,count*4U,0)) return -KERNEL_EFAULT;
        if (a->query.program_flags) {
            for (unsigned j=0;j<count;j++) values[j]=set->flags;
            if (bpf_user_copy(mm,a->query.program_flags+offset*4U,values,count*4U,0)) return -KERNEL_EFAULT;
        }
        offset+=count;
    }
    return offset<chain.count ? -KERNEL_ENOSPC : 0;
}

static int edit_set(struct kernel_cgroup *g,const union bpf_attribute *a,bool attach,
    struct kernel_bpf_program *program,struct kernel_bpf_program *replace,
    struct bpf_device_set *next)
{
    struct bpf_device_set *old=g->devices;
    uint32_t count=old?old->count:0, at=count;
    uint32_t flags=a->attach.flags & (ALLOW_OVERRIDE|ALLOW_MULTI);
    if (!g->linked) return -KERNEL_ENOENT;
    if (a->attach.revision && a->attach.revision!=g->device_revision) return -KERNEL_ESTALE;
    if (attach) {
        for (struct kernel_cgroup *p=g->parent;p;p=p->parent) {
            if (!p->devices) continue;
            if (!p->devices->flags) return -KERNEL_EPERM;
            break;
        }
        if (old && old->flags!=flags) return -KERNEL_EPERM;
        if (count>=DEVICE_MAX) return -KERNEL_E2BIG;
        if (!(flags&ALLOW_MULTI)) at=0;
        else {
            for (unsigned i=0;i<count;i++) {
                if (old->program[i]==program && program!=replace) return -KERNEL_EINVAL;
                if (old->program[i]==replace) at=i;
            }
            if (replace && at==count) return -KERNEL_ENOENT;
        }
    } else {
        if (!old) return -KERNEL_ENOENT;
        flags=old->flags;
        if (!(flags&ALLOW_MULTI)) at=0;
        else {
            if (!program) return -KERNEL_EINVAL;
            for (unsigned i=0;i<count;i++) if (old->program[i]==program) at=i;
            if (at==count) return -KERNEL_ENOENT;
        }
    }
    next->flags=flags;
    for (unsigned i=0;i<count;i++) {
        if (!attach && i==at) continue;
        next->program[next->count++]=i==at ? program : old->program[i];
    }
    if (attach && at==count) next->program[next->count++]=program;
    for (unsigned i=0;i<next->count;i++) kernel_bpf_program_get(next->program[i]);
    set_local_locked(g,next->count ? next : NULL);
    g->device_revision++;
    return 0;
}

static int target_group(struct kernel_files *files,int32_t fd,struct kernel_cgroup **group)
{
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
    return file ? kernel_cgroup_from_file(file,group) : -KERNEL_EBADF;
}

int bpf_device_command(struct kernel_files *files,struct kernel_mm *mm,unsigned command,
    uint64_t address,uint32_t size,const union bpf_attribute *a)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (!kernel_credentials_capable(cred,KERNEL_CAP_NET_ADMIN) &&
        !kernel_credentials_capable(cred,KERNEL_CAP_SYS_ADMIN)) return -KERNEL_EPERM;
    bool attach=command==BPF_PROG_ATTACH;
    struct kernel_cgroup *g=NULL;
    struct kernel_bpf_program *program=NULL,*replace=NULL;
    int error;
    if (command==BPF_PROG_QUERY) {
        if (a->query.type!=BPF_CGROUP_DEVICE || (a->query.flags&~QUERY_EFFECTIVE) ||
            (a->query.flags && a->query.program_flags)) return -KERNEL_EINVAL;
        error=target_group(files,a->query.target_fd,&g);
        if (!error) error=query(mm,g,a,address,size);
        kernel_cgroup_put(g);
        return error;
    }
    unsigned flags=a->attach.flags;
    if (a->attach.type!=BPF_CGROUP_DEVICE || a->attach.relative ||
        (flags&~(ALLOW_OVERRIDE|ALLOW_MULTI|REPLACE)) || (!attach && flags) ||
        ((flags&ALLOW_OVERRIDE) && (flags&ALLOW_MULTI)) ||
        ((flags&REPLACE) && !(flags&ALLOW_MULTI))) return -KERNEL_EINVAL;
    if (attach) {
        error=kernel_bpf_program_fd(files,a->attach.program_fd,BPF_DEVICE_PROGRAM,&program);
        if (error) return error;
    }
    error=target_group(files,a->attach.target_fd,&g);
    if (error) goto done;
    if (flags&REPLACE) {
        error=kernel_bpf_program_fd(files,a->attach.replace_fd,BPF_DEVICE_PROGRAM,&replace);
        if (error) goto done;
    }
    /* Legacy single-program detach accepts a missing program descriptor. */
    if (!attach) (void)kernel_bpf_program_fd(files,a->attach.program_fd,BPF_DEVICE_PROGRAM,&program);
    struct bpf_device_set *next=NULL,*old=NULL;
    if (kernel_heap_allocate_zeroed(files->heap,1,sizeof(*next),(void **)&next)) {
        error=-KERNEL_ENOMEM;
        goto done;
    }
    next->heap=files->heap;
    next->refs=1;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        old=g->devices;
        error=edit_set(g,a,attach,program,replace,next);
        if (!error && next->count) next=NULL;
    }
    if (!error) put_set(old);
    put_set(next);
done:
    kernel_cgroup_put(g);
    kernel_bpf_program_put(replace);
    kernel_bpf_program_put(program);
    return error;
}
