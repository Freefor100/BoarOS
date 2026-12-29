#include "vfs_objects.h"
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <string.h>
#include "../third_party/lwext4/include/misc/tree.h"

#define OVERLAY_MAGIC UINT64_C(0x794c7630)
#define UPPER_INODE (UINT64_C(1) << 63)
#define COOKIE_BITS 54U
#define LOCAL_COOKIE_MASK ((UINT64_C(1) << COOKIE_BITS)-1)
#define LAYER_INODE_BITS 54U
#define OPAQUE_XATTR "trusted.overlay.opaque"

struct overlay_work {
    struct overlay_work *next;
    bool directory;
    char name[25];
};
struct overlay_copy_work {
    struct overlay_work cleanup;
    struct kernel_vfs_stat stat;
    struct kernel_vfs_file file;
};
struct overlay_origin {
    RB_ENTRY(overlay_origin) index;
    uint64_t inode, upper_inode;
    uint32_t generation, upper_generation;
};
RB_HEAD(overlay_origins, overlay_origin);

static int origin_order(const struct overlay_origin *a,const struct overlay_origin *b)
{ return a->upper_inode<b->upper_inode ? -1 : a->upper_inode!=b->upper_inode; }
RB_GENERATE_INTERNAL(overlay_origins,overlay_origin,index,origin_order,static inline)

struct overlay_mount {
    struct kernel_vfs_instance instance;
    struct kernel_vfs_mount view;
    struct kernel_vfs_path *upper, *work;
    unsigned lower_count;
    struct kernel_vfs_path **lowers;
    const struct kernel_credentials *creator;
    struct overlay_mount *next;
    struct overlay_work *cleanup;
    struct overlay_origins origins;
    uint64_t temporary;
};
struct overlay_node {
    struct kernel_vfs_node vfs;
    struct kernel_vfs_path *lower, *upper;
    struct kernel_vfs_node *parent;
    uint32_t generation;
    unsigned lower_slot;
    struct kernel_vfs_path **other_dirs;
    char name[];
};
static struct overlay_mount *active_overlays;

static struct overlay_mount *volume(const struct kernel_vfs_instance *i)
{ return i->backend_data; }
static struct overlay_node *entry(struct kernel_vfs_node *n)
{ return (struct overlay_node *)n; }
static struct kernel_vfs_path *upper(const struct overlay_node *e)
{ return __atomic_load_n(&e->upper,__ATOMIC_ACQUIRE); }
static struct kernel_vfs_path *real(const struct overlay_node *e)
{
    struct kernel_vfs_path *p=upper(e);
    return p ? p : e->lower;
}
static const struct kernel_vfs_file *data_file(struct kernel_vfs_node *n)
{ return &real(entry(n))->file; }
static struct kernel_vfs_path *event_backing(struct kernel_vfs_node *n)
{ return real(entry(n)); }
static void put_path(struct kernel_vfs_path **p)
{ if (*p && kernel_vfs_path_release(p)) __builtin_trap(); }
static void put_node(struct kernel_vfs_node **n)
{ if (*n && kernel_vfs_node_release(n)) __builtin_trap(); }
static void restore_credentials(const struct kernel_credentials **previous)
{ (void)kernel_credentials_override(*previous); }
#define LAYER_CREDS(m) \
    const struct kernel_credentials *previous __attribute__((cleanup(restore_credentials))) = \
        kernel_credentials_override((m)->creator)
#define PATH_OWNER(n) struct kernel_vfs_path *n __attribute__((cleanup(put_path))) = NULL
#define NODE_OWNER(n) struct kernel_vfs_node *n __attribute__((cleanup(put_node)))

static int is_dir(const struct kernel_vfs_path *p)
{ return p && (p->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR; }

static int lookup(struct kernel_vfs_path *dir,const char *name,size_t length,
    struct kernel_vfs_path **out)
{
    if (!is_dir(dir)) return 0;
    int error=kernel_vfs_path_lookup_layer(dir,name,length,out);
    return error==-KERNEL_ENOENT ? 0 : error;
}
static int is_whiteout(struct kernel_vfs_path *p)
{
    if (!p || (p->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFCHR) return 0;
    struct kernel_vfs_stat st;
    int error=kernel_vfs_path_stat(p,&st);
    return error ? error : st.rdev==0;
}
static int is_opaque(struct kernel_vfs_path *p)
{
    struct kernel_vfs_node *backing=p->file.private_data;
    if (!backing->instance->ops->xattr) return 0;
    char value;
    int result=kernel_vfs_path_xattr(p,KERNEL_XATTR_GET,OPAQUE_XATTR,&value,1,0);
    if (result==-KERNEL_ENODATA) return 0;
    return result<0 ? result : result==1 && value=='y';
}
struct overlay_match {
    struct overlay_mount *mount;
    struct kernel_vfs_path *lower, *upper, **other_dirs;
    unsigned lower_slot;
};

static void release_match(struct overlay_match *match)
{
    put_path(&match->upper);
    put_path(&match->lower);
    if (match->other_dirs) {
        for (unsigned i=0;i<match->mount->lower_count;i++) put_path(&match->other_dirs[i]);
        kernel_heap_release(match->mount->instance.heap,match->other_dirs);
    }
}

static struct kernel_vfs_path *lower_at(const struct overlay_node *node,unsigned slot)
{
    if (slot==node->lower_slot) return node->lower;
    return node->other_dirs ? node->other_dirs[slot] : NULL;
}

static int lookup_first_lower(const struct overlay_node *parent,const char *name,size_t length,
    struct kernel_vfs_path **path)
{
    unsigned count=parent->other_dirs ? volume(parent->vfs.instance)->lower_count : 1;
    for (unsigned i=0;i<count;i++) {
        unsigned slot=parent->other_dirs ? i : parent->lower_slot;
        int error=lookup(lower_at(parent,slot),name,length,path);
        if (error) return error;
        if (!*path) continue;
        int hidden=is_whiteout(*path);
        if (hidden>0) put_path(path);
        return hidden<0 ? hidden : 0;
    }
    return 0;
}

static int add_lower_match(struct overlay_match *match,struct kernel_vfs_path **path,unsigned slot)
{
    if (!match->lower) {
        match->lower=*path;
        match->lower_slot=slot;
    } else {
        if (!match->other_dirs && kernel_heap_allocate_zeroed(match->mount->instance.heap,
            match->mount->lower_count,sizeof(*match->other_dirs),(void **)&match->other_dirs))
            return -KERNEL_ENOMEM;
        match->other_dirs[slot]=*path;
    }
    *path=NULL;
    return 0;
}

static int lookup_layers(struct overlay_node *parent,const char *name,size_t length,
    struct overlay_match *match)
{
    int error=lookup(upper(parent),name,length,&match->upper);
    if (error) return error;
    int hidden=is_whiteout(match->upper);
    if (hidden) return hidden<0 ? hidden : -KERNEL_ENOENT;
    if (is_dir(match->upper)) {
        int opaque=is_opaque(match->upper);
        if (opaque) return opaque<0 ? opaque : 0;
    }

    unsigned count=parent->other_dirs ? match->mount->lower_count : 1;
    for (unsigned i=0;i<count;i++) {
        unsigned slot=parent->other_dirs ? i : parent->lower_slot;
        PATH_OWNER(path);
        error=lookup(lower_at(parent,slot),name,length,&path);
        if (error) return error;
        if (!path) continue;
        hidden=is_whiteout(path);
        if (hidden<0) return hidden;
        if (hidden || (match->lower && !is_dir(path))) break;
        bool merge=is_dir(path) && (!match->upper || is_dir(match->upper));
        int opaque=merge && i+1<count ? is_opaque(path) : 0;
        if (opaque<0) return opaque;
        error=add_lower_match(match,&path,slot);
        if (error) return error;
        if (!merge || opaque) break;
    }
    return match->lower || match->upper ? 0 : -KERNEL_ENOENT;
}

static uint64_t layer_inode(uint64_t inode,bool up,unsigned slot)
{
    return up ? inode | UPPER_INODE : inode | ((uint64_t)slot << LAYER_INODE_BITS);
}

static uint32_t layer_generation(const struct kernel_vfs_path *p)
{
    struct kernel_vfs_node *n=p->file.private_data;
    return n->instance->ops->export->generation(n);
}

static struct overlay_origin *find_origin(struct overlay_mount *m,uint64_t inode)
{
    struct overlay_origin probe={.upper_inode=inode};
    return RB_FIND(overlay_origins,&m->origins,&probe);
}

static uint64_t inode_number(struct overlay_mount *m,const struct kernel_vfs_path *p,
    bool up,unsigned slot,uint32_t *generation)
{
    uint64_t inode=kernel_vfs_path_inode(p);
    if (generation) *generation=layer_generation(p);
    if (up) {
        /* A promoted object keeps the same identity through all upper names. */
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        struct overlay_origin *origin=find_origin(m,inode);
        if (origin && origin->upper_generation==(generation ? *generation : layer_generation(p))) {
            if (generation) *generation=origin->generation;
            return origin->inode;
        }
    }
    return layer_inode(inode,up,slot);
}

static void forget_origin(struct overlay_mount *m,const struct kernel_vfs_path *upper_path)
{
    if (!upper_path) return;
    struct overlay_origin *origin;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        origin=find_origin(m,kernel_vfs_path_inode(upper_path));
        if (origin && origin->upper_generation==layer_generation(upper_path))
            RB_REMOVE(overlay_origins,&m->origins,origin);
        else origin=NULL;
    }
    if (origin) kernel_heap_release(m->instance.heap,origin);
}

static int close_node(struct kernel_vfs_node *node)
{
    struct overlay_node *e=entry(node);
    struct overlay_match match={.mount=volume(node->instance),
        .lower=e->lower,.upper=e->upper,.other_dirs=e->other_dirs};
    release_match(&match);
    put_node(&e->parent);
    return 0;
}

static int publish(struct kernel_vfs_mount *view,struct kernel_vfs_node *parent,
    const char *name,size_t length,struct overlay_match *match,struct kernel_vfs_file *file)
{
    struct kernel_vfs_instance *i=view->private_data;
    struct kernel_vfs_path *path=match->upper ? match->upper : match->lower;
    struct kernel_vfs_node *backing=path->file.private_data;
    unsigned type=backing->mode&KERNEL_VFS_S_IFMT;
    if (type!=KERNEL_VFS_S_IFDIR && type!=KERNEL_VFS_S_IFREG && type!=KERNEL_VFS_S_IFLNK)
        return -KERNEL_EOPNOTSUPP;
    if (kernel_vfs_path_inode(path)>=(UINT64_C(1)<<LAYER_INODE_BITS)) return -KERNEL_EOVERFLOW;
    struct overlay_node *e;
    if (kernel_heap_allocate_zeroed(i->heap,1,sizeof(*e)+length+1,(void **)&e))
        return -KERNEL_ENOMEM;
    if (parent && kernel_vfs_node_acquire(parent)) {
        kernel_heap_release(i->heap,e);
        return -KERNEL_EOVERFLOW;
    }
    memcpy(e->name,name,length);
    e->parent=parent;
    e->vfs.inode=inode_number(match->mount,path,match->upper!=NULL,match->lower_slot,&e->generation);
    if (!parent) e->vfs.inode=UINT64_MAX;
    e->vfs.mode=backing->mode;
    e->vfs.uid=backing->uid;
    e->vfs.gid=backing->gid;
    e->vfs.size=kernel_vfs_node_size(backing);
    e->vfs.max_size=backing->max_size;
    e->vfs.attributes=kernel_vfs_node_attributes(backing);
    e->lower=match->lower;
    e->lower_slot=match->lower_slot;
    e->upper=match->upper;
    e->other_dirs=match->other_dirs;
    match->lower=match->upper=NULL;
    match->other_dirs=NULL;
    return kernel_vfs_publish_node(view,&e->vfs,file,false);
}

static int lookup_open(struct kernel_vfs_node *parent,const char *name,size_t length,
    struct kernel_vfs_file *file)
{
    struct overlay_match match __attribute__((cleanup(release_match)))={.mount=volume(parent->instance)};
    LAYER_CREDS(match.mount);
    int error=lookup_layers(entry(parent),name,length,&match);
    return error ? error : publish(parent->mount,parent,name,length,&match,file);
}

static int root(struct kernel_vfs_instance *i,uint64_t *inode,uint32_t *mode)
{
    struct overlay_mount *m=volume(i);
    *inode=UINT64_MAX; *mode=kernel_vfs_path_mode(m->upper ? m->upper : m->lowers[0]);
    return 0;
}

static int open_root(struct kernel_vfs_mount *view,const char *path,uint64_t inode,
    uint32_t mode,struct kernel_vfs_file *file)
{
    (void)path; (void)mode;
    if (inode!=UINT64_MAX) return -KERNEL_ENOENT;
    struct overlay_mount *m=volume(view->private_data);
    struct overlay_match match __attribute__((cleanup(release_match)))={.mount=m};
    LAYER_CREDS(m);
    if (m->upper) {
        int error=kernel_vfs_path_acquire(m->upper);
        if (error) return error;
        match.upper=m->upper;
        int opaque=is_opaque(match.upper);
        if (opaque) return opaque<0 ? opaque : publish(view,NULL,"",0,&match,file);
    }
    for (unsigned i=0;i<m->lower_count;i++) {
        int error=kernel_vfs_path_acquire(m->lowers[i]);
        if (error) return error;
        PATH_OWNER(lower);
        lower=m->lowers[i];
        int opaque=i+1<m->lower_count ? is_opaque(lower) : 0;
        if (opaque<0) return opaque;
        error=add_lower_match(&match,&lower,i);
        if (error) return error;
        if (opaque) break;
    }
    return publish(view,NULL,"",0,&match,file);
}

static int stat_inode(const struct kernel_vfs_file *f,struct kernel_vfs_stat *st)
{
    struct kernel_vfs_node *n=f->private_data;
    int error=kernel_vfs_fstat(data_file(n),st);
    if (!error) { st->dev=n->instance->device_id; st->ino=n->inode; }
    return error;
}
static int statfs(struct kernel_vfs_mount *view,struct kernel_vfs_statfs *st)
{
    struct overlay_mount *m=volume(view->private_data);
    int error=kernel_vfs_mount_statfs((m->upper ? m->upper : m->lowers[0])->file.mount,st);
    if (!error) st->type=OVERLAY_MAGIC;
    return error;
}
static int readlink(struct kernel_vfs_node *n,char *buffer,size_t size,size_t *count)
{ return kernel_vfs_path_readlink(real(entry(n)),buffer,size,count); }
static int permission(struct kernel_vfs_node *n,const struct kernel_credentials *actor,unsigned access)
{
    struct kernel_vfs_node *backing=data_file(n)->private_data;
    const struct kernel_vfs_backend *ops=backing->instance->ops;
    if (!ops->acl_permission)
        return kernel_vfs_dac_permission(backing->mode,backing->uid,backing->gid,access,actor);
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(backing,&io,0);
    return ops->acl_permission(backing,actor,access);
}
static void accessed(struct kernel_vfs_file *f)
{
    struct kernel_vfs_file backing=*data_file(f->private_data);
    kernel_vfs_file_accessed(&backing,0);
}
static int mount_error(struct kernel_vfs_instance *i)
{ return i->quiescing ? -KERNEL_EIO : 0; }
static void temp_name(struct overlay_mount *m,char name[25])
{
    static const char hex[]="0123456789abcdef";
    uint64_t number=++m->temporary;
    memcpy(name,".boaros-",8);
    for (unsigned i=0;i<16;i++) name[8+i]=hex[(number>>(60U-4U*i))&15U];
    name[24]=0;
}

static struct overlay_work *prepare_work(struct overlay_mount *m,size_t size)
{
    struct overlay_work *work;
    if (kernel_heap_allocate_zeroed(m->instance.heap,1,size,(void **)&work))
        return NULL;
    temp_name(m,work->name);
    return work;
}

static int remove_work(struct overlay_mount *,const char *,bool);
static void finish_work(struct overlay_mount *m,struct overlay_work *work,bool remove,bool directory)
{
    int error=remove ? remove_work(m,work->name,directory) : 0;
    if (error && error!=-KERNEL_ENOENT) {
        work->directory=directory;
        work->next=m->cleanup;
        m->cleanup=work;
    } else kernel_heap_release(m->instance.heap,work);
}

static int copy_xattrs(struct overlay_mount *m,struct kernel_vfs_path *from,
    struct kernel_vfs_path *to)
{
    struct kernel_vfs_node *backing=from->file.private_data;
    if (!backing->instance->ops->xattr) return 0;
    int size=kernel_vfs_path_xattr(from,KERNEL_XATTR_LIST,NULL,NULL,0,0);
    if (size<=0) return size;
    char *names;
    if (kernel_heap_allocate(m->instance.heap,(size_t)size,(void **)&names)) return -KERNEL_ENOMEM;
    int error=kernel_vfs_path_xattr(from,KERNEL_XATTR_LIST,NULL,names,(size_t)size,0);
    if (error<0) goto done;
    char *end=names+error;
    error=0;
    for (const char *name=names;name<end;name+=strlen(name)+1) {
        if (!strncmp(name,"trusted.overlay.",16)) continue;
        int length=kernel_vfs_path_xattr(from,KERNEL_XATTR_GET,name,NULL,0,0);
        if (length<0) { error=length; break; }
        void *value=NULL;
        if (length && kernel_heap_allocate(m->instance.heap,(size_t)length,&value)) {
            error=-KERNEL_ENOMEM;
            break;
        }
        int n=kernel_vfs_path_xattr(from,KERNEL_XATTR_GET,name,value,(size_t)length,0);
        error=n<0 ? n : kernel_vfs_path_xattr(to,KERNEL_XATTR_SET,name,value,(size_t)n,0);
        if (value) kernel_heap_release(m->instance.heap,value);
        if (error) break;
    }
done:
    kernel_heap_release(m->instance.heap,names);
    return error;
}

static int copy_data(struct overlay_mount *m,struct kernel_vfs_path *from,
    struct kernel_vfs_file *to,uint64_t size)
{
    void *buffer;
    if (kernel_heap_allocate(m->instance.heap,BOAROS_PAGE_SIZE,&buffer)) return -KERNEL_ENOMEM;
    struct kernel_vfs_file input=from->file;
    int error=0;
    for (uint64_t pos=0;pos<size;) {
        size_t length=size-pos<BOAROS_PAGE_SIZE ? (size_t)(size-pos) : BOAROS_PAGE_SIZE;
        size_t count, written;
        error=kernel_vfs_pread(&input,pos,buffer,length,&count,NULL);
        if (error) break;
        if (!count) { error=-KERNEL_EIO; break; }
        error=kernel_vfs_pwrite(to,pos,buffer,count,&written);
        if (!error && written!=count) error=-KERNEL_ENOSPC;
        if (error) break;
        pos+=count;
    }
    kernel_heap_release(m->instance.heap,buffer);
    return error;
}

/* The overlay namespace lock covers construction and publication. The old
 * layer path stays owned by the inode after the upper path becomes visible. */
static int copy_one(struct overlay_mount *m,struct overlay_node *e)
{
    struct kernel_vfs_path *parent=upper(entry(e->parent));
    struct kernel_vfs_path *original=e->lower;
    struct overlay_copy_work *copy=(void *)prepare_work(m,sizeof(*copy));
    if (!copy) return -KERNEL_ENOMEM;
    struct kernel_vfs_stat *st=&copy->stat;
    int error=kernel_vfs_path_stat(original,st);
    bool directory=is_dir(original);
    if (!error && !directory && ((st->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG || st->nlink!=1))
        error=-KERNEL_EOPNOTSUPP;
    struct overlay_work *work=&copy->cleanup;
    if (error) { finish_work(m,work,false,directory); return error; }
    struct overlay_origin *origin;
    if (kernel_heap_allocate(m->instance.heap,sizeof(*origin),(void **)&origin)) {
        finish_work(m,work,false,directory);
        return -KERNEL_ENOMEM;
    }
    const char *name=work->name;
    struct kernel_vfs_file *file=&copy->file;
    if (directory) error=kernel_vfs_mkdir_at(m->work,m->work,name,0700,0);
    else error=kernel_vfs_create_at(m->work,m->work,name,0600,file,0);
    if (error) {
        finish_work(m,work,false,directory);
        kernel_heap_release(m->instance.heap,origin);
        return error;
    }

    PATH_OWNER(candidate);
    error=lookup(m->work,name,strlen(name),&candidate);
    if (!error && !candidate) error=-KERNEL_EIO;
    if (!error && !directory) {
        file->notify_suppressed=1;
        error=copy_data(m,original,file,st->size);
    }
    if (!error) error=kernel_vfs_path_set_owner(candidate,st->uid,st->gid);
    if (!error) error=kernel_vfs_path_set_mode(candidate,st->mode&07777U);
    if (!error) error=copy_xattrs(m,original,candidate);
    if (!error) {
        struct kernel_vfs_timespec times[2]={st->atime,st->mtime};
        error=kernel_vfs_path_set_times(candidate,times);
    }
    if (file->private_data) {
        if (!error) error=kernel_vfs_stage_layer_copy(file);
        if (kernel_vfs_close(file) && !error) error=-KERNEL_EIO;
    }
    int sync_error=0;
    if (!error) error=kernel_vfs_rename_layer_commit(m->work,parent,name,e->name,1,&sync_error);
    finish_work(m,work,error!=0,directory);
    if (error) {
        kernel_heap_release(m->instance.heap,origin);
        return error;
    }
    *origin=(struct overlay_origin){.inode=e->vfs.inode,.generation=e->generation,
        .upper_inode=kernel_vfs_path_inode(candidate),.upper_generation=layer_generation(candidate)};
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        struct overlay_origin *stale=find_origin(m,origin->upper_inode);
        if (stale) RB_REMOVE(overlay_origins,&m->origins,stale);
        RB_INSERT(overlay_origins,&m->origins,origin);
        __atomic_store_n(&e->upper,candidate,__ATOMIC_RELEASE);
        origin=stale;
    }
    if (origin) kernel_heap_release(m->instance.heap,origin);
    candidate=NULL;
    return sync_error;
}

static int ensure_upper(struct overlay_node *e)
{
    if (upper(e)) return 0;
    struct overlay_mount *m=volume(e->vfs.instance);
    if (!m->upper) return -KERNEL_EROFS;
    VFS_NAMESPACE_SCOPE(namespace);
    kernel_vfs_namespace_lock(&m->view,&namespace);
    if (e->vfs.unlinked) return -KERNEL_ENOENT;
    LAYER_CREDS(m);
    struct overlay_node *a=e;
    size_t depth=0;
    while (!upper(a)) {
        if (!a->parent) return -KERNEL_EROFS;
        depth++;
        a=entry(a->parent);
    }
    if (!depth) return 0;
    if (depth==1) return copy_one(m,e);
    struct overlay_node **missing;
    if (kernel_heap_allocate(m->instance.heap,depth*sizeof(*missing),(void **)&missing))
        return -KERNEL_ENOMEM;
    for (size_t j=0;j<depth;j++) {
        missing[j]=e;
        e=entry(e->parent);
    }
    int error=0;
    while (depth && !error) error=copy_one(m,missing[--depth]);
    kernel_heap_release(m->instance.heap,missing);
    return error;
}
static int copy_up(struct kernel_vfs_file *f)
{ return ensure_upper(entry(f->private_data)); }

static int modified(struct kernel_vfs_file *f,uint64_t offset,int append)
{
    if (kernel_vfs_mount_is_readonly(f->mount)) return -KERNEL_EROFS;
    int error=copy_up(f);
    if (error) return error;
    struct kernel_vfs_file file=*data_file(f->private_data);
    return kernel_vfs_file_modified(&file,offset,append);
}

static int prepare_access(struct kernel_vfs_path *path,unsigned access)
{
    struct overlay_node *e=path->file.private_data;
    if ((access&KERNEL_VFS_MAY_WRITE) && kernel_vfs_mount_is_readonly(path->file.mount))
        return -KERNEL_EROFS;
    LAYER_CREDS(volume(e->vfs.instance));
    unsigned real_access=access;
    if ((access&KERNEL_VFS_MAY_WRITE) && !upper(e))
        real_access=(access&~KERNEL_VFS_MAY_WRITE)|KERNEL_VFS_MAY_READ;
    int error=kernel_vfs_path_permission(real(e),real_access);
    if (!error && (access&KERNEL_VFS_MAY_WRITE)) {
        error=ensure_upper(e);
        if (!error) error=kernel_vfs_path_permission(real(e),access);
    }
    return error;
}

static void refresh_ids(struct overlay_node *e)
{
    const struct kernel_vfs_node *backing=upper(e)->file.private_data;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(&e->vfs,&io,1);
    e->vfs.mode=backing->mode;
    e->vfs.uid=backing->uid;
    e->vfs.gid=backing->gid;
}
static int set_mode(struct kernel_vfs_file *f,uint32_t mode)
{
    struct overlay_node *e=f->private_data;
    const struct kernel_credentials *actor=kernel_credentials_current();
    if (actor->fsuid!=e->vfs.uid && !kernel_credentials_capable(actor,KERNEL_CAP_FOWNER))
        return -KERNEL_EPERM;
    if (!kernel_credentials_in_group(actor,e->vfs.gid) &&
        !kernel_credentials_capable(actor,KERNEL_CAP_FSETID)) mode&=~02000U;
    int error=ensure_upper(e);
    if (error) return error;
    LAYER_CREDS(volume(e->vfs.instance));
    error=kernel_vfs_path_set_mode(upper(e),mode);
    if (!error) refresh_ids(e);
    return error;
}
static int set_owner(struct kernel_vfs_file *f,uint32_t uid,uint32_t gid)
{
    struct overlay_node *e=f->private_data;
    const struct kernel_credentials *actor=kernel_credentials_current();
    if (!kernel_credentials_capable(actor,KERNEL_CAP_CHOWN) &&
        (actor->fsuid!=e->vfs.uid || (uid!=UINT32_MAX && uid!=e->vfs.uid) ||
         (gid!=UINT32_MAX && gid!=e->vfs.gid && !kernel_credentials_in_group(actor,gid))))
        return -KERNEL_EPERM;
    int error=ensure_upper(e);
    if (error) return error;
    LAYER_CREDS(volume(e->vfs.instance));
    error=kernel_vfs_path_set_owner(upper(e),uid,gid);
    if (!error) refresh_ids(e);
    return error;
}
static int set_times(struct kernel_vfs_file *f,const struct kernel_vfs_timespec times[2])
{
    struct overlay_node *e=f->private_data;
    int error=kernel_vfs_inode_times_allowed(&e->vfs,times);
    if (error) return error;
    error=ensure_upper(e);
    if (error) return error;
    LAYER_CREDS(volume(e->vfs.instance));
    return kernel_vfs_path_set_times(upper(e),times);
}
static int xattr(struct kernel_vfs_node *n,enum kernel_xattr_operation op,const char *name,
    void *buffer,size_t size,uint32_t flags)
{
    if (op!=KERNEL_XATTR_LIST && !strncmp(name,"trusted.overlay.",16)) return -KERNEL_EOPNOTSUPP;
    const struct kernel_vfs_file *file=data_file(n);
    struct kernel_vfs_node *backing=file->private_data;
    bool write=op==KERNEL_XATTR_SET || op==KERNEL_XATTR_REMOVE;
    if (write && (!upper(entry(n)) || kernel_vfs_mount_is_readonly(file->mount))) return -KERNEL_EROFS;
    KERNEL_LOCK_SCOPE(mutation);
    if (write) kernel_vfs_mutation_lock(file->mount,&mutation);
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(backing,&io,write);
    if (!backing->instance->ops->xattr) return op==KERNEL_XATTR_LIST ? 0 : -KERNEL_EOPNOTSUPP;
    int result=backing->instance->ops->xattr(backing,op,name,buffer,size,
        op==KERNEL_XATTR_LIST ? flags&~KERNEL_XATTR_LIST_TRUSTED : flags);
    if (!result && write) n->mode=backing->mode;
    return result;
}

static uint64_t directory_field(const unsigned char *record,size_t offset)
{
    uint64_t value;
    memcpy(&value,record+offset,sizeof(value));
    return value;
}

static int read_directory(struct kernel_vfs_file *f,struct kernel_vfs_dir_batch *output)
{
    struct overlay_node *e=f->private_data;
    LAYER_CREDS(volume(e->vfs.instance));
    struct kernel_vfs_path *up=upper(e);
    unsigned phase=output->position >> COOKIE_BITS;
    uint64_t position=output->position & LOCAL_COOKIE_MASK;
    if (!up && !phase) phase=e->lower_slot+1;
    unsigned last=e->other_dirs ? volume(e->vfs.instance)->lower_count : e->lower ? e->lower_slot+1 : 0;
    unsigned char data[512];
    while (phase<=last) {
        struct kernel_vfs_path *layer=phase ? lower_at(e,phase-1) : up;
        if (!is_dir(layer)) { phase++;position=0;continue; }
        struct kernel_vfs_dir_batch scan={.data=data,.capacity=sizeof(data),.position=position};
        int result=kernel_vfs_read_directory(&layer->file,&scan,NULL);
        if (result<0) return result;
        for (size_t offset=0;offset<scan.used;) {
            const unsigned char *record=data+offset;
            uint16_t length;
            memcpy(&length,record+16,sizeof(length));
            const char *name=(const char *)record+19;
            offset+=length;
            position=directory_field(record,8);
            if (position>LOCAL_COOKIE_MASK) return -KERNEL_EOVERFLOW;
            bool dot=!strcmp(name,".");
            bool dotdot=!strcmp(name,"..");
            uint64_t inode=directory_field(record,0);
            if (dot || dotdot) {
                if (phase && (up || phase!=e->lower_slot+1)) continue;
                inode=dotdot && e->parent ? e->parent->inode : e->vfs.inode;
            } else {
                size_t size=strlen(name);
                bool shadowed=false;
                if (phase) {
                    for (unsigned earlier=0;earlier<phase;earlier++) {
                        struct kernel_vfs_path *higher=earlier ? lower_at(e,earlier-1) : up;
                        PATH_OWNER(shadow);
                        int error=lookup(higher,name,size,&shadow);
                        if (error) return error;
                        if (shadow) { shadowed=true;break; }
                        if (!e->other_dirs) break;
                    }
                }
                if (shadowed) continue;
                if (record[18]==2) { /* DT_CHR */
                    PATH_OWNER(path);
                    int error=lookup(layer,name,size,&path);
                    if (error) return error;
                    int hidden=is_whiteout(path);
                    if (hidden<0) return hidden;
                    if (hidden) continue;
                }
                bool copied=false;
                if (!phase) {
                    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
                    copied=find_origin(volume(e->vfs.instance),inode)!=NULL;
                }
                if (copied) {
                    PATH_OWNER(path);
                    int error=lookup(layer,name,size,&path);
                    if (error) return error;
                    if (!path) continue;
                    inode=inode_number(volume(e->vfs.instance),path,true,0,NULL);
                } else inode=layer_inode(inode,!phase,phase ? phase-1 : 0);
            }
            uint64_t cookie=position|((uint64_t)phase << COOKIE_BITS);
            if (kernel_vfs_dir_emit(output,cookie,inode,record[18],name,strlen(name))!=1) return 1;
        }
        position=scan.position;
        if (result) continue;
        phase++;
        position=0;
        output->position=(uint64_t)phase << COOKIE_BITS;
    }
    return 0;
}

/* Check ordinary or merged directories. A directory being removed can have
 * only whiteout entries on disk while still being empty in the overlay. */
static int directory_empty(struct kernel_vfs_file *file,bool merged)
{
    unsigned char bytes[512];
    struct kernel_vfs_dir_batch batch={.data=bytes,.capacity=sizeof(bytes)};
    for (;;) {
        batch.used=0;
        int result=merged ? read_directory(file,&batch) : kernel_vfs_read_directory(file,&batch,NULL);
        if (result<0) return result;
        for (size_t pos=0;pos<batch.used;) {
            const char *name=(const char *)bytes+pos+19;
            uint16_t length;
            memcpy(&length,bytes+pos+16,sizeof(length));
            if (strcmp(name,".") && strcmp(name,"..")) return 0;
            pos+=length;
        }
        if (!result) return 1;
    }
}

static int remove_work(struct overlay_mount *m,const char *name,bool directory)
{
    if (directory) {
        PATH_OWNER(path);
        int error=lookup(m->work,name,strlen(name),&path);
        if (error || !path) return error ? error : -KERNEL_ENOENT;
        /* Only a merged-empty directory reaches this cleanup after exchange. */
        unsigned char bytes[512];
        for (;;) {
            struct kernel_vfs_dir_batch batch={.data=bytes,.capacity=sizeof(bytes)};
            int result=kernel_vfs_read_directory(&path->file,&batch,NULL);
            if (result<0) return result;
            bool removed=false;
            for (size_t pos=0;pos<batch.used;) {
                const char *child=(const char *)bytes+pos+19;
                uint16_t length;
                memcpy(&length,bytes+pos+16,sizeof(length));
                pos+=length;
                if (!strcmp(child,".") || !strcmp(child,"..")) continue;
                PATH_OWNER(marker);
                error=lookup(path,child,strlen(child),&marker);
                if (error) return error;
                int hidden=is_whiteout(marker);
                if (hidden<0) return hidden;
                if (!hidden) return -KERNEL_ENOTEMPTY;
                error=kernel_vfs_unlink_at(path,path,child,0);
                if (error) return error;
                removed=true;
            }
            if (!removed) break;
        }
    }
    return kernel_vfs_unlink_at(m->work,m->work,name,directory);
}

static void filesystem_id(struct kernel_vfs_instance *, unsigned char[16]);

static int create_object(struct kernel_vfs_mount *view,uint64_t parent_inode,
    const char *name,uint32_t mode,const char *link,struct kernel_vfs_file *output,uint32_t umask,
    struct kernel_vfs_handle *handle)
{
    uint32_t type=mode&KERNEL_VFS_S_IFMT;
    if (type!=KERNEL_VFS_S_IFREG && type!=KERNEL_VFS_S_IFDIR && type!=KERNEL_VFS_S_IFLNK)
        return -KERNEL_EOPNOTSUPP;
    struct kernel_vfs_instance *i=view->private_data;
    struct overlay_mount *m=volume(i);
    NODE_OWNER(parent)=kernel_vfs_node_pin(i,parent_inode);
    if (!parent) return -KERNEL_ENOENT;
    struct overlay_node *dir=entry(parent);
    int error=ensure_upper(dir);
    if (error) return error;
    struct kernel_vfs_path *destination=upper(dir);
    uint32_t uid,gid;
    kernel_vfs_creation_identity(parent->mode,parent->gid,&mode,&uid,&gid);
    LAYER_CREDS(m);
    PATH_OWNER(old); PATH_OWNER(candidate);
    error=lookup(destination,name,strlen(name),&old);
    if (error) return error;
    int hidden=is_whiteout(old);
    if (hidden<0) return hidden;
    if (old && !hidden) return -KERNEL_EEXIST;

    struct overlay_work *pending=prepare_work(m,sizeof(*pending));
    if (!pending) return -KERNEL_ENOMEM;
    const char *work_name=pending->name;
    bool directory=(mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR;
    struct kernel_vfs_file file={0};
    if (directory) error=kernel_vfs_mkdir_at(m->work,m->work,work_name,mode&07777U,umask);
    else if (link) error=kernel_vfs_symlink_at(m->work,m->work,link,work_name);
    else error=kernel_vfs_create_at(m->work,m->work,work_name,mode&07777U,&file,umask);
    if (error) { finish_work(m,pending,false,directory); return error; }
    if (file.private_data && kernel_vfs_close(&file)) error=-KERNEL_EIO;
    if (!error) error=lookup(m->work,work_name,strlen(work_name),&candidate);
    if (!error && !candidate) error=-KERNEL_EIO;
    if (!error) error=kernel_vfs_path_set_owner(candidate,uid,gid);
    if (!error && !link) error=kernel_vfs_path_set_mode(candidate,(mode&07777U)&~umask);
    if (!error && directory && hidden) {
        char opaque='y';
        error=kernel_vfs_path_xattr(candidate,KERNEL_XATTR_SET,OPAQUE_XATTR,&opaque,1,0);
    }
    if (!error && directory && hidden)
        error=kernel_vfs_rename_layer_entries(m->work,destination,work_name,name,2);
    else if (!error)
        error=kernel_vfs_rename_layer_entries(m->work,destination,work_name,name,hidden ? 0 : 1);
    finish_work(m,pending,error!=0 || (directory && hidden),error!=0 && directory);
    if (error) return error;
    if (output) {
        struct overlay_match match __attribute__((cleanup(release_match)))={.mount=m,.upper=candidate};
        candidate=NULL;
        return publish(view,parent,name,strlen(name),&match,output);
    }
    if (handle) {
        struct kernel_vfs_node *backing = candidate->file.private_data;
        *handle = (struct kernel_vfs_handle){.inode = inode_number(m,candidate,true,0,NULL),
            .generation = backing->instance->ops->export->generation(backing)};
        filesystem_id(i, handle->filesystem);
    }
    return 0;
}
static int create(struct kernel_vfs_mount *view,struct kernel_vfs_node *parent,const char *name,
    uint32_t mode,struct kernel_vfs_file *file,uint32_t umask)
{ return create_object(view,parent->inode,name,mode,NULL,file,umask,NULL); }
static int mkdir(struct kernel_vfs_mount *view,uint64_t parent,const char *name,uint32_t mode,uint32_t mask)
{ return create_object(view,parent,name,KERNEL_VFS_S_IFDIR|(mode&07777U),NULL,NULL,mask,NULL); }
static int symlink(struct kernel_vfs_instance *i,uint64_t parent,const char *target,const char *name)
{ return create_object(&i->backend_mount,parent,name,KERNEL_VFS_S_IFLNK|0777U,target,NULL,0,NULL); }
static int create_with_handle(struct kernel_vfs_mount *view, uint64_t parent, const char *name,
    uint32_t mode, uint32_t device, const char *target, uint32_t umask,
    struct kernel_vfs_handle *handle)
{
    (void)device;
    return create_object(view,parent,name,mode,target,NULL,umask,handle);
}

static int remove_resolved(struct kernel_vfs_mount *view,uint64_t number,const char *name,
    struct kernel_vfs_node *node,bool directory,bool exclusive,struct kernel_page_cache_disposal *disposal)
{
    (void)exclusive;(void)disposal;
    struct overlay_mount *m=volume(view->private_data);
    struct overlay_node *e=entry(node);
    if (directory != (bool)is_dir(real(e))) return directory ? -KERNEL_ENOTDIR : -KERNEL_EISDIR;
    bool last_link=directory;
    if (directory) {
        struct kernel_vfs_file file={.private_data=node,.mode=node->mode};
        int result=directory_empty(&file,true);
        if (result<=0) return result ? result : -KERNEL_ENOTEMPTY;
    } else {
        struct kernel_vfs_stat stat;
        int error=kernel_vfs_path_stat(real(e),&stat);
        if (error) return error;
        last_link=stat.nlink<=1;
    }
    NODE_OWNER(parent)=kernel_vfs_node_pin(&m->instance,number);
    if (!parent) return -KERNEL_ENOENT;
    struct overlay_node *dir=entry(parent);
    /* The overlay namespace excludes another change to this name. Backing
     * locks still serialize removal with accesses to the actual upper inode. */
    int error=ensure_upper(dir);
    if (error) return error;
    LAYER_CREDS(m);
    struct kernel_vfs_path *destination=upper(dir);
    PATH_OWNER(low);
    error=lookup_first_lower(dir,name,strlen(name),&low);
    if (error) return error;
    if (!low && !directory)
        error=kernel_vfs_unlink_at(destination,destination,name,0);
    else if (!upper(e)) {
        error=kernel_vfs_mknod_at(destination,destination,name,KERNEL_VFS_S_IFCHR,0,0);
    } else {
        struct overlay_work *work=prepare_work(m,sizeof(*work));
        if (!work) return -KERNEL_ENOMEM;
        if (low) {
            error=kernel_vfs_mknod_at(m->work,m->work,work->name,KERNEL_VFS_S_IFCHR,0,0);
            bool created=error==0;
            if (created)
                error=kernel_vfs_rename_layer_entries(m->work,destination,work->name,name,2);
            finish_work(m,work,created,!error && directory);
        } else {
            error=kernel_vfs_rename_layer_entries(destination,m->work,name,work->name,1);
            finish_work(m,work,!error,directory);
        }
    }
    if (!error && last_link) {
        forget_origin(m,upper(e));
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,1);
        node->unlinked=1;
    }
    return error;
}

static void release_unlinked(struct kernel_vfs_node *node)
{
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,1);
    if (!node->open_files) node->retired=1;
}

static int link_inode(struct kernel_vfs_instance *i,uint64_t inode,uint64_t parent_inode,
    const char *name)
{
    struct overlay_mount *m=volume(i);
    NODE_OWNER(source)=kernel_vfs_node_pin(i,inode);
    NODE_OWNER(parent)=kernel_vfs_node_pin(i,parent_inode);
    if (!source || !parent) return -KERNEL_ENOENT;
    struct overlay_node *from=entry(source),*to=entry(parent);
    int error=ensure_upper(from);
    if (!error) error=ensure_upper(to);
    if (error) return error;
    LAYER_CREDS(m);
    struct kernel_vfs_path *backing=upper(from),*destination=upper(to);
    PATH_OWNER(old);
    error=lookup(destination,name,strlen(name),&old);
    if (error) return error;
    if (!old) return kernel_vfs_link_at(backing,destination,destination,name);
    int hidden=is_whiteout(old);
    if (hidden<=0) return hidden ? hidden : -KERNEL_EEXIST;

    struct overlay_work *work=prepare_work(m,sizeof(*work));
    if (!work) return -KERNEL_ENOMEM;
    error=kernel_vfs_link_at(backing,m->work,m->work,work->name);
    bool created=error==0;
    if (created) error=kernel_vfs_rename_layer_entries(m->work,destination,work->name,name,0);
    finish_work(m,work,created && error!=0,false);
    return error;
}

static int rename_inode(struct kernel_vfs_instance *i,uint64_t old_number,const char *old_name,
    uint64_t new_number,const char *new_name,unsigned flags,struct kernel_vfs_rename_result *result)
{
    struct overlay_mount *m=volume(i);
    NODE_OWNER(old_parent)=kernel_vfs_node_pin(i,old_number);
    NODE_OWNER(new_parent)=kernel_vfs_node_pin(i,new_number);
    if (!old_parent || !new_parent) return -KERNEL_ENOENT;
    struct overlay_node *from=entry(old_parent), *to=entry(new_parent);
    LAYER_CREDS(m);
    struct overlay_match old __attribute__((cleanup(release_match)))={.mount=m};
    struct overlay_match new __attribute__((cleanup(release_match)))={.mount=m};
    int error=lookup_layers(from,old_name,strlen(old_name),&old);
    if (error) return error;
    /* An opaque directory hides its lower directory during lookup. Moving
     * it would still need a whiteout at the original name. */
    if (is_dir(old.upper) && !old.lower) {
        error=lookup_first_lower(from,old_name,strlen(old_name),&old.lower);
        if (error) return error;
    }
    struct kernel_vfs_path *source=old.upper ? old.upper : old.lower;
    if (old.lower && (source->file.mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG)
        return -KERNEL_EXDEV;
    error=lookup_layers(to,new_name,strlen(new_name),&new);
    if (error && error!=-KERNEL_ENOENT) return error;
    bool target_exists=error==0;
    if (is_dir(old.upper) && is_dir(new.upper) && !new.lower) {
        error=lookup_first_lower(to,new_name,strlen(new_name),&new.lower);
        if (error) return error;
    }
    if (new.lower && is_dir(old.upper)) return -KERNEL_EXDEV;
    if ((flags&1U) && target_exists) return -KERNEL_EEXIST;
    uint64_t replaced=target_exists ? inode_number(m,new.upper ? new.upper : new.lower,
        new.upper!=NULL,new.lower_slot,NULL) : 0;
    bool last_link=false;
    if (target_exists) {
        struct kernel_vfs_path *target=new.upper ? new.upper : new.lower;
        struct kernel_vfs_stat stat;
        error=kernel_vfs_path_stat(target,&stat);
        if (error) return error;
        last_link=is_dir(target) || stat.nlink<=1;
    }
    if (new.lower && !new.upper) {
        /* The upper rename hides a lower file that remains a live object. */
        if (is_dir(new.lower)) return -KERNEL_EISDIR;
        if (is_dir(old.upper)) return -KERNEL_ENOTDIR;
    }
    bool hidden=!target_exists && new.upper;
    unsigned layer_flags=hidden ? 0 : flags;
    if (old.lower) {
        if (is_dir(new.upper)) return -KERNEL_EISDIR;
        if (!m->upper) return -KERNEL_EROFS;
        struct kernel_vfs_instance *backing=m->upper->file.mount->private_data;
        /* A whiteout at the destination can be moved back by exchange.
         * Otherwise the backend must create one as part of the same rename. */
        if (hidden) layer_flags=2;
        else {
            if (!backing->layer_whiteout) return -KERNEL_EXDEV;
            if (!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_MKNOD))
                return -KERNEL_EPERM;
            layer_flags|=KERNEL_VFS_LAYER_WHITEOUT;
        }
        if (!old.upper) {
            error=kernel_vfs_path_permission(old.lower,KERNEL_VFS_MAY_READ);
            if (error) return error;
            NODE_OWNER(node)=kernel_vfs_node_pin(i,inode_number(m,old.lower,false,old.lower_slot,NULL));
            if (!node) return -KERNEL_ENOENT;
            error=ensure_upper(entry(node));
            if (error) return error;
        }
    }
    error=ensure_upper(to);
    if (error) return error;
    error=kernel_vfs_rename_layer_commit(upper(from),upper(to),old_name,new_name,
        layer_flags,&result->sync_error);
    if (!error) {
        if (last_link) forget_origin(m,new.upper);
        result->changed=1;
        result->replaced_inode=replaced;
        result->replaced_last_link=last_link;
    }
    return error;
}

static int sync_filesystem(struct kernel_vfs_mount *view)
{
    struct overlay_mount *m=volume(view->private_data);
    /* Flush the upper and return its current error. Only the outer syncfs
     * has an open description whose filesystem error cursor can advance. */
    return m->upper ? kernel_vfs_sync_mount(m->upper->file.mount,NULL) : 0;
}
static int sync_metadata(struct kernel_vfs_mount *view)
{
    struct overlay_mount *m = volume(view->private_data);
    if (!m->upper) return 0;
    struct kernel_vfs_mount *upper = m->upper->file.mount;
    struct kernel_vfs_instance *instance = upper->private_data;
    if (!instance->ops->sync_metadata) return 0;
    KERNEL_LOCK_SCOPE(configuration);
    kernel_vfs_mutation_lock(upper,&configuration);
    return instance->ops->sync_metadata(upper);
}
static int remount(struct kernel_vfs_mount *view,int read_only)
{
    struct overlay_mount *m=volume(view->private_data);
    return !read_only && (!m->upper || kernel_vfs_mount_is_readonly(m->upper->file.mount)) ?
        -KERNEL_EROFS : 0;
}

static int unmount(struct kernel_vfs_mount *view)
{
    struct overlay_mount *m=volume(view->private_data);
    if (m->instance.external_files || !kernel_vfs_nodes_idle(&m->instance,NULL)) return -KERNEL_EBUSY;
    if (m->cleanup) {
        LAYER_CREDS(m);
        do {
            struct overlay_work *work=m->cleanup;
            int error=remove_work(m,work->name,work->directory);
            if (error && error!=-KERNEL_ENOENT) return error;
            m->cleanup=work->next;
            kernel_heap_release(m->instance.heap,work);
        } while (m->cleanup);
    }
    struct overlay_origin *origin;
    while ((origin=RB_MIN(overlay_origins,&m->origins))) {
        RB_REMOVE(overlay_origins,&m->origins,origin);
        kernel_heap_release(m->instance.heap,origin);
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        struct overlay_mount **link=&active_overlays;
        while (*link!=m) link=&(*link)->next;
        *link=m->next;
    }
    put_path(&m->work);
    put_path(&m->upper);
    for (unsigned i=0;i<m->lower_count;i++) put_path(&m->lowers[i]);
    kernel_credentials_put(m->creator);
    kernel_heap_release(m->instance.heap,m);
    return 0;
}
static void filesystem_id(struct kernel_vfs_instance *i,unsigned char id[16])
{
    memset(id,0,16);
    memcpy(id,&i->device_id,sizeof(i->device_id));
}
static uint32_t generation(struct kernel_vfs_node *n)
{ return entry(n)->generation; }
static const struct kernel_vfs_export_ops overlay_export={
    .type=KERNEL_VFS_HANDLE_OVERLAY,.filesystem=filesystem_id,.generation=generation,
};
static const struct kernel_vfs_backend overlay_ops={
    .type="overlay",.read_execution=KERNEL_VFS_EXECUTION_CALLER,
    .file_operation_execution=KERNEL_VFS_EXECUTION_CALLER,.namespace_execution=KERNEL_VFS_EXECUTION_CALLER,
    .owns_dentry_names=true,.export=&overlay_export,.error=mount_error,.root=root,.open=open_root,
    .lookup_open=lookup_open,.data_file=data_file,.event_backing=event_backing,
    .copy_range_backing=data_file,
    .prepare_access=prepare_access,.copy_up=copy_up,.close_node=close_node,
    .readlink=readlink,.stat=stat_inode,.statfs=statfs,.acl_permission=permission,
    .accessed=accessed,.modified=modified,.set_mode=set_mode,.set_owner=set_owner,.set_times=set_times,.xattr=xattr,
    .create=create,.mkdir=mkdir,.symlink=symlink,.remove_resolved=remove_resolved,
    .create_with_handle=create_with_handle,
    .release_unlinked=release_unlinked,.rename=rename_inode,.link=link_inode,
    .read_directory=read_directory,.sync_filesystem=sync_filesystem,.remount=remount,.unmount=unmount,
    .sync_metadata=sync_metadata,
};

/* The mount topology mutex excludes directory attachment changes. The VFS
 * state lock also stabilizes rename's directory-parent publication. */
static bool same_or_below(const struct kernel_vfs_path *path,const struct kernel_vfs_path *root)
{
    if (!path || !root) return false;
    for (const struct kernel_vfs_dentry *d=path->dentry;d;d=d->parent)
        if (d==root->dentry) return true;
    return false;
}
static bool overlaps(const struct kernel_vfs_path *a,const struct kernel_vfs_path *b)
{ return same_or_below(a,b) || same_or_below(b,a); }

static bool lower_supported(const struct kernel_vfs_path *path)
{
    struct kernel_vfs_instance *instance=path->file.mount->private_data;
    const char *type=instance->ops->type;
    return instance->ops->export && (!strcmp(type,"ext4") || !strcmp(type,"ext3") ||
        !strcmp(type,"ext2") || !strcmp(type,"vfat") || !strcmp(type,"tmpfs"));
}

int kernel_overlay_mount(struct kernel_heap *heap,uint64_t flags,const struct kernel_credentials *creator,
    const struct kernel_overlay_layers *layers,struct kernel_vfs_mount **owner)
{
    struct kernel_vfs_path *up=layers->upper,*work=layers->work;
    if (!layers->count || layers->count>KERNEL_OVERLAY_MAX_LOWER || (!!up!=!!work))
        return -KERNEL_EINVAL;
    for (unsigned i=0;i<layers->count;i++) {
        if (!is_dir(layers->lower[i])) return -KERNEL_ENOTDIR;
        if (!lower_supported(layers->lower[i])) return -KERNEL_EOPNOTSUPP;
    }
    if (up) {
        if (!is_dir(up) || !is_dir(work)) return -KERNEL_ENOTDIR;
        if (work->file.mount!=up->file.mount) return -KERNEL_EINVAL;
        struct kernel_vfs_instance *instance=up->file.mount->private_data;
        if (!instance->ops->exchange_support || !instance->ops->xattr ||
            !instance->ops->mknod || !instance->ops->export)
            return -KERNEL_EOPNOTSUPP;
        if (kernel_vfs_mount_is_readonly(up->file.mount)) return -KERNEL_EROFS;
    }
    struct overlay_mount *m;
    if (kernel_heap_allocate_zeroed(heap,1,sizeof(*m)+layers->count*sizeof(*m->lowers),(void **)&m))
        return -KERNEL_ENOMEM;
    m->lowers=(struct kernel_vfs_path **)(m+1);
    m->lower_count=layers->count;
    m->creator=kernel_credentials_get(creator);
    m->instance.heap=heap;
    m->instance.ops=&overlay_ops;
    m->instance.backend_data=m;
    m->instance.read_only=!up;
    kernel_rwlock_init(&m->instance.reconfiguration,13,(uintptr_t)&m->instance);
    kernel_mutex_init(&m->instance.namespace_lock,14,(uintptr_t)&m->instance);
    kernel_raw_lock_init(&m->instance.error_lock,KERNEL_RAW_RANK_OBJECT);
    m->view.private_data=&m->instance;
    m->view.source_name="overlay";
    m->view.id=kernel_vfs_allocate_mount_id();
    m->view.state=VFS_MOUNT_STATE_LIVE;

    int error=0;
    for (unsigned i=0;i<layers->count;i++) {
        error=kernel_vfs_path_acquire(layers->lower[i]);
        if (error) goto fail;
        m->lowers[i]=layers->lower[i];
        m->instance.namespace_cpu0_backing |= kernel_vfs_namespace_requires_cpu0(layers->lower[i]->file.mount);
    }
    if (up) {
        error=kernel_vfs_path_acquire(up);
        if (error) goto fail;
        m->upper=up;
        m->instance.namespace_cpu0_backing |= kernel_vfs_namespace_requires_cpu0(up->file.mount);
        error=kernel_vfs_path_acquire(work);
        if (error) goto fail;
        m->work=work;
    }
    if (work) {
        LAYER_CREDS(m);
        int empty=directory_empty(&work->file,false);
        if (empty<=0) { error=empty ? empty : -KERNEL_ENOTEMPTY; goto fail; }
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (overlaps(up,work)) error=-KERNEL_EINVAL;
        for (unsigned i=0;i<m->lower_count && !error;i++)
            if (overlaps(m->lowers[i],up) || overlaps(m->lowers[i],work))
                error=-KERNEL_EINVAL;
        for (struct overlay_mount *v=active_overlays;v && !error;v=v->next) {
            if (overlaps(up,v->upper) || overlaps(work,v->work) ||
                overlaps(up,v->work) || overlaps(work,v->upper)) error=-KERNEL_EBUSY;
            for (unsigned i=0;i<m->lower_count && !error;i++)
                if (overlaps(m->lowers[i],v->upper) || overlaps(m->lowers[i],v->work))
                    error=-KERNEL_EBUSY;
            for (unsigned i=0;i<v->lower_count && !error;i++)
                if (overlaps(up,v->lowers[i]) || overlaps(work,v->lowers[i]))
                    error=-KERNEL_EBUSY;
        }
        if (!error) { m->next=active_overlays; active_overlays=m; }
    }
    if (error) goto fail;
    kernel_vfs_mount_initialize(&m->view);
    m->view.read_only=(flags&1U)!=0 || !up;
    *owner=&m->view;
    return 0;
fail:
    put_path(&m->work);
    put_path(&m->upper);
    for (unsigned i=0;i<m->lower_count;i++) put_path(&m->lowers[i]);
    kernel_credentials_put(m->creator);
    kernel_heap_release(heap,m);
    return error;
}
