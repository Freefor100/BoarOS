#include "cgroup_internal.h"
#include "vfs_objects.h"
#include <kernel/credentials.h>
#include <kernel/bpf.h>
#include <kernel/errno.h>
#include <kernel/open_file.h>
#include <kernel/files.h>
#include <kernel/namespace.h>
#include <kernel/page.h>
#include <kernel/time.h>
#include <kernel/wait_internal.h>
#include <string.h>

enum {
    CG_DIR, CG_PROCS, CG_THREADS, CG_CONTROLLERS, CG_SUBTREE, CG_TYPE, CG_EVENTS,
    CG_PIDS_MAX, CG_PIDS_CURRENT, CG_PIDS_PEAK, CG_PIDS_EVENTS, CG_PIDS_EVENTS_LOCAL,
    CG_CPU_MAX, CG_CPU_WEIGHT, CG_MEMORY_CURRENT, CG_MEMORY_MAX, CG_MEMORY_STAT,
    CG_MEMORY_MIN, CG_MEMORY_LOW, CG_MEMORY_SWAP_MAX, CG_MEMORY_EVENTS, CG_MEMORY_OOM_GROUP, CG_MEMORY_SWAP_CURRENT,
    CG_MEMORY_HIGH,
};
#define CGROUP_CONTROLLERS (CGROUP_PIDS|CGROUP_CPU|CGROUP_MEMORY)
#define CG_PIDS_UNLIMITED UINT64_C(4194305)
static const char *names[KERNEL_CGROUP_FILES]={"", "cgroup.procs", "cgroup.threads",
    "cgroup.controllers", "cgroup.subtree_control", "cgroup.type", "cgroup.events",
    "pids.max", "pids.current", "pids.peak", "pids.events", "pids.events.local",
    "cpu.max", "cpu.weight", "memory.current", "memory.max", "memory.stat",
    "memory.min", "memory.low", "memory.swap.max", "memory.events", "memory.oom.group", "memory.swap.current",
    "memory.high"};
static const uint32_t modes[KERNEL_CGROUP_FILES]={0755,0644,0644,0444,0644,0644,0444,
    0644,0444,0444,0444,0444,0644,0644,0444,0644,0444,0644,0644,0644,0444,0644,0444,0644};
static struct kernel_cgroup root_group={.refs=1,.id=1,.linked=1};
struct cgroup_namespace {
    struct kernel_namespace base;
    struct kernel_cgroup *root;
};
static struct cgroup_namespace initial_namespace={
    .base={.references=1,.type=KERNEL_NS_CGROUP,.id=UINT64_C(4026531835)},
    .root=&root_group,
};
static bool nsdelegate;
static struct kernel_cgroup *retired_memory_groups;
static struct kernel_cgroup *groups=&root_group;
static uint64_t next_id=2,device_id;
static unsigned initialized;
static uint64_t allocated_groups,mounts;
struct cgroup_node { struct kernel_vfs_node node; struct cgroup_node *next; };
struct cgroup_mount { struct kernel_vfs_mount mount; struct kernel_vfs_instance instance; };
static struct kernel_vfs_backend cgroup_ops;
struct kernel_cgroup *kernel_cgroup_root(void){return &root_group;}
unsigned kernel_cgroup_active_mask;
uint64_t kernel_memory_revision;
struct kernel_namespace *kernel_cgroup_namespace_initial(void)
{ return &initial_namespace.base; }
struct kernel_cgroup *kernel_cgroup_namespace_root(const struct kernel_namespace *ns)
{ return ns?((const struct cgroup_namespace *)ns)->root:&root_group; }

static void cgroup_namespace_destroy(struct kernel_namespace *base)
{
    struct cgroup_namespace *ns=(struct cgroup_namespace *)base;
    kernel_cgroup_put(ns->root);
    kernel_heap_release(base->heap,ns);
}

int kernel_cgroup_namespace_create(struct kernel_heap *heap,struct kernel_namespace *user,
    struct kernel_namespace **owner)
{
    struct cgroup_namespace *ns=NULL;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*ns),(void **)&ns))return -KERNEL_ENOMEM;
    kernel_namespace_init(&ns->base,KERNEL_NS_CGROUP,heap,cgroup_namespace_destroy);
    ns->base.user_owner=kernel_namespace_get(user);
    *owner=&ns->base;
    return 0;
}

void kernel_cgroup_namespace_set_root(struct kernel_namespace *base,struct kernel_cgroup *group)
{
    struct cgroup_namespace *ns=(struct cgroup_namespace *)base;
    ns->root=kernel_cgroup_get(group?:&root_group);
}

bool kernel_cgroup_nsdelegate(void)
{ return __atomic_load_n(&nsdelegate,__ATOMIC_ACQUIRE); }

int kernel_cgroup_parse_options(const char *options,bool *delegate)
{
    *delegate=false;
    if(!options || !*options)return 0;
    for(const char *p=options;*p;) {
        const char *end=p;while(*end && *end!=',')end++;
        if(end-p!=10 || memcmp(p,"nsdelegate",10))return -KERNEL_EINVAL;
        *delegate=true;
        p=*end?end+1:end;
    }
    return 0;
}

void kernel_cgroup_apply_options(bool delegate)
{
    if(!kernel_cgroup_namespace_current())
        __atomic_store_n(&nsdelegate,delegate,__ATOMIC_RELEASE);
}

int kernel_cgroup_mount_path(const struct kernel_namespace *ns,char *path,size_t size)
{
    const struct kernel_cgroup *group=kernel_cgroup_namespace_root(ns);
    size_t begin=size-1;path[begin]=0;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    for(;group->parent;group=group->parent) {
        if(!group->linked)return -KERNEL_ENOENT;
        size_t length=strlen(group->name);
        if(begin<=length)return -KERNEL_ENAMETOOLONG;
        begin-=length;memcpy(path+begin,group->name,length);path[--begin]='/';
    }
    memmove(path,path+begin,size-begin);
    return 0;
}
struct kernel_cgroup *kernel_cgroup_get(struct kernel_cgroup *g)
{
    if(g && g!=&root_group && __atomic_fetch_add(&g->refs,1,__ATOMIC_RELAXED)==UINT32_MAX)__builtin_trap();
    return g;
}
static struct kernel_cgroup *free_group(struct kernel_cgroup *g)
{
    if(g->linked || g->members || g->dying_members || g->children || g->nodes || g->swap_pages || cgroup_resident_pages(g))
        __builtin_trap();
    struct kernel_cgroup *p=g->parent;
    if(g->registered) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_cgroup **link=&groups;
        while(*link!=g)link=&(*link)->all_next;
        *link=g->all_next;
    }
    if (g->devices) kernel_bpf_device_release(g);
    __atomic_fetch_sub(&allocated_groups,1,__ATOMIC_RELAXED);
    kernel_heap_release(g->heap,g);
    return p;
}
void kernel_cgroup_put(struct kernel_cgroup *g)
{
    while(g && g!=&root_group && __atomic_fetch_sub(&g->refs,1,__ATOMIC_ACQ_REL)==1)
        g=free_group(g);
}

extern uint32_t kernel_vfs_reap_pending;
void kernel_cgroup_memory_adjust(struct kernel_cgroup *g,enum kernel_memory_class type,int64_t delta)
{
    for(struct kernel_cgroup *p=g;p->parent;p=p->parent)
        __atomic_fetch_add(&p->memory_pages[type],delta,__ATOMIC_RELAXED);
}

void kernel_cgroup_memory_release(struct kernel_cgroup *g,uint64_t pages,enum kernel_memory_class type)
{
    if(pages)kernel_cgroup_memory_adjust(g,type,-(int64_t)pages);
    if(__atomic_fetch_sub(&g->refs,1,__ATOMIC_ACQ_REL)!=1)return;
    struct kernel_cgroup *first=__atomic_load_n(&retired_memory_groups,__ATOMIC_RELAXED);
    do g->retired_next=first;
    while(!__atomic_compare_exchange_n(&retired_memory_groups,&first,g,1,__ATOMIC_RELEASE,__ATOMIC_RELAXED));
    __atomic_store_n(&kernel_vfs_reap_pending,1,__ATOMIC_RELEASE);
}

bool kernel_cgroup_memory_pending(void)
{return __atomic_load_n(&retired_memory_groups,__ATOMIC_ACQUIRE)!=NULL;}

void kernel_cgroup_memory_drain(void)
{
    if(!kernel_cgroup_memory_pending())return;
    struct kernel_cgroup *list=__atomic_exchange_n(&retired_memory_groups,NULL,__ATOMIC_ACQUIRE);
    while(list) {
        struct kernel_cgroup *next=list->retired_next;
        kernel_cgroup_put(free_group(list));
        list=next;
    }
}
static struct kernel_vfs_timespec now(void)
{uint64_t t=kernel_time_realtime_ns();return (struct kernel_vfs_timespec){t/1000000000,t%1000000000};}
#define CG_INODE_SHIFT 5U
#define CG_INODE_STRIDE (1U<<CG_INODE_SHIFT)
_Static_assert(KERNEL_CGROUP_FILES<=CG_INODE_STRIDE,"cgroup inode kind overflow");
static unsigned kind(uint64_t id){return id&(CG_INODE_STRIDE-1);}
static unsigned controller(unsigned k)
{return k<CG_PIDS_MAX?0:k<CG_CPU_MAX?CGROUP_PIDS:k<CG_MEMORY_CURRENT?CGROUP_CPU:CGROUP_MEMORY;}
static uint64_t *controller_inode(struct kernel_cgroup *g,unsigned bit)
{return bit==CGROUP_PIDS?&g->pids_inode:bit==CGROUP_CPU?&g->cpu_inode:&g->memory_inode;}
static unsigned controllers(const struct kernel_cgroup *g)
{return (g->pids_inode?CGROUP_PIDS:0)|(g->cpu_inode?CGROUP_CPU:0)|(g->memory_inode?CGROUP_MEMORY:0);}
static uint64_t ino(const struct kernel_cgroup *g,unsigned k)
{return ((k<CG_PIDS_MAX?g->id:k<CG_CPU_MAX?g->pids_inode:k<CG_MEMORY_CURRENT?g->cpu_inode:g->memory_inode)<<CG_INODE_SHIFT)|k;}
/* Callers hold wait_domain: no object allocation, disposal or uaccess here. */
static struct kernel_cgroup *find(uint64_t id)
{for(struct kernel_cgroup *g=groups;g;g=g->all_next)if(g->id==id)return g;return NULL;}
static struct kernel_cgroup *find_control(uint64_t id,unsigned bit)
{for(struct kernel_cgroup *g=groups;g;g=g->all_next)if(*controller_inode(g,bit)==id)return g;return NULL;}
static struct kernel_cgroup *child(struct kernel_cgroup *p,const char *s,size_t n)
{for(struct kernel_cgroup *g=p->children;g;g=g->next)if(strlen(g->name)==n&&!memcmp(g->name,s,n))return g;return NULL;}
static void set_stat(struct kernel_cgroup *g,unsigned k,uint32_t uid,uint32_t gid,
    struct kernel_vfs_timespec time)
{
    g->stat[k]=(struct kernel_vfs_stat){
        .dev=device_id,.ino=ino(g,k),.mode=(k?KERNEL_VFS_S_IFREG:KERNEL_VFS_S_IFDIR)|modes[k],
        .uid=uid,.gid=gid,.nlink=k?1:2,.blksize=BOAROS_PAGE_SIZE,.atime=time,.mtime=time,.ctime=time};
}
static void initialize_stat(struct kernel_cgroup *g,uint32_t uid,uint32_t gid,struct kernel_vfs_timespec time)
{for(unsigned k=0;k<CG_PIDS_MAX;k++)set_stat(g,k,uid,gid,time);}
static int available(const struct kernel_cgroup *g,unsigned k)
{
    return k<KERNEL_CGROUP_FILES && (k>=CG_PIDS_MAX ? !!(controllers(g)&controller(k)) :
        (g!=&root_group || (k!=CG_EVENTS && k!=CG_TYPE)));
}
static int node_live(const struct kernel_vfs_node *n,const struct kernel_cgroup *g)
{
    unsigned k=kind(n->inode);
    return g->linked && available(g,k) && n->inode==ino(g,k);
}
static void enable_controller(struct kernel_cgroup *g,unsigned bit,
    const struct kernel_credentials *owner,struct kernel_vfs_timespec time)
{
    if(bit==CGROUP_PIDS) {
        g->pids_limit=CG_PIDS_UNLIMITED;
        g->pids_peak=g->pids_current;
        g->pids_events=g->pids_events_local=0;
    } else if(bit==CGROUP_CPU) {
        KERNEL_RAW_SCOPE(guard,&g->cpu_bandwidth);
        g->cpu_quota=UINT64_MAX;g->cpu_period=100000000;
        g->cpu_used=g->cpu_start=0;
        __atomic_store_n(&g->cpu_weight,100,__ATOMIC_RELAXED);
    } else {
        __atomic_store_n(&g->memory_limit,UINT64_MAX,__ATOMIC_RELAXED);
        g->memory_high=UINT64_MAX;
        g->memory_min=g->memory_low=0;
        g->oom_group=false;
        g->swap_limit=UINT64_MAX;
    }
    __atomic_store_n(controller_inode(g,bit),next_id++,__ATOMIC_RELEASE);
    for(unsigned k=CG_PIDS_MAX;k<KERNEL_CGROUP_FILES;k++)
        if(controller(k)==bit)set_stat(g,k,owner->fsuid,owner->fsgid,time);
}
static int dac(struct kernel_cgroup *g,unsigned k,const struct kernel_credentials *c,unsigned access)
{struct kernel_vfs_stat *s=&g->stat[k];return kernel_vfs_dac_permission(s->mode,s->uid,s->gid,access,c);}
static struct kernel_cgroup *common_parent(struct kernel_cgroup *src,struct kernel_cgroup *dst)
{
    struct kernel_cgroup *a=src,*b=dst;
    /* Parent chains share root. Switching heads aligns their depths without
     * stored depth metadata or a quadratic ancestor search. */
    while(a!=b){a=a?a->parent:dst;b=b?b->parent:src;}
    return a;
}
int kernel_cgroup_migration_permission(struct kernel_cgroup *src,struct kernel_cgroup *dst,
    const struct kernel_credentials *c,const struct kernel_namespace *ns,struct kernel_cgroup **parent)
{
    if(!src)src=&root_group;
    if(!dst)dst=&root_group;
    if(!dst->linked)return -KERNEL_ENODEV;
    struct kernel_cgroup *shared=common_parent(src,dst);
    if(parent)*parent=shared;
    int error=dac(shared,CG_PROCS,c,2);
    if(!error && ns && kernel_cgroup_nsdelegate()) {
        const struct kernel_cgroup *root=kernel_cgroup_namespace_root(ns),*g=shared;
        for(;g && g!=root;g=g->parent) {}
        if(!g)return -KERNEL_ENOENT;
    }
    return error;
}
static int domain_valid(const struct kernel_cgroup *g)
{
    for(g=g->parent;g && g->parent;g=g->parent)
        if(g->subtree && g->members)return 0;
    return 1;
}
static int has_populated_child(const struct kernel_cgroup *g)
{
    for(const struct kernel_cgroup *child=g->children;child;) {
        if(child->members)return 1;
        if(child->children){child=child->children;continue;}
        while(child->parent!=g && !child->next)child=child->parent;
        child=child->next;
    }
    return 0;
}
int kernel_cgroup_domain_locked(const struct kernel_cgroup *g)
{
    if(!root_group.subtree || !g->parent)return 0;
    if(!domain_valid(g))return -KERNEL_EOPNOTSUPP;
    if((g->subtree&(CGROUP_CPU|CGROUP_MEMORY)) ||
       ((g->subtree&CGROUP_PIDS) && has_populated_child(g)))return -KERNEL_EBUSY;
    return 0;
}
int kernel_cgroup_pids_check_locked(struct kernel_cgroup *g)
{
    if(!(root_group.subtree&CGROUP_PIDS))return 0;
    for(;g->parent;g=g->parent) {
        if(!g->pids_inode || g->pids_current<g->pids_limit)continue;
        g->pids_events_local++;
        for(;g->parent;g=g->parent)g->pids_events++;
        return -KERNEL_EAGAIN;
    }
    return 0;
}
static void pids_add(struct kernel_cgroup *g,struct kernel_cgroup *end,unsigned count)
{
    for(;g!=end;g=g->parent) {
        g->pids_current+=count;
        if(g->pids_current>g->pids_peak)g->pids_peak=g->pids_current;
    }
}
static void pids_remove(struct kernel_cgroup *g,struct kernel_cgroup *end,unsigned count)
{
    for(;g!=end;g=g->parent) {
        if(g->pids_current<count)__builtin_trap();
        g->pids_current-=count;
    }
}
void kernel_cgroup_task_add_locked(struct kernel_cgroup *g)
{
    g->members++;
    if(root_group.subtree&CGROUP_PIDS)pids_add(g,&root_group,1);
}
void kernel_cgroup_task_depart_locked(struct kernel_cgroup *g)
{
    if(!g->members)__builtin_trap();
    g->members--;
    g->dying_members++;
}
void kernel_cgroup_task_release_locked(struct kernel_cgroup *g)
{
    if(!g->dying_members)__builtin_trap();
    g->dying_members--;
    if(root_group.subtree&CGROUP_PIDS)pids_remove(g,&root_group,1);
}
void kernel_cgroup_pids_move_locked(struct kernel_cgroup *src,struct kernel_cgroup *dst,
    struct kernel_cgroup *parent,unsigned count)
{
    if(!(root_group.subtree&CGROUP_PIDS) || !count)return;
    if(!src)src=&root_group;
    if(!dst)dst=&root_group;
    if(!parent)parent=common_parent(src,dst);
    pids_remove(src,parent,count);
    pids_add(dst,parent,count);
}
int kernel_cgroup_permission(struct kernel_cgroup *src,struct kernel_cgroup *dst,
    const struct kernel_credentials *c,const struct kernel_namespace *ns)
{
    if(!dst)dst=&root_group;
    if(!dst->linked)return -KERNEL_ENODEV;
    int error=dac(dst,CG_PROCS,c,2);
    if(!error)error=kernel_cgroup_migration_permission(src,dst,c,ns,NULL);
    return error?error:kernel_cgroup_domain_locked(dst);
}
int kernel_cgroup_file(const struct kernel_vfs_file *file)
{return file && file->mount && file->mount->private_data && ((struct kernel_vfs_instance *)file->mount->private_data)->ops==&cgroup_ops;}
int kernel_cgroup_from_file(struct kernel_open_file_description *file,struct kernel_cgroup **out)
{
    struct kernel_vfs_path *path=kernel_open_file_path(file);
    const struct kernel_vfs_file *f=path?&path->file:kernel_open_file_vfs_borrow(file);
    if(!kernel_cgroup_file(f))return -KERNEL_EBADF;
    struct kernel_vfs_node *n=f->private_data;
    if(!n || kind(n->inode)!=CG_DIR)return -KERNEL_EBADF;
    struct kernel_cgroup *g=n->backend_data;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if(!g->linked)return -KERNEL_ENOENT;
    if(n->instance->read_only)return -KERNEL_EROFS;
    *out=kernel_cgroup_get(g);return 0;
}
static int error(struct kernel_vfs_instance *i){(void)i;return 0;}
static int root(struct kernel_vfs_instance *i,uint64_t *id,uint32_t *mode)
{(void)i;KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);*id=ino(&root_group,0);*mode=root_group.stat[0].mode;return 0;}
static int lookup(struct kernel_vfs_instance *i,uint64_t parent,const char *name,size_t n,uint64_t *id,uint32_t *mode)
{
    (void)i;if(kind(parent))return -KERNEL_ENOTDIR;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);struct kernel_cgroup *p=find(parent>>CG_INODE_SHIFT);
    if(!p || !p->linked)return -KERNEL_ENOENT;
    for(unsigned k=1;k<KERNEL_CGROUP_FILES;k++)if(available(p,k)&&strlen(names[k])==n&&!memcmp(name,names[k],n)){
        *id=ino(p,k);*mode=p->stat[k].mode;return 0;}
    struct kernel_cgroup *g=child(p,name,n);if(!g)return -KERNEL_ENOENT;
    *id=ino(g,0);*mode=g->stat[0].mode;return 0;
}
static int open_inode(struct kernel_vfs_mount *m,const char *path,uint64_t id,uint32_t mode,struct kernel_vfs_file *file)
{
    (void)path;(void)mode;struct kernel_vfs_instance *i=m->private_data;
    struct cgroup_node *cn=NULL;if(kernel_heap_allocate_zeroed(i->heap,1,sizeof(*cn),(void **)&cn))return -KERNEL_ENOMEM;
    struct kernel_vfs_node *n=&cn->node;int r=0;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);unsigned k=kind(id);
        struct kernel_cgroup *g=k>=CG_PIDS_MAX?find_control(id>>CG_INODE_SHIFT,controller(k)):find(id>>CG_INODE_SHIFT);
        if(!g || !g->linked || !available(g,k))r=-KERNEL_ENOENT;
        else {
            n->inode=id;n->backend_data=kernel_cgroup_get(g);n->mode=g->stat[k].mode;n->uid=g->stat[k].uid;n->gid=g->stat[k].gid;
            if(k){
                if(modes[k]&0222)n->generated_control=KERNEL_VFS_CONTROL_WRITE;
                if(k==CG_MEMORY_MAX || k==CG_MEMORY_HIGH)n->generated_control|=KERNEL_VFS_CONTROL_SYSTEM;
                if(k!=CG_PROCS && k!=CG_THREADS)n->generated_control|=KERNEL_VFS_CONTROL_READ;
                n->max_size=UINT64_MAX;}
            cn->next=g->nodes;g->nodes=cn;
        }
    }
    if(r){kernel_heap_release(i->heap,cn);return r;}
    return kernel_vfs_publish_node(m,n,file,0);
}
static int close_node(struct kernel_vfs_node *n)
{
    struct kernel_cgroup *g=n->backend_data;
    {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);struct cgroup_node **p=&g->nodes;
        while(*p && &(*p)->node!=n)p=&(*p)->next;
        if(!*p)__builtin_trap();
        *p=(*p)->next;}
    kernel_cgroup_put(g);return 0;
}
static int mkdir_inode(struct kernel_vfs_mount *m,uint64_t parent,const char *name,uint32_t mode,uint32_t umask)
{
    if(kind(parent))return -KERNEL_ENOTDIR;
    size_t length=strlen(name);if(!length || length>255)return -KERNEL_ENAMETOOLONG;
    struct kernel_vfs_instance *i=m->private_data;struct kernel_cgroup *g=NULL;
    if(kernel_heap_allocate_zeroed(i->heap,1,sizeof(*g),(void **)&g))return -KERNEL_ENOMEM;
    g->heap=i->heap;g->refs=1;memcpy(g->name,name,length+1);
    kernel_raw_lock_init(&g->cpu_bandwidth,KERNEL_RAW_RANK_RUNQUEUE+1);
    struct kernel_vfs_timespec time=now();const struct kernel_credentials *c=kernel_credentials_current();int r=0;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);struct kernel_cgroup *p=find(parent>>CG_INODE_SHIFT);
        if(!p || !p->linked)r=-KERNEL_ENOENT;
        else if(child(p,name,length))r=-KERNEL_EEXIST;
        else if(next_id+3>=UINT64_MAX/CG_INODE_STRIDE)r=-KERNEL_ENOSPC;
        else {
            for(unsigned k=1;k<KERNEL_CGROUP_FILES;k++)
                if(available(p,k) && !strcmp(names[k],name)){r=-KERNEL_EEXIST;break;}
            if(!r){g->id=next_id++;g->parent=kernel_cgroup_get(p);g->linked=g->registered=1;
                initialize_stat(g,c->fsuid,c->fsgid,time);g->stat[0].mode=KERNEL_VFS_S_IFDIR|(mode&0777&~umask);
                for(unsigned bit=CGROUP_PIDS;bit<=CGROUP_MEMORY;bit<<=1)
                    if(p->subtree&bit)enable_controller(g,bit,c,time);
                __atomic_fetch_add(&allocated_groups,1,__ATOMIC_RELAXED);
                g->next=p->children;p->children=g;g->all_next=groups;groups=g;
                p->stat[0].nlink++;p->stat[0].mtime=p->stat[0].ctime=time;}
        }
    }
    if(r)kernel_heap_release(i->heap,g);
    return r;
}
static int rmdir_inode(struct kernel_vfs_mount *m,uint64_t parent,const char *name)
{
    (void)m;struct kernel_cgroup *g;struct kernel_vfs_timespec time=now();
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);struct kernel_cgroup *p=find(parent>>CG_INODE_SHIFT);
        if(!p || kind(parent))return -KERNEL_ENOENT;
        g=child(p,name,strlen(name));if(!g)return -KERNEL_ENOENT;
        if(g->children || g->members)return -KERNEL_EBUSY;
        struct kernel_cgroup **link=&p->children;while(*link!=g)link=&(*link)->next;*link=g->next;g->next=NULL;
        if(g->memory_inode)++kernel_memory_revision;
        g->linked=0;for(unsigned k=0;k<KERNEL_CGROUP_FILES;k++)g->stat[k].nlink=0;
        p->stat[0].nlink--;p->stat[0].mtime=p->stat[0].ctime=time;
    }
    if (g->devices) kernel_bpf_device_release(g);
    kernel_cgroup_put(g);return 0;
}
static int unlink_inode(struct kernel_vfs_mount *m,uint64_t p,const char *n)
{(void)m;(void)p;(void)n;return -KERNEL_EPERM;}
static int rename_inode(struct kernel_vfs_instance *i,uint64_t p,const char *s,uint64_t q,const char *t,unsigned f,struct kernel_vfs_rename_result *r)
{(void)i;(void)p;(void)s;(void)q;(void)t;(void)f;(void)r;return -KERNEL_EPERM;}
static int permission(struct kernel_vfs_node *n,const struct kernel_credentials *c,unsigned access)
{KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);return dac(n->backend_data,kind(n->inode),c,access);}
static int stat_inode(const struct kernel_vfs_file *file,struct kernel_vfs_stat *s)
{
    struct kernel_vfs_node *n=file->private_data;struct kernel_cgroup *g=n->backend_data;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    *s=g->stat[kind(n->inode)];
    if(!node_live(n,g)){s->ino=n->inode;s->nlink=0;s->mode=n->mode;s->uid=n->uid;s->gid=n->gid;}
    return 0;
}
static int statfs_inode(struct kernel_vfs_mount *m,struct kernel_vfs_statfs *s)
{*s=(struct kernel_vfs_statfs){.type=0x63677270,.block_size=BOAROS_PAGE_SIZE,.name_length=255,.fsid=device_id,.flags=m->read_only?1:0};return 0;}
static void refresh_nodes(struct kernel_cgroup *g,unsigned k)
{for(struct cgroup_node *n=g->nodes;n;n=n->next)if(n->node.inode==ino(g,k)){n->node.mode=g->stat[k].mode;n->node.uid=g->stat[k].uid;n->node.gid=g->stat[k].gid;}}
static int set_mode(struct kernel_vfs_file *f,uint32_t mode)
{
    struct kernel_vfs_node *n=f->private_data;struct kernel_cgroup *g=n->backend_data;unsigned k=kind(n->inode);
    struct kernel_vfs_timespec time=now();KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if(!node_live(n,g))return -KERNEL_ENODEV;
    g->stat[k].mode=(g->stat[k].mode&KERNEL_VFS_S_IFMT)|(mode&07777);g->stat[k].ctime=time;refresh_nodes(g,k);return 0;
}
static int set_owner(struct kernel_vfs_file *f,uint32_t uid,uint32_t gid)
{
    struct kernel_vfs_node *n=f->private_data;struct kernel_cgroup *g=n->backend_data;unsigned k=kind(n->inode);
    struct kernel_vfs_timespec time=now();KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if(!node_live(n,g))return -KERNEL_ENODEV;
    if(uid!=UINT32_MAX)g->stat[k].uid=uid;
    if(gid!=UINT32_MAX)g->stat[k].gid=gid;
    g->stat[k].ctime=time;refresh_nodes(g,k);return 0;
}
static int set_times(struct kernel_vfs_file *f,const struct kernel_vfs_timespec t[2])
{struct kernel_vfs_node *n=f->private_data;KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);struct kernel_cgroup *g=n->backend_data;
    if(!node_live(n,g))return -KERNEL_ENODEV;
    g->stat[kind(n->inode)].atime=t[0];g->stat[kind(n->inode)].mtime=t[1];return 0;}
static int dir_entry(struct kernel_vfs_file *f,uint64_t position,uint64_t *next,uint64_t *id,uint8_t *type,char *name,size_t size)
{
    struct kernel_vfs_node *n=f->private_data;if(kind(n->inode))return -KERNEL_ENOTDIR;
    struct kernel_cgroup *g=n->backend_data;KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    if(!g->linked)return 0;
    const char *s=NULL;
    if(position<2){s=position?"..":".";*id=ino(position&&g->parent?g->parent:g,0);*next=position+1;*type=4;}
    else {
        for(unsigned k=1;k<KERNEL_CGROUP_FILES;k++)if(position<=k+1 && available(g,k)){
            s=names[k];*id=ino(g,k);*next=k+2;*type=8;break;}
        if(!s){struct kernel_cgroup *best=NULL;uint64_t after=position>KERNEL_CGROUP_FILES?position-KERNEL_CGROUP_FILES:0;
            for(struct kernel_cgroup *p=g->children;p;p=p->next)if(p->id>=after && (!best || p->id<best->id))best=p;
            if(!best)return 0;
            s=best->name;*id=ino(best,0);*next=best->id+KERNEL_CGROUP_FILES+1;*type=4;}
    }
    size_t len=strlen(s);if(size<=len)return -KERNEL_ERANGE;memcpy(name,s,len+1);return 1;
}
static void copy_part(uint64_t offset,uint64_t start,const char *part,size_t len,char *out,size_t size,size_t *done)
{
    if(offset>=start+len || offset+*done<start || *done>=size)return;
    size_t begin=(size_t)(offset+*done-start);if(begin>=len)return;
    size_t count=len-begin;if(count>size-*done)count=size-*done;memcpy(out+*done,part+begin,count);*done+=count;
}
static int whitespace(char c){return c==' '||c=='\t'||c=='\n'||c=='\r'||c=='\v'||c=='\f';}
/* Match kstrtoint(..., 0) followed by the cgroup PID nonnegative check. */
static int parse_number(const char *text,size_t length,uint64_t *number)
{
    if(!length)return -KERNEL_EINVAL;
    size_t at=0;int negative=0;
    if(text[at]=='+' || text[at]=='-'){negative=text[at]=='-';if(++at==length)return -KERNEL_EINVAL;}
    unsigned base=10;
    if(text[at]=='0') {
        base=8;
        if(at+1<length && (text[at+1]=='x' || text[at+1]=='X')){base=16;at+=2;}
    }
    if(at==length)return -KERNEL_EINVAL;
    uint64_t value=0,limit=negative?(uint64_t)INT64_MAX+1:INT64_MAX;
    for(;at<length;at++) {
        unsigned digit=text[at]>='0'&&text[at]<='9'?(unsigned)(text[at]-'0'):
            text[at]>='a'&&text[at]<='f'?(unsigned)(text[at]-'a'+10):
            text[at]>='A'&&text[at]<='F'?(unsigned)(text[at]-'A'+10):UINT32_MAX;
        if(digit>=base)return -KERNEL_EINVAL;
        if(value>(limit-digit)/base)return -KERNEL_ERANGE;
        value=value*base+digit;
    }
    if(negative && value)return -KERNEL_EINVAL;
    *number=value;return 0;
}
static const char *const controller_names[]={"pids","cpu","memory"};
static int parse_subtree(const char *text,size_t length,unsigned *enabled,unsigned *disabled)
{
    size_t position=0;
    while(position<length) {
        if(whitespace(text[position])){position++;continue;}
        size_t end=position;
        while(end<length && !whitespace(text[end]))end++;
        char action=text[position++];
        if(action!='+' && action!='-')return -KERNEL_EINVAL;
        unsigned bit=0;
        for(unsigned i=0;i<3;i++)
            if(strlen(controller_names[i])==end-position &&
               !memcmp(text+position,controller_names[i],end-position))bit=1U<<i;
        if(!bit)return -KERNEL_EINVAL;
        if(action=='+'){*enabled|=bit;*disabled&=~bit;}
        else {*disabled|=bit;*enabled&=~bit;}
        position=end;
    }
    return 0;
}
static void recount_pids(void)
{
    for(struct kernel_cgroup *g=groups;g->parent;g=g->all_next)
        g->pids_current=g->members+g->dying_members;
    /* Descendants precede their parents in the group registry. */
    for(struct kernel_cgroup *g=groups;g->parent;g=g->all_next)
        if(g->parent->parent)g->parent->pids_current+=g->pids_current;
}
static int set_subtree_locked(struct kernel_cgroup *g,unsigned enable,unsigned disable,
    const struct kernel_credentials *owner,struct kernel_vfs_timespec time)
{
    if(!g->linked)return -KERNEL_ENODEV;
    enable&=~g->subtree;disable&=g->subtree;
    if(!enable && !disable)return 0;
    if(g->parent && (enable&~controllers(g)))return -KERNEL_ENOENT;
    if(enable && !domain_valid(g))return -KERNEL_EOPNOTSUPP;
    if(g->parent && g->members &&
       ((enable&(CGROUP_CPU|CGROUP_MEMORY)) || (enable && has_populated_child(g))))return -KERNEL_EBUSY;
    uint64_t needed=0;
    for(struct kernel_cgroup *c=g->children;c;c=c->next) {
        if(c->subtree&disable)return -KERNEL_EBUSY;
        needed+=!!(enable&CGROUP_PIDS)+!!(enable&CGROUP_CPU)+!!(enable&CGROUP_MEMORY);
        for(struct kernel_cgroup *d=c->children;enable && d;d=d->next)
            for(unsigned k=CG_PIDS_MAX;k<KERNEL_CGROUP_FILES;k++)
                if((enable&controller(k)) && !strcmp(d->name,names[k]))return -KERNEL_EEXIST;
    }
    if(needed>=UINT64_MAX/CG_INODE_STRIDE-next_id)return -KERNEL_ENOSPC;
    if(!g->parent && (enable&CGROUP_PIDS))recount_pids();
    for(struct kernel_cgroup *c=g->children;c;c=c->next)
        for(unsigned bit=CGROUP_PIDS;bit<=CGROUP_MEMORY;bit<<=1) {
            if(enable&bit)enable_controller(c,bit,owner,time);
            if(disable&bit)__atomic_store_n(controller_inode(c,bit),0,__ATOMIC_RELEASE);
        }
    __atomic_store_n(&g->subtree,(g->subtree|enable)&~disable,__ATOMIC_RELEASE);
    if((enable|disable)&CGROUP_MEMORY)++kernel_memory_revision;
    if(!g->parent)__atomic_store_n(&kernel_cgroup_active_mask,g->subtree,__ATOMIC_RELEASE);
    if((enable|disable)&CGROUP_CPU)kernel_cgroup_cpu_changed_locked();
    return 0;
}

static const char *controller_list(unsigned mask,char buffer[24])
{
    size_t used=0;
    for(unsigned i=0;i<3;i++)if(mask&(1U<<i)) {
        if(used)buffer[used++]=' ';
        size_t len=strlen(controller_names[i]);
        memcpy(buffer+used,controller_names[i],len);used+=len;
    }
    if(used)buffer[used++]='\n';
    buffer[used]=0;
    return buffer;
}

static int cpu_configuration(struct kernel_cgroup *g,unsigned k,const char *text,size_t length)
{
    if(k==CG_CPU_WEIGHT) {
        uint64_t weight;
        int error=parse_number(text,length,&weight);
        if(error)return error;
        if(weight<1 || weight>10000)return -KERNEL_ERANGE;
        __atomic_store_n(&g->cpu_weight,(uint32_t)weight,__ATOMIC_RELAXED);
        return 0;
    }
    size_t count=0;
    while(count<length && !whitespace(text[count]))count++;
    uint64_t quota=UINT64_MAX,period=0;
    if(count!=3 || memcmp(text,"max",3)) {
        if(parse_number(text,count,&quota) || quota<1000 || quota>UINT64_MAX/1000)return -KERNEL_EINVAL;
        quota*=1000;
    }
    size_t pos=count;while(pos<length && whitespace(text[pos]))pos++;
    if(pos<length && (parse_number(text+pos,length-pos,&period) || period<1000 || period>1000000))
        return -KERNEL_EINVAL;
    KERNEL_RAW_SCOPE(guard,&g->cpu_bandwidth);
    g->cpu_quota=quota;
    if(period)g->cpu_period=period*1000;
    g->cpu_used=g->cpu_start=0;
    return 0;
}
static int memory_limit_value(const char *text,size_t length,uint64_t *pages)
{
    if(length==3 && !memcmp(text,"max",3)){*pages=UINT64_MAX;return 0;}
    if(!length)return -KERNEL_EINVAL;
    unsigned shift=0;
    switch(text[length-1]) {
    case 'k':case 'K':shift=10;break;
    case 'm':case 'M':shift=20;break;
    case 'g':case 'G':shift=30;break;
    case 't':case 'T':shift=40;break;
    case 'p':case 'P':shift=50;break;
    case 'e':case 'E':shift=60;break;
    }
    uint64_t bytes;
    int error=parse_number(text,length-!!shift,&bytes);
    if(error)return error;
    if(bytes>UINT64_MAX>>shift)return -KERNEL_ERANGE;
    *pages=(bytes<<shift)>>BOAROS_PAGE_SHIFT;
    return 0;
}
static const char *decimal(uint64_t number,const char *prefix,char buffer[32])
{
    char *p=buffer+31;
    *p--=0;
    *p='\n';
    do {*--p=(char)('0'+number%10);number/=10;}while(number);
    size_t n=strlen(prefix);
    memcpy(p-n,prefix,n);
    return p-n;
}
static int control(struct kernel_vfs_node *n,void *context,int write,uint64_t *offset,char *bytes,size_t size,size_t *count)
{
    const struct kernel_cgroup_control *open=context;
    const struct kernel_namespace *ns=open?open->ns:NULL;
    struct kernel_cgroup *g=n->backend_data;unsigned k=kind(n->inode);*count=0;
    if(write) {
        if(!size)return 0;
        if(ns && kernel_cgroup_nsdelegate() && g==kernel_cgroup_namespace_root(ns) &&
           k!=CG_PROCS && k!=CG_THREADS && k!=CG_SUBTREE)return -KERNEL_EPERM;
        size_t begin=0,end=size;while(begin<end&&whitespace(bytes[begin]))begin++;while(end>begin&&whitespace(bytes[end-1]))end--;
        if(k==CG_PROCS || k==CG_THREADS){
            uint64_t pid;
            if(parse_number(bytes+begin,end-begin,&pid) || pid>INT32_MAX)return -KERNEL_EINVAL;
            int r=kernel_cgroup_move(g,(int32_t)pid,k==CG_THREADS,kernel_credentials_current(),ns);if(r)return r;
        }else if(k==CG_SUBTREE){
            unsigned enable=0,disable=0;
            int r=parse_subtree(bytes+begin,end-begin,&enable,&disable);
            if(r)return r;
            struct kernel_vfs_timespec time=now();
            const struct kernel_credentials *owner=kernel_credentials_current();
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            r=set_subtree_locked(g,enable,disable,owner,time);if(r)return r;
        }else if(k==CG_PIDS_MAX) {
            uint64_t max=CG_PIDS_UNLIMITED;
            if(end-begin!=3 || memcmp(bytes+begin,"max",3)) {
                int r=parse_number(bytes+begin,end-begin,&max);if(r)return r;
                if(max>=CG_PIDS_UNLIMITED)return -KERNEL_EINVAL;
            }
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            if(!node_live(n,g))return -KERNEL_ENODEV;
            g->pids_limit=max;
        }else if(k==CG_CPU_MAX || k==CG_CPU_WEIGHT) {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            if(!node_live(n,g))return -KERNEL_ENODEV;
            int error=cpu_configuration(g,k,bytes+begin,end-begin);
            if(error)return error;
            kernel_cgroup_cpu_changed_locked();
        }else if(k==CG_MEMORY_OOM_GROUP) {
            if(end-begin!=1 || (bytes[begin]!='0' && bytes[begin]!='1'))return -KERNEL_EINVAL;
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            if(!node_live(n,g))return -KERNEL_ENODEV;
            g->oom_group=bytes[begin]=='1';
        }else if(k==CG_MEMORY_MAX || k==CG_MEMORY_MIN || k==CG_MEMORY_LOW ||
                 k==CG_MEMORY_HIGH || k==CG_MEMORY_SWAP_MAX) {
            uint64_t max;
            int error=memory_limit_value(bytes+begin,end-begin,&max);
            if(error)return error;
            {
                KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
                if(!node_live(n,g))return -KERNEL_ENODEV;
                ++kernel_memory_revision;
                if(k==CG_MEMORY_MIN)g->memory_min=max;
                else if(k==CG_MEMORY_LOW)g->memory_low=max;
                else if(k==CG_MEMORY_HIGH)g->memory_high=max;
                else if(k==CG_MEMORY_SWAP_MAX)g->swap_limit=max;
                else __atomic_store_n(&g->memory_limit,max,__ATOMIC_RELEASE);
            }
            if((k==CG_MEMORY_MAX || k==CG_MEMORY_HIGH) &&
               !(open && (open->flags&KERNEL_FILES_O_NONBLOCK)) && cgroup_resident_pages(g)>max) {
                if(k==CG_MEMORY_HIGH)kernel_cgroup_enforce_high(g);
                else kernel_cgroup_enforce_max(g);
            }
        }else if(k==CG_TYPE){return end-begin==8&&!memcmp(bytes+begin,"threaded",8)?-KERNEL_EOPNOTSUPP:-KERNEL_EINVAL;}
        else return -KERNEL_EACCES;
        *count=size;*offset+=size;return 0;
    }
    if(k==CG_PROCS || k==CG_THREADS)return -KERNEL_EINVAL;
    const char *text="";
    uint64_t value=0,period=0,stats[(unsigned)CG_MEM_COUNT>(unsigned)CG_EVENT_COUNT?CG_MEM_COUNT:CG_EVENT_COUNT];
    char list[24];
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(!node_live(n,g))return -KERNEL_ENODEV;
        switch(k) {
        case CG_CONTROLLERS:text=controller_list(!g->parent?CGROUP_CONTROLLERS:controllers(g),list);break;
        case CG_SUBTREE:text=controller_list(g->subtree,list);break;
        case CG_TYPE:text=!domain_valid(g)?"domain invalid\n":
            g->members && g->subtree?"domain threaded\n":"domain\n";break;
        case CG_PIDS_MAX:value=g->pids_limit;break;
        case CG_PIDS_CURRENT:value=g->pids_current;break;
        case CG_PIDS_PEAK:value=g->pids_peak;break;
        case CG_PIDS_EVENTS:value=g->pids_events;break;
        case CG_PIDS_EVENTS_LOCAL:value=g->pids_events_local;break;
        case CG_CPU_MAX: {
            KERNEL_RAW_SCOPE(bandwidth,&g->cpu_bandwidth);
            value=g->cpu_quota==UINT64_MAX?UINT64_MAX:g->cpu_quota/1000;
            period=g->cpu_period/1000;
            break;
        }
        case CG_CPU_WEIGHT:value=__atomic_load_n(&g->cpu_weight,__ATOMIC_RELAXED);break;
        case CG_MEMORY_SWAP_CURRENT:value=__atomic_load_n(&g->swap_pages,__ATOMIC_RELAXED)<<BOAROS_PAGE_SHIFT;break;
        case CG_MEMORY_CURRENT:value=cgroup_resident_pages(g)<<BOAROS_PAGE_SHIFT;break;
        case CG_MEMORY_STAT:
            for(unsigned i=0;i<CG_MEM_COUNT;i++)
                stats[i]=__atomic_load_n(&g->memory_pages[i],__ATOMIC_RELAXED);
            break;
        case CG_MEMORY_OOM_GROUP:value=g->oom_group;break;
        case CG_MEMORY_EVENTS:
            for(unsigned i=0;i<CG_EVENT_COUNT;i++)
                stats[i]=__atomic_load_n(&g->memory_events[i],__ATOMIC_RELAXED);
            break;
        case CG_MEMORY_MIN:
        case CG_MEMORY_LOW:
        case CG_MEMORY_HIGH:
        case CG_MEMORY_SWAP_MAX:
        case CG_MEMORY_MAX:
            value=k==CG_MEMORY_MIN?g->memory_min:k==CG_MEMORY_LOW?g->memory_low:
                k==CG_MEMORY_HIGH?g->memory_high:k==CG_MEMORY_SWAP_MAX?g->swap_limit:
                __atomic_load_n(&g->memory_limit,__ATOMIC_RELAXED);
            if(value!=UINT64_MAX)value<<=BOAROS_PAGE_SHIFT;
            break;
        }
    }
    char number[32],limits[48];
    if(k==CG_MEMORY_STAT || k==CG_MEMORY_EVENTS) {
        static const char *const event_keys[CG_EVENT_COUNT]={
            [CG_EVENT_LOW]="low ", [CG_EVENT_HIGH]="high ", [CG_EVENT_MAX]="max ",
            [CG_EVENT_OOM]="oom ", [CG_EVENT_KILL]="oom_kill ",
            [CG_EVENT_GROUP_KILL]="oom_group_kill ",
        };
        static const char *const keys[CG_MEM_COUNT]={
            [CG_MEM_ANON]="anon ", [CG_MEM_CACHE]="file ", [CG_MEM_SHMEM]="shmem ",
            [CG_MEM_DIRTY]="file_dirty ", [CG_MEM_WRITEBACK]="file_writeback ",
            [CG_MEM_ANON_THP]="anon_thp ",
        };
        const char *const *labels=k==CG_MEMORY_STAT?keys:event_keys;
        unsigned fields=k==CG_MEMORY_STAT?CG_MEM_COUNT:CG_EVENT_COUNT;
        unsigned shift=k==CG_MEMORY_STAT?BOAROS_PAGE_SHIFT:0;
        if(k==CG_MEMORY_STAT)stats[CG_MEM_CACHE]+=stats[CG_MEM_SHMEM];
        size_t at=0;
        for(unsigned i=0;i<fields && *count<size;i++) {
            size_t keylen=strlen(labels[i]);
            copy_part(*offset,at,labels[i],keylen,bytes,size,count);
            at+=keylen;
            text=decimal(stats[i]<<shift,"",number);
            size_t len=strlen(text);
            copy_part(*offset,at,text,len,bytes,size,count);
            at+=len;
        }
        *offset+=*count;return 0;
    }
    if(k==CG_EVENTS)text=kernel_cgroup_populated(g)?"populated 1\nfrozen 0\n":"populated 0\nfrozen 0\n";
    else if(k==CG_CPU_MAX) {
        char quota[32];
        const char *first=value==UINT64_MAX?"max ":decimal(value,"",quota);
        size_t space=strlen(first);
        if(value!=UINT64_MAX)quota[sizeof(quota)-2]=' ';
        text=decimal(period,"",number);
        memcpy(limits,first,space);strcpy(limits+space,text);text=limits;
    } else if(k>=CG_PIDS_MAX) {
        bool unlimited=(k==CG_PIDS_MAX && value==CG_PIDS_UNLIMITED) ||
            (k>=CG_MEMORY_MAX && value==UINT64_MAX);
        text=unlimited?"max\n":decimal(value,k==CG_PIDS_EVENTS || k==CG_PIDS_EVENTS_LOCAL?"max ":"",number);
    }
    copy_part(*offset,0,text,strlen(text),bytes,size,count);
    *offset+=*count;return 0;
}
static int snapshot(struct kernel_vfs_node *n,struct kernel_heap *heap,
    struct kernel_namespace *ns,struct kernel_pid_registry *view,char **buffer,size_t *size)
{
    (void)ns;(void)view;unsigned k=kind(n->inode);
    if(k!=CG_PROCS && k!=CG_THREADS)return -KERNEL_EINVAL;
    return kernel_cgroup_members_snapshot(n->backend_data,k==CG_THREADS,heap,buffer,size);
}
static int no_truncate(struct kernel_vfs_node *n,uint64_t s,uint64_t *a,int *changed)
{(void)n;(void)s;(void)a;*changed=0;return -KERNEL_EINVAL;}
static int pread_inode(struct kernel_vfs_node *n,uint64_t o,void *b,size_t s,size_t *c)
{if(!kind(n->inode))return -KERNEL_EISDIR;return control(n,NULL,0,&o,b,s,c);}
static void accessed(struct kernel_vfs_file *f){(void)f;}
static int modified(struct kernel_vfs_file *f,uint64_t o,int a){(void)f;(void)o;(void)a;return -KERNEL_EINVAL;}
static void release_unlinked(struct kernel_vfs_node *n){(void)n;}
static int unmount(struct kernel_vfs_mount *m)
{
    struct kernel_vfs_instance *i=m->private_data;
    if(m->covered_path||m->root_path||m->child_mounts||i->external_files||!kernel_vfs_nodes_idle(i,0)||i->paths)return -KERNEL_EBUSY;
    {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);if(!mounts)__builtin_trap();mounts--;}
    kernel_heap_release(i->heap,i->backend_data);return 0;
}
static struct kernel_vfs_backend cgroup_ops={.type="cgroup2",.control_open_credentials=true,
    .error=error,.root=root,.lookup=lookup,.open=open_inode,.close_node=close_node,
    .mkdir=mkdir_inode,.rmdir=rmdir_inode,.unlink=unlink_inode,.rename=rename_inode,
    .permission=permission,.stat=stat_inode,.statfs=statfs_inode,.set_mode=set_mode,.set_owner=set_owner,.set_times=set_times,
    .dir_entry=dir_entry,.control=control,.snapshot=snapshot,.pread=pread_inode,.truncate=no_truncate,
    .accessed=accessed,.modified=modified,.release_unlinked=release_unlinked,.writeback_allowed=error,.flush=error,.unmount=unmount};
int kernel_cgroup_mount(struct kernel_heap *heap,uint64_t flags,struct kernel_vfs_mount **out)
{
    if(!heap || !out || *out)return -KERNEL_EINVAL;
    struct cgroup_mount *m=NULL;if(kernel_heap_allocate_zeroed(heap,1,sizeof(*m),(void **)&m))return -KERNEL_ENOMEM;
    m->instance.heap=heap;m->instance.ops=&cgroup_ops;m->instance.backend_data=m;m->instance.read_only=!!(flags&1);
    kernel_rwlock_init(&m->instance.reconfiguration,19,(uintptr_t)&m->instance);
    kernel_mutex_init(&m->instance.namespace_lock,20,(uintptr_t)&m->instance);
    kernel_raw_lock_init(&m->instance.error_lock,KERNEL_RAW_RANK_OBJECT);
    m->mount.private_data=&m->instance;m->mount.id=kernel_vfs_allocate_mount_id();m->mount.state=VFS_MOUNT_STATE_LIVE;
    struct kernel_vfs_timespec time=now();
    {KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);if(!initialized){device_id=m->mount.id;initialize_stat(&root_group,0,0,time);initialized=1;}mounts++;}
    kernel_vfs_mount_initialize(&m->mount);m->instance.device_id=device_id;*out=&m->mount;return 0;
}

/* Final kernel shutdown only, after tasks and VFS views have been destroyed.
 * Unmount deliberately retains the hierarchy. Reject every outside owner
 * before changing anything; detached groups also count until their final put. */
int kernel_cgroup_shutdown(struct kernel_heap *heap)
{
    kernel_cgroup_memory_drain();
    struct kernel_cgroup *release;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(mounts || root_group.nodes || root_group.members)return -KERNEL_EBUSY;
        uint64_t count=0;
        for(struct kernel_cgroup *g=groups;g;g=g->all_next) {
            if(g==&root_group)continue;
            uint64_t expected=1;
            for(struct kernel_cgroup *c=g->children;c;c=c->next)expected++;
            if(g->heap!=heap || g->nodes || g->members || g->dying_members || !g->linked ||
                __atomic_load_n(&g->refs,__ATOMIC_ACQUIRE)!=expected)return -KERNEL_EBUSY;
            count++;
        }
        if(count!=__atomic_load_n(&allocated_groups,__ATOMIC_RELAXED))return -KERNEL_EBUSY;
        release=groups;
        for(struct kernel_cgroup *g=release;g;g=g->all_next) {
            if(g==&root_group)continue;
            g->linked=g->registered=0;g->children=NULL;g->next=NULL;
        }
        groups=&root_group;root_group.children=NULL;root_group.all_next=NULL;
        __atomic_store_n(&root_group.subtree,0,__ATOMIC_RELEASE);
        __atomic_store_n(&kernel_cgroup_active_mask,0,__ATOMIC_RELEASE);
        memset(root_group.stat,0,sizeof(root_group.stat));
        initialized=0;device_id=0;next_id=2;
    }
    if (root_group.devices) kernel_bpf_device_release(&root_group);
    root_group.device_revision=0;
    /* Newest-first insertion orders descendants before ancestors; each group
     * still owns its parent until its own tree reference is dropped. */
    while(release && release!=&root_group) {
        struct kernel_cgroup *next=release->all_next;release->all_next=NULL;
        kernel_cgroup_put(release);release=next;
    }
    return 0;
}
