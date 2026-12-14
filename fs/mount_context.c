#include "mount_context.h"
#include "cgroup_internal.h"
#include "vfs_internal.h"
#include "vfs_objects.h"
#include "open_file_internal.h"
#include "char_device_internal.h"
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/tmpfs.h>
#include <kernel/loop.h>
#include <kernel/devpts.h>
#include <kernel/procfs.h>
#include <kernel/proc_task.h>
#include <kernel/pid.h>
#include <kernel/namespace.h>
#include <kernel/mqueue.h>
#include <kernel/ipc_namespace.h>
#include <kernel/bpf.h>
#include <string.h>

/* The context owns one instance view; fsmount gives each returned FD a separate
 * view of that same instance. No namespace connection is owned by the context. */
struct mount_context {
    struct kernel_mount_parameters parameters;
    struct kernel_heap *heap;
    struct kernel_vfs_path *root;
    struct kernel_vfs_mount *picked;
    const struct kernel_credentials *creator;
    struct kernel_mutex lock;
    char empty[1];
    unsigned phase; /* 0=create parameters, 1=ready, 2=reconfigure, 3=failed */
};
static const struct mount_type {
    const char *name;
    bool block;
} mount_types[] = {
    {"devtmpfs", false}, {"tmpfs", false}, {"ext4", true}, {"ext3", true}, {"ext2", true},
    {"vfat", true}, {"devpts", false}, {"proc", false}, {"mqueue", false},
    {"bpf", false}, {"tracefs", false}, {"sysfs", false}, {"cgroup2", false},
    {"overlay", false}, {"hugetlbfs", false},
};

static const struct mount_type *find_mount_type(const char *name)
{
    for (size_t index = 0; index < sizeof(mount_types) / sizeof(mount_types[0]); index++)
        if (!strcmp(name, mount_types[index].name)) return &mount_types[index];
    return NULL;
}

int kernel_mount_type_supported(const char *type)
{ return find_mount_type(type) != NULL; }

static struct kernel_namespace *mount_user_owner(const struct kernel_fs_context *fs)
{ return kernel_mount_namespace_base(fs->namespace)->user_owner; }

bool kernel_mount_may_change(const struct kernel_fs_context *fs)
{ return kernel_userns_capable(kernel_credentials_current(),mount_user_owner(fs),KERNEL_CAP_SYS_ADMIN); }

bool kernel_mount_may_reconfigure(const struct kernel_vfs_mount *mount)
{
    const struct kernel_vfs_instance *instance=mount->private_data;
    return kernel_userns_capable(kernel_credentials_current(),instance->user_owner,KERNEL_CAP_SYS_ADMIN);
}

static void release_proc_mount_view(struct kernel_pid_registry **view)
{
    if (*view) kernel_proc_view_release(*view);
}

const char *kernel_mount_registered_type(size_t index, int *block)
{
    if (index >= sizeof(mount_types) / sizeof(mount_types[0])) return NULL;
    *block = mount_types[index].block;
    return mount_types[index].name;
}
void kernel_mount_discard(struct kernel_vfs_path **owner)
{
    if (!*owner)return;
    kernel_vfs_close_tree(kernel_vfs_path_mount(*owner));
    if(kernel_vfs_path_release(owner))__builtin_trap();
}

static void mount_creation_flags(struct kernel_vfs_mount *mount, uint64_t flags)
{
    mount->nosuid = !!(flags & 2U);
    mount->nodev = !!(flags & 4U);
    mount->noexec = !!(flags & 8U);
    mount->nosymfollow = !!(flags & VFS_MS_NOSYMFOLLOW);
    mount->silent = !!(flags & 32768U);
    mount->atime_policy = kernel_vfs_atime_policy(flags, 0, 0);
}

static void mount_creation_super_flags(struct kernel_vfs_mount *mount, uint64_t flags)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    __atomic_store_n(&instance->sync_flags, flags & VFS_MS_SYNC_FLAGS, __ATOMIC_RELAXED);
}

static void overlay_put_path(struct kernel_vfs_path **path)
{
    if (*path && kernel_vfs_path_release(path)) __builtin_trap();
}

static void overlay_release_lower(struct kernel_heap *heap, struct kernel_overlay_layers *layers)
{
    for (unsigned i=0;i<layers->count;i++) overlay_put_path(&layers->lower[i]);
    if (layers->lower) kernel_heap_release(heap,layers->lower);
    layers->lower=NULL;
    layers->count=layers->capacity=0;
    layers->incremental=false;
}

static void overlay_release_layers(struct kernel_heap *heap, struct kernel_overlay_layers *layers)
{
    overlay_release_lower(heap,layers);
    overlay_put_path(&layers->upper);
    overlay_put_path(&layers->work);
}

static int overlay_resolve_layer(const struct kernel_fs_paths *paths,
    const char *value, struct kernel_vfs_path **owner)
{
    if (!*value) return -KERNEL_ENOENT;
    int error=kernel_vfs_path_resolve(paths->cwd,paths->root,value,1,owner);
    if (!error && (kernel_vfs_path_mode(*owner)&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) {
        overlay_put_path(owner);
        return -KERNEL_ENOTDIR;
    }
    return error;
}

static int overlay_add_lower(struct kernel_heap *heap, struct kernel_overlay_layers *layers,
    const struct kernel_fs_paths *paths, const char *value)
{
    if (layers->count == KERNEL_OVERLAY_MAX_LOWER) return -KERNEL_EINVAL;
    struct kernel_vfs_path *path=NULL;
    int error=overlay_resolve_layer(paths,value,&path);
    if (error) return error;
    if (layers->count==layers->capacity) {
        unsigned capacity=layers->capacity ? 2*layers->capacity : 1;
        if (capacity>KERNEL_OVERLAY_MAX_LOWER) capacity=KERNEL_OVERLAY_MAX_LOWER;
        struct kernel_vfs_path **lower;
        if (kernel_heap_allocate(heap, capacity*sizeof(*lower),(void **)&lower)) {
            overlay_put_path(&path);
            return -KERNEL_ENOMEM;
        }
        if (layers->count) memcpy(lower,layers->lower,layers->count*sizeof(*lower));
        if (layers->lower) kernel_heap_release(heap,layers->lower);
        layers->lower=lower;
        layers->capacity=capacity;
    }
    layers->lower[layers->count++]=path;
    return 0;
}

static int overlay_layer_value(const char **argument,char *decoded,bool colon,bool monolithic)
{
    const char *input=*argument;
    while (*input && (!monolithic || *input!=',') && (!colon || *input!=':')) {
        char byte=*input++;
        if (byte=='\\') {
            if (!*input) return -KERNEL_EINVAL;
            byte=*input++;
        }
        *decoded++=byte;
    }
    *decoded=0;
    *argument=input;
    return 0;
}

static int overlay_option(struct kernel_heap *heap, const struct kernel_fs_paths *paths,
    struct kernel_overlay_layers *layers,const char *key,size_t length,const char **input,
    char *decoded,bool monolithic)
{
    if (length==8 && !memcmp(key,"lowerdir",8)) {
        struct kernel_overlay_layers candidate={0};
        int error=0;
        if (**input && (!monolithic || **input!=',')) {
            for (;;) {
                error=overlay_layer_value(input,decoded,true,monolithic);
                if (error) break;
                error=*decoded?overlay_add_lower(heap,&candidate,paths,decoded):-KERNEL_EINVAL;
                if (error || **input!=':') break;
                (*input)++;
            }
        }
        if (error) {
            overlay_release_lower(heap,&candidate);
            return error;
        }
        overlay_release_lower(heap,layers);
        layers->lower=candidate.lower;
        layers->count=candidate.count;
        layers->capacity=candidate.capacity;
        return 0;
    }
    if (length==9 && !memcmp(key,"lowerdir+",9) && !monolithic) {
        if (layers->count && !layers->incremental) return -KERNEL_EINVAL;
        int error=overlay_add_lower(heap,layers,paths,*input);
        if (!error) layers->incremental=true;
        return error;
    }
    struct kernel_vfs_path **slot;
    if (length==8 && !memcmp(key,"upperdir",8)) slot=&layers->upper;
    else if (length==7 && !memcmp(key,"workdir",7)) slot=&layers->work;
    else return -KERNEL_EINVAL;
    struct kernel_vfs_path *path=NULL;
    int error=overlay_layer_value(input,decoded,false,monolithic);
    if (!error) error=overlay_resolve_layer(paths,decoded,&path);
    if (error) return error;
    overlay_put_path(slot);
    *slot=path;
    return 0;
}

static int overlay_resolve_options(const struct kernel_fs_context *fs,const char *options,
    struct kernel_overlay_layers *layers)
{
    KERNEL_FS_PATHS(paths,fs);
    char *argument;
    if (kernel_heap_allocate(fs->heap,strlen(options)+1,(void **)&argument)) return -KERNEL_ENOMEM;
    int error=0;
    for (const char *input=options;*input && !error;) {
        const char *key=input;
        while (*input && *input!='=' && *input!=',') input++;
        if (*input!='=') {error=-KERNEL_EINVAL;break;}
        size_t length=input-key;
        input++;
        error=overlay_option(fs->heap,&paths,layers,key,length,&input,argument,true);
        if (*input==',') input++;
    }
    kernel_heap_release(fs->heap,argument);
    return error;
}

static int mount_overlay(const struct kernel_fs_context *fs,const struct kernel_mount_parameters *p,
    const struct kernel_credentials *creator,struct kernel_vfs_path **owner)
{
    struct kernel_overlay_layers resolved={0};
    struct kernel_vfs_mount *mount=NULL;
    int error=0;
    if (p->options[0]) {
        error=overlay_resolve_options(fs,p->options,&resolved);
        if (!error) error=kernel_overlay_mount(fs->heap,p->flags,creator,&resolved,&mount);
        overlay_release_layers(fs->heap,&resolved);
    } else error=kernel_overlay_mount(fs->heap,p->flags,creator,&p->overlay,&mount);
    if (error) return error;
    mount_creation_flags(mount,p->flags);
    mount_creation_super_flags(mount,p->flags);
    error=kernel_vfs_mount_set_source(mount,p->source);
    if (!error) error=kernel_vfs_detach_created_mount(mount,fs->heap,kernel_fs_context_namespace_id(fs),owner);
    if (error && kernel_vfs_unmount(mount)) __builtin_trap();
    return error;
}

static int mount_cgroup_tree(const struct kernel_fs_context *fs,const struct kernel_mount_parameters *p,
    const struct kernel_namespace *ns,struct kernel_vfs_path **owner)
{
    bool delegate;
    int error=kernel_cgroup_parse_options(p->options,&delegate);
    if(error)return error;
    uint64_t origin=kernel_fs_context_namespace_id(fs);
    error=kernel_vfs_reuse_cgroup_tree(fs->heap,origin,owner);
    if(error==1) {
        struct kernel_vfs_mount *mount=NULL;
        error=kernel_cgroup_mount(fs->heap,p->flags&1U,&mount);
        if(error)return error;
        error=kernel_vfs_mount_set_source(mount,p->source);
        if(!error)error=kernel_vfs_detach_created_mount(mount,fs->heap,origin,owner);
        if(error && kernel_vfs_unmount(mount))__builtin_trap();
    }
    if(error)return error;
    struct kernel_vfs_mount *mount=kernel_vfs_path_mount(*owner);
    mount->inherited_locks=0;
    mount->read_only=!!(p->flags&1U);
    mount_creation_flags(mount,p->flags);
    error=kernel_vfs_change_propagation(*owner,UINT64_C(262144),0);
    struct kernel_cgroup *selected=kernel_cgroup_namespace_root(ns);
    if(!error && selected!=kernel_cgroup_root()) {
        char *name=NULL;
        if(kernel_heap_allocate(fs->heap,KERNEL_FS_PATH_MAX,(void **)&name))error=-KERNEL_ENOMEM;
        else {
            error=kernel_cgroup_mount_path(ns,name,KERNEL_FS_PATH_MAX);
            struct kernel_vfs_path *group=NULL,*tree=NULL;
            if(!error) {
                const struct kernel_credentials *old=kernel_credentials_override(kernel_credentials_initial());
                error=kernel_vfs_path_resolve(*owner,*owner,name,1,&group);
                kernel_credentials_override(old);
            }
            if(!error && ((struct kernel_vfs_node *)group->file.private_data)->backend_data!=selected)
                error=-KERNEL_ENOENT;
            if(!error)error=kernel_vfs_clone_tree(group,0,&tree);
            if(group && kernel_vfs_path_release(&group))__builtin_trap();
            if(!error) {
                kernel_vfs_path_mount(tree)->detached_origin=origin;
                kernel_mount_discard(owner);
                *owner=tree;
            }
            kernel_heap_release(fs->heap,name);
        }
    }
    if(error)kernel_mount_discard(owner);
    else kernel_cgroup_apply_options(delegate);
    return error;
}

int kernel_mount_prepare(const struct kernel_fs_context *fs, const char *type)
{
    if (strcmp(type, "devtmpfs") ||
        !kernel_userns_capable(kernel_credentials_current(), NULL, KERNEL_CAP_SYS_ADMIN)) return 0;
    /* Device-node publication can acquire the topology lock under loop control. */
    return kernel_loop_initialize(fs->heap);
}

int kernel_mount_create(const struct kernel_fs_context *fs,const struct kernel_mount_parameters *p,
    const struct kernel_credentials *creator,int exclusive,struct kernel_vfs_path **owner)
{
    const struct mount_type *type = find_mount_type(p->type);
    if (!type) return -KERNEL_ENODEV;
    bool tmpfs=!strcmp(p->type,"tmpfs"),proc=!strcmp(p->type,"proc");
    bool cgroup=!strcmp(p->type,"cgroup2");
    const struct kernel_namespace *cg=p->cgroup_namespace;
    if(cgroup && !cg)cg=kernel_cgroup_namespace_current();
    struct kernel_pid_registry *local_view __attribute__((cleanup(release_proc_mount_view)))=NULL;
    struct kernel_pid_registry *view=p->pid_view;
    if (proc && !view) view=local_view=kernel_proc_view_acquire();
    struct kernel_namespace *user=tmpfs?creator->user_namespace:proc && view?view->user_owner:
        cg?cg->user_owner:NULL;
    if (!kernel_userns_capable(kernel_credentials_current(),user,KERNEL_CAP_SYS_ADMIN)) return -KERNEL_EPERM;
    KERNEL_LOCK_SCOPE(topology);kernel_vfs_mount_topology_lock(&topology);
    if(cgroup)return mount_cgroup_tree(fs,p,cg,owner);
    if (!strcmp(p->type,"overlay")) return mount_overlay(fs,p,creator,owner);
    bool disk = type->block;
    uint64_t device=0;
    if(disk) {
        if(!p->source[0])return -KERNEL_EINVAL;
        KERNEL_FS_PATHS(paths,fs);
        struct kernel_vfs_path *source=NULL;
        int error=kernel_vfs_path_resolve(paths.cwd,paths.root,p->source,1,&source);
        if(error)return error;
        struct kernel_vfs_stat st={0};
        error=kernel_vfs_path_stat(source,&st);
        if(!error && (st.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFBLK)error=-KERNEL_ENOTBLK;
        if(!error && kernel_vfs_path_mount(source)->nodev)error=-KERNEL_EACCES;
        device=st.rdev;
        if(kernel_vfs_path_release(&source))__builtin_trap();
        if(error)return error;
    }
    if (!strcmp(p->type, "devtmpfs")) {
        int error = kernel_devtmpfs_mount(fs->heap, p->options, owner);
        if (error) return error;
        struct kernel_vfs_mount *mount = kernel_vfs_path_mount(*owner);
        mount->detached_origin = kernel_fs_context_namespace_id(fs);
        mount->read_only = !!(p->flags & 1U);
        mount_creation_flags(mount, p->flags);
        return 0;
    }
    bool hugetlbfs = !strcmp(p->type,"hugetlbfs");
    bool fat = !strcmp(p->type,"vfat");
    struct kernel_vfat_options fat_options;
    if (fat) {
        unsigned mask = p->creator_umask_set ? p->creator_umask : kernel_fs_context_umask(fs);
        fat_options = (struct kernel_vfat_options){creator->uid, creator->gid, mask, mask};
        for (const char *option = p->options; *option;) {
            const char *end = option;
            while (*end && *end != ',') end++;
            const char *equal = option;
            while (equal != end && *equal != '=') equal++;
            if (equal == end) return -KERNEL_EINVAL;
            int error = kernel_vfat_option(&fat_options, option, equal - option, equal + 1, end - equal - 1);
            if (error) return error;
            option = *end ? end + 1 : end;
        }
    }
    if (!hugetlbfs && !fat && strcmp(p->type,"tmpfs") && strcmp(p->type,"devpts") &&
        strcmp(p->type,"proc") && p->options[0])
        return -KERNEL_ENOTSUP;
    if(disk) {
        int reused=kernel_vfs_reuse_block_tree(device,p->type,!!(p->flags&1U),exclusive,
            fs->heap,kernel_fs_context_namespace_id(fs),owner);
        if(reused<0)return reused;
        if(!reused){
            struct kernel_vfs_mount *mount=kernel_vfs_path_mount(*owner);
            mount->read_only = !!(p->flags & 1U);
            mount_creation_flags(mount, p->flags);
            int error=kernel_vfs_change_propagation(*owner,UINT64_C(262144),0);
            if(error)kernel_mount_discard(owner);
            return error;
        }
    }
    struct kernel_vfs_mount *mount=NULL;
    const struct kernel_credentials *previous=kernel_credentials_override(creator);
    int error=disk?kernel_vfs_disk_create(fs->heap,device,p->flags&1U,p->source,p->type,fat?&fat_options:NULL,&mount):
        !strcmp(p->type,"bpf")?kernel_bpffs_mount(fs->heap,p->flags&1U,&mount):
        !strcmp(p->type,"tracefs")?kernel_tracefs_mount(fs->heap,p->flags&1U,&mount):
        !strcmp(p->type,"sysfs")?kernel_sysfs_mount(fs->heap,p->flags&1U,&mount):
        !strcmp(p->type,"devpts")?kernel_devpts_create(fs->heap,p->flags&1U,p->options,&mount):
        !strcmp(p->type,"mqueue")?kernel_mqueue_fs_create(fs->heap,p->flags&1U,p->ipc_namespace?p->ipc_namespace:kernel_task_ipc_namespace(),&mount):
        !strcmp(p->type,"tmpfs")?kernel_tmpfs_create(fs->heap,p->flags&1U,p->options,&mount):
        hugetlbfs?kernel_hugetlbfs_create(fs->heap,p->flags&1U,p->options,&mount):
        kernel_procfs_create_in(fs->heap,p->flags&1U,view,p->options,&mount);
    kernel_credentials_override(previous);

    if(error)return error;
    ((struct kernel_vfs_instance *)mount->private_data)->user_owner=kernel_namespace_get(user);
    mount_creation_flags(mount, p->flags);
    mount_creation_super_flags(mount, p->flags);
    if (!disk) error=kernel_vfs_mount_set_source(mount,p->source);
    if (!error) error=kernel_vfs_detach_created_mount(mount,fs->heap,kernel_fs_context_namespace_id(fs),owner);
    if(error) {
        int cleanup=kernel_vfs_unmount(mount);
        if(cleanup){if(disk)kernel_vfs_disk_defer_cleanup(mount);else __builtin_trap();}
    }
    return error;
}
/* fsopen and fspick initially have no source or option text. Own only
 * strings supplied by fsconfig, and discard them after reconfiguration. */
static void context_clear_strings(struct mount_context *ctx)
{
    struct kernel_mount_parameters *p=&ctx->parameters;
    if (p->source!=ctx->empty) kernel_heap_release(ctx->heap,p->source);
    if (p->options!=ctx->empty) kernel_heap_release(ctx->heap,p->options);
    p->source=p->options=ctx->empty;
}

static void context_release(void *object)
{
    struct mount_context *ctx=object;
    if(ctx->picked)kernel_vfs_drop_picked_view(ctx->picked);
    else kernel_mount_discard(&ctx->root);
    kernel_namespace_put(ctx->parameters.cgroup_namespace);
    overlay_release_layers(ctx->heap,&ctx->parameters.overlay);
    kernel_credentials_put(ctx->creator);
    if(ctx->parameters.ipc_namespace)kernel_namespace_put(ctx->parameters.ipc_namespace);
    if(ctx->parameters.pid_view)kernel_proc_view_release(ctx->parameters.pid_view);
    context_clear_strings(ctx);
    kernel_heap_release(ctx->heap,ctx);
}
static int context_read(void *object,struct kernel_task *task,uint32_t flags,
    void *buffer,size_t size,size_t *count)
{
    (void)object;(void)task;(void)flags;(void)buffer;(void)size;(void)count;
    return -KERNEL_ENODATA;
}
static const struct kernel_char_device context_operations={.release=context_release,.read=context_read,.read_once=1};
int kernel_mount_context_open(const struct kernel_fs_context *fs,const char *type,struct kernel_vfs_path *root,
    struct kernel_open_file_description **owner)
{
    struct kernel_heap *heap=fs->heap;
    struct mount_context *ctx=NULL;
    struct kernel_open_file_description *file=NULL;
    if(kernel_heap_allocate(heap,sizeof(*ctx),(void **)&ctx))return -KERNEL_ENOMEM;
    kernel_mount_parameters_init(&ctx->parameters,ctx->empty,ctx->empty);
    ctx->root=NULL;ctx->picked=NULL;
    ctx->phase=0;
    ctx->heap=heap;ctx->creator=kernel_credentials_get(kernel_credentials_current());
    kernel_mutex_init(&ctx->lock,11,(uintptr_t)ctx);
    if(type)memcpy(ctx->parameters.type,type,strlen(type)+1);
    if(type&&!strcmp(type,"vfat")) {
        ctx->parameters.creator_umask=kernel_fs_context_umask(fs);
        ctx->parameters.creator_umask_set=true;
    }
    if(type&&!strcmp(type,"mqueue")&&!root)
        ctx->parameters.ipc_namespace=kernel_namespace_get(kernel_task_ipc_namespace());
    if(type&&!strcmp(type,"proc")&&!root)
        ctx->parameters.pid_view=kernel_proc_view_acquire();
    if(type&&!strcmp(type,"cgroup2")&&!root)
        ctx->parameters.cgroup_namespace=kernel_namespace_get(
            kernel_cgroup_namespace_current()?:kernel_cgroup_namespace_initial());
    if(root) {
        int error=kernel_vfs_pick_view(root,&ctx->picked);
        if(error){context_release(ctx);return error;}
        const char *mounted_type=kernel_vfs_mount_type(ctx->picked);
        if(mounted_type)memcpy(ctx->parameters.type,mounted_type,strlen(mounted_type)+1);
        ctx->phase=2;
    }
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*file),(void **)&file)){
        context_release(ctx);return -KERNEL_ENOMEM;
    }
    file->heap=heap;file->references=1;file->kind=KERNEL_OPEN_FILE_KIND_FS_CONTEXT;
    file->open_flags=2;file->credentials=kernel_credentials_get(kernel_credentials_current());
    file->device=&context_operations;file->device_instance=ctx;file->device_opened=1;
    kernel_mutex_init(&file->offset_lock,10,(uintptr_t)file);
    *owner=file;return 0;
}
static int context_parameter(struct mount_context *ctx,const struct kernel_fs_context *fs,
    unsigned command,const char *key,const char *value,char *candidate)
{
    struct kernel_mount_parameters *p=&ctx->parameters;
    if(!strcmp(key,"ro") || !strcmp(key,"rw")) {
        p->mask|=1U;p->flags=(p->flags&~UINT64_C(1))|(!strcmp(key,"ro")?1U:0U);return 0;
    }
    if (!strcmp(key,"sync") || !strcmp(key,"async") || !strcmp(key,"dirsync")) {
        uint64_t bit = !strcmp(key,"dirsync") ? VFS_MS_DIRSYNC : VFS_MS_SYNCHRONOUS;
        p->mask |= bit;
        p->flags = (p->flags & ~bit) | (!strcmp(key,"async") ? 0 : bit);
        return 0;
    }
    if(!strcmp(key,"source")) {
        if(command!=1 || p->source!=ctx->empty)return -KERNEL_EINVAL;
        size_t n=strlen(value);if(n>=KERNEL_FS_PATH_MAX)return -KERNEL_ENAMETOOLONG;
        char *source=NULL;
        if(kernel_heap_allocate(ctx->heap,n+1,(void **)&source))return -KERNEL_ENOMEM;
        memcpy(source,value,n+1);p->source=source;return 0;
    }
    bool proc=!strcmp(p->type,"proc");
    bool cgroup=!strcmp(p->type,"cgroup2");
    if((ctx->phase==2 && !proc && !cgroup) || command>1)return -KERNEL_EINVAL;
    if (!strcmp(p->type,"overlay")) {
        if (command!=1) return -KERNEL_EINVAL;
        KERNEL_FS_PATHS(paths,fs);
        return overlay_option(fs->heap,&paths,&p->overlay,key,strlen(key),&value,candidate,false);
    }
    int tmpfs=!strcmp(p->type,"tmpfs") || !strcmp(p->type,"devtmpfs"),devpts=!strcmp(p->type,"devpts");
    const char *scalar=command==0?NULL:value;
    struct kernel_vfat_options fat_options;
    uint64_t proc_options=KERNEL_PROC_MOUNT_DEFAULT;
    int error=cgroup?(command==0 && !strcmp(key,"nsdelegate")?0:-KERNEL_EINVAL):
        tmpfs?kernel_tmpfs_check_mount_parameter(ctx->heap,key,scalar):
        devpts?kernel_devpts_check_mount_parameter(key,scalar):
        proc?kernel_procfs_option(&proc_options,key,strlen(key),scalar,scalar?strlen(scalar):0):
        !strcmp(p->type,"vfat")?kernel_vfat_option(&fat_options,key,strlen(key),scalar,scalar?strlen(scalar):0):
        !strcmp(p->type,"hugetlbfs")?kernel_hugetlbfs_check_mount_parameter(key,scalar):-KERNEL_EINVAL;
    if(error)return error;
    int flag=command==0;
    size_t used=0,keylen=strlen(key);
    for(const char *at=p->options;*at;) {
        const char *end=at;while(*end&&*end!=',')end++;
        if(!((size_t)(end-at)>=keylen && !memcmp(at,key,keylen) && (at[keylen]=='='||at+keylen==end))) {
            size_t n=(size_t)(end-at);if(used)candidate[used++]=',';
            memcpy(candidate+used,at,n);used+=n;
        }
        at=*end?end+1:end;
    }
    size_t n=keylen+(flag?0:1+strlen(value));
    if(used+n+!!used>=KERNEL_MOUNT_OPTIONS_MAX)return -KERNEL_E2BIG;
    if(used)candidate[used++]=',';
    memcpy(candidate+used,key,keylen);used+=keylen;
    if(!flag){candidate[used++]='=';memcpy(candidate+used,value,strlen(value));used+=strlen(value);}
    candidate[used]=0;
    if(p->options==ctx->empty) {
        char *options=NULL;
        if(kernel_heap_allocate(ctx->heap,KERNEL_MOUNT_OPTIONS_MAX,(void **)&options))return -KERNEL_ENOMEM;
        p->options=options;
    }
    memcpy(p->options,candidate,used+1);
    return 0;
}
int kernel_mount_context_configure(struct kernel_open_file_description *file,const struct kernel_fs_context *fs,
    unsigned command,const char *key,const char *value,char *candidate)
{
    if(file->kind!=KERNEL_OPEN_FILE_KIND_FS_CONTEXT)return -KERNEL_EINVAL;
    struct mount_context *ctx=file->device_instance;
    bool create=command==6 || command==8;
    int preparation=create ? kernel_mount_prepare(fs,ctx->parameters.type) : 0;
    KERNEL_LOCK_SCOPE(guard);kernel_mutex_lock(&ctx->lock,&guard);
    if(create) {
        if(ctx->phase!=0)return -KERNEL_EBUSY;
        int error=preparation ?: kernel_mount_create(fs,&ctx->parameters,ctx->creator,command==8,&ctx->root);
        overlay_release_layers(ctx->heap,&ctx->parameters.overlay);
        ctx->phase=error?3:1;return error;
    }
    if(command==7) {
        if(ctx->phase!=2)return -KERNEL_EBUSY;
        int error;
        struct kernel_vfs_mount *view=ctx->picked ? ctx->picked : kernel_vfs_path_mount(ctx->root);
        if(!kernel_mount_may_reconfigure(view))error=-KERNEL_EPERM;
        else error=kernel_vfs_reconfigure_view(view,ctx->parameters.flags,ctx->parameters.mask,ctx->parameters.options);
        if(error)ctx->phase=3;
        else {ctx->parameters.flags=ctx->parameters.mask=0;context_clear_strings(ctx);}
        return error;
    }
    if(ctx->phase!=0 && ctx->phase!=2)return -KERNEL_EBUSY;
    return context_parameter(ctx,fs,command,key,value,candidate);
}
int kernel_mount_context_mount(struct kernel_open_file_description *file,const struct kernel_fs_context *fs,
    unsigned flags,unsigned attributes,struct kernel_open_file_description **owner)
{
    if(file->kind!=KERNEL_OPEN_FILE_KIND_FS_CONTEXT)return -KERNEL_EINVAL;
    struct mount_context *ctx=file->device_instance;
    KERNEL_LOCK_SCOPE(guard);kernel_mutex_lock(&ctx->lock,&guard);
    if(!ctx->root && !ctx->picked)return -KERNEL_EINVAL;
    if(ctx->phase!=1)return -KERNEL_EBUSY;
    const struct kernel_namespace *cg=ctx->parameters.cgroup_namespace;
    if(cg?!kernel_userns_capable(kernel_credentials_current(),cg->user_owner,KERNEL_CAP_SYS_ADMIN):
        !kernel_mount_may_reconfigure(kernel_vfs_path_mount(ctx->root)))return -KERNEL_EPERM;
    struct kernel_vfs_path *root=NULL;
    int error=kernel_vfs_clone_tree(ctx->root,0,&root);
    if(error)return error;
    struct kernel_vfs_mount *mount=kernel_vfs_path_mount(root);
    mount->detached_origin=kernel_fs_context_namespace_id(fs);
    mount->read_only=!!(attributes&1U);mount->nosuid=!!(attributes&2U);
    mount->nodev=!!(attributes&4U);mount->noexec=!!(attributes&8U);
    mount->nosymfollow=!!(attributes&VFS_MOUNT_ATTR_NOSYMFOLLOW);
    mount->atime_policy=((attributes&0x70U)==0x20U?VFS_ATIME_STRICT:attributes&0x10U?VFS_ATIME_NONE:0)|(attributes&0x80U?VFS_ATIME_NODIR:0);
    if (mount_user_owner(fs) && kernel_procfs_is_mount(mount) &&
        !kernel_vfs_proc_mount_visible(kernel_fs_context_mount_root(fs),mount)) {
        kernel_mount_discard(&root);
        return -KERNEL_EPERM;
    }
    ctx->phase=2;ctx->parameters.flags=ctx->parameters.mask=0;
    context_clear_strings(ctx);
    if(flags&2U)error=kernel_mount_namespace_take_tree(&root,fs->heap,owner);
    else error=kernel_open_file_create_path(fs->heap,root,mount,owner);
    if(error)kernel_mount_discard(&root);
    else {
        if(root && kernel_vfs_path_release(&root))__builtin_trap();
    }
    return error;
}
