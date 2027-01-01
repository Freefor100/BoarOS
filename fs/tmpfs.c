#include "vfs_objects.h"
#include "vfs_notify.h"
#include "char_device_internal.h"
#include <kernel/block.h>
#include <kernel/nvme.h>
#include <kernel/tmpfs.h>
#include <kernel/credentials.h>
#include <kernel/hugetlb.h>
#include <kernel/posix_acl.h>
#include <kernel/scheduler.h>
#include <kernel/memory_object.h>
#include <kernel/physical_page.h>
#include <kernel/page.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <kernel/namespace.h>
#include <arch/mmu.h>
#include "../third_party/lwext4/include/misc/tree.h"
#include <string.h>

#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_userns_id_down
#endif

/* Fixed Linux mm/shmem.c BOGO_DIRENT_SIZE: includes . and .. in i_size. */
#define TMPFS_DIRENT_SIZE 20U
#define TMPFS_INODE_SPACE 1024U

RB_HEAD(tmp_name_tree, tmp_entry);
RB_HEAD(tmp_cookie_tree, tmp_entry);
struct tmp_xattr {
    struct tmp_xattr *next;
    size_t name_size,value_size;
    char bytes[];
};
struct tmp_inode {
    RB_ENTRY(tmp_inode) index;
    struct tmp_name_tree names;
    struct tmp_cookie_tree cookies;
    struct tmp_entry *last_cookie;
    uint64_t number, parent, size, rdev;
    uint32_t mode, links, references, uid, gid;
    struct kernel_memory_object *memory;
    char *target;
    uint8_t memfd, initial_seals, attributes, in_backing;
    struct kernel_vfs_timespec atime, mtime, ctime;
    struct tmp_xattr *xattrs, *capability, *access_acl, *default_acl;
    struct kernel_hugetlb_map *hugetlb;
};
struct tmp_entry {
    RB_ENTRY(tmp_entry) name_index;
    RB_ENTRY(tmp_entry) cookie_index;
    struct tmp_inode *inode, *parent;
    uint64_t cookie;
    uint32_t name_length, name_hash;
    char name[];
};
RB_HEAD(tmp_inode_tree, tmp_inode);
struct tmp_mount {
    struct kernel_vfs_mount mount;
    struct kernel_vfs_instance instance;
    struct tmp_inode_tree inodes;
    struct tmp_inode *last_inode;
    struct kernel_raw_lock index_lock;
    struct kernel_memory_budget pages;
    struct kernel_hugetlb_subpool *huge_subpool;
    uint64_t inode_limit, inode_count, next_inode, next_cookie;
};
static int inode_compare(const struct tmp_inode *a, const struct tmp_inode *b)
{ return (a->number > b->number) - (a->number < b->number); }
/* Sort by the cached hash, then exact length and bytes. Enumeration has
 * its own cookie order, so a common prefix costs one hash per lookup. */
static int name_order(uint32_t hash, const char *name, size_t n, const struct tmp_entry *e)
{
    if (hash != e->name_hash) return hash < e->name_hash ? -1 : 1;
    if (n != e->name_length) return n < e->name_length ? -1 : 1;
    return memcmp(name, e->name, n);
}
static int entry_name_compare(const struct tmp_entry *a, const struct tmp_entry *b)
{ return name_order(a->name_hash, a->name, a->name_length, b); }
static int cookie_compare(const struct tmp_entry *a, const struct tmp_entry *b)
{ return (a->cookie > b->cookie) - (a->cookie < b->cookie); }
RB_GENERATE_INTERNAL(tmp_inode_tree, tmp_inode, index, inode_compare, static inline)
RB_GENERATE_INTERNAL(tmp_name_tree, tmp_entry, name_index, entry_name_compare, static inline)
RB_GENERATE_INTERNAL(tmp_cookie_tree, tmp_entry, cookie_index, cookie_compare, static inline)
static const struct kernel_vfs_backend tmp_ops, huge_ops;
int kernel_tmpfs_is_mount(const struct kernel_vfs_mount *mount)
{
    const struct kernel_vfs_instance *instance = mount ? mount->private_data : 0;
    return instance && instance->ops == &tmp_ops;
}
static struct tmp_mount *tm(struct kernel_vfs_instance *i) { return i->backend_data; }
static struct tmp_inode *ti(struct kernel_vfs_node *n) { return n->backend_data; }
static bool huge_mount(const struct tmp_mount *m) { return m->instance.ops == &huge_ops; }
int kernel_tmpfs_check_domain(const struct kernel_vfs_node *node,
    const struct kernel_heap *heap, const struct physical_page_allocator *allocator)
{
    if (!node || !node->instance || node->instance->ops != &tmp_ops ||
        node->instance->heap != heap || !heap || heap->page_allocator != allocator ||
        !node->backend_data || (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG)
        return -KERNEL_EINVAL;
    struct tmp_mount *mount = tm(node->instance);
    struct tmp_inode *inode = node->backend_data;
    if (inode->memory != node->memory || inode->number != node->inode ||
        kernel_memory_object_check_budget_domain(inode->memory, heap, allocator, &mount->pages))
        return -KERNEL_EINVAL;
    return 0;
}
static struct kernel_vfs_timespec now(void)
{
    uint64_t ns = kernel_time_realtime_ns();
    return (struct kernel_vfs_timespec){ns / 1000000000, ns % 1000000000};
}
static void dispose(struct tmp_mount *m, void *p)
{ if (p) kernel_heap_release(m->instance.heap, p); }
static int allocate(struct tmp_mount *m, size_t n, void **out)
{
    enum kernel_heap_status r = kernel_heap_allocate_zeroed(m->instance.heap, 1, n, out);
    return r == KERNEL_HEAP_STATUS_OK ? 0 : r == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
}
static int regular_backing(struct tmp_mount *m, struct tmp_inode *i)
{
    struct kernel_heap *heap=m->instance.heap;
    if (huge_mount(m)) {
        struct kernel_hstate *state=NULL;
        enum kernel_hugetlb_status status=kernel_hstate_get_or_create(heap,heap->page_allocator,
            ARCH_MMU_HUGE_ORDER,&state);
        if (!status) {
            status=kernel_hugetlb_file_create(state,m->huge_subpool,&i->hugetlb);
            kernel_hstate_put(state);
        }
        return status ? -KERNEL_ENOMEM : 0;
    }
    if (kernel_memory_object_create(heap,heap->page_allocator,&i->memory))
        return -KERNEL_ENOMEM;
    kernel_memory_object_set_budget(i->memory,&m->pages);
    return 0;
}

static int allocate_inode(struct tmp_mount *m, uint32_t type, struct tmp_inode **out)
{
    if (type != KERNEL_VFS_S_IFREG || huge_mount(m))
        return allocate(m,sizeof(**out),(void **)out);
    struct kernel_memory_object *object = NULL;
    struct kernel_heap *heap = m->instance.heap;
    void *storage;
    if (kernel_memory_object_create_with_storage(heap,heap->page_allocator,
            &object,sizeof(**out),&storage)) return -KERNEL_ENOMEM;
    kernel_memory_object_set_budget(object,&m->pages);
    *out = storage;
    (*out)->memory = object;
    (*out)->in_backing = 1;
    return 0;
}
static struct tmp_inode *inode(struct tmp_mount *m, uint64_t id)
{
    /* The caller keeps the name, inode or topology stable. Other directories
     * may still rotate the mount's inode tree underneath a lookup. */
    KERNEL_TASK_LOCK_SCOPE(index, &m->index_lock);
    struct tmp_inode key = {.number = id};
    return RB_FIND(tmp_inode_tree, &m->inodes, &key);
}
struct tmp_name_slot {
    struct tmp_entry *parent, **link;
};
static struct tmp_entry *find_entry(struct tmp_inode *parent, const char *name, size_t n,
    uint32_t hash, struct tmp_name_slot *slot)
{
    struct tmp_entry *prev = NULL, **link = &RB_ROOT(&parent->names);
    while (*link) {
        struct tmp_entry *e = *link;
        int order = name_order(hash, name, n, e);
        if (!order) return e;
        prev = e;
        link = order < 0 ? &RB_LEFT(e, name_index) : &RB_RIGHT(e, name_index);
    }
    if (slot) *slot = (struct tmp_name_slot){prev, link};
    return NULL;
}
static struct tmp_entry *entry(struct tmp_inode *parent, const char *name, size_t n)
{ return find_entry(parent, name, n, vfs_name_hash(name, n), NULL); }
static void remove_attribute(struct tmp_mount *m,struct tmp_inode *i,struct tmp_xattr *attr)
{
    struct tmp_xattr **link=&i->xattrs;
    while (*link!=attr) {if (!*link) __builtin_trap();link=&(*link)->next;}
    *link=attr->next;
    if (i->capability==attr) i->capability=NULL;
    if (i->access_acl==attr) __atomic_store_n(&i->access_acl,NULL,__ATOMIC_RELEASE);
    if (i->default_acl==attr) i->default_acl=NULL;
    dispose(m,attr);
}
static int xattr_inode(struct kernel_vfs_node *n,enum kernel_xattr_operation op,
    const char *name,void *value,size_t size,uint32_t flags)
{
    struct tmp_inode *i=ti(n);struct tmp_mount *m=tm(n->instance);
    if (op==KERNEL_XATTR_LIST) {
        size_t length=0;
        for (struct tmp_xattr *a=i->xattrs;a;a=a->next) {
            if (!(flags & KERNEL_XATTR_LIST_TRUSTED) && !strncmp(a->bytes,"trusted.",8)) continue;
            length+=a->name_size;
        }
        if (size && size<length) return -KERNEL_ERANGE;
        char *out=value;
        if (size) for (struct tmp_xattr *a=i->xattrs;a;a=a->next) {
            if (!(flags & KERNEL_XATTR_LIST_TRUSTED) && !strncmp(a->bytes,"trusted.",8)) continue;
            memcpy(out,a->bytes,a->name_size);out+=a->name_size;
        }
        return (int)length;
    }
    struct tmp_xattr *a=i->xattrs;
    while (a && strcmp(a->bytes,name)) a=a->next;
    int acl=!strcmp(name,KERNEL_ACL_ACCESS) || !strcmp(name,KERNEL_ACL_DEFAULT);
    int access_acl=!strcmp(name,KERNEL_ACL_ACCESS);
    if (op==KERNEL_XATTR_GET) {
        if (!a) return -KERNEL_ENODATA;
        if (size && size<a->value_size) return -KERNEL_ERANGE;
        if (size && a->value_size) memcpy(value,a->bytes+a->name_size,a->value_size);
        return (int)a->value_size;
    }
    if (op==KERNEL_XATTR_SET) {
        if (a && (flags & KERNEL_XATTR_CREATE)) return -KERNEL_EEXIST;
        if (!a && (flags & KERNEL_XATTR_REPLACE)) return -KERNEL_ENODATA;
        uint32_t mode=i->mode;
        int extended=access_acl ? kernel_acl_mode(value,size,&mode) : 1;
        if (extended<0) return extended;
        if (access_acl) {
            int allowed=kernel_vfs_chmod_allowed(n->uid,n->gid,&mode);
            if (allowed) return allowed;
            if ((n->file_seals&KERNEL_SEAL_EXEC) && ((mode^i->mode)&0111U)) return -KERNEL_EPERM;
        }
        if (!extended) {
            if (a) remove_attribute(m,i,a);
            i->mode=n->mode=mode;
            struct kernel_vfs_timespec time=now();
            KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);i->ctime=time;
            return 0;
        }
        size_t namesize=strlen(name)+1;struct tmp_xattr *candidate;
        int result=allocate(m,sizeof(*candidate)+namesize+size,(void **)&candidate);
        if (result) return result;
        candidate->name_size=namesize;candidate->value_size=size;
        memcpy(candidate->bytes,name,namesize);
        if (size) memcpy(candidate->bytes+namesize,value,size);
        if (acl && kernel_acl_normalize(candidate->bytes+namesize,size)) __builtin_trap();
        if (a) remove_attribute(m,i,a);
        candidate->next=i->xattrs;i->xattrs=candidate;
        if (!strcmp(name,"security.capability")) i->capability=candidate;
        if (access_acl) __atomic_store_n(&i->access_acl,candidate,__ATOMIC_RELEASE);
        else if (acl) i->default_acl=candidate;
        if (access_acl) i->mode=n->mode=mode;
    } else {
        if (!a && !acl) return -KERNEL_ENODATA;
        if (a) remove_attribute(m,i,a);
    }
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);i->ctime=time;
    return 0;
}
static bool access_cached(struct kernel_vfs_node *n,const struct kernel_credentials *cred,unsigned access)
{
    /* The namespace sequence covers ACL replacement and its mode update.
     * Only test presence here. Reading an ACL requires the inode guard. */
    if (cred->fsuid != n->uid && (n->mode & 0070U) &&
        __atomic_load_n(&ti(n)->access_acl,__ATOMIC_ACQUIRE)) return false;
    return !kernel_vfs_dac_permission(n->mode,n->uid,n->gid,access,cred);
}

static int permission(struct kernel_vfs_node *n,const struct kernel_credentials *cred,unsigned access)
{
    if (cred->fsuid==n->uid || !(n->mode & 0070U))
        return kernel_vfs_dac_permission(n->mode,n->uid,n->gid,access,cred);
    struct tmp_xattr *a=ti(n)->access_acl;
    return a ? kernel_acl_dac_permission(a->bytes+a->name_size,a->value_size,
                         n->mode,n->uid,n->gid,cred,access) :
        kernel_vfs_dac_permission(n->mode,n->uid,n->gid,access,cred);
}
static int exec_metadata(struct kernel_vfs_node *n,struct kernel_vfs_exec_metadata *out)
{
    struct tmp_xattr *a=ti(n)->capability;
    if (!a) return 0;
    if (a->value_size>sizeof(out->filecap)) return -KERNEL_EINVAL;
    memcpy(out->filecap,a->bytes+a->name_size,a->value_size);
    out->filecap_size=a->value_size;out->filecap_present=1;return 0;
}
static void destroy_inode(struct tmp_mount *m, struct tmp_inode *i)
{
    /* A regular tmpfs inode occupies the tail of its memory object. A
     * mapping may keep that allocation live after the last name and handle.
     * A memfd instead embeds its inode in the VFS node. */
    bool separate = !i->memfd && !i->in_backing;
    while (i->xattrs) remove_attribute(m,i,i->xattrs);
    if (i->hugetlb) kernel_hugetlb_map_release(&i->hugetlb);
    if (i->memory) kernel_memory_object_release(&i->memory);
    else dispose(m,i->target);
    if (separate) dispose(m,i);
}
/* One reference belongs to the name index, independent of the number
 * of hard links. Each published or private VFS node owns another. A last
 * close may execute on a different CPU and never edits the name index. */
static inline void inode_get(struct tmp_inode *i)
{
    if (__atomic_fetch_add(&i->references, 1, __ATOMIC_RELAXED) == UINT32_MAX)
        __builtin_trap();
}

static inline void return_inode_charge(struct tmp_mount *m)
{
    if (!__atomic_fetch_sub(&m->inode_count, 1, __ATOMIC_RELAXED)) __builtin_trap();
}

static int charge_inode(struct tmp_mount *m)
{
    uint64_t used=__atomic_load_n(&m->inode_count, __ATOMIC_RELAXED);
    do {
        if (used == UINT64_MAX || (m->inode_limit && used >= m->inode_limit))
            return -KERNEL_ENOSPC;
    } while (!__atomic_compare_exchange_n(&m->inode_count,&used,used+1,1,
                                          __ATOMIC_RELAXED,__ATOMIC_RELAXED));
    return 0;
}

static int next_number(uint64_t *counter, uint64_t *number)
{
    uint64_t n=__atomic_load_n(counter,__ATOMIC_RELAXED);
    do {
        if (n==UINT64_MAX) return -KERNEL_EOVERFLOW;
    } while (!__atomic_compare_exchange_n(counter,&n,n+1,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED));
    *number=n;
    return 0;
}

static void inode_put(struct tmp_mount *m, struct tmp_inode *i)
{
    uint32_t before = __atomic_fetch_sub(&i->references, 1, __ATOMIC_ACQ_REL);
    if (!before) __builtin_trap();
    if (before != 1) return;
    if (!i->memfd) return_inode_charge(m);
    destroy_inode(m, i);
}

/* Namespace writer, or exclusive mount teardown. An unnamed inode can be
 * linked after newer names, so only the monotonic case can append directly. */
static void index_inode(struct tmp_mount *m, struct tmp_inode *i)
{
    KERNEL_TASK_LOCK_SCOPE(index, &m->index_lock);
    if (i->number > m->last_inode->number) {
        RB_SET(i, m->last_inode, index);
        RB_RIGHT(m->last_inode, index) = i;
        m->last_inode = i;
        tmp_inode_tree_RB_INSERT_COLOR(&m->inodes,i);
    } else if (RB_INSERT(tmp_inode_tree, &m->inodes, i)) __builtin_trap();
}

static void unindex_inode(struct tmp_mount *m, struct tmp_inode *i)
{
    {
        KERNEL_TASK_LOCK_SCOPE(index, &m->index_lock);
        if (m->last_inode == i)
            m->last_inode = RB_PREV(tmp_inode_tree, &m->inodes, i);
        if (!RB_EMPTY(&i->names) || !RB_EMPTY(&i->cookies) ||
            RB_REMOVE(tmp_inode_tree, &m->inodes, i) != i) __builtin_trap();
    }
    inode_put(m, i);
}
static int resolve(struct tmp_mount *m, const char *path, struct tmp_inode **out)
{
    if (!path || path[0] != '/') return -KERNEL_EINVAL;
    struct tmp_inode *i = inode(m, 1);
    while (*path == '/') path++;
    while (*path) {
        const char *end = path;
        while (*end && *end != '/') end++;
        if ((i->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
        struct tmp_entry *e = entry(i, path, (size_t)(end - path));
        if (!e) return -KERNEL_ENOENT;
        i = e->inode; path = end;
        while (*path == '/') path++;
    }
    *out = i; return 0;
}

static int allocate_entry(struct tmp_mount *m, struct tmp_inode *parent,
                          const char *name, size_t n, struct tmp_entry **out, struct tmp_name_slot *slot)
{
    uint32_t hash = vfs_name_hash(name, n);
    if (slot && find_entry(parent, name, n, hash, slot)) return -KERNEL_EEXIST;
    uint64_t cookie;
    if (next_number(&m->next_cookie,&cookie)) return -KERNEL_EOVERFLOW;
    int r = allocate(m, sizeof(**out) + n + 1, (void **)out);
    if (r) return r;
    (*out)->parent = parent; (*out)->cookie = cookie;
    (*out)->name_length = n; (*out)->name_hash = hash;
    memcpy((*out)->name, name, n); return 0;
}
static void publish_entry(struct tmp_entry *e, struct tmp_inode *i, const struct tmp_name_slot *slot)
{
    struct tmp_inode *parent = e->parent;
    if (parent->size > UINT64_MAX - TMPFS_DIRENT_SIZE) __builtin_trap();
    parent->size += TMPFS_DIRENT_SIZE;
    e->inode = i;
    /* Create and link retain the namespace writer from the duplicate check.
     * Rename can remove a neighbour before publication and must search anew. */
    if (slot) {
        RB_SET(e, slot->parent, name_index);
        *slot->link = e;
        tmp_name_tree_RB_INSERT_COLOR(&parent->names, e);
    } else if (RB_INSERT(tmp_name_tree, &parent->names, e)) __builtin_trap();
    /* Cookies and inode numbers are monotonic. The rightmost node is the
     * insertion parent even when earlier entries have been removed. */
    RB_SET(e, parent->last_cookie, cookie_index);
    if (parent->last_cookie) RB_RIGHT(parent->last_cookie, cookie_index) = e;
    else RB_ROOT(&parent->cookies) = e;
    parent->last_cookie = e;
    tmp_cookie_tree_RB_INSERT_COLOR(&parent->cookies,e);
}
static void remove_entry(struct tmp_mount *m, struct tmp_entry *e)
{
    struct tmp_inode *parent = e->parent;
    if (parent->last_cookie == e)
        parent->last_cookie = RB_PREV(tmp_cookie_tree, &parent->cookies, e);
    if (parent->size < 3 * TMPFS_DIRENT_SIZE ||
        RB_REMOVE(tmp_name_tree, &parent->names, e) != e ||
        RB_REMOVE(tmp_cookie_tree, &parent->cookies, e) != e) __builtin_trap();
    parent->size -= TMPFS_DIRENT_SIZE;
    dispose(m, e);
}
static int create_in_directory(struct tmp_mount *m, struct tmp_inode *parent, const char *path, uint32_t mode,
                        const char *target, struct tmp_entry **out,uint32_t umask,struct tmp_inode **unnamed)
{
    if (m->instance.read_only) return -KERNEL_EROFS;
    if (m->inode_limit && __atomic_load_n(&m->inode_count, __ATOMIC_RELAXED) >= m->inode_limit) return -KERNEL_ENOSPC;
    struct tmp_inode *i = 0;
    struct tmp_entry *e = 0;
    const char *name; size_t n;
    if (!parent || !parent->links) return -KERNEL_ENOENT;
    if ((parent->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    name = path; n = name ? strlen(name) : 0;
    int r = 0;
    struct tmp_name_slot slot;
    if (name) {
        r = allocate_entry(m, parent, name, n, &e, &slot);
        if (r) return r;
    }
    uint32_t type=mode & KERNEL_VFS_S_IFMT;
    r = allocate_inode(m,type,&i);
    if (r) { dispose(m, e); return r; }
    kernel_vfs_creation_identity(parent->mode,parent->gid,&mode,&i->uid,&i->gid);
    struct tmp_xattr *def=parent->default_acl;
    if (type!=KERNEL_VFS_S_IFLNK && def) {
        const char *names[2]={KERNEL_ACL_ACCESS,KERNEL_ACL_DEFAULT};
        unsigned count=type==KERNEL_VFS_S_IFDIR ? 2U : 1U;
        for (unsigned j=0;j<count && !r;j++) {
            size_t namesize=strlen(names[j])+1;
            struct tmp_xattr *candidate=NULL;
            r=allocate(m,sizeof(*candidate)+namesize+def->value_size,(void **)&candidate);
            if (r) break;
            candidate->name_size=namesize;candidate->value_size=def->value_size;
            memcpy(candidate->bytes,names[j],namesize);
            memcpy(candidate->bytes+namesize,def->bytes+def->name_size,def->value_size);
            int extended=j ? 1 : kernel_acl_create(candidate->bytes+namesize,def->value_size,&mode);
            if (extended<0) {dispose(m,candidate);r=-KERNEL_EIO;break;}
            if (extended) {
                candidate->next=i->xattrs;i->xattrs=candidate;
                if (j) i->default_acl=candidate;else i->access_acl=candidate;
            }
            else dispose(m,candidate);
        }
    } else if (type!=KERNEL_VFS_S_IFLNK) mode &= ~umask;
    i->attributes=parent->attributes&KERNEL_VFS_INODE_NODUMP;
    i->mode = mode; i->parent = parent->number;
    if ((mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) i->size = 2 * TMPFS_DIRENT_SIZE;
    if (!r && type == KERNEL_VFS_S_IFREG && huge_mount(m)) r=regular_backing(m,i);
    if (target && !r) {
        i->size = strlen(target);
        if (i->size + 1 > BOAROS_PAGE_SIZE) r = -KERNEL_ENAMETOOLONG;
        else if (i->size + 1 <= 128) {
            r = allocate(m, i->size + 1, (void **)&i->target);
            if (!r) memcpy(i->target, target, i->size + 1);
        } else {
            enum kernel_memory_object_status status = kernel_memory_object_create(
                m->instance.heap, m->instance.heap->page_allocator, &i->memory);
            if (status != KERNEL_MEMORY_OBJECT_OK) r = -KERNEL_ENOMEM;
            else {
                kernel_memory_object_set_budget(i->memory, &m->pages);
                uint64_t address; int created;
                status = kernel_memory_object_get_page(i->memory, 0, &address, &created);
                if (status != KERNEL_MEMORY_OBJECT_OK)
                    r = status == KERNEL_MEMORY_OBJECT_NO_SPACE ? -KERNEL_ENOSPC : -KERNEL_ENOMEM;
                else {
                    void *bytes;
                    if (physical_page_resolve(m->instance.heap->page_allocator, address, &bytes) != PHYSICAL_PAGE_STATUS_OK)
                        __builtin_trap();
                    i->target = bytes;
                    memcpy(i->target, target, i->size + 1);
                    (void)physical_page_release(m->instance.heap->page_allocator, address);
                }
            }
        }
    }
    if (!r) r=next_number(&m->next_inode,&i->number);
    if (!r) r=charge_inode(m);
    if (r) {
        destroy_inode(m,i);
        dispose(m, e);
        return r;
    }
    i->links = unnamed ? 0 : (mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? 2 : 1;
    i->atime = i->mtime = i->ctime = now();
    i->references = 1;
    if (unnamed) *unnamed = i;
    else {
        index_inode(m, i);
        publish_entry(e, i, &slot);
    }
    if ((mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) parent->links++;
    if (e) parent->mtime = parent->ctime = i->ctime;
    if (out) *out = e;
    return 0;
}
static int create_child(struct tmp_mount *m, uint64_t parent_inode, const char *path, uint32_t mode,
                        const char *target, struct tmp_entry **out,uint32_t umask,struct tmp_inode **unnamed)
{
    return create_in_directory(m,inode(m,parent_inode),path,mode,target,out,umask,unnamed);
}
static int error(struct kernel_vfs_instance *instance) { (void)instance; return 0; }
static int root(struct kernel_vfs_instance *instance, uint64_t *id, uint32_t *mode)
{ *id = 1; *mode = inode(tm(instance), 1)->mode; return 0; }
static int lookup_child(struct tmp_inode *p, const char *name, size_t n,
                        uint64_t *id, uint32_t *mode)
{
    if (!p) return -KERNEL_ENOENT;
    if ((p->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    struct tmp_entry *e = entry(p, name, n);
    if (!e) return -KERNEL_ENOENT;
    *id = e->inode->number; if (mode) *mode = e->inode->mode; return 0;
}
static int lookup(struct kernel_vfs_instance *instance, uint64_t parent, const char *name,
                   size_t n, uint64_t *id, uint32_t *mode)
{ return lookup_child(inode(tm(instance),parent),name,n,id,mode); }
static int lookup_node(struct kernel_vfs_node *parent, const char *name,
                       size_t n, uint64_t *id, uint32_t *mode, bool *cached)
{ (void)cached;return lookup_child(ti(parent),name,n,id,mode); }
static void bind_inode(struct tmp_inode *i, struct kernel_vfs_node *n)
{
    n->inode = i->number; n->mode = i->mode; n->uid=i->uid; n->gid=i->gid; n->size = i->size; n->max_size = INT64_MAX;
    n->attributes=i->attributes;
    n->backend_data=i; n->memory=i->memory; n->hugetlb=i->hugetlb; inode_get(i);
    n->memfd=i->memfd; n->unlinked=i->memfd;
    n->file_seals=i->memfd ? i->initial_seals : KERNEL_SEAL_SEAL;
}
static int open_known_inode(struct kernel_vfs_mount *mount,struct tmp_mount *m,
    struct tmp_inode *i,struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *n = NULL;
    int error = allocate(m, sizeof(*n), (void **)&n);
    if (error) return error;
    bind_inode(i, n);
    return kernel_vfs_publish_node(mount, n, file, 0);
}
static int open_inode(struct kernel_vfs_mount *mount, const char *path, uint64_t id,
                       uint32_t mode, struct kernel_vfs_file *file)
{
    (void)mode;
    struct tmp_mount *m = tm(mount->private_data); struct tmp_inode *i = 0;
    int r = id ? 0 : resolve(m, path, &i);
    if (id) i = inode(m, id);
    if (r || !i) return r ? r : -KERNEL_ENOENT;
    return open_known_inode(mount,m,i,file);
}
static void tmp_handle_filesystem(struct kernel_vfs_instance *instance, unsigned char identity[16])
{
    memset(identity, 0, 16);
    memcpy(identity, &instance->device_id, sizeof(instance->device_id));
}

static uint32_t tmp_handle_generation(struct kernel_vfs_node *node)
{
    (void)node;
    /* Inode numbers increase monotonically within this tmpfs instance. */
    return 0;
}

static int tmp_handle_open(struct kernel_vfs_mount *mount, const struct kernel_vfs_handle *handle,
    struct kernel_vfs_file *file)
{
    struct tmp_inode *object = inode(tm(mount->private_data), handle->inode);
    if (!object || !object->links || handle->generation) return -KERNEL_ESTALE;
    return open_known_inode(mount, tm(mount->private_data), object, file);
}

static const struct kernel_vfs_export_ops tmp_export = {
    .type = KERNEL_VFS_HANDLE_TMPFS,
    .filesystem = tmp_handle_filesystem,
    .generation = tmp_handle_generation,
    .open = tmp_handle_open,
};

static int close_node(struct kernel_vfs_node *n)
{
    struct tmp_mount *m = tm(n->instance); struct tmp_inode *i = ti(n);
    inode_put(m, i);
    return 0;
}
static int create(struct kernel_vfs_mount *mount, struct kernel_vfs_node *parent, const char *path, uint32_t mode,
                   struct kernel_vfs_file *file,uint32_t umask)
{
    struct tmp_mount *m = tm(mount->private_data); struct tmp_entry *e;
    uint32_t type=mode & KERNEL_VFS_S_IFMT;
    if (!type) type=KERNEL_VFS_S_IFREG;
    if (type!=KERNEL_VFS_S_IFREG && type!=KERNEL_VFS_S_IFSOCK) return -KERNEL_ENOTSUP;
    int r = create_in_directory(m, ti(parent), path, type | (mode & 07777), 0, &e,umask,NULL);
    if (r) return r;
    struct tmp_inode *i = e->inode;
    r = open_known_inode(mount, m, i, file);
    if (r) {
        remove_entry(m, e); i->links = 0; unindex_inode(m, i);
    }
    return r;
}
static int tmpfile_inode(struct kernel_vfs_mount *mount,uint64_t parent,uint32_t mode,
    struct kernel_vfs_file *file,uint32_t umask)
{
    struct tmp_mount *m=tm(mount->private_data);
    struct tmp_inode *i=NULL;
    int result=create_child(m,parent,NULL,mode,NULL,NULL,umask,&i);
    if (result) return result;
    result=open_known_inode(mount,m,i,file);
    inode_put(m, i);
    return result;
}
static int mkdir(struct kernel_vfs_mount *mount, uint64_t parent_inode, const char *path, uint32_t mode,uint32_t umask)
{ return create_child(tm(mount->private_data), parent_inode, path, KERNEL_VFS_S_IFDIR | (mode & 07777), 0, 0,umask,NULL); }
static int symlink(struct kernel_vfs_instance *instance, uint64_t parent_inode, const char *target, const char *path)
{ return create_child(tm(instance), parent_inode, path, KERNEL_VFS_S_IFLNK | 0777, target, 0,0,NULL); }
static int mknod_node(struct kernel_vfs_instance *instance, uint64_t parent_inode, const char *path,
    uint32_t type, uint32_t mode, uint32_t device,uint32_t umask)
{
    if (type != KERNEL_VFS_S_IFREG && type != KERNEL_VFS_S_IFIFO &&
        type != KERNEL_VFS_S_IFCHR && type != KERNEL_VFS_S_IFBLK &&
        type != KERNEL_VFS_S_IFSOCK) return -KERNEL_ENOTSUP;
    struct tmp_entry *created = 0;
    int result = create_child(tm(instance), parent_inode, path, type | (mode & 07777), 0, &created,umask,NULL);
    if (!result && (type == KERNEL_VFS_S_IFCHR || type == KERNEL_VFS_S_IFBLK))
        created->inode->rdev = device;
    return result;
}
static int create_with_handle(struct kernel_vfs_mount *mount, uint64_t parent, const char *name,
    uint32_t mode, uint32_t device, const char *target, uint32_t umask,
    struct kernel_vfs_handle *handle)
{
    uint32_t type = mode & KERNEL_VFS_S_IFMT;
    if (type != KERNEL_VFS_S_IFREG && type != KERNEL_VFS_S_IFDIR &&
        type != KERNEL_VFS_S_IFIFO && type != KERNEL_VFS_S_IFCHR &&
        type != KERNEL_VFS_S_IFBLK && type != KERNEL_VFS_S_IFSOCK &&
        type != KERNEL_VFS_S_IFLNK) return -KERNEL_ENOTSUP;
    struct tmp_entry *created = NULL;
    int result = create_child(tm(mount->private_data), parent, name, mode, target,
                              &created, umask, NULL);
    if (!result) {
        if (type == KERNEL_VFS_S_IFCHR || type == KERNEL_VFS_S_IFBLK)
            created->inode->rdev = device;
        *handle = (struct kernel_vfs_handle){.inode = created->inode->number};
        tmp_handle_filesystem(mount->private_data, handle->filesystem);
    }
    return result;
}
static const char *cached_link(struct kernel_vfs_node *n, size_t *length)
{
    const struct tmp_inode *i = ti(n);
    *length = i->size;
    return i->target;
}
static int readlink(struct kernel_vfs_node *n, char *buffer, size_t size, size_t *count)
{
    size_t length;
    const char *target = cached_link(n, &length);
    if (!target) return -KERNEL_EINVAL;
    *count = length < size ? length : size;
    memcpy(buffer, target, *count); return 0;
}
static int empty(struct tmp_inode *i) { return RB_EMPTY(&i->names); }
static void unlink_inode(struct tmp_mount *m, struct tmp_inode *i, struct kernel_vfs_timespec when)
{
    if (!i->links) __builtin_trap();
    if ((i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) i->links = 0;
    else {
        if (i->links > 1 && !huge_mount(m)) {
            return_inode_charge(m);
        }
        i->links--;
    }
    i->ctime = when;
    if (!i->links) {
        KERNEL_IRQ_LOCK_SCOPE(vfs_state, &kernel_vfs_state_lock);
        struct kernel_vfs_node *node = kernel_vfs_node_find(&m->instance, i->number);
        if (node) node->unlinked = 1;
    }
    if (!i->links) unindex_inode(m, i);
}
static int remove_path(struct kernel_vfs_mount *mount, uint64_t parent_inode, const char *path, int directory)
{
    struct tmp_mount *m = tm(mount->private_data); struct tmp_inode *parent;
    const char *name; size_t n;
    parent = inode(m, parent_inode);
    if (!parent || !parent->links) return -KERNEL_ENOENT;
    name = path; n = strlen(name);
    struct tmp_entry *e = entry(parent, name, n); if (!e) return -KERNEL_ENOENT;
    struct tmp_inode *i = e->inode;
    int isdir = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    if (directory != isdir) return directory ? -KERNEL_ENOTDIR : -KERNEL_EISDIR;
    if (isdir && !empty(i)) return -KERNEL_ENOTEMPTY;
    remove_entry(m, e); if (isdir) parent->links--;
    parent->ctime = parent->mtime = now();
    unlink_inode(m, i, parent->ctime);
    return 0;
}
static int unlink_file(struct kernel_vfs_mount *m, uint64_t parent_inode, const char *p) { return remove_path(m,parent_inode,p,0); }
static int rmdir(struct kernel_vfs_mount *m, uint64_t parent_inode, const char *p) { return remove_path(m,parent_inode,p,1); }
static void release_unlinked(struct kernel_vfs_node *n)
{
    KERNEL_LOCK_SCOPE(guard);
    kernel_vfs_node_lock(n, &guard, 1);
    if (n->unlinked && !n->open_files && !n->exec_users) n->retired = 1;
}
static int link_common(struct kernel_vfs_instance *instance, struct tmp_inode *i, uint64_t parent, const char *name,int temporary)
{
    struct tmp_mount *m = tm(instance); struct tmp_inode *p = inode(m,parent);
    if (!i || !p || !p->links || (!i->links && !temporary)) return -KERNEL_ENOENT;
    if (temporary && i->links) return -KERNEL_EINVAL;
    if ((i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) return -KERNEL_EPERM;
    if (i->links == UINT32_MAX) return -KERNEL_EMLINK;
    bool charge_link=!temporary && !huge_mount(m);
    if (charge_link && m->inode_limit && __atomic_load_n(&m->inode_count, __ATOMIC_RELAXED) >= m->inode_limit) return -KERNEL_ENOSPC;
    size_t n = strlen(name);
    struct tmp_name_slot slot;
    struct tmp_entry *e = 0; int r = allocate_entry(m,p,name,n,&e,&slot); if(r) return r;
    if (temporary) {
        inode_get(i);
        index_inode(m, i);
    }
    if (charge_link && (r=charge_inode(m))) { dispose(m,e); return r; }
    publish_entry(e,i,&slot);
    i->links++;
    i->ctime = p->ctime = p->mtime = now();
    return 0;
}
static int link_inode(struct kernel_vfs_instance *instance,uint64_t source,uint64_t parent,const char *name)
{ return link_common(instance,inode(tm(instance),source),parent,name,0); }
static int link_tmpfile(struct kernel_vfs_node *node,uint64_t parent,const char *name)
{ return link_common(node->instance,ti(node),parent,name,1); }

static int check_directory_move(struct tmp_mount *m, struct tmp_inode *moving, struct tmp_inode *parent)
{
    for (;;) {
        if (parent == moving) return -KERNEL_EINVAL;
        if (parent->number == 1) return 0;
        parent = inode(m, parent->parent);
        if (!parent) __builtin_trap();
    }
}

static int rename_inode(struct kernel_vfs_instance *instance, uint64_t old_parent, const char *old_name,
                          uint64_t new_parent, const char *new_name, unsigned flags,
                          struct kernel_vfs_rename_result *result)
{
    struct tmp_mount *m = tm(instance);
    struct tmp_inode *op = inode(m, old_parent), *np = inode(m, new_parent);
    if (!np || !op) return -KERNEL_ENOENT;
    struct tmp_entry *old = entry(op,old_name,strlen(old_name));
    size_t new_length = strlen(new_name);
    struct tmp_entry *dest = entry(np,new_name,new_length);
    if (!old) return -KERNEL_ENOENT;
    if (dest && (flags & 1)) return -KERNEL_EEXIST;
    if (dest && dest->inode == old->inode) return 0;
    struct tmp_inode *i = old->inode;
    int dir = (i->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    if (flags & 2U) {
        if (!dest) return -KERNEL_ENOENT;
        struct tmp_inode *other = dest->inode;
        int other_dir = (other->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
        int error = dir ? check_directory_move(m, i, np) : 0;
        if (!error && other_dir) error = check_directory_move(m, other, op);
        if (error) return error;
        if (op != np && dir != other_dir && (dir ? np : op)->links == UINT32_MAX)
            return -KERNEL_EMLINK;
        old->inode = other;
        dest->inode = i;
        if (op != np) {
            if (dir) i->parent = new_parent;
            if (other_dir) other->parent = old_parent;
            op->links = op->links - dir + other_dir;
            np->links = np->links - other_dir + dir;
        }
        struct kernel_vfs_timespec time = now();
        i->ctime = other->ctime = op->mtime = op->ctime = np->mtime = np->ctime = time;
        result->changed = 1;
        return 0;
    }
    if (dest) {
        int dd = (dest->inode->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
        if (dir != dd) return dir ? -KERNEL_ENOTDIR : -KERNEL_EISDIR;
        if (dd && !empty(dest->inode)) return -KERNEL_ENOTEMPTY;
    }
    if (dir) {
        int error = check_directory_move(m, i, np);
        if (error) return error;
    }
    struct tmp_entry *replacement = 0;
    /* 先预留新名字，之后的目录项与 link count 提交不再分配。 */
    int r = allocate_entry(m,np,new_name,new_length,&replacement,NULL);
    if(r) return r;
    struct tmp_inode *marker=NULL;
    if (flags & KERNEL_VFS_LAYER_WHITEOUT) {
        /* Charge and initialize the marker before removing either name.
         * The old entry itself becomes the marker's link. */
        r=create_in_directory(m,op,NULL,KERNEL_VFS_S_IFCHR,NULL,NULL,0,&marker);
        if (r) { dispose(m,replacement); return r; }
        marker->links=1;
        index_inode(m, marker);
    }
    struct kernel_vfs_timespec when=now();
    if(dest) {
        struct tmp_inode *di=dest->inode;
        result->replaced_inode=di->number;
        result->replaced_last_link=dir || di->links==1;
        remove_entry(m,dest); if(dir) np->links--; unlink_inode(m,di,when);
    }
    if (marker) old->inode=marker;
    else remove_entry(m,old);
    publish_entry(replacement,i,NULL);
    if(dir && op!=np) { op->links--; np->links++; i->parent=new_parent; }
    i->ctime=op->mtime=op->ctime=np->mtime=np->ctime=when; result->changed=1;
    return 0;
}
static int get_flags(struct kernel_vfs_node *node,uint32_t *flags)
{
    *flags=ti(node)->attributes;
    return 0;
}
static int set_flags(struct kernel_vfs_node *node,uint32_t flags)
{
    struct tmp_inode *i=ti(node);
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&node->io_lock.metadata);
    i->attributes=flags;
    i->ctime=time;
    __atomic_store_n(&node->attributes,flags,__ATOMIC_RELEASE);
    return 0;
}
static int stat_inode(const struct kernel_vfs_file *f, struct kernel_vfs_stat *s)
{
    struct kernel_vfs_node *n=f->private_data; struct tmp_inode *i=ti(n);
    uint64_t pages=i->hugetlb ? kernel_hugetlb_map_resident_pages(i->hugetlb) : 0;
    uint64_t block_size=huge_mount(tm(n->instance)) ? ARCH_MMU_HUGE_SIZE : BOAROS_PAGE_SIZE;
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    if (i->memory) pages=kernel_memory_object_resident_pages(i->memory);
    *s=(struct kernel_vfs_stat){.dev=n->instance->backend_mount.id,.ino=i->number,.mode=i->mode,.nlink=i->links,.uid=i->uid,.gid=i->gid,.rdev=i->rdev,
        .size=i->size,.blksize=block_size,.attributes=i->attributes,.attributes_mask=KERNEL_VFS_INODE_ATTRIBUTES,
        .blocks=pages*(BOAROS_PAGE_SIZE/512),
        .atime=i->atime,.mtime=i->mtime,.ctime=i->ctime}; return 0;
}
static int statfs(struct kernel_vfs_mount *mount, struct kernel_vfs_statfs *s)
{
    struct tmp_mount *m=tm(mount->private_data);
    *s=(struct kernel_vfs_statfs){.type=0x01021994,.block_size=BOAROS_PAGE_SIZE,.blocks=m->pages.limit,
        .free_blocks=m->pages.limit ? m->pages.limit-__atomic_load_n(&m->pages.used, __ATOMIC_ACQUIRE) : 0,
        .available_blocks=m->pages.limit ? m->pages.limit-__atomic_load_n(&m->pages.used, __ATOMIC_ACQUIRE) : 0,
        .inodes=m->inode_limit,.free_inodes=m->inode_limit ? m->inode_limit-__atomic_load_n(&m->inode_count, __ATOMIC_RELAXED) : 0,
        .fsid=m->instance.backend_mount.id,.name_length=255,.flags=m->instance.read_only ? 1 : 0}; return 0;
}
static int huge_statfs(struct kernel_vfs_mount *mount, struct kernel_vfs_statfs *s)
{
    struct tmp_mount *m=tm(mount->private_data);
    uint64_t blocks,available;
    kernel_hugetlb_subpool_capacity(m->huge_subpool,&blocks,&available);
    *s=(struct kernel_vfs_statfs){.type=0x958458f6,.block_size=ARCH_MMU_HUGE_SIZE,
        .blocks=blocks,.free_blocks=available,.available_blocks=available,
        .inodes=m->inode_limit,.free_inodes=m->inode_limit ? m->inode_limit-__atomic_load_n(&m->inode_count, __ATOMIC_RELAXED) : 0,
        .fsid=m->instance.device_id,.name_length=255,.flags=m->instance.read_only ? 1 : 0};
    return 0;
}
static int read_directory(struct kernel_vfs_file *file, struct kernel_vfs_dir_batch *batch)
{
    struct tmp_inode *directory = ti(file->private_data);
    if ((directory->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    while (batch->position < 2) {
        uint64_t position = batch->position;
        if (kernel_vfs_dir_emit(batch, position + 1,
            position ? directory->parent : directory->number, KERNEL_VFS_DT_DIR,
            position ? ".." : ".", position ? 2 : 1) != 1) return 1;
    }
    struct tmp_entry key = {.cookie = batch->position};
    struct tmp_entry *entry = RB_NFIND(tmp_cookie_tree, &directory->cookies, &key);
    for (; entry; entry = RB_NEXT(tmp_cookie_tree, &directory->cookies, entry)) {
        if (kernel_vfs_dir_emit(batch, entry->cookie + 1, entry->inode->number,
            (entry->inode->mode & KERNEL_VFS_S_IFMT) >> 12,
            entry->name, entry->name_length) != 1) return 1;
    }
    return 0;
}

static int truncate_inode(struct kernel_vfs_node *n,uint64_t size,uint64_t *actual,int *changed)
{
    struct tmp_inode *i=ti(n);
    /* Growth retains KEEP_SIZE reservations beyond the new EOF. */
    if (i->hugetlb) kernel_hugetlb_file_remove(i->hugetlb,size/ARCH_MMU_HUGE_SIZE,UINT64_MAX);
    else if (size<=i->size) kernel_memory_object_truncate(i->memory,size);
    if (i->capability) remove_attribute(tm(n->instance),i,i->capability);
    uint32_t mode = kernel_vfs_write_mode(n->mode, n->gid);
    if (n->mode != mode) {
        vfs_seq_write_begin(&n->attr_seq);
        i->mode = n->mode = mode;
        vfs_seq_write_end(&n->attr_seq);
    }
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->size=size; i->ctime=i->mtime=time; *actual=size; *changed=1; return 0;
}

void kernel_vfs_hugetlb_grow(struct kernel_vfs_node *node, uint64_t size)
{
    struct tmp_inode *i=ti(node);
    KERNEL_RAW_SCOPE(metadata,&node->io_lock.metadata);
    i->size=size;
    __atomic_store_n(&node->size,size,__ATOMIC_RELEASE);
}

static void huge_zero_partial(struct kernel_vfs_node *n,uint64_t offset,uint64_t end)
{
    uint64_t physical;
    if (kernel_hugetlb_file_find_page(n->hugetlb,offset/ARCH_MMU_HUGE_SIZE,&physical))
        return;
    struct physical_page_allocator *allocator=n->instance->heap->page_allocator;
    void *bytes;
    if (physical_page_map_owned(allocator,physical,&bytes)) __builtin_trap();
    memset((unsigned char *)bytes+(offset&(ARCH_MMU_HUGE_SIZE-1)),0,end-offset);
    if (physical_page_release_order(allocator,physical,ARCH_MMU_HUGE_ORDER)) __builtin_trap();
}

static int huge_fallocate(struct kernel_vfs_node *n,unsigned mode,uint64_t offset,
    uint64_t length,uint64_t *actual,int *changed)
{
    struct tmp_inode *i=ti(n);
    *actual=i->size; *changed=0;
    uint64_t end=offset+length;
    const uint64_t mask=ARCH_MMU_HUGE_SIZE-1;
    if (mode == (KERNEL_VFS_FALLOC_KEEP_SIZE | KERNEL_VFS_FALLOC_PUNCH_HOLE)) {
        uint64_t first_full=(offset+mask)&~mask, end_full=end&~mask;
        if (offset<first_full) huge_zero_partial(n,offset,end<first_full?end:first_full);
        if (end_full>=first_full && end_full<end) huge_zero_partial(n,end_full,end);
        if (first_full<end_full)
            kernel_hugetlb_file_punch(n->hugetlb,first_full/ARCH_MMU_HUGE_SIZE,end_full/ARCH_MMU_HUGE_SIZE);
        return 0;
    } else if (!mode || mode==KERNEL_VFS_FALLOC_KEEP_SIZE) {
        struct physical_page_allocator *allocator=n->instance->heap->page_allocator;
        for (uint64_t index=offset/ARCH_MMU_HUGE_SIZE;index<(end+mask)/ARCH_MMU_HUGE_SIZE;index++) {
            struct kernel_hugetlb_claim claim={0};
            enum kernel_hugetlb_status status=kernel_hugetlb_fault_begin(n->hugetlb,index,0,&claim);
            if (status) return status==KERNEL_HUGETLB_BUS ? -KERNEL_ENOSPC :
                status==KERNEL_HUGETLB_BUSY ? -KERNEL_EAGAIN : -KERNEL_ENOMEM;
            uint64_t physical=claim.physical_address;
            kernel_hugetlb_fault_finish(&claim,1);
            if (physical_page_release_order(allocator,physical,ARCH_MMU_HUGE_ORDER)) __builtin_trap();
        }
    } else return -KERNEL_EOPNOTSUPP;

    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    if (!mode && end>i->size) i->size=end;
    i->ctime=time;
    *actual=i->size; *changed=1;
    return 0;
}
static int fallocate_inode(struct kernel_vfs_node *n,unsigned mode,uint64_t offset,
    uint64_t length,uint64_t *actual,int *changed)
{
    struct tmp_inode *i=ti(n);
    *actual=i->size; *changed=0;
    uint64_t end=offset+length;
    if (mode == (KERNEL_VFS_FALLOC_KEEP_SIZE | KERNEL_VFS_FALLOC_PUNCH_HOLE)) {
        /* KEEP_SIZE reservations can also lie beyond EOF. */
        kernel_memory_object_punch(i->memory,offset,end);
    } else if (!mode || mode==KERNEL_VFS_FALLOC_KEEP_SIZE) {
        enum kernel_memory_object_status status=kernel_memory_object_preallocate(i->memory,
            offset>>BOAROS_PAGE_SHIFT,((end-1)>>BOAROS_PAGE_SHIFT)+1);
        if (status) return status==KERNEL_MEMORY_OBJECT_NO_SPACE ? -KERNEL_ENOSPC :
            status==KERNEL_MEMORY_OBJECT_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        if (!mode && end>i->size) i->size=end;
    } else return -KERNEL_EOPNOTSUPP;
    *actual=i->size;
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->ctime=i->mtime=time; *changed=1;
    return 0;
}
static int pread_inode(struct kernel_vfs_node *n,uint64_t offset,void *buffer,size_t size,size_t *read)
{
    struct tmp_mount *m=tm(n->instance); struct tmp_inode *i=ti(n); *read=0;
    while(*read<size && offset<i->size) {
        uint64_t address; size_t start=offset & BOAROS_PAGE_MASK;
        size_t count=BOAROS_PAGE_SIZE-start;
        if(count>size-*read) count=size-*read;
        if(count>i->size-offset) count=i->size-offset;
        enum kernel_memory_object_status r=kernel_memory_object_find_page(i->memory,offset>>BOAROS_PAGE_SHIFT,&address);
        if(r==KERNEL_MEMORY_OBJECT_NOT_FOUND) memset((char *)buffer+*read,0,count);
        else if(r==KERNEL_MEMORY_OBJECT_OK) {
            void *p; if(physical_page_resolve(m->instance.heap->page_allocator,address,&p)!=PHYSICAL_PAGE_STATUS_OK) __builtin_trap();
            memcpy((char *)buffer+*read,(char *)p+start,count);
            (void)physical_page_release(m->instance.heap->page_allocator,address);
        } else return -KERNEL_EIO;
        *read+=count; offset+=count;
    }
    return 0;
}
static int huge_pread(struct kernel_vfs_node *n,uint64_t offset,void *buffer,size_t size,size_t *read)
{
    struct tmp_inode *i=ti(n);
    struct physical_page_allocator *allocator=n->instance->heap->page_allocator;
    *read=0;
    while (*read<size && offset<i->size) {
        uint64_t physical;
        size_t within=offset&(ARCH_MMU_HUGE_SIZE-1), chunk=ARCH_MMU_HUGE_SIZE-within;
        if (chunk>size-*read) chunk=size-*read;
        if (chunk>i->size-offset) chunk=i->size-offset;
        enum kernel_hugetlb_status status=kernel_hugetlb_file_find_page(i->hugetlb,
            offset/ARCH_MMU_HUGE_SIZE,&physical);
        if (status==KERNEL_HUGETLB_NOT_FOUND) memset((unsigned char *)buffer+*read,0,chunk);
        else if (!status) {
            void *bytes;
            if (physical_page_map_owned(allocator,physical,&bytes)) __builtin_trap();
            memcpy((unsigned char *)buffer+*read,(unsigned char *)bytes+within,chunk);
            if (physical_page_release_order(allocator,physical,ARCH_MMU_HUGE_ORDER)) __builtin_trap();
        } else return -KERNEL_EIO;
        *read+=chunk; offset+=chunk;
    }
    return 0;
}
static void memory_written(struct kernel_vfs_node *n,uint64_t end)
{
    struct tmp_inode *i=ti(n);
    if(end>i->size) i->size=end;
    n->size=i->size;
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->ctime=i->mtime=time;
}
static int set_times(struct kernel_vfs_file *f,const struct kernel_vfs_timespec t[2])
{
    if (t) for (unsigned j = 0; j < 2; j++)
        if (t[j].nanoseconds != KERNEL_VFS_UTIME_NOW && t[j].nanoseconds != KERNEL_VFS_UTIME_OMIT &&
            (t[j].nanoseconds < 0 || t[j].nanoseconds >= 1000000000)) return -KERNEL_EINVAL;
    if (t && t[0].nanoseconds == KERNEL_VFS_UTIME_OMIT && t[1].nanoseconds == KERNEL_VFS_UTIME_OMIT) return 0;
    struct kernel_vfs_node *n = f->private_data;
    KERNEL_LOCK_SCOPE(guard);
    kernel_vfs_node_lock(n, &guard, 1);
    if (n->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_inode_times_allowed(n,t); if (allowed) return allowed;
    struct tmp_inode *i = ti(n); struct kernel_vfs_timespec time = now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    if (!t || t[0].nanoseconds != KERNEL_VFS_UTIME_OMIT)
        i->atime = !t || t[0].nanoseconds == KERNEL_VFS_UTIME_NOW ? time : t[0];
    if (!t || t[1].nanoseconds != KERNEL_VFS_UTIME_OMIT)
        i->mtime = !t || t[1].nanoseconds == KERNEL_VFS_UTIME_NOW ? time : t[1];
    i->ctime = time;
    return 0;
}
static int set_mode(struct kernel_vfs_file *f,uint32_t mode)
{
    struct kernel_vfs_node *n = f->private_data;
    KERNEL_LOCK_SCOPE(guard);
    kernel_vfs_node_lock(n, &guard, 1);
    if (n->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_chmod_allowed(n->uid,n->gid,&mode); if (allowed) return allowed;
    struct tmp_inode *i = ti(n);
    if ((n->file_seals&KERNEL_SEAL_EXEC) && ((mode^i->mode)&0111U)) return -KERNEL_EPERM;
    if (i->access_acl) {
        struct tmp_xattr *a=i->access_acl;
        int result=kernel_acl_chmod(a->bytes+a->name_size,a->value_size,mode);
        if (result) return -KERNEL_EIO;
    }
    i->mode = (i->mode & KERNEL_VFS_S_IFMT) | (mode & 07777);
    n->mode = f->mode = i->mode;
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->ctime = time;
    return 0;
}
static int set_owner(struct kernel_vfs_file *f, uint32_t uid, uint32_t gid)
{
    struct kernel_vfs_node *n = f->private_data;
    KERNEL_LOCK_SCOPE(guard);
    kernel_vfs_node_lock(n, &guard, 1);
    if (n->instance->read_only) return -KERNEL_EROFS;
    int allowed=kernel_vfs_chown_allowed(n->uid,n->gid,n->mode,uid,gid); if (allowed) return allowed;
    struct tmp_inode *i = ti(n);
    if (uid != UINT32_MAX) i->uid = uid;
    if (gid != UINT32_MAX) i->gid = gid;
    if (i->capability && (i->mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR)
        remove_attribute(tm(n->instance),i,i->capability);
    i->mode = kernel_vfs_chown_mode(i->mode,n->gid,i->gid);
    n->mode = f->mode = i->mode; n->uid=i->uid; n->gid=i->gid;
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->ctime = time;
    return 0;
}
static int time_not_after(struct kernel_vfs_timespec a, struct kernel_vfs_timespec b)
{
    return a.seconds < b.seconds || (a.seconds == b.seconds && a.nanoseconds <= b.nanoseconds);
}
static int access_time_changed(const struct tmp_inode *i, unsigned policy)
{
    return (policy & VFS_ATIME_STRICT) || time_not_after(i->atime,i->mtime) ||
        time_not_after(i->atime,i->ctime);
}
static int access_time_expired(const struct tmp_inode *i, struct kernel_vfs_timespec t)
{
    return t.seconds >= i->atime.seconds && (uint64_t)t.seconds - (uint64_t)i->atime.seconds >= 86400;
}
static void accessed(struct kernel_vfs_file *f)
{
    struct kernel_vfs_node *n=f->private_data;
    struct tmp_inode *i=ti(n);
#if BOAROS_MAX_CPUS == 1
    /* In a single nonblocking section, an idle remount writer cannot
     * intervene between checking the mount policy and storing atime. */
    {
        KERNEL_IRQ_LOCK_SCOPE(metadata,&n->io_lock.metadata);
        if (f->write_lease || !kernel_rwlock_busy_locked(&n->instance->reconfiguration,0)) {
            if (!kernel_vfs_file_atime_enabled(f)) return;
            struct kernel_vfs_timespec t=now();
            if (access_time_changed(i,f->mount->atime_policy) || access_time_expired(i,t))
                i->atime=t;
            return;
        }
    }
#endif
    /* If the file changed since the last access, only the timestamp after
     * mount write admission matters. Otherwise check the daily refresh. */
    {
        KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
        if (!access_time_changed(i,f->mount->atime_policy) && !access_time_expired(i,now())) return;
    }
    KERNEL_LOCK_SCOPE(mutation);
    if (!f->write_lease) kernel_vfs_mutation_lock(f->mount,&mutation);
    if (!kernel_vfs_file_atime_enabled(f)) return;
    struct kernel_vfs_timespec t=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    if (access_time_changed(i,f->mount->atime_policy) || access_time_expired(i,t)) i->atime=t;
}

static int killpriv(struct kernel_vfs_node *n,uint32_t mode)
{
    struct tmp_inode *i=ti(n);
    if (n->mode!=mode || i->capability) {
        if (i->capability) remove_attribute(tm(n->instance),i,i->capability);
        i->mode=n->mode=mode;
        struct kernel_vfs_timespec time=now();
        KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);i->ctime=time;
    }
    return 0;
}
static int modified(struct kernel_vfs_file *f,uint64_t offset,int append)
{
    (void)offset; (void)append;
    struct kernel_vfs_node *n=f->private_data;
    struct tmp_inode *i=ti(n);
    struct kernel_vfs_timespec time=now();
    KERNEL_RAW_SCOPE(metadata,&n->io_lock.metadata);
    i->mtime=i->ctime=time;
    return 0;
}
void kernel_tmpfs_memory_modified(struct kernel_vfs_file *file)
{
    if (!file || !kernel_tmpfs_is_mount(file->mount) || !file->private_data)
        __builtin_trap();
    /* 短metadata与stat/CPU0时间修改互斥，不升级缺页持有的inode读锁。 */
    (void)modified(file, 0, 0);
}
static int no_writeback(struct kernel_vfs_instance *i) { (void)i; return 0; }
static int unmount(struct kernel_vfs_mount *mount)
{
    struct tmp_mount *m=tm(mount->private_data);
    if(mount->covered_path || mount->root_path || mount->child_mounts || m->instance.external_files || !kernel_vfs_nodes_idle(&m->instance, NULL)) return -KERNEL_EBUSY;
    struct tmp_inode *parent;
    RB_FOREACH(parent, tmp_inode_tree, &m->inodes) {
        struct tmp_entry *e;
        while ((e = RB_MIN(tmp_name_tree, &parent->names))) {
            struct tmp_inode *i = e->inode;
            /* 父目录仍被inode索引持有；移除所有名字后再统一释放inode。 */
            if (!huge_mount(m) && (i->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR && i->links > 1) {
                if (!m->inode_count) __builtin_trap();
                i->links--; m->inode_count--;
            }
            remove_entry(m, e);
        }
    }
    struct tmp_inode *i;
    while ((i = RB_MIN(tmp_inode_tree, &m->inodes))) { i->links=0; unindex_inode(m,i); }
    if(__atomic_load_n(&m->pages.used, __ATOMIC_ACQUIRE) || m->inode_count) __builtin_trap();
    kernel_hugetlb_subpool_put(m->huge_subpool);
    struct kernel_heap *heap=m->instance.heap;
    kernel_heap_release(heap,m);
    return 0;
}
static const struct kernel_vfs_backend tmp_ops = {
    .type="tmpfs", .namespace_execution=KERNEL_VFS_EXECUTION_CALLER,
    .owns_dentry_names=true, .exchange_support=KERNEL_VFS_EXCHANGE_NATIVE, .export=&tmp_export,
    .check_domain=kernel_tmpfs_check_domain,
    .error=error, .root=root, .lookup=lookup, .lookup_node=lookup_node, .open=open_inode, .close_node=close_node,
    .create=create, .tmpfile=tmpfile_inode, .link_tmpfile=link_tmpfile, .mkdir=mkdir, .symlink=symlink, .mknod=mknod_node, .readlink=readlink,
    .cached_link=cached_link,
    .create_with_handle=create_with_handle,
    .unlink=unlink_file, .rmdir=rmdir, .release_unlinked=release_unlinked, .link=link_inode,
    .rename=rename_inode, .stat=stat_inode, .statfs=statfs, .read_directory=read_directory,
    .truncate=truncate_inode, .fallocate=fallocate_inode, .pread=pread_inode,
    .memory_written=memory_written, .set_times=set_times, .set_mode=set_mode, .set_owner=set_owner,
    .get_flags=get_flags,.set_flags=set_flags,
    .accessed=accessed, .modified=modified, .killpriv=killpriv, .writeback_allowed=no_writeback,
    .flush=error, .unmount=unmount, .xattr=xattr_inode, .exec_metadata=exec_metadata,
    .acl_permission=permission, .access_cached=access_cached,
};

static int huge_check_domain(const struct kernel_vfs_node *node,const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    return node && node->hugetlb && node->instance->heap==heap &&
        heap->page_allocator==allocator ? 0 : -KERNEL_EINVAL;
}
static const struct kernel_vfs_backend huge_ops = {
    .type="hugetlbfs", .owns_dentry_names=true, .check_domain=huge_check_domain,
    .error=error, .root=root, .lookup=lookup, .lookup_node=lookup_node, .open=open_inode, .close_node=close_node,
    .create=create, .tmpfile=tmpfile_inode, .link_tmpfile=link_tmpfile,
    .mkdir=mkdir, .symlink=symlink, .mknod=mknod_node, .readlink=readlink,
    .unlink=unlink_file, .rmdir=rmdir, .release_unlinked=release_unlinked, .link=link_inode,
    .rename=rename_inode, .stat=stat_inode, .statfs=huge_statfs, .read_directory=read_directory,
    .truncate=truncate_inode, .fallocate=huge_fallocate, .pread=huge_pread,
    .set_times=set_times, .set_mode=set_mode, .set_owner=set_owner,
    .accessed=accessed, .modified=modified, .killpriv=killpriv, .writeback_allowed=no_writeback,
    .flush=error, .unmount=unmount,
};

/* The memfd backends own disconnected inodes; they have no visible mount. */
static struct tmp_mount memfd_mount, huge_memfd_mount;
static int memfd_mount_prepare(struct tmp_mount *m, struct kernel_heap *heap,
    const struct kernel_vfs_backend *ops)
{
    struct kernel_vfs_instance *instance=&m->instance;
    if (!__atomic_load_n(&instance->heap,__ATOMIC_ACQUIRE)) {
        uint64_t id=kernel_vfs_allocate_mount_id();
        KERNEL_TASK_LOCK_SCOPE(guard,&kernel_vfs_state_lock);
        if (!instance->heap) {
            instance->backend_data=m;
            instance->ops=ops;
            m->next_inode=2;
            kernel_raw_lock_init(&m->index_lock,KERNEL_RAW_RANK_OBJECT);
            kernel_rwlock_init(&instance->reconfiguration,19,(uintptr_t)instance);
            kernel_mutex_init(&instance->namespace_lock,20,(uintptr_t)instance);
            kernel_raw_lock_init(&instance->error_lock,KERNEL_RAW_RANK_OBJECT);
            m->mount=(struct kernel_vfs_mount){.private_data=instance,.id=id,
                .state=VFS_MOUNT_STATE_LIVE,.references=1};
            instance->backend_mount=(struct kernel_vfs_mount){.private_data=instance,.id=id,
                .state=VFS_MOUNT_STATE_LIVE,.backend_owner=1};
            if (ops==&huge_ops) instance->device_id=id;
            __atomic_store_n(&instance->heap,heap,__ATOMIC_RELEASE);
        }
    }
    return instance->heap==heap ? 0 : -KERNEL_EINVAL;
}

int kernel_tmpfs_memfd(struct kernel_heap *heap,const char *name,uint32_t flags,struct kernel_vfs_file *file)
{
    bool huge=flags&KERNEL_MFD_HUGETLB;
    unsigned shift=flags>>26;
    if (huge && shift && shift!=BOAROS_PAGE_SHIFT+ARCH_MMU_HUGE_ORDER) return -KERNEL_ENODEV;
    struct tmp_mount *m=huge?&huge_memfd_mount:&memfd_mount;
    int result=memfd_mount_prepare(m,heap,huge?&huge_ops:&tmp_ops);
    if (result) return result;
    /* A disconnected inode has no name or link that can outlive its VFS
     * node. Reopens retain that node; mappings retain the backing separately.
     * Only the VFS index needs an entry, not the named tmpfs inode tree. */
    struct memfd_node {
        struct kernel_vfs_node node;
        struct tmp_inode inode;
    } *storage = NULL;
    result=allocate(m,sizeof(*storage),(void **)&storage);
    if (result) return result;
    struct tmp_inode *i=&storage->inode;
    result=next_number(&m->next_inode,&i->number);
    if (result) { dispose(m,storage); return result; }
    result=regular_backing(m,i);
    if (result) {
        dispose(m,storage);
        return result;
    }
    i->mode=KERNEL_VFS_S_IFREG | ((flags&KERNEL_MFD_NOEXEC_SEAL) ? 0666U : 0777U);
    const struct kernel_credentials *cred=kernel_credentials_current();
    i->uid=cred->fsuid;i->gid=cred->fsgid;
    i->atime=i->mtime=i->ctime=now();
    i->memfd=1;
    i->initial_seals=(flags&KERNEL_MFD_NOEXEC_SEAL) ? KERNEL_SEAL_EXEC :
        (flags&KERNEL_MFD_ALLOW_SEALING) ? 0 : KERNEL_SEAL_SEAL;
    /* Publication consumes storage, including rollback through close_node. */
    bind_inode(i, &storage->node);
    return kernel_vfs_publish_memfd(&m->mount, &storage->node, file, name);
}

int kernel_tmpfs_file_seals(struct kernel_vfs_file *file,int add,uint32_t seals)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || (node->instance->ops!=&tmp_ops && node->instance->ops!=&huge_ops) ||
        (node->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(operation);
    if (add) kernel_vfs_file_write_lock(file,&operation);
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,add);
    if (!add) return node->file_seals;
    if (node->file_seals&KERNEL_SEAL_SEAL) return -KERNEL_EPERM;
    if ((seals&KERNEL_SEAL_EXEC) && (node->mode&0111U))
        seals|=KERNEL_SEAL_SHRINK | KERNEL_SEAL_GROW | KERNEL_SEAL_WRITES;
    if ((seals&KERNEL_SEAL_WRITE) && __atomic_load_n(&node->shared_write_bytes,__ATOMIC_ACQUIRE))
        return -KERNEL_EBUSY;
    node->file_seals|=(uint8_t)seals;
    return 0;
}

static int number(const char *p,size_t n,unsigned base,uint64_t *value)
{
    if(!n) return -KERNEL_EINVAL;
    uint64_t v=0;
    for(size_t j=0;j<n;j++) {
        unsigned d=(unsigned)(p[j]-'0');
        if(d>=base || v>(UINT64_MAX-d)/base) return -KERNEL_EINVAL;
        v=v*base+d;
    }
    *value=v; return 0;
}
static unsigned digit(char c)
{
    if (c >= '0' && c <= '9') return (unsigned)(c - '0');
    if (c >= 'a' && c <= 'f') return (unsigned)(c - 'a') + 10;
    if (c >= 'A' && c <= 'F') return (unsigned)(c - 'A') + 10;
    return 16;
}
static size_t memory_number(const char *p, size_t n, uint64_t *value)
{
    size_t j = 0;
    unsigned base = n && p[0] == '0' ? 8 : 10;
    if (n >= 3 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && digit(p[2]) < 16) {
        base = 16; j = 2;
    }
    uint64_t v = 0;
    for (; j < n && digit(p[j]) < base; j++) {
        unsigned d = digit(p[j]);
        v = v > (UINT64_MAX - d) / base ? UINT64_MAX : v * base + d;
    }
    if (j && j < n) {
        unsigned shift = 0;
        switch (p[j]) {
        case 'k': case 'K': shift = 10; break;
        case 'm': case 'M': shift = 20; break;
        case 'g': case 'G': shift = 30; break;
        case 't': case 'T': shift = 40; break;
        case 'p': case 'P': shift = 50; break;
        case 'e': case 'E': shift = 60; break;
        }
        if (shift) { v = v > (UINT64_MAX >> shift) ? UINT64_MAX : v << shift; j++; }
    }
    *value = v;
    return j;
}
struct tmpfs_mount_options {
    size_t pages;
    uint64_t inodes;
    uint32_t mode,uid,gid;
};

static int parse_mount_parameter(uint64_t total,const char *key,size_t keylen,
    const char *value,size_t length,struct tmpfs_mount_options *options)
{
    if(!value)return -KERNEL_EINVAL;
    uint64_t v;
    if(keylen==4&&!memcmp(key,"mode",4)){
        int error=number(value,length,8,&v);
        if(error||v>UINT32_MAX)return -KERNEL_EINVAL;
        options->mode=(uint32_t)v&07777;return 0;
    }
    if(keylen==3 && (!memcmp(key,"uid",3) || !memcmp(key,"gid",3))){
        if(number(value,length,10,&v) || v>=UINT32_MAX)return -KERNEL_EINVAL;
        bool group=key[0]=='g';
        const struct kernel_namespace *ns=kernel_credentials_current()->user_namespace;
        uint32_t id=ns?kernel_userns_id_down(ns,group,(uint32_t)v,1):(uint32_t)v;
        if(id==UINT32_MAX)return -KERNEL_EINVAL;
        if(group)options->gid=id;
        else options->uid=id;
        return 0;
    }
    size_t consumed=memory_number(value,length,&v);
    int size=keylen==4&&!memcmp(key,"size",4);
    if(size&&consumed<length&&value[consumed]=='%'){
        v=((v<<BOAROS_PAGE_SHIFT)*total)/100;consumed++;
    }
    if(!length||consumed!=length)return -KERNEL_EINVAL;
    if(size)options->pages=(v+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT;
    else if(keylen==9&&!memcmp(key,"nr_blocks",9)&&v<=INT64_MAX)options->pages=v;
    else if(keylen==9&&!memcmp(key,"nr_inodes",9)&&v<=UINT64_MAX/TMPFS_INODE_SPACE)options->inodes=v;
    else return -KERNEL_EINVAL;
    return 0;
}
static int parse_mount_options(uint64_t total,const char *options,struct tmpfs_mount_options *result)
{
    for(const char *p=options?options:"";*p;){
        const char *end=p;while(*end&&*end!=',')end++;
        const char *eq=p;while(eq<end&&*eq!='=')eq++;
        if(eq==end)return -KERNEL_EINVAL;
        int error=parse_mount_parameter(total,p,(size_t)(eq-p),eq+1,(size_t)(end-eq-1),result);
        if(error)return error;
        p=*end?end+1:end;
    }
    return 0;
}
int kernel_tmpfs_check_mount_parameter(struct kernel_heap *heap,const char *key,const char *value)
{
    struct tmpfs_mount_options options={0};
    return parse_mount_parameter(physical_page_total(heap->page_allocator),key,strlen(key),
        value,value?strlen(value):0,&options);
}

struct huge_mount_options {
    uint64_t inodes;
    uint32_t uid, gid, mode;
    bool limit_inodes;
    struct huge_mount_limit {
        uint64_t value;
        bool present, percent;
    } maximum, minimum;
};

static int parse_huge_parameter(const char *key,size_t keys,const char *value,
    size_t length,struct huge_mount_options *parameters)
{
    if (!length) return -KERNEL_EINVAL;
    uint64_t result;
    if (keys==8 && !memcmp(key,"pagesize",8))
        return memory_number(value,length,&result)==length && result==ARCH_MMU_HUGE_SIZE ?
            0 : -KERNEL_EINVAL;
    if (keys==9 && !memcmp(key,"nr_inodes",9)) {
        if (memory_number(value,length,&result)!=length || result>INT64_MAX)
            return -KERNEL_EINVAL;
        parameters->limit_inodes=true;
        parameters->inodes=result;
        return 0;
    }
    if (keys==4 && !memcmp(key,"mode",4)) {
        if (number(value,length,8,&result) || result>UINT32_MAX) return -KERNEL_EINVAL;
        parameters->mode=(uint32_t)result&01777U;
        return 0;
    }
    if (keys==3 && (!memcmp(key,"uid",3) || !memcmp(key,"gid",3))) {
        if (number(value,length,10,&result) || result>=UINT32_MAX) return -KERNEL_EINVAL;
        if (key[0]=='u') parameters->uid=(uint32_t)result;
        else parameters->gid=(uint32_t)result;
        return 0;
    }
    struct huge_mount_limit *limit=NULL;
    if (keys==4 && !memcmp(key,"size",4)) limit=&parameters->maximum;
    else if (keys==8 && !memcmp(key,"min_size",8)) limit=&parameters->minimum;
    if (limit) {
        size_t consumed=memory_number(value,length,&result);
        if (!consumed || result==UINT64_MAX) return -KERNEL_EINVAL;
        bool percent=consumed<length && value[consumed]=='%' && consumed+1==length;
        if (consumed!=length && !percent) return -KERNEL_EINVAL;
        *limit=(struct huge_mount_limit){.value=result,.present=true,.percent=percent};
        return 0;
    }
    return -KERNEL_EINVAL;
}

int kernel_hugetlbfs_check_mount_parameter(const char *key,const char *value)
{
    struct huge_mount_options parameters={0};
    return parse_huge_parameter(key,strlen(key),value,value?strlen(value):0,&parameters);
}

static int parse_huge_options(const char *options,struct huge_mount_options *parameters)
{
    for (const char *p=options?options:"";*p;) {
        const char *end=p;
        while (*end && *end!=',') end++;
        const char *eq=p;
        while (eq<end && *eq!='=') eq++;
        if (eq==end) return -KERNEL_EINVAL;
        int error=parse_huge_parameter(p,(size_t)(eq-p),eq+1,(size_t)(end-eq-1),parameters);
        if (error) return error;
        p=*end?end+1:end;
    }
    return parameters->limit_inodes && !parameters->inodes ? -KERNEL_ENOMEM : 0;
}

static int huge_mount_pages(struct huge_mount_limit limit,uint64_t pool_pages,uint64_t *pages)
{
    if (!limit.present) return 0;
    if (limit.percent) {
        uint64_t total;
        if (__builtin_mul_overflow(limit.value,pool_pages,&total)) return -KERNEL_EINVAL;
        *pages=total/100;
    } else *pages=limit.value/ARCH_MMU_HUGE_SIZE;
    return 0;
}

static int prepare_huge_subpool(struct tmp_mount *m,const struct huge_mount_options *options)
{
    if (!options->minimum.present && !options->maximum.present) return 0;
    struct kernel_heap *heap=m->instance.heap;
    struct kernel_hstate *state=NULL;
    if (kernel_hstate_get_or_create(heap,heap->page_allocator,ARCH_MMU_HUGE_ORDER,&state))
        return -KERNEL_ENOMEM;
    struct kernel_hstate_snapshot capacity;
    kernel_hstate_snapshot(state,&capacity);
    uint64_t maximum=UINT64_MAX,minimum=0;
    int error=huge_mount_pages(options->maximum,capacity.persistent,&maximum);
    if (!error) error=huge_mount_pages(options->minimum,capacity.persistent,&minimum);
    if (!error && minimum>maximum) error=-KERNEL_EINVAL;
    if (!error && kernel_hugetlb_subpool_create(state,maximum,minimum,&m->huge_subpool))
        error=-KERNEL_ENOMEM;
    kernel_hstate_put(state);
    return error;
}

static int ramfs_create(struct kernel_heap *heap,uint64_t flags,const char *options,
    struct kernel_vfs_mount **owner,bool huge)
{
    if(!heap || !owner || *owner) return -KERNEL_EINVAL;
    struct tmp_mount *m=0;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*m),(void **)&m)!=KERNEL_HEAP_STATUS_OK) return -KERNEL_ENOMEM;
    m->instance.heap=heap; m->instance.backend_data=m;
    const struct kernel_credentials *cred=kernel_credentials_current();
    uint32_t uid=cred->fsuid,gid=cred->fsgid,mode=01777;
    int r;
    if (huge) {
        struct huge_mount_options parameters={.uid=uid,.gid=gid,.mode=0755};
        r=parse_huge_options(options,&parameters);
        if (!r) r=prepare_huge_subpool(m,&parameters);
        uid=parameters.uid;gid=parameters.gid;mode=parameters.mode;
        m->inode_limit=parameters.inodes;
    } else {
        uint64_t total=physical_page_total(heap->page_allocator);
        struct tmpfs_mount_options parameters={
            .pages=total/2,.inodes=total/2,.uid=uid,.gid=gid,.mode=mode,
        };
        r=parse_mount_options(total,options,&parameters);
        m->pages.limit=parameters.pages;m->inode_limit=parameters.inodes;
        uid=parameters.uid;gid=parameters.gid;mode=parameters.mode;
    }
    if(r) {dispose(m,m);return r;}
    struct tmp_inode *i=0; r=allocate(m,sizeof(*i),(void **)&i);
    if(r) {kernel_hugetlb_subpool_put(m->huge_subpool);dispose(m,m);return r;}
    i->number=i->parent=1; i->mode=KERNEL_VFS_S_IFDIR|mode; i->links=2; i->references=1;
    i->uid=uid;i->gid=gid;
    i->size=2 * TMPFS_DIRENT_SIZE;
    i->atime=i->mtime=i->ctime=now();
    if (RB_INSERT(tmp_inode_tree, &m->inodes, i)) __builtin_trap();
    m->last_inode=i; m->inode_count=1; m->next_inode=2; m->next_cookie=2;
    m->instance.ops=huge?&huge_ops:&tmp_ops; m->instance.read_only=(flags & 1)!=0;
    m->instance.layer_whiteout=!huge;
    kernel_raw_lock_init(&m->index_lock, KERNEL_RAW_RANK_OBJECT);
    kernel_rwlock_init(&m->instance.reconfiguration, 19, (uintptr_t)&m->instance);
    kernel_mutex_init(&m->instance.namespace_lock,20,(uintptr_t)&m->instance);
    kernel_raw_lock_init(&m->instance.error_lock, KERNEL_RAW_RANK_OBJECT);
    m->mount.private_data=&m->instance; m->mount.id=kernel_vfs_allocate_mount_id(); m->mount.state=VFS_MOUNT_STATE_LIVE;
    kernel_vfs_mount_initialize(&m->mount);
    *owner=&m->mount; return 0;
}
int kernel_tmpfs_create(struct kernel_heap *heap,uint64_t flags,const char *options,struct kernel_vfs_mount **owner)
{
    int r=ramfs_create(heap,flags,options,owner,false);
#if BOAROS_MAX_CPUS > 1
    if (!r) ((struct kernel_vfs_instance *)(*owner)->private_data)->namespace_parallel=1;
#endif
    return r;
}

int kernel_hugetlbfs_create(struct kernel_heap *heap,uint64_t flags,const char *options,struct kernel_vfs_mount **owner)
{ return ramfs_create(heap,flags,options,owner,true); }

/* The hidden, writable view owns the instance until boot teardown. User mounts
 * clone only the view, including when the last user mount was unmounted. */
static struct kernel_vfs_path *devtmpfs_root;
extern __attribute__((weak)) int kernel_nvme_visit_command_nodes(
    int (*)(void *, const char *, uint64_t), void *);

static int devtmpfs_nvme_node(void *root, const char *name, uint64_t rdev)
{
    return kernel_vfs_mknod_at(root, root, name, KERNEL_VFS_S_IFCHR | 0600, rdev, 0);
}

int kernel_devtmpfs_is_mount(const struct kernel_vfs_mount *mount)
{
    return devtmpfs_root && mount && mount->private_data ==
        kernel_vfs_path_mount(devtmpfs_root)->private_data;
}

static int devtmpfs_add_blocks(struct kernel_vfs_mount *mount,
    struct kernel_block_device *const *devices, size_t count, kernel_block_activate_fn activate)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    char name[32];
    int error = 0;
    size_t staged = 0;
    /* The namespace lock keeps the new names private until the whole batch
     * exists. No lookup has populated a dentry for a staged inode. */
    while (staged < count) {
        struct kernel_block_device *device = devices[staged];
        device->devtmpfs_inode = 0;
        if (kernel_block_device_name(device->device_number, name)) {
            struct tmp_entry *e = NULL;
            error = create_child(tm(instance), 1, name, KERNEL_VFS_S_IFBLK | 0600,
                NULL, &e, 0, NULL);
            if (!error) {
                e->inode->rdev = device->device_number;
                device->devtmpfs_inode = e->inode->number;
            } else if (error == -KERNEL_EEXIST) error = 0;
            else break;
        }
        staged++;
    }
    if (!error && activate) activate(devices, count);
    for (size_t i = 0; i < staged; i++) {
        struct kernel_block_device *device = devices[i];
        if (!device->devtmpfs_inode) continue;
        kernel_block_device_name(device->device_number, name);
        if (error) {
            if (remove_path(mount, 1, name, 0)) __builtin_trap();
            device->devtmpfs_inode = 0;
        } else kernel_vfs_notify_create(devtmpfs_root, name);
    }
    return error;
}

static int devtmpfs_block_nodes(struct kernel_block_device *const *devices,
    size_t count, int create_nodes, kernel_block_activate_fn activate)
{
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(topology);
    kernel_vfs_mount_topology_lock(&topology);
    if (!devtmpfs_root) {
        if (activate) activate(devices, count);
        return 0;
    }
    struct kernel_vfs_mount *mount = kernel_vfs_path_mount(devtmpfs_root);
    KERNEL_LOCK_SCOPE(mutation);
    kernel_vfs_mutation_lock(mount, &mutation);
    VFS_NAMESPACE_SCOPE(namespace);
    kernel_vfs_serial_writer_lock(mount, &namespace);
    const struct kernel_credentials *previous = kernel_credentials_override(kernel_credentials_initial());
    int error = 0;
    if (create_nodes) error = devtmpfs_add_blocks(mount, devices, count, activate);
    else {
        if (count != 1) __builtin_trap();
        struct kernel_block_device *device = devices[0];
        uint64_t id;
        char name[32];
        if (device->devtmpfs_inode && kernel_block_device_name(device->device_number, name)) {
            error = lookup(mount->private_data, 1, name, strlen(name), &id, NULL);
            /* Leave a userspace replacement in place, even for the same rdev. */
            if (!error && id == device->devtmpfs_inode)
                error = kernel_vfs_unlink_at(devtmpfs_root, devtmpfs_root, name, 0);
            if (error == -KERNEL_ENOENT) error = 0;
        }
        if (!error) device->devtmpfs_inode = 0;
    }
    kernel_credentials_override(previous);
    return error;
}

void kernel_devtmpfs_shutdown(void)
{
    KERNEL_LOCK_SCOPE(topology);
    kernel_vfs_mount_topology_lock(&topology);
    kernel_block_set_devnode_publisher(NULL);
    if (devtmpfs_root) {
        kernel_vfs_close_tree(kernel_vfs_path_mount(devtmpfs_root));
        if (kernel_vfs_path_release(&devtmpfs_root)) __builtin_trap();
    }
}

static int devtmpfs_initialize(struct kernel_heap *heap)
{
    static const struct {
        const char *name;
        uint32_t number, mode;
    } characters[] = {
        {"null", 0x103, 0666}, {"zero", 0x105, 0666}, {"full", 0x107, 0666},
        {"random", 0x108, 0666}, {"urandom", 0x109, 0666}, {"console", 0x501, 0600},
        {"tty", 0x500, 0666}, {"ttyS0", 0x440, 0600}, {"ptmx", 0x502, 0666},
        {"rtc0", 0xa87, 0600}, {"loop-control", 0xaed, 0600},
    };
    struct kernel_vfs_mount *mount = NULL;
    /* Device discovery publishes several names under the mount writer. */
    int error = ramfs_create(heap, 0, "mode=0755", &mount, false);
    if (error) return error;
    error = kernel_vfs_detach_created_mount(mount, heap, 0, &devtmpfs_root);
    if (error) {
        if (kernel_vfs_unmount(mount)) __builtin_trap();
        return error;
    }
    for (size_t i = 0; i < sizeof(characters) / sizeof(characters[0]); i++) {
        if (!kernel_char_device_lookup(characters[i].number)) continue;
        error = kernel_vfs_mknod_at(devtmpfs_root, devtmpfs_root, characters[i].name,
            KERNEL_VFS_S_IFCHR | characters[i].mode, characters[i].number, 0);
        if (error) break;
    }
    if (!error && kernel_nvme_visit_command_nodes)
        error = kernel_nvme_visit_command_nodes(devtmpfs_nvme_node, devtmpfs_root);
    if (!error) {
        kernel_block_set_devnode_publisher(devtmpfs_block_nodes);
        struct kernel_block_device **devices = NULL;
        size_t count = 0;
        error = kernel_block_snapshot(NULL, 0, &count);
        if (error == -KERNEL_ENOSPC) {
            if (kernel_heap_allocate_zeroed(heap, count, sizeof(*devices), (void **)&devices))
                error = -KERNEL_ENOMEM;
            else {
                /* New registrations need this topology lock to finish publication. */
                error = kernel_block_snapshot(devices, count, &count);
                if (!error) {
                    error = devtmpfs_block_nodes(devices, count, 1, NULL);
                    for (size_t i = 0; i < count; i++) kernel_block_put(devices[i]);
                }
                kernel_heap_release(heap, devices);
            }
        }
    }
    if (error) kernel_devtmpfs_shutdown();
    return error;
}

int kernel_devtmpfs_mount(struct kernel_heap *heap, const char *options, struct kernel_vfs_path **owner)
{
    if (options && *options) {
        struct tmpfs_mount_options parameters={0};
        int error = parse_mount_options(physical_page_total(heap->page_allocator),
            options, &parameters);
        if (error) return error;
    }
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(topology);
    kernel_vfs_mount_topology_lock(&topology);
    if (!devtmpfs_root) {
        const struct kernel_credentials *previous = kernel_credentials_override(kernel_credentials_initial());
        int error = devtmpfs_initialize(heap);
        kernel_credentials_override(previous);
        if (error) return error;
    }
    return kernel_vfs_clone_tree(devtmpfs_root, 0, owner);
}
