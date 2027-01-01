#include "vfs_notify.h"
#include "fanotify_internal.h"
#include "vfs_objects.h"
#include "vfs_internal.h"
#include "record_lock.h"
#include "lease.h"
#include "write_source.h"
#include "cgroup_internal.h"
#include <arch/context.h>
#include <arch/mmu.h>

#include <kernel/accounting.h>
#include <kernel/block.h>
#include <kernel/bpf.h>
#include <kernel/credentials.h>
#include <kernel/io_context.h>
#if BOAROS_USER_SMP
#include <kernel/task_state.h>
#endif
#include <kernel/irq.h>
#include <kernel/errno.h>
#include <kernel/swap.h>
#include <kernel/process_acct.h>
#include <kernel/namespace.h>
#include <kernel/procfs.h>

/* Also linked by VFS test binaries without the scheduler accounting owner. */
#pragma weak kernel_process_acct_lock
#pragma weak kernel_process_acct_has_mount
#pragma weak kernel_process_acct_unmount
#pragma weak kernel_bpf_filesystem_type
#pragma weak kernel_devtmpfs_is_mount
#pragma weak kernel_procfs_is_mount
#pragma weak kernel_procfs_mount_policy
#pragma weak kernel_procfs_parse_options
#pragma weak kernel_procfs_publish_policy
#pragma weak kernel_cgroup_parse_options
#pragma weak kernel_cgroup_apply_options
#pragma weak kernel_cgroup_memory_pending
#pragma weak kernel_cgroup_memory_drain
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_mount_namespace_base
#pragma weak kernel_namespace_put
#pragma weak kernel_userns_can_see
#endif
#include <kernel/file_mapping.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/page_cache.h>
#include <kernel/memory_object.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/posix_acl.h>
#include <kernel/scheduler.h>
#include <kernel/tmpfs.h>
#include <kernel/time.h>
#include <kernel/vfs.h>

#include <string.h>
#include <stdlib.h>

#include <stddef.h>
#include <stdint.h>

/* Read and write opener counts share one atomic word with the active lease
 * bit. A racing opener either sees the bit and checks the lease, or its
 * increment precedes the setter's atomic publication and is counted there. */
#define LEASE_ACTIVE (UINT64_C(1) << 63)
#define LEASE_WRITER (UINT64_C(1) << 32)
#define LEASE_READER UINT64_C(1)

struct kernel_inode_leases {
    struct kernel_mutex lock;
    struct kernel_wait_queue waiters;
    struct kernel_file_lease *first;
};

static int lease_break_seconds=45;

int kernel_vfs_lease_break_time(void)
{
    return __atomic_load_n(&lease_break_seconds,__ATOMIC_RELAXED);
}

void kernel_vfs_set_lease_break_time(int seconds)
{
    __atomic_store_n(&lease_break_seconds,seconds,__ATOMIC_RELAXED);
}

static struct kernel_inode_leases *lease_context(struct kernel_vfs_node *node, bool create)
{
    struct kernel_inode_leases *context=__atomic_load_n(&node->leases,__ATOMIC_ACQUIRE);
    if (context || !create) return context;
    struct kernel_inode_leases *fresh=NULL;
    struct kernel_heap *heap=node->instance->heap;
    if (kernel_heap_allocate_zeroed(heap,1,sizeof(*fresh),(void **)&fresh)) return NULL;
    kernel_mutex_init(&fresh->lock,8,(uintptr_t)&fresh->lock);
    kernel_wait_queue_init(&fresh->waiters);
    if (__atomic_compare_exchange_n(&node->leases,&context,fresh,0,__ATOMIC_RELEASE,__ATOMIC_ACQUIRE))
        return fresh;
    kernel_heap_release(heap,fresh);
    return context;
}

static void lease_wake(struct kernel_inode_leases *context)
{
    if (!kernel_wait_queue_registrations(&context->waiters)) return;
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_wait_queue_wake_all(&context->waiters)) __builtin_trap();
}

static void lease_unlink(struct kernel_file_lease **slot)
{
    struct kernel_file_lease *lease=*slot;
    lease->notify->clear(lease->description);
    *slot=lease->next;
    lease->downgrade_pending=lease->unlock_pending=false;
    lease->downgrade_deadline=lease->unlock_deadline=0;
    /* Once the active marker clears, final close can free the record. */
    __atomic_store_n(&lease->file->lease_owner,0,__ATOMIC_RELEASE);
}

static void lease_expire(struct kernel_vfs_node *node,struct kernel_inode_leases *context,uint64_t now)
{
    bool changed=false;
    for (struct kernel_file_lease **slot=&context->first;*slot;) {
        struct kernel_file_lease *lease=*slot;
        if (lease->unlock_deadline && lease->unlock_deadline<=now) {
            lease_unlink(slot);
            changed=true;
            continue;
        }
        if (lease->downgrade_deadline && lease->downgrade_deadline<=now) {
            lease->type=KERNEL_LEASE_READ;
            lease->downgrade_pending=false;
            lease->downgrade_deadline=0;
            changed=true;
        }
        slot=&lease->next;
    }
    if (changed) {
        if (!context->first) __atomic_fetch_and(&node->lease_access,~LEASE_ACTIVE,__ATOMIC_RELEASE);
        lease_wake(context);
    }
}

static int lease_break(struct kernel_vfs_node *node,bool write,bool nonblock)
{
    struct kernel_inode_leases *context=lease_context(node,false);
    if (!context) __builtin_trap();
    for (;;) {
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&context->lock,&guard);
        uint64_t now=kernel_time_monotonic_ns();
        lease_expire(node,context,now);
        bool conflict=false, deadline_changed=false;
        uint64_t deadline=0;
        for (struct kernel_file_lease *lease=context->first;lease;lease=lease->next) {
            if (!write && lease->type==KERNEL_LEASE_READ) continue;
            conflict=true;
            if (write ? !lease->unlock_pending : !lease->unlock_pending && !lease->downgrade_pending) {
                int seconds=kernel_vfs_lease_break_time();
                uint64_t expires=seconds>0 ? now+(uint64_t)seconds*UINT64_C(1000000000) : 0;
                if (write) {
                    lease->unlock_pending=true;
                    lease->unlock_deadline=expires;
                } else {
                    lease->downgrade_pending=true;
                    lease->downgrade_deadline=expires;
                }
                deadline_changed |= expires != 0;
                lease->notify->signal(lease->description);
            }
            uint64_t next=lease->unlock_deadline;
            if (!write && lease->downgrade_deadline && (!next || lease->downgrade_deadline<next))
                next=lease->downgrade_deadline;
            if (next && (!deadline || next<deadline)) deadline=next;
        }
        if (deadline_changed) lease_wake(context);
        if (!conflict) return 0;
        if (nonblock) return -KERNEL_EAGAIN;
        struct kernel_wait_token token={0};
        enum kernel_scheduler_status status=deadline ?
            kernel_wait_prepare_monotonic(&context->waiters,deadline,1,&token) :
            kernel_wait_prepare(&context->waiters,0,1,&token);
        if (status) __builtin_trap();
        kernel_lock_scope_release(&guard);
        enum kernel_wait_wake_reason reason;
        status=kernel_wait_park(&token,&reason);
        if (kernel_wait_finish(&token) || status) __builtin_trap();
        if (reason==KERNEL_WAIT_SIGNALLED) return -KERNEL_ERESTARTSYS;
    }
}

int kernel_vfs_lease_open(struct kernel_vfs_file *file,int mode,int nonblock)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || (file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return 0;
    if (file->lease_access) __builtin_trap();
    /* Linux reserves access mode 3 for ioctl-only descriptors. It requests
     * a write-style break without retaining a data-access opener count. */
    if (mode==3)
        return (__atomic_load_n(&node->lease_access,__ATOMIC_ACQUIRE)&LEASE_ACTIVE) ?
            lease_break(node,true,nonblock) : 0;
    bool write=mode!=0;
    uint64_t delta=write ? LEASE_WRITER : LEASE_READER;
    uint64_t previous=__atomic_fetch_add(&node->lease_access,delta,__ATOMIC_ACQ_REL);
    /* The system-wide limit on open files is smaller than either counter. */
    file->lease_access=write ? 2U : 1U;
    if (!(previous&LEASE_ACTIVE)) return 0;
    return lease_break(node,write,nonblock);
}

static void lease_drop_access(struct kernel_vfs_file *file,struct kernel_vfs_node *node)
{
    if (!file->lease_access) return;
    uint64_t delta=file->lease_access==2U ? LEASE_WRITER : LEASE_READER;
    __atomic_fetch_sub(&node->lease_access,delta,__ATOMIC_RELEASE);
    file->lease_access=0;
}

int kernel_vfs_lease_get(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || !(__atomic_load_n(&node->lease_access,__ATOMIC_ACQUIRE)&LEASE_ACTIVE))
        return KERNEL_LEASE_UNLOCK;
    struct kernel_inode_leases *context=lease_context(node,false);
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&context->lock,&guard);
    lease_expire(node,context,kernel_time_monotonic_ns());
    for (struct kernel_file_lease *lease=context->first;lease;lease=lease->next)
        if (lease->file==file)
            return lease->unlock_pending ? KERNEL_LEASE_UNLOCK :
                lease->downgrade_pending ? KERNEL_LEASE_READ : lease->type;
    return KERNEL_LEASE_UNLOCK;
}

static int lease_set_locked(struct kernel_vfs_node *node,struct kernel_inode_leases *context,
    struct kernel_file_lease *record,enum kernel_lease_type type,int fd,struct kernel_vfs_file *file)
{
    struct kernel_file_lease *own=NULL;
    for (struct kernel_file_lease *lease=context->first;lease;lease=lease->next) {
        if (lease==record) own=lease;
        else if (type==KERNEL_LEASE_WRITE || lease->unlock_pending) return -KERNEL_EAGAIN;
    }
    uint64_t opens=__atomic_fetch_or(&node->lease_access,LEASE_ACTIVE,__ATOMIC_ACQ_REL)&~LEASE_ACTIVE;
    uint64_t self=file->lease_access==1U ? LEASE_READER :
                  file->lease_access==2U ? LEASE_WRITER : 0;
    if (type==KERNEL_LEASE_READ ? opens>=LEASE_WRITER : opens!=self) {
        if (!context->first) __atomic_fetch_and(&node->lease_access,~LEASE_ACTIVE,__ATOMIC_RELEASE);
        return -KERNEL_EAGAIN;
    }
    if (!own) {
        own=record;
        own->next=context->first;
        context->first=own;
        __atomic_store_n(&file->lease_owner,1,__ATOMIC_RELEASE);
    }
    own->type=type;
    own->notify->install(own->description,fd);
    if (type==KERNEL_LEASE_READ) {
        own->downgrade_pending=false;
        own->downgrade_deadline=0;
        lease_wake(context);
    }
    return 0;
}

int kernel_vfs_lease_set(struct kernel_vfs_file *file,enum kernel_lease_type type,int fd,
    struct kernel_file_lease *record)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || (file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG ||
        (unsigned)type>KERNEL_LEASE_UNLOCK) return -KERNEL_EINVAL;
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (!kernel_credentials_capable(cred,KERNEL_CAP_LEASE)) {
        KERNEL_LOCK_SCOPE(guard);
        kernel_vfs_node_lock(node,&guard,0);
        if (node->uid!=cred->fsuid) return -KERNEL_EACCES;
    }
    struct kernel_inode_leases *context=lease_context(node,type!=KERNEL_LEASE_UNLOCK);
    if (!context) return type==KERNEL_LEASE_UNLOCK ? -KERNEL_EAGAIN : -KERNEL_ENOMEM;
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&context->lock,&guard);
    if (type==KERNEL_LEASE_UNLOCK) {
        struct kernel_file_lease **slot=&context->first;
        while (*slot && (*slot)->file!=file) slot=&(*slot)->next;
        if (!*slot) return -KERNEL_EAGAIN;
        lease_unlink(slot);
        if (!context->first) __atomic_fetch_and(&node->lease_access,~LEASE_ACTIVE,__ATOMIC_RELEASE);
        lease_wake(context);
        return 0;
    }
    if (!record || record->file!=file) __builtin_trap();
    if (context->first) lease_expire(node,context,kernel_time_monotonic_ns());
    return lease_set_locked(node,context,record,type,fd,file);
}

void kernel_vfs_lease_release(struct kernel_vfs_file *file)
{
    if (!__atomic_load_n(&file->lease_owner,__ATOMIC_ACQUIRE)) return;
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    struct kernel_inode_leases *context=lease_context(node,false);
    KERNEL_LOCK_SCOPE(guard);
    kernel_mutex_lock(&context->lock,&guard);
    struct kernel_file_lease **slot=&context->first;
    while (*slot && (*slot)->file!=file) slot=&(*slot)->next;
    if (!*slot) return; /* A racing access expired this lease. */
    lease_unlink(slot);
    if (!context->first) __atomic_fetch_and(&node->lease_access,~LEASE_ACTIVE,__ATOMIC_RELEASE);
    lease_wake(context);
}

static void lease_destroy(struct kernel_vfs_node *node)
{
    struct kernel_inode_leases *context=node->leases;
    if (!context) return;
    if (context->first || node->lease_access ||
        kernel_wait_queue_close(&context->waiters) || kernel_wait_queue_destroy(&context->waiters))
        __builtin_trap();
    kernel_heap_release(node->instance->heap,context);
}

#define VFS_SYMLINK_MAX_FOLLOWS 40U

struct kernel_raw_lock kernel_vfs_state_lock = {
    .rank = KERNEL_RAW_RANK_OBJECT, .initialized = KERNEL_RAW_INITIALIZED
};

/* Parent links and mount edges publish under kernel_vfs_state_lock. A
 * scoped walk retries instead of using a topology observed across changes. */
static uint64_t path_topology_generation;
static void path_topology_changed(void)
{
    if (++path_topology_generation==0) __builtin_trap();
}

/* VFS state protects the weak directory. Its parent references keep the
 * chain alive to the anchor while the directory remains indexed. */
static struct {
    struct kernel_vfs_dentry *directory, *anchor;
    uint64_t mount_id;
    size_t length;
    char name[64];
} recent_stat_prefix;

/* The name cache is weak and protected by kernel_vfs_state_lock. Serial
 * mounts validate names against the instance, parallel mounts against the
 * parent directory. Stable sequences are even, so their low bit can label
 * serial entries across the transition to per-directory locking. */
#define VFS_NEGATIVE_BUCKETS 16U
#define VFS_NEGATIVE_WAYS 2U
#define VFS_NEGATIVE_NAME_MAX 47U
#define VFS_NEGATIVE_SERIAL 1U
struct vfs_negative_entry {
    struct kernel_vfs_dentry *parent;
    uint32_t dir_seq;
    uint32_t name_hash;
    uint8_t length;
    char name[VFS_NEGATIVE_NAME_MAX];
};
struct vfs_negative_hint {
    const struct vfs_negative_entry *entry;
    uint32_t published;
};
static struct {
    struct vfs_negative_entry slots[VFS_NEGATIVE_BUCKETS][VFS_NEGATIVE_WAYS];
    uint8_t next_way[VFS_NEGATIVE_BUCKETS];
    uint32_t active;
    struct vfs_negative_hint recent[8];
} vfs_negative_cache;

/* Alternate missing names can share a directory with a hot positive entry.
 * Probe one hint, then check its entire key and publication sequence. */
static inline struct vfs_negative_hint *negative_hint(const char *name,size_t length)
{
    unsigned index=(unsigned)length ^ (unsigned char)name[0] ^ (unsigned char)name[length-1];
    return &vfs_negative_cache.recent[index & 7U];
}

static void forget_negative_hint(const struct vfs_negative_entry *entry)
{
    if (!entry->length) return;
    struct vfs_negative_hint *hint=negative_hint(entry->name,entry->length);
    if (hint->entry==entry) hint->entry=NULL;
}

static inline unsigned vfs_negative_bucket(const struct kernel_vfs_dentry *parent, uint32_t hash)
{
    uintptr_t p = (uintptr_t)parent;
    return (unsigned)(((p >> 6U) ^ (p >> 14U) ^ hash) & (VFS_NEGATIVE_BUCKETS - 1U));
}

static void vfs_negative_scrub_parent_locked(const struct kernel_vfs_dentry *parent)
{
    if (!vfs_negative_cache.active) return;
    for (unsigned b = 0; b < VFS_NEGATIVE_BUCKETS; b++) {
        for (unsigned w = 0; w < VFS_NEGATIVE_WAYS; w++) {
            if (vfs_negative_cache.slots[b][w].parent == parent) {
                vfs_negative_cache.slots[b][w].parent = NULL;
                vfs_negative_cache.active--;
            }
        }
    }
}

static const struct vfs_negative_entry *vfs_negative_lookup_locked(const struct kernel_vfs_dentry *parent, uint32_t dir_seq,
    const char *name, size_t length, uint32_t hash)
{
    if (!vfs_negative_cache.active || !length || length > VFS_NEGATIVE_NAME_MAX) return NULL;
    unsigned b = vfs_negative_bucket(parent, hash);
    for (unsigned w = 0; w < VFS_NEGATIVE_WAYS; w++) {
        const struct vfs_negative_entry *e = &vfs_negative_cache.slots[b][w];
        if (e->parent == parent && e->dir_seq == dir_seq && e->name_hash == hash &&
            e->length == length && !memcmp(e->name, name, length))
            return e;
    }
    return NULL;
}

static void vfs_negative_insert(struct kernel_vfs_dentry *parent, uint32_t dir_seq,
    const char *name, size_t length)
{
    if (!length || length > VFS_NEGATIVE_NAME_MAX) return;
    uint32_t hash = 2166136261U;
    for (size_t i = 0; i < length; i++) hash = (hash ^ (unsigned char)name[i]) * 16777619U;
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    struct kernel_vfs_node *dir = parent->file.private_data;
    if (parent->detached || dir->unlinked || !parent->index_height) return;
    unsigned b = vfs_negative_bucket(parent, hash);
    for (unsigned w = 0; w < VFS_NEGATIVE_WAYS; w++) {
        struct vfs_negative_entry *e = &vfs_negative_cache.slots[b][w];
        if (e->parent == parent && e->name_hash == hash &&
            e->length == length && !memcmp(e->name, name, length)) {
            forget_negative_hint(e);
            e->dir_seq = dir_seq;
            return;
        }
    }
    unsigned way = vfs_negative_cache.next_way[b] & (VFS_NEGATIVE_WAYS - 1U);
    vfs_negative_cache.next_way[b] = (uint8_t)(way + 1U);
    struct vfs_negative_entry *slot = &vfs_negative_cache.slots[b][way];
    forget_negative_hint(slot);
    if (!slot->parent) vfs_negative_cache.active++;
    slot->parent = parent;
    slot->dir_seq = dir_seq;
    slot->name_hash = hash;
    slot->length = (uint8_t)length;
    memcpy(slot->name, name, length);
}

#define VFS_MUTATION_SCOPE(name, mount) KERNEL_LOCK_SCOPE(name); kernel_vfs_mutation_lock(mount,&name)
#define VFS_FILE_MUTATION_SCOPE(name, file) KERNEL_LOCK_SCOPE(name); \
    if (!(file)->write_lease) kernel_vfs_mutation_lock((file)->mount,&name)

/* The live inode keeps the three DAC fields together. Callers retain the
 * namespace/inode qualification through mutations; reads take a small snapshot. */
int kernel_vfs_dac_permission(uint32_t mode, uint32_t uid, uint32_t gid,
    unsigned access, const struct kernel_credentials *cred)
{
    unsigned granted=mode;
    if (cred->fsuid==uid) granted=mode>>6;
    /* Group membership cannot affect an access bit shared by both classes. */
    else if (((mode^(mode>>3))&access&7U) && kernel_credentials_in_group(cred,gid))
        granted=mode>>3;
    if (!(access & ~granted & 7U)) return 0;
    int directory = (mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR;
    if (kernel_credentials_capable(cred, KERNEL_CAP_DAC_OVERRIDE) &&
        (directory || !(access & 1U) || (mode & 0111U))) return 0;
    if (kernel_credentials_capable(cred, KERNEL_CAP_DAC_READ_SEARCH) &&
        (directory ? !(access & 2U) : access == 4U)) return 0;
    return -KERNEL_EACCES;
}
uint32_t kernel_vfs_node_attributes(const struct kernel_vfs_node *node)
{
    return __atomic_load_n(&node->attributes,__ATOMIC_ACQUIRE);
}

static int node_dac_permission(struct kernel_vfs_node *node,
    const struct kernel_credentials *cred,unsigned access)
{
    if ((access & 2U) && (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_IMMUTABLE)) return -KERNEL_EPERM;
    const struct kernel_vfs_backend *ops=node->instance->ops;
    if (ops->permission) return ops->permission(node,cred,access);
    if (ops->acl_permission) {
        if (!access) return 0;
        return ops->acl_permission(node,cred,access);
    }
    return kernel_vfs_dac_permission(node->mode,node->uid,node->gid,access,cred);
}
static int inode_permission(struct kernel_vfs_node *node,unsigned access,int directory_guarded,
    bool inode_guarded)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    uint32_t type=node->mode & KERNEL_VFS_S_IFMT;
    if ((access & 2U) && node->instance->read_only &&
        (type==KERNEL_VFS_S_IFREG || type==KERNEL_VFS_S_IFDIR || type==KERNEL_VFS_S_IFLNK)) return -KERNEL_EROFS;
    /* Type is fixed for this inode identity. A DAC override needs no mutable
     * owner/mode snapshot except the execute-bit check on non-directories. */
    if (!access || (!(access&2U) && !node->instance->ops->acl_permission && kernel_credentials_capable(cred,KERNEL_CAP_DAC_OVERRIDE) &&
        (!(access & 1U) || (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR))) return 0;
    /* Directory chmod/chown/ACL changes take the namespace writer already
     * excluded by this path walk. Reuse that qualification for the DAC/ACL
     * snapshot; backend-specific dynamic permission still uses inode I/O. */
    KERNEL_LOCK_SCOPE(io);
    if (!inode_guarded &&
        (!directory_guarded || type!=KERNEL_VFS_S_IFDIR || node->instance->ops->permission))
        kernel_vfs_node_lock(node,&io,0);
    return node_dac_permission(node,cred,access);
}
int kernel_vfs_file_noappend_allowed(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node) __builtin_trap();
    return !(kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_APPEND);
}

static int file_noatime_allowed(const struct kernel_vfs_file *file,bool inode_guarded)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (kernel_credentials_capable(cred,KERNEL_CAP_FOWNER)) return 1;
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node) return 0;
    KERNEL_LOCK_SCOPE(io);
    if (!inode_guarded) kernel_vfs_node_lock(node,&io,0);
    return cred->fsuid==node->uid;
}

int kernel_vfs_file_noatime_allowed(const struct kernel_vfs_file *file)
{
    return file_noatime_allowed(file,false);
}

int kernel_vfs_file_mincore_allowed(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    const struct kernel_credentials *cred = kernel_credentials_current();
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node, &io, 0);
    if (cred->fsuid == node->uid || kernel_credentials_capable(cred, KERNEL_CAP_FOWNER)) return 1;
    if (kernel_vfs_mount_is_readonly(file->mount)) return 0;
    return !node_dac_permission(node,cred,2U);
}

static int path_permission(struct kernel_vfs_path *path,unsigned access,bool inode_guarded)
{
    if (!path || !path->file.private_data) return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if ((access & 2U) && kernel_vfs_mount_is_readonly(path->file.mount) &&
        ((path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG ||
         (path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR ||
         (path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK)) return -KERNEL_EROFS;
    return inode_permission(path->file.private_data,access,0,inode_guarded);
}

static int device_permission(const struct kernel_vfs_stat *stat,unsigned access)
{
    if (!stat->rdev) return 0;
    return kernel_bpf_device_check((stat->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFCHR ?
            KERNEL_DEVICE_CHAR : KERNEL_DEVICE_BLOCK, stat->rdev,
            (access & KERNEL_VFS_MAY_READ ? KERNEL_DEVICE_READ : 0) |
            (access & KERNEL_VFS_MAY_WRITE ? KERNEL_DEVICE_WRITE : 0));
}

int kernel_vfs_path_permission(struct kernel_vfs_path *path, unsigned access)
{
    int result=path_permission(path,access,false);
    if (result) return result;
    unsigned type=path->file.mode & KERNEL_VFS_S_IFMT;
    if ((type==KERNEL_VFS_S_IFCHR || type==KERNEL_VFS_S_IFBLK) && kernel_bpf_device_active()) {
        struct kernel_vfs_stat stat;
        result=kernel_vfs_path_stat(path,&stat);
        if (!result) result=device_permission(&stat,access);
    }
    return result;
}
int kernel_vfs_chmod_allowed(uint32_t uid,uint32_t gid,uint32_t *mode)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (cred->fsuid != uid && !kernel_credentials_capable(cred,KERNEL_CAP_FOWNER))
        return -KERNEL_EPERM;
    if ((*mode & 02000U) && !kernel_credentials_in_group(cred,gid) &&
        !kernel_credentials_capable(cred,KERNEL_CAP_FSETID)) *mode &= ~02000U;
    return 0;
}
int kernel_vfs_chown_allowed(uint32_t old_uid,uint32_t old_gid,uint32_t mode,uint32_t uid,uint32_t gid)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    int privileged=kernel_credentials_capable(cred,KERNEL_CAP_CHOWN);
    if (uid!=UINT32_MAX && !(cred->fsuid==old_uid && uid==old_uid) && !privileged)
        return -KERNEL_EPERM;
    if (gid!=UINT32_MAX && !(cred->fsuid==old_uid &&
        (gid==old_gid || kernel_credentials_in_group(cred,gid))) && !privileged)
        return -KERNEL_EPERM;
    /* notify_change turns an actual set-ID removal into ATTR_MODE. Even an
     * otherwise empty chown must satisfy that attribute's owner check. */
    if (kernel_vfs_chown_mode(mode,old_gid,gid==UINT32_MAX?old_gid:gid)!=mode && cred->fsuid!=old_uid &&
        !kernel_credentials_capable(cred,KERNEL_CAP_FOWNER)) return -KERNEL_EPERM;
    return 0;
}

uint32_t kernel_vfs_chown_mode(uint32_t mode,uint32_t old_gid,uint32_t new_gid)
{
    if ((mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) return mode;
    const struct kernel_credentials *cred=kernel_credentials_current();
    uint32_t original=mode;
    mode &= ~04000U;
    if ((mode & 0010U) || (!kernel_credentials_in_group(cred,old_gid) &&
        !kernel_credentials_capable(cred,KERNEL_CAP_FSETID))) mode &= ~02000U;
    /* Linux first removes set-ID against the old inode. Only an actual MODE
     * update passes the remaining SGID through the requested group's check. */
    if (mode!=original && !kernel_credentials_in_group(cred,new_gid) &&
        !kernel_credentials_capable(cred,KERNEL_CAP_FSETID)) mode &= ~02000U;
    return mode;
}
uint32_t kernel_vfs_write_mode(uint32_t mode,uint32_t gid)
{
    if (kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_FSETID)) return mode;
    return (mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG ? kernel_vfs_chown_mode(mode,gid,gid) : mode;
}
int kernel_vfs_inode_times_allowed(struct kernel_vfs_node *node,const struct kernel_vfs_timespec times[2])
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    int touch=!times || (times[0].nanoseconds==KERNEL_VFS_UTIME_NOW && times[1].nanoseconds==KERNEL_VFS_UTIME_NOW);
    uint32_t denied=touch ? KERNEL_VFS_INODE_IMMUTABLE : KERNEL_VFS_INODE_PROTECTED;
    if (kernel_vfs_node_attributes(node)&denied) return -KERNEL_EPERM;
    if (cred->fsuid==node->uid || kernel_credentials_capable(cred,KERNEL_CAP_FOWNER)) return 0;
    if (touch)
        return node_dac_permission(node,cred,2U);
    return -KERNEL_EPERM;
}
void kernel_vfs_creation_identity(uint32_t parent_mode,uint32_t parent_gid,
    uint32_t *mode,uint32_t *uid,uint32_t *gid)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    *uid=cred->fsuid; *gid=cred->fsgid;
    if (parent_mode & 02000U) {
        *gid=parent_gid;
        if ((*mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) *mode |= 02000U;
        else if ((mode[0] & 0010U) && !kernel_credentials_in_group(cred,parent_gid) &&
                 !kernel_credentials_capable(cred,KERNEL_CAP_FSETID)) *mode &= ~02000U;
    }
}
static int directory_target_allowed(struct kernel_vfs_path *parent,struct kernel_vfs_path *target)
{
    struct kernel_vfs_node *dir=parent->file.private_data;
    const struct kernel_credentials *cred=kernel_credentials_current();
    struct kernel_vfs_node *node=target->file.private_data;
    if (node->swap_active || (kernel_vfs_node_attributes(dir)&KERNEL_VFS_INODE_APPEND) ||
        (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_PROTECTED)) return -KERNEL_EPERM;
    uint32_t parent_mode=dir->mode,parent_uid=dir->uid,target_uid=node->uid;
    struct kernel_vfs_stat stat;
    int result;
    if(dir->instance->ops->permission){
        result=dir->instance->ops->stat(&parent->file,&stat);if(result)return result;
        parent_mode=stat.mode;parent_uid=stat.uid;
    }
    if(node->instance->ops->permission){
        result=node->instance->ops->stat(&target->file,&stat);if(result)return result;
        target_uid=stat.uid;
    }
    if ((parent_mode & 01000U) && cred->fsuid!=parent_uid && cred->fsuid!=target_uid &&
        !kernel_credentials_capable(cred,KERNEL_CAP_FOWNER)) return -KERNEL_EPERM;
    return 0;
}
static int directory_mutation_allowed(struct kernel_vfs_path *parent,struct kernel_vfs_path *target)
{
    /* Parent permissions are protected by the namespace writer. Taking
     * the parent I/O lock under the target lock would reverse inode order. */
    int result=node_dac_permission(parent->file.private_data,kernel_credentials_current(),3U);
    if (result || !target) return result;
    return directory_target_allowed(parent,target);
}
int kernel_vfs_exec_metadata(struct kernel_vfs_file *file,struct kernel_vfs_exec_metadata *out, int read_filecap)
{
    if (!file || !file->exec_lease || !file->private_data || !out) return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(file->mount));
    const struct kernel_vfs_file *data=kernel_vfs_data_file(file);
    struct kernel_vfs_node *node=data->private_data;
    KERNEL_LOCK_SCOPE(io);kernel_vfs_node_lock(node,&io,0);
    const struct kernel_credentials *cred=kernel_credentials_current();
    *out=(struct kernel_vfs_exec_metadata){.mode=node->mode,.uid=node->uid,.gid=node->gid,
        .nosuid=file->mount->nosuid || (node->instance->user_owner &&
            !kernel_userns_can_see(node->instance->user_owner,cred->user_namespace)),
        .readable=!node_dac_permission(node,cred,4U)};
    return read_filecap && !out->nosuid && node->instance->ops->exec_metadata
        ? node->instance->ops->exec_metadata(node,out) : 0;
}

static int xattr_permission(struct kernel_vfs_node *node, const char *name, int write)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (!strncmp(name,"user.",5)) {
        uint32_t type=node->mode & KERNEL_VFS_S_IFMT;
        if (type!=KERNEL_VFS_S_IFREG && type!=KERNEL_VFS_S_IFDIR)
            return write ? -KERNEL_EPERM : -KERNEL_ENODATA;
        if (write && type==KERNEL_VFS_S_IFDIR && (node->mode & 01000U) &&
            cred->fsuid!=node->uid && !kernel_credentials_capable(cred,KERNEL_CAP_FOWNER))
            return -KERNEL_EPERM;
        int result=node_dac_permission(node,cred,write?2U:4U);
        return result ? result : name[5] ? 0 : -KERNEL_EINVAL;
    }
    if (!strncmp(name,"trusted.",8)) {
        if (!kernel_credentials_capable(cred,KERNEL_CAP_SYS_ADMIN)) return write ? -KERNEL_EPERM : -KERNEL_ENODATA;
        return name[8] ? 0 : -KERNEL_EINVAL;
    }
    if (!strncmp(name,"security.",9)) {
        if (write && !kernel_credentials_capable(cred,!strcmp(name,"security.capability") ? KERNEL_CAP_SETFCAP : KERNEL_CAP_SYS_ADMIN))
            return -KERNEL_EPERM;
        return name[9] ? 0 : -KERNEL_EINVAL;
    }
    return -KERNEL_EOPNOTSUPP;
}
static int capability_header(const void *value, size_t size, uint32_t *magic)
{
    if (size!=20 && size!=24) return -KERNEL_EINVAL;
    memcpy(magic,value,4);
    uint32_t revision=size==20 ? 0x02000000U : 0x03000000U;
    return (*magic & ~1U)==revision ? 0 : -KERNEL_EINVAL;
}
static void namespace_node_lock(struct kernel_vfs_node *,struct kernel_vfs_namespace_guard *,int);
static void notify_file_at(const struct kernel_vfs_file *,const struct kernel_vfs_path *,uint32_t);
static int set_file_times(struct kernel_vfs_file *,struct kernel_vfs_path *,
    const struct kernel_vfs_timespec [2]);
static int set_file_mode(struct kernel_vfs_file *,struct kernel_vfs_path *,uint32_t);
static int set_file_owner(struct kernel_vfs_file *,struct kernel_vfs_path *,uint32_t,uint32_t);
static int sync_changed_metadata(struct kernel_vfs_mount *mount, uint64_t mask)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    if (!(kernel_vfs_super_sync_flags(instance) & mask) || !instance->ops->sync_metadata)
        return 0;
    VFS_MUTATION_SCOPE(configuration,mount);
    if (instance->quiescing) return -KERNEL_EIO;
    if (instance->read_only) return 0;
    return instance->ops->sync_metadata(mount);
}
static int file_xattr(struct kernel_vfs_file *file,struct kernel_vfs_path *path, enum kernel_xattr_operation op,
    const char *name, void *value, size_t size, uint32_t flags)
{
    KERNEL_SERVICE_SCOPE_IF(service,file && kernel_vfs_namespace_requires_cpu0(file->mount));
    if (!file || !file->private_data || !file->mount || op>KERNEL_XATTR_REMOVE) return -KERNEL_EINVAL;
    struct kernel_vfs_node *node=file->private_data;
    struct kernel_vfs_instance *instance=node->instance;
    int write=op==KERNEL_XATTR_SET || op==KERNEL_XATTR_REMOVE;
    int acl=op!=KERNEL_XATTR_LIST && (!strcmp(name,KERNEL_ACL_ACCESS) ||
                                     !strcmp(name,KERNEL_ACL_DEFAULT));
    if (acl && op==KERNEL_XATTR_SET) {
        uint32_t version=0;
        if (size==4) memcpy(&version,value,4);
        if (!size || (size==4 && version==2)) op=KERNEL_XATTR_REMOVE;
        else {int result=kernel_acl_validate(value,size);if (result) return result;}
    }
    KERNEL_LOCK_SCOPE(operation);
    if (write) kernel_vfs_file_write_lock(file,&operation);
    KERNEL_LOCK_SCOPE(mutation);
    if (write && !file->write_lease) kernel_vfs_mutation_lock(file->mount,&mutation);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    if (acl && write) namespace_node_lock(node,&namespace_guard,1);
    KERNEL_LOCK_SCOPE(inode);
    kernel_vfs_node_lock(node,&inode,write);
    if (instance->quiescing) return -KERNEL_EIO;
    if (write && kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    int cap=op!=KERNEL_XATTR_LIST && !strcmp(name,"security.capability");
    uint32_t magic=0;
    /* Linux validates a nonempty filecap header before checking CAP_SETFCAP. */
    if (cap && op==KERNEL_XATTR_SET && size) {
        int result=capability_header(value,size,&magic);if (result) return result;
        if (!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SETFCAP)) return -KERNEL_EPERM;
        if (size==24) {
            uint32_t root;memcpy(&root,(char *)value+20,4);
            if (root==UINT32_MAX) return -KERNEL_EINVAL;
        }
    }
    if (write && (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_PROTECTED)) return -KERNEL_EPERM;
    if (acl) {
        if (!instance->ops->acl_permission || (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK)
            return -KERNEL_EOPNOTSUPP;
        if (write && !strcmp(name,KERNEL_ACL_DEFAULT) &&
            (node->mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR)
            return op==KERNEL_XATTR_SET ? -KERNEL_EACCES : 0;
        if (write && kernel_credentials_current()->fsuid!=node->uid &&
            !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_FOWNER)) return -KERNEL_EPERM;
        flags=0; /* Linux ACL operations do not use XATTR_CREATE/REPLACE. */
    } else if (op!=KERNEL_XATTR_LIST) {
        int result=xattr_permission(node,name,write && !(cap && op==KERNEL_XATTR_SET));
        if (result) return result;
    }
    if (!instance->ops->xattr) return op==KERNEL_XATTR_LIST ? 0 : -KERNEL_EOPNOTSUPP;
    if (write && instance->ops->copy_up) {
        kernel_lock_scope_release(&inode);
        int result=instance->ops->copy_up(file);
        if (result) return result;
        kernel_vfs_node_lock(node,&inode,1);
    }
    if (op==KERNEL_XATTR_LIST) flags=kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN) ? KERNEL_XATTR_LIST_TRUSTED : 0;
    if (cap && op==KERNEL_XATTR_GET) {
        unsigned char raw[24];
        int result=instance->ops->xattr(node,op,name,raw,sizeof(raw),0);
        if (result<0) return result==-KERNEL_ERANGE ? -KERNEL_EINVAL : result;
        if (capability_header(raw,(size_t)result,&magic)) return -KERNEL_EINVAL;
        if (result==24) {
            uint32_t root;memcpy(&root,raw+20,4);
            if (root==UINT32_MAX) return -KERNEL_EOVERFLOW;
            if (!root) {magic=0x02000000U|(magic & 1U);memcpy(raw,&magic,4);result=20;}
        }
        if (size && size<(size_t)result) return -KERNEL_ERANGE;
        if (size) memcpy(value,raw,(size_t)result);
        return result;
    }
    int result=instance->ops->xattr(node,op,name,value,size,flags);
    if (!result && write) {
        notify_file_at(file,path,VFS_NOTIFY_ATTRIB);
        kernel_lock_scope_release(&inode);
        kernel_vfs_namespace_guard_release(&namespace_guard);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}
int kernel_vfs_file_xattr(struct kernel_vfs_file *file,enum kernel_xattr_operation op,
    const char *name,void *value,size_t size,uint32_t flags)
{
    return file_xattr(file,file?file->path:NULL,op,name,value,size,flags);
}

int kernel_vfs_path_xattr(struct kernel_vfs_path *path, enum kernel_xattr_operation op,
    const char *name, void *value, size_t size, uint32_t flags)
{
    return path ? file_xattr(&path->file,path,op,name,value,size,flags) : -KERNEL_EINVAL;
}

static int vfs_open_raw(struct kernel_vfs_mount *mount,
                        const char *path, uint64_t inode_number,
                        uint32_t inode_mode,
                        struct kernel_vfs_file *file);
static int vfs_create_raw(struct kernel_vfs_mount *mount,
                          struct kernel_vfs_node *parent, const char *path,
                          uint32_t mode,
                          struct kernel_vfs_file *file,uint32_t umask);
static int vfs_mkdir_raw(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path,
                         uint32_t mode,uint32_t umask);
static int vfs_unlink_raw(struct kernel_vfs_mount *mount,
                          uint64_t parent_inode, const char *path);
static int vfs_rmdir_raw(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path);
static void kernel_vfs_try_release_orphan(struct kernel_vfs_node *node);
static int finish_executable_open(struct kernel_vfs_file *file, int result);
static void release_path_pin(struct kernel_vfs_path **path);

enum vfs_trailing_policy {
    VFS_TRAILING_NOFOLLOW,
    VFS_TRAILING_FOLLOW,
    VFS_TRAILING_PRESERVE,
    VFS_TRAILING_CREATE,
};

static int mount_put(struct kernel_vfs_mount *);
static uint32_t mount_references(const struct kernel_vfs_mount *mount)
{ return __atomic_load_n(&mount->references,__ATOMIC_RELAXED); }

int kernel_vfs_mount_view_acquire_locked(struct kernel_vfs_mount *mount)
{
    uint32_t references=mount_references(mount);
    if (!references || references==UINT32_MAX) return -KERNEL_EOVERFLOW;
    /* Only final release and acquisition are serialized here. An ordinary
     * put may decrement this word concurrently. */
    __atomic_fetch_add(&mount->references,1,__ATOMIC_RELAXED);
    return 0;
}
static struct kernel_vfs_path *find_location(struct kernel_vfs_mount *,struct kernel_vfs_dentry *);
static int dentry_acquire(struct kernel_vfs_dentry *);
static void dentry_release(struct kernel_vfs_dentry **);
static void release_node_pin(struct kernel_vfs_node **);
static struct kernel_vfs_node *find_stat_node(struct kernel_vfs_instance *,uint64_t);

struct vfs_walk_stat {
    struct kernel_vfs_stat *stat;
    struct kernel_vfs_statx_extra *extra;
};

struct vfs_walk_readlink {
    char *buffer;
    size_t size, *count;
};

static void statx_mount_info(struct kernel_vfs_mount *mount,
    struct kernel_vfs_stat *stat,struct kernel_vfs_statx_extra *extra)
{
    if (mount) extra->mount_id=extra->request&KERNEL_VFS_STATX_MNT_ID_UNIQUE ?
        kernel_vfs_unique_mount_id(mount->id) : mount->id;
    stat->attributes_mask|=KERNEL_VFS_STATX_ATTR_MOUNT_ROOT;
}

static inline void clear_mount_expiry(struct kernel_vfs_mount *mount)
{
    if (*(const volatile uint32_t *)&mount->expiry_mark)
        __atomic_store_n(&mount->expiry_mark,0U,__ATOMIC_RELAXED);
}

struct vfs_path_walk {
    const struct kernel_vfs_path *start, *root;
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_mount *mount_owner;
    struct kernel_vfs_dentry *directory_owner;
    struct kernel_vfs_path *component,*terminal,*local_directory;
    struct kernel_vfs_namespace_guard guard;
    struct kernel_lock_guard mutation;
    struct kernel_service_scope service;
    struct kernel_vfs_node *directory;
    struct kernel_vfs_path **pathless_link;
    struct kernel_vfs_path *create_parent;
    const struct vfs_walk_stat *stat;
    const struct vfs_walk_readlink *readlink;
    uint32_t missing_observed;
    unsigned final_write, resolve;
    bool cached_prefix;
    bool mkdir;
    bool readlink_terminal;
    uint64_t topology_generation;
};
static void path_walk_release(struct vfs_path_walk *walk)
{
    kernel_vfs_namespace_guard_release(&walk->guard);
    kernel_lock_scope_release(&walk->mutation);
    if (walk->directory_owner) dentry_release(&walk->directory_owner);
    walk->local_directory=NULL;
    if (walk->mount_owner) { (void)mount_put(walk->mount_owner);walk->mount_owner=NULL; }
    kernel_service_scope_end(&walk->service);
    walk->service.entered=0;
    walk->mount=NULL;
    walk->directory=NULL;
}

static int readlink_walk_inode(struct vfs_path_walk *walk, struct kernel_vfs_mount *mount,
                               uint64_t inode)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    const struct vfs_walk_readlink *link = walk->readlink;
    kernel_vfs_namespace_guard_release(&walk->guard);
    kernel_lock_scope_release(&walk->mutation);
    int result = instance->ops->readlink_inode(instance, inode, link->buffer, link->size, link->count);
    if (!result) clear_mount_expiry(mount);
    return result;
}
static int sync_directory_change(struct vfs_path_walk *walk, struct kernel_vfs_mount *mount)
{
    if (!(kernel_vfs_super_sync_flags(mount->private_data) & VFS_MS_SYNC_FLAGS)) return 0;
    /* The name is visible. Keep the reconfiguration owner, but release the
     * directory lock before waiting for the backend's durable target. */
    kernel_vfs_namespace_guard_release(&walk->guard);
    return sync_changed_metadata(mount,VFS_MS_SYNC_FLAGS);
}
static int namespace_is_parallel(const struct kernel_vfs_instance *instance)
{ return __atomic_load_n(&instance->namespace_parallel,__ATOMIC_ACQUIRE); }

static inline void namespace_write_begin(struct kernel_vfs_namespace_guard *guard,
    uint32_t *seq)
{
    /* Cached misses may outlive a full turn of the sequence counter.
     * The namespace writer excludes new misses for this set of names. */
    if (__builtin_expect(*seq == UINT32_MAX - 1U, 0)) {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        memset(&vfs_negative_cache, 0, sizeof(vfs_negative_cache));
    }
    guard->seq = seq;
    vfs_seq_write_begin(seq);
}

/* Serial readers and writers own the same mutex. Only the first writer
 * sharing that mutex opens the sequence and closes it on guard release. */
static inline void serial_namespace_write_begin(struct kernel_vfs_instance *instance,
    struct kernel_vfs_namespace_guard *guard)
{
    if (instance->ops->access_cached && !(instance->namespace_seq & 1U))
        namespace_write_begin(guard, &instance->namespace_seq);
}

/* Device discovery can publish a whole set of names without walking paths. */
void kernel_vfs_serial_writer_lock(struct kernel_vfs_mount *mount, struct kernel_vfs_namespace_guard *guard)
{
    kernel_vfs_namespace_lock(mount,guard);
    serial_namespace_write_begin(mount->private_data,guard);
}

static void namespace_node_lock(struct kernel_vfs_node *node,
    struct kernel_vfs_namespace_guard *guard, int write)
{
    struct kernel_vfs_instance *instance = node->instance;
    if (!namespace_is_parallel(instance)) {
        if (write) kernel_vfs_serial_writer_lock(node->mount,guard);
        else kernel_vfs_namespace_lock(node->mount,guard);
        return;
    }
    if (kernel_lock_held(&node->namespace_lock, write)) return;
    if (write) {
        kernel_rwlock_write(&node->namespace_lock, &guard->lock);
        if (guard->lock.lock && instance->ops->access_cached)
            namespace_write_begin(guard, &node->namespace_seq);
    } else {
        kernel_rwlock_read(&node->namespace_lock, &guard->lock);
    }
}
struct namespace_guards {
    struct kernel_vfs_namespace_guard guard[4];
    unsigned count;
};
static void namespace_guards_release(struct namespace_guards *guards)
{
    while (guards->count) kernel_vfs_namespace_guard_release(&guards->guard[--guards->count]);
}
static int namespace_nodes_lock(struct namespace_guards *guards,
    struct kernel_vfs_node **nodes, unsigned count)
{
    if (guards->count || !count || count>4) __builtin_trap();
    for (unsigned i=1;i<count;i++) {
        struct kernel_vfs_node *node=nodes[i];unsigned j=i;
        while (j && nodes[j-1]->inode>node->inode) { nodes[j]=nodes[j-1];j--; }
        nodes[j]=node;
    }
    for (unsigned i=1;i<count;i++) if (nodes[i]->inode==nodes[i-1]->inode && nodes[i]!=nodes[i-1]) {
        /* A deleted dirfd can outlive disk inode reuse. Its old directory
         * is no longer a mutation endpoint, even though the object is alive. */
        if (nodes[i]->unlinked || nodes[i]->retired || nodes[i-1]->unlinked || nodes[i-1]->retired)
            return -KERNEL_ENOENT;
        __builtin_trap();
    }
    for (unsigned i=0;i<count;i++) {
        if (i && nodes[i]==nodes[i-1]) continue;
        namespace_node_lock(nodes[i],&guards->guard[guards->count],1);
        if (guards->guard[guards->count].lock.lock) guards->count++;
    }
    return 0;
}
/* Link sources and removal/replacement targets share retirement state with
 * FD operations. Parent metadata and a rename source use backend inode locks. */
static void namespace_inode_lock(struct kernel_vfs_node *node,
    struct kernel_lock_guard *guard)
{
    if (node->instance->ops->data_file) return;
    if (namespace_is_parallel(node->instance) ||
        (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR)
        kernel_vfs_node_lock(node, guard, 1);
}
static __attribute__((noinline)) int path_walk_change_mode(struct vfs_path_walk *walk,
    struct kernel_vfs_path *path, int write, int use_local_directory, int parallel,
    struct kernel_lock_offer *offer)
{
    struct kernel_vfs_mount *mount=path->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_node *node=path->file.private_data;
    int keep_mount=walk->mount==mount && parallel && !write && !walk->mutation.lock;
    if (keep_mount) {
        kernel_vfs_namespace_guard_release(&walk->guard);
        if (walk->directory_owner) dentry_release(&walk->directory_owner);
        walk->local_directory=NULL;
    } else path_walk_release(walk);
    /* The dentry keeps both lock storage and the final close alive until
     * qualifications are dropped. A node pin alone would allow last close
     * under the directory guard after a concurrent rmdir. */
    int crossing=(!walk->start || walk->start->file.mount!=mount) &&
        (!walk->root || walk->root->file.mount!=mount);
    int anchored=(walk->start && walk->start->dentry==path->dentry) ||
        (walk->root && walk->root->dentry==path->dentry);
    if (!crossing && !write && use_local_directory) {
        walk->local_directory=path;
    } else if ((parallel || crossing) && !anchored) {
        if (dentry_acquire(path->dentry)) return -KERNEL_EOVERFLOW;
        walk->directory_owner=path->dentry;
    }
    if (crossing && !keep_mount) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (kernel_vfs_mount_view_acquire_locked(mount)) return -KERNEL_EOVERFLOW;
        walk->mount_owner=mount;
    }
#if BOAROS_USER_SMP
    if (!keep_mount && kernel_vfs_namespace_requires_cpu0(mount))
        kernel_service_scope_begin(&walk->service);
#endif
    if (write) kernel_vfs_mutation_lock(mount,&walk->mutation);
#if BOAROS_USER_SMP
    if (offer) {
        kernel_rwlock_write_offer(&node->namespace_lock,&walk->guard.lock,offer);
        if (offer->completed) return 0;
        namespace_write_begin(&walk->guard,&node->namespace_seq);
    } else
#else
    (void)offer;
#endif
        namespace_node_lock(node,&walk->guard,write);
    walk->mount=mount;
    walk->directory=node;
    return instance->quiescing ? -KERNEL_EIO : 0;
}
static inline int path_walk_select_mode(struct vfs_path_walk *walk,
    struct kernel_vfs_path *path, int write, int use_local_directory)
{
    struct kernel_vfs_mount *mount=path->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    int parallel=namespace_is_parallel(instance);
    if (walk->mount==mount && (!write || walk->mutation.lock ||
        kernel_lock_held(&instance->reconfiguration,0)) && (!parallel ||
        (walk->directory==path->file.private_data && (!write || walk->guard.lock.write)))) {
        /* A caller holding reconfiguration may reuse the prefix read
         * guard for the final mutation instead of changing lock mode. */
        if (write && !parallel) serial_namespace_write_begin(instance, &walk->guard);
        return 0;
    }
    return path_walk_change_mode(walk,path,write,use_local_directory,parallel,NULL);
}
static int path_walk_select(struct vfs_path_walk *walk,struct kernel_vfs_path *path)
{ return path_walk_select_mode(walk,path,0,0); }
#define VFS_PATH_WALK(name, initial, boundary) \
    struct vfs_path_walk name __attribute__((cleanup(path_walk_release))) = { \
        .start=(initial), .root=(boundary) }

static int resolve_object(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root,
                          const char *path, size_t length, int follow_final,
                          int allow_missing_final,
                          int allow_missing_trailing,
                          enum vfs_trailing_policy follow_trailing_final,
                          struct kernel_vfs_path **owner,
                          char missing_name[256], struct vfs_path_walk *walk);

static void release_path(struct kernel_heap *heap, char *work)
{
    kernel_heap_release(heap, work);
}

uint64_t kernel_vfs_allocate_mount_id(void)
{
    static uint64_t next = 1;
    kernel_task_lock_guard irq = {0};
    kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
    if (next >= UINT64_MAX-KERNEL_VFS_MOUNT_UNIQUE_ID_BASE) __builtin_trap();
    uint64_t id = next++;
    kernel_task_lock_release(&irq);
    return id;
}

uint32_t kernel_vfs_reap_pending;
static struct kernel_vfs_instance *pending_instances, *retired_instances, *active_instances;
static struct kernel_vfs_mount *retired_mount_trees;
static void detach_retired_mount_tree(struct kernel_vfs_mount *);
static void propagation_forget(struct kernel_vfs_mount *);
static int enter_mounts(struct kernel_vfs_path **,unsigned);
static int dentry_acquire(struct kernel_vfs_dentry *);
static void dentry_release(struct kernel_vfs_dentry **);
static void dentry_cache_trim(struct kernel_vfs_instance *,size_t);
static void dentry_cache_trim_bounded(struct kernel_vfs_instance *,size_t,size_t);
static struct kernel_vfs_path *reuse_path_locked(struct kernel_vfs_mount *,
    struct kernel_vfs_dentry *);
static int path_wrap(struct kernel_vfs_mount *,struct kernel_vfs_dentry *,struct kernel_vfs_path **);
static int path_wrap_new(struct kernel_vfs_mount *,struct kernel_vfs_dentry **,
    struct kernel_vfs_path **,bool,bool *);
static int path_walk_wrap(struct kernel_vfs_mount *,struct kernel_vfs_dentry *,
    struct kernel_vfs_path **,struct vfs_path_walk *);
static int mount_put(struct kernel_vfs_mount *);
static void instance_register(struct kernel_vfs_instance *instance)
{
    if (instance->active_previous) return;
    instance->active_next=active_instances;instance->active_previous=&active_instances;
    if (instance->active_next) instance->active_next->active_previous=&instance->active_next;
    active_instances=instance;
}
static unsigned cache_pressure=100;

unsigned kernel_vfs_cache_pressure(void)
{
    return __atomic_load_n(&cache_pressure,__ATOMIC_RELAXED);
}

void kernel_vfs_set_cache_pressure(unsigned pressure)
{
    __atomic_store_n(&cache_pressure,pressure,__ATOMIC_RELAXED);
}

enum { RECLAIM_DATA=1U, RECLAIM_METADATA=2U };

static int can_reclaim_clean(const struct kernel_vfs_instance *instance,
    const struct physical_page_allocator *allocator,unsigned sources)
{
    int metadata=(sources&RECLAIM_METADATA) &&
        (instance->ops->reclaim_clean || instance->dentry_cache_count);
    int data=(sources&RECLAIM_DATA) && instance->page_cache;
    return (metadata || data) && instance->heap->page_allocator==allocator &&
        instance->backend_mount.state==VFS_MOUNT_STATE_LIVE && !instance->quiescing &&
        !instance->cleanup_running && !instance->cleanup_queued && instance->views;
}

static uint64_t reclaim_instances(struct physical_page_allocator *allocator,uint64_t target_pages,
    unsigned sources,unsigned pressure)
{
    bool count_released=target_pages!=UINT64_MAX || pressure;
    struct kernel_vfs_instance *current=NULL;
    size_t remaining=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for (struct kernel_vfs_instance *it=active_instances;it;it=it->active_next) {
            remaining++;
            if (!current && can_reclaim_clean(it,allocator,sources)) current=it;
        }
        if (current) {
            if (current->transient_owners==SIZE_MAX) __builtin_trap();
            current->transient_owners++;
        }
    }
    uint64_t released=0;
    while (current && remaining--) {
        uint64_t before=count_released?physical_page_available(allocator):0;
        if ((sources&RECLAIM_DATA) && current->page_cache)
            kernel_page_cache_drop_clean(current->page_cache);
        if (sources&RECLAIM_METADATA) {
            struct kernel_io_context *context=kernel_io_context_current();
            if (!context->user_pins && !context->cache_writes) {
                if (!pressure) {
                    dentry_cache_trim(current,0);
                } else if (!context->locks) {
                    /* Convert a page target to a dentry budget. Pressure only
                     * affects the amount of metadata scanned under pressure. */
                    uint64_t per_page=(BOAROS_PAGE_SIZE/sizeof(struct kernel_vfs_dentry)) *
                        (uint64_t)pressure;
                    uint64_t pages=target_pages-released;
                    size_t budget=SIZE_MAX;
                    if (pages<=UINT64_MAX/per_page) {
                        uint64_t scaled=pages*per_page;
                        budget=scaled/100+(scaled%100!=0);
                    }
                    dentry_cache_trim_bounded(current,0,budget);
                }
            }
            if (current->ops->reclaim_clean) current->ops->reclaim_clean(current);
        }
        if (count_released) {
            uint64_t after=physical_page_available(allocator);
            if (after>before) released+=after-before;
        }
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        /* The current owner keeps its registry links alive. Borrow the next
         * eligible instance before returning this owner; never keep a raw
         * next pointer across unlock. New registrations are prepended, and
         * the initial population also bounds this pass. */
        struct kernel_vfs_instance *next=NULL;
        if (released<target_pages && remaining) {
            for (next=current->active_next;next;next=next->active_next)
                if (can_reclaim_clean(next,allocator,sources)) break;
            if (next) {
                if (next->transient_owners==SIZE_MAX) __builtin_trap();
                next->transient_owners++;
            }
        }
        if (!current->transient_owners) __builtin_trap();
        current->transient_owners--;
        current=next;
    }
    return released;
}

uint64_t kernel_vfs_reclaim_clean(struct physical_page_allocator *allocator,uint64_t target_pages)
{
    unsigned pressure=kernel_vfs_cache_pressure();
    return target_pages && pressure ?
        reclaim_instances(allocator,target_pages,RECLAIM_METADATA,pressure) : 0;
}

void kernel_vfs_drop_caches(struct physical_page_allocator *allocator,unsigned flags)
{
    unsigned sources=flags&(RECLAIM_DATA|RECLAIM_METADATA);
    if (sources) (void)reclaim_instances(allocator,UINT64_MAX,sources,0);
}
void kernel_vfs_mount_initialize(struct kernel_vfs_mount *mount)
{
    if (!mount || !mount->private_data || mount->backend_owner) return;
    struct kernel_vfs_instance *instance=mount->private_data;
    uint64_t pages=physical_page_total(instance->heap->page_allocator);
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (!instance->backend_mount.private_data) {
        /* Retaining a name can keep its inode live. Leave the first 128 MiB
         * on the compact budget so names do not displace file data there. */
        const uint64_t reserve=(128U*1024U*1024U)/BOAROS_PAGE_SIZE;
        size_t limit=pages/(UINT64_C(1048576)/BOAROS_PAGE_SIZE);
        if (pages>reserve)
            limit+=(pages-reserve)/(UINT64_C(32768)/BOAROS_PAGE_SIZE);
        instance->dentry_cache_limit=limit<16 ? 16 : limit>32768 ? 32768 : limit;
        instance->backend_mount.private_data=instance;
        instance->backend_mount.id=mount->id;
        instance->device_id=mount->id;
        instance->backend_mount.state=mount->state;
        instance->backend_mount.backend_owner=1;
        instance->backend_mount.source_name=mount->source_name;
        instance->mount_views=1;instance->views=mount;mount->instance_previous=&instance->views;mount->references=1;mount->retired=0;
        mount->read_only=instance->read_only;
    }
    if (mount->state==VFS_MOUNT_STATE_LIVE) instance_register(instance);
    if (mount->release_owner) {
        instance->owner_storage=mount;instance->release_storage=mount->release_owner;
    }
}
/* Creation has not yet published any view of this instance. Bind mounts and
 * namespace clones borrow the same source for their whole lifetime. */
int kernel_vfs_mount_set_source(struct kernel_vfs_mount *mount,const char *source)
{
    if (!*source) return 0;
    struct kernel_vfs_instance *instance=mount->private_data;
    size_t bytes=strlen(source)+1;
    char *name;
    if (kernel_heap_allocate(instance->heap,bytes,(void **)&name)) return -KERNEL_ENOMEM;
    memcpy(name,source,bytes);
    instance->owned_source_name=name;
    instance->backend_mount.source_name=mount->source_name=name;
    return 0;
}

const char *kernel_vfs_mount_type(const struct kernel_vfs_mount *mount)
{
    const char *bpf=kernel_bpf_filesystem_type?kernel_bpf_filesystem_type(mount):NULL;
    if (bpf) return bpf;
    if (kernel_devtmpfs_is_mount && kernel_devtmpfs_is_mount(mount)) return "devtmpfs";
    return ((const struct kernel_vfs_instance *)mount->private_data)->ops->type;
}

static void unqueue_instance(struct kernel_vfs_instance *instance)
{
    if (!instance->cleanup_queued) return;
    struct kernel_vfs_instance **head=instance->cleanup_queued==1 ? &retired_instances : &pending_instances;
    struct kernel_vfs_instance *first=__atomic_load_n(head,__ATOMIC_RELAXED);
    if (first==instance) __atomic_store_n(head,instance->cleanup_next,__ATOMIC_RELEASE);
    else {
        if (!first) __builtin_trap();
        struct kernel_vfs_instance **link=&first->cleanup_next;
        while (*link!=instance) {if (!*link) __builtin_trap();link=&(*link)->cleanup_next;}
        *link=instance->cleanup_next;
    }
    instance->cleanup_next=NULL;instance->cleanup_queued=0;
}
static void notify_inode(struct kernel_vfs_instance *instance,uint64_t inode,
    uint32_t mask,uint32_t cookie,const char *name,int detached)
{
    const struct kernel_vfs_notify_ops *ops=__atomic_load_n(&instance->notify_ops,__ATOMIC_ACQUIRE);
    if (ops) ops->emit(instance,inode,mask,cookie,name,detached);
}

static const struct kernel_fanotify_ops *fanotify_ops(const struct kernel_vfs_instance *instance)
{
    return __atomic_load_n(&instance->fanotify_ops, __ATOMIC_ACQUIRE);
}

static int notify_permission_path(const struct kernel_vfs_file *file,
    const struct kernel_vfs_path *path, uint32_t mask, uint8_t *track_access, bool nowait)
{
    const struct kernel_vfs_node *node = file->private_data;
    struct kernel_vfs_instance *instance = node->instance;
    uint32_t interest = __atomic_load_n(&instance->fanotify_interest, __ATOMIC_ACQUIRE);
    uint32_t wanted = mask | (track_access ? VFS_NOTIFY_ACCESS_PERM : 0);
    if (!(interest & wanted)) return 0;
    if (!(interest & VFS_NOTIFY_ACCESS_PERM)) track_access = NULL;
    const struct kernel_fanotify_ops *ops = fanotify_ops(instance);
    if (!ops) return 0;

    struct kernel_vfs_node *parent = NULL;
    if (__atomic_load_n(&instance->fanotify_parent_interest, __ATOMIC_ACQUIRE) & wanted) {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        const struct kernel_vfs_dentry *entry = path->dentry;
        parent = entry->parent ? entry->parent->file.private_data : NULL;
        if (parent && parent->instance == instance && parent != node) {
            int error = kernel_vfs_node_acquire(parent);
            if (error) return error;
        } else parent = NULL;
    }
    uint32_t directory = (file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? VFS_NOTIFY_ISDIR : 0;
    uint32_t ordered[] = {VFS_NOTIFY_OPEN_EXEC_PERM, VFS_NOTIFY_OPEN_PERM, VFS_NOTIFY_ACCESS_PERM};
    int result = 0;
    if (!(mask & interest)) {
        result = ops->permission(file, path, parent, directory, track_access, nowait);
    } else {
        for (size_t i = 0; i < sizeof(ordered) / sizeof(*ordered); i++) {
            if (!(mask & interest & ordered[i])) continue;
            result = ops->permission(file, path, parent, ordered[i] | directory, track_access, nowait);
            if (result) break;
            track_access = NULL;
        }
    }
    if (parent && kernel_vfs_node_release(&parent)) __builtin_trap();
    return result;
}

static int __attribute__((noinline)) notify_permission(const struct kernel_vfs_file *file,
    struct kernel_vfs_node *node, uint32_t mask, uint8_t *track_access, bool nowait)
{
    unsigned type = file->mode & KERNEL_VFS_S_IFMT;
    if (type != KERNEL_VFS_S_IFREG && type != KERNEL_VFS_S_IFDIR) return 0;
    int result = notify_permission_path(file, file->path, mask, track_access, nowait);
    if (result || !node->instance->ops->event_backing) return result;

    struct kernel_vfs_path *backing = node->instance->ops->event_backing(node);
    if (backing) {
        struct kernel_vfs_file real = backing->file;
        real.mount = &((struct kernel_vfs_node *)real.private_data)->instance->backend_mount;
        result = notify_permission_path(&real, backing, mask, track_access, nowait);
    }
    return result;
}

static inline int fanotify_permission(const struct kernel_vfs_file *file, uint32_t mask,
                                      uint8_t *track_access, bool nowait)
{
    struct kernel_vfs_node *node = file->private_data;
    if (!node || !file->path || file->notify_suppressed) return 0;
    struct kernel_vfs_instance *instance = node->instance;
    uint32_t wanted = mask | (track_access ? VFS_NOTIFY_ACCESS_PERM : 0);
    if (!(__atomic_load_n(&instance->fanotify_interest, __ATOMIC_ACQUIRE) & wanted) &&
        !instance->ops->event_backing) return 0;
    return notify_permission(file, node, mask, track_access, nowait);
}

int kernel_vfs_fanotify_permission(const struct kernel_vfs_file *file, uint32_t mask,
                                   uint8_t *track_access)
{ return fanotify_permission(file, mask, track_access, false); }

int kernel_vfs_fanotify_access_nowait(const struct kernel_vfs_file *file)
{ return fanotify_permission(file, VFS_NOTIFY_ACCESS_PERM, NULL, true); }

static const struct kernel_fanotify_ops *fanotify_interest(
    const struct kernel_vfs_instance *instance, uint32_t mask)
{
    const struct kernel_fanotify_ops *ops = fanotify_ops(instance);
    return ops && (__atomic_load_n(&instance->fanotify_interest, __ATOMIC_ACQUIRE) & mask)
        ? ops : NULL;
}

static void notify_self(const struct kernel_vfs_file *file, uint32_t mask)
{
    const struct kernel_vfs_node *node = file->private_data;
    struct kernel_vfs_instance *instance = node->instance;
    notify_inode(instance, node->inode, mask, 0, NULL, 0);
    const struct kernel_fanotify_ops *ops = fanotify_interest(instance, mask);
    if (ops) {
        /* These events belong to the inode, independent of the alias used
         * for the operation. The file has no reportable mount identity. */
        struct kernel_vfs_file inode = *file;
        inode.mount = &instance->backend_mount;
        inode.path = NULL;
        uint32_t directory = (inode.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR
            ? VFS_NOTIFY_ISDIR : 0;
        ops->notify(&inode, NULL, NULL, NULL, mask | directory);
    }
}

static void notify_link_count(const struct kernel_vfs_path *path)
{
    notify_self(&path->file, VFS_NOTIFY_ATTRIB);
}

static void notify_child(struct kernel_vfs_path *parent, const char *name, uint32_t mask,
    const struct kernel_vfs_file *file, const struct kernel_vfs_handle *handle)
{
    struct kernel_vfs_node *node=parent->file.private_data;
    notify_inode(node->instance,node->inode,mask,0,name,0);
    const struct kernel_fanotify_ops *fanotify = fanotify_interest(node->instance, mask);
    if (fanotify) fanotify->notify_entry(parent, name, file, handle, NULL, NULL, mask);
}

static bool capture_create_handle(const struct kernel_vfs_instance *instance)
{
    return __atomic_load_n(&instance->fanotify_create_targets, __ATOMIC_ACQUIRE) &&
        instance->ops->create_with_handle;
}

static int __attribute__((noinline)) create_notified_entry(struct kernel_vfs_path *parent,
    const char *name, uint32_t mode, uint32_t device, const char *target, uint32_t umask)
{
    struct kernel_vfs_mount *mount=parent->file.mount;
    const struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_handle handle;
    int result=instance->ops->create_with_handle(mount,kernel_vfs_path_inode(parent),
        name,mode,device,target,umask,&handle);
    if (!result) {
        uint32_t mask=VFS_NOTIFY_CREATE;
        if ((mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) mask|=VFS_NOTIFY_ISDIR;
        notify_child(parent,name,mask,NULL,&handle);
    }
    return result;
}

void kernel_vfs_notify_create(struct kernel_vfs_path *parent, const char *name)
{
    notify_child(parent, name, VFS_NOTIFY_CREATE, NULL, NULL);
}


static void __attribute__((noinline)) notify_file_path(const struct kernel_vfs_file *file,
    const struct kernel_vfs_path *path,uint32_t mask,
    const struct kernel_vfs_notify_ops *inotify, const struct kernel_fanotify_ops *fanotify)
{
    struct kernel_vfs_node *node=file->private_data;
    struct kernel_vfs_node *parent = NULL;
    uint64_t parent_inode = 0;
    int detached=0;
    char name[256];
    if (path) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        const struct kernel_vfs_dentry *entry=path->dentry;
        parent=entry->parent?entry->parent->file.private_data:NULL;
        detached=entry->detached;
        if (parent && parent->instance==node->instance) {
            parent_inode = parent->inode;
            if (fanotify && kernel_vfs_node_acquire(parent)) __builtin_trap();
            size_t length=strlen(entry->name)+1;
            if (length>sizeof(name)) __builtin_trap();
            memcpy(name,entry->name,length);
        } else parent = NULL;
    }
    if (inotify) {
        if (parent_inode) inotify->emit(node->instance,parent_inode,mask,0,name,detached);
        inotify->emit(node->instance,node->inode,mask,0,NULL,0);
    }
    if (fanotify) fanotify->notify(file,path,parent,parent ? name : NULL,mask);
    if (fanotify && parent && kernel_vfs_node_release(&parent)) __builtin_trap();
}

static void notify_file_one(const struct kernel_vfs_file *file,
    const struct kernel_vfs_path *path,struct kernel_vfs_node *node,uint32_t mask)
{
    const struct kernel_vfs_notify_ops *inotify =
        __atomic_load_n(&node->instance->notify_ops,__ATOMIC_ACQUIRE);
    const struct kernel_fanotify_ops *fanotify = fanotify_interest(node->instance, mask);
    if (!inotify && !fanotify) return;
    uint32_t interest = fanotify
        ? __atomic_load_n(&node->instance->fanotify_parent_interest, __ATOMIC_ACQUIRE) : 0;
    bool parent = inotify || (interest & mask);
    if ((file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) mask |= VFS_NOTIFY_ISDIR;
    if (parent && path) notify_file_path(file,path,mask,inotify,fanotify);
    else {
        if (inotify) inotify->emit(node->instance,node->inode,mask,0,NULL,0);
        if (fanotify) fanotify->notify(file,path,NULL,NULL,mask);
    }
}

static void notify_backing(const struct kernel_vfs_path *path,uint32_t mask)
{
    struct kernel_vfs_file real=path->file;
    struct kernel_vfs_node *node=real.private_data;
    /* The operation reached this inode through a private layer view. Retain
     * the real path for inode and parent events, but no user mount mark. */
    real.mount=&node->instance->backend_mount;
    notify_file_one(&real,path,node,mask);
}

static void notify_file_at(const struct kernel_vfs_file *file,
    const struct kernel_vfs_path *path,uint32_t mask)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || file->notify_suppressed) return;
    notify_file_one(file,path,node,mask);
    if (node->instance->ops->event_backing) {
        struct kernel_vfs_path *backing=node->instance->ops->event_backing(node);
        if (backing) notify_backing(backing,mask);
    }
}

void kernel_vfs_notify_open(const struct kernel_vfs_file *file,struct kernel_vfs_path **backing,
                            uint32_t mask)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || file->notify_suppressed) return;
    if (node->instance->ops->event_backing) {
        struct kernel_vfs_path *selected=node->instance->ops->event_backing(node);
        if (selected && !kernel_vfs_path_acquire(selected)) {
            *backing=selected;
            notify_backing(selected,mask);
        }
    }
    notify_file_one(file,file->path,node,mask);
}

void kernel_vfs_notify_close(const struct kernel_vfs_file *file,uint32_t mask,
    struct kernel_vfs_path **backing)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (node && !file->notify_suppressed) notify_file_one(file,file->path,node,mask);
    if (*backing) {
        notify_backing(*backing,mask);
        if (kernel_vfs_path_release(backing)) __builtin_trap();
    }
}

#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
uint32_t kernel_vfs_notify_active_instances;

void kernel_vfs_notify_file_slow(const struct kernel_vfs_file *file,uint32_t mask)
{
    notify_file_at(file,file?file->path:NULL,mask);
}
#endif

void (kernel_vfs_notify_file)(const struct kernel_vfs_file *file,uint32_t mask)
{
    notify_file_at(file,file?file->path:NULL,mask);
}

static int release_instance_owned(struct kernel_vfs_instance *instance)
{
    void (*release)(struct kernel_vfs_mount *)=instance->release_storage;
    struct kernel_vfs_mount *storage=instance->owner_storage,*retry=instance->retry_view;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (!instance->cleanup_running) __builtin_trap();
        if (instance->active_previous) {
            *instance->active_previous=instance->active_next;
            if (instance->active_next) instance->active_next->active_previous=instance->active_previous;
            instance->active_next=NULL;instance->active_previous=NULL;
        }
        if (retry) {retry->private_data=NULL;retry->state=VFS_MOUNT_STATE_EMPTY;}
    }
    dentry_cache_trim(instance,0);
    const struct kernel_vfs_notify_ops *notify=__atomic_load_n(&instance->notify_ops,__ATOMIC_ACQUIRE);
    /* No mount view remains. Retire weak marks before the backend can free
     * the instance, including when teardown has to be retried. */
    if (notify) notify->unmount(instance);
    const struct kernel_fanotify_ops *fanotify = fanotify_ops(instance);
    if (fanotify) fanotify->retire_instance(instance);
    struct kernel_heap *heap=instance->heap;
    char *source=instance->owned_source_name;
    struct kernel_namespace *user_owner=instance->user_owner;
    int result=instance->ops->unmount(&instance->backend_mount);
    if (!result) {
        if (source) kernel_heap_release(heap,source);
        if (user_owner) kernel_namespace_put(user_owner);
        if (release) release(storage);
        return 0;
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (retry) {retry->private_data=instance;retry->state=VFS_MOUNT_STATE_CLEANUP;retry->retired=1;}
        instance->cleanup_running=0;instance_register(instance);
        instance->cleanup_next=__atomic_load_n(&pending_instances,__ATOMIC_RELAXED);
        __atomic_store_n(&pending_instances,instance,__ATOMIC_RELEASE);instance->cleanup_queued=2;
    }
    return result;
}
static struct kernel_vfs_instance *take_ready_instances(struct kernel_vfs_instance **queue)
{
    struct kernel_vfs_instance *first=__atomic_load_n(queue,__ATOMIC_RELAXED);
    struct kernel_vfs_instance *batch=NULL,**tail=&batch,**link=&first;
    while (*link) {
        struct kernel_vfs_instance *instance=*link;
        if (instance->transient_owners) {link=&instance->cleanup_next;continue;}
        if (instance->cleanup_running) __builtin_trap();
        *link=instance->cleanup_next;
        instance->cleanup_next=NULL;instance->cleanup_queued=0;instance->cleanup_running=1;
        *tail=instance;tail=&instance->cleanup_next;
    }
    __atomic_store_n(queue,first,__ATOMIC_RELEASE);
    return batch;
}
static int drain_instances(int retry_failed)
{
    if (!__atomic_load_n(&retired_mount_trees,__ATOMIC_ACQUIRE) &&
        !__atomic_load_n(&retired_instances,__ATOMIC_ACQUIRE) &&
        (!retry_failed || !__atomic_load_n(&pending_instances,__ATOMIC_ACQUIRE)) &&
        !(kernel_cgroup_memory_pending && kernel_cgroup_memory_pending()) &&
        !__atomic_load_n(&kernel_vfs_reap_pending,__ATOMIC_RELAXED)) return 0;
    /* 返回用户或退出清理的调用者已经归还 VFS 资格和用户页借用。 */
    struct kernel_io_context *io=kernel_io_context_current();
    if (io->locks || io->user_pins || io->cache_writes || kernel_cpu_current()->raw_locks) __builtin_trap();
    KERNEL_SERVICE_SCOPE(service);
    int first=0;
    for (;;) {
        struct kernel_vfs_mount *trees;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            trees=__atomic_exchange_n(&retired_mount_trees,NULL,__ATOMIC_ACQ_REL);
        }
        while (trees) {
            struct kernel_vfs_mount *next=trees->namespace_retirement_next;
            trees->namespace_retirement_next=NULL;
            detach_retired_mount_tree(trees);
            trees=next;
        }
        struct kernel_vfs_instance *batch;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            batch=take_ready_instances(&retired_instances);
            if (retry_failed) {
                struct kernel_vfs_instance **tail=&batch;
                while (*tail) tail=&(*tail)->cleanup_next;
                *tail=take_ready_instances(&pending_instances);
                retry_failed=0;
            }
            if (!__atomic_load_n(&retired_mount_trees,__ATOMIC_RELAXED) &&
                !__atomic_load_n(&retired_instances,__ATOMIC_RELAXED))
                __atomic_store_n(&kernel_vfs_reap_pending, 0U, __ATOMIC_RELEASE);
        }
        if (!batch) break;
        while (batch) {
            struct kernel_vfs_instance *instance=batch;batch=batch->cleanup_next;instance->cleanup_next=NULL;
            int result=release_instance_owned(instance);if (result && !first) first=result;
        }
        /* 卸载 loop 后端可归还另一个实例的最后 OFD；继续排空新退休 owner，
         * 失败队列只取最初一批，不能在坏介质上反复重试。 */
    }
    return first;
}
int kernel_vfs_reap_mounts(void)
{
    int error=drain_instances(0);
    if(kernel_cgroup_memory_drain)kernel_cgroup_memory_drain();
    return error;
}
int kernel_vfs_cleanup_pending(void)
{
    int error=drain_instances(1);
    if(kernel_cgroup_memory_drain)kernel_cgroup_memory_drain();
    return error;
}
static int mount_release(struct kernel_vfs_mount *mount,struct kernel_vfs_instance **cleanup_owner)
{
    uint32_t references=mount_references(mount);
    while (references>1) {
        if (__atomic_compare_exchange_n(&mount->references,&references,references-1,1,
            __ATOMIC_RELEASE,__ATOMIC_RELAXED)) return 0;
    }
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_heap *heap=instance->heap;
    struct kernel_vfs_dentry *root=NULL;
    const struct kernel_fanotify_ops *fanotify;
    int final=0,dynamic=mount->dynamic_view;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        references=__atomic_fetch_sub(&mount->references,1,__ATOMIC_ACQ_REL);
        if (!references) __builtin_trap();
        if (references!=1) return 0;
        if (!mount->retired || mount->paths || mount->root_path || mount->covered_path || mount->child_mounts || !instance->mount_views)
            __builtin_trap();
        root=mount->root_dentry;mount->root_dentry=NULL;
        if (!mount->instance_previous || *mount->instance_previous!=mount) __builtin_trap();
        *mount->instance_previous=mount->instance_next;
        if (mount->instance_next) mount->instance_next->instance_previous=mount->instance_previous;
        mount->instance_next=NULL;mount->instance_previous=NULL;
        final=!--instance->mount_views;
        if (final && cleanup_owner && !instance->transient_owners) {
            instance->cleanup_running=1;*cleanup_owner=instance;
            if (!dynamic) instance->retry_view=mount;
        }
        fanotify = fanotify_ops(instance);
        if (fanotify) {
            /* The view no longer has public owners. Keep backend and view
             * storage stable until its weak marks have been detached. */
            if (instance->transient_owners == SIZE_MAX) __builtin_trap();
            instance->transient_owners++;
        } else {
            memset(mount,0,sizeof(*mount));
        }
        /* 后端及失败清理的 owner 已转入实例；调用者的视图存储恢复完整 EMPTY。 */
    }
    if (fanotify) fanotify->retire_mount(mount);
    if (root) dentry_release(&root);
    if (fanotify) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        memset(mount,0,sizeof(*mount));
        instance->transient_owners--;
    }
    if (dynamic) kernel_heap_release(heap,mount);
    if (final && (!cleanup_owner || !*cleanup_owner)) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        instance->cleanup_next=__atomic_load_n(&retired_instances,__ATOMIC_RELAXED);
        __atomic_store_n(&retired_instances,instance,__ATOMIC_RELEASE);instance->cleanup_queued=1;
        __atomic_store_n(&kernel_vfs_reap_pending, 1U, __ATOMIC_RELEASE);
    }
    return 0;
}
static int mount_put(struct kernel_vfs_mount *mount) {return mount_release(mount,NULL);}
void kernel_vfs_mount_view_release(struct kernel_vfs_mount *mount)
{ (void)mount_put(mount); }
static void file_location_acquire(struct kernel_vfs_file *file)
{
    struct kernel_vfs_mount *mount=file->mount;
    if (mount->backend_owner) {file->location_owner=0;return;}
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (kernel_vfs_mount_view_acquire_locked(mount)) __builtin_trap();
    file->location_owner=1;
}
static struct kernel_mutex mount_topology;
void kernel_vfs_mount_topology_lock(struct kernel_lock_guard *guard)
{
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (!mount_topology.lock.rank) kernel_mutex_init(&mount_topology,12,(uintptr_t)&mount_topology);
    }
    if (!kernel_lock_held(&mount_topology.lock,1)) kernel_mutex_lock(&mount_topology,guard);
}
#define mount_topology_lock kernel_vfs_mount_topology_lock

int kernel_vfs_mount_contains(struct kernel_vfs_mount *root, const struct kernel_vfs_path *path)
{
    if (!root || !path) return 0;
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    for (struct kernel_vfs_mount *view=path->file.mount;view;view=view->parent)
        if (view==root && !view->retired) return 1;
    return 0;
}
/* A mount edge is published after both paths are pinned. The short IRQ
 * section protects the edge and reference transfer; it never waits for I/O. */
static void publish_mount_edge(struct kernel_vfs_mount *mount,struct kernel_vfs_path *covered,struct kernel_vfs_path *root)
{
    struct kernel_vfs_mount *parent=covered->file.mount;
    /* Sticky for this dentry lifetime. A move or overmount can transiently
     * remove every edge under VFS state before publishing replacements. */
    __atomic_store_n(&covered->dentry->mountpoint_seen,1,__ATOMIC_RELEASE);
    parent->child_mounts++;mount->covered_path=covered;mount->root_path=root;mount->parent=parent;
    mount->propagation_staged=0;
    mount->previous_sibling=NULL;mount->next_sibling=parent->first_child;
    if(parent->first_child)parent->first_child->previous_sibling=mount;
    parent->first_child=mount;covered->mounted_here=mount;covered->dentry->mountpoints++;
}
static void unpublish_mount_edge(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_mount *parent=mount->parent;struct kernel_vfs_path *covered=mount->covered_path;
    if(!parent || covered->mounted_here!=mount || !parent->child_mounts || !covered->dentry->mountpoints)__builtin_trap();
    if(mount->previous_sibling)mount->previous_sibling->next_sibling=mount->next_sibling;
    else parent->first_child=mount->next_sibling;
    if(mount->next_sibling)mount->next_sibling->previous_sibling=mount->previous_sibling;
    covered->dentry->mountpoints--;covered->mounted_here=NULL;parent->child_mounts--;
    mount->parent=mount->next_sibling=mount->previous_sibling=NULL;
    mount->root_path=mount->covered_path=NULL;
}
static int mount_attach_one(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_path *covered)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_path *new_root = 0;
    struct kernel_vfs_mount *parent;
    kernel_task_lock_guard irq = {0};
    int result;

    if (!mount || mount->state != VFS_MOUNT_STATE_LIVE || !mount->private_data ||
        mount->root_path || mount->covered_path || !covered ||
        mount->parent || mount->next_sibling || mount->previous_sibling || mount->retired ||
        covered->references == 0 || !covered->file.mount ||
        !covered->dentry)
        return -KERNEL_EINVAL;
    parent = covered->file.mount;
    if (parent->retired) return -KERNEL_EINVAL;
    if (((struct kernel_vfs_instance *)parent->private_data)->quiescing) return -KERNEL_EIO;
    if (parent == mount) return -KERNEL_EINVAL;
    result = kernel_vfs_path_root(mount,
                    ((struct kernel_vfs_instance *)mount->private_data)->heap,
                    &new_root);
    if (result) return result;
    if (((new_root->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) !=
        ((covered->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)) {
        (void)kernel_vfs_path_release(&new_root);return -KERNEL_ENOTDIR;
    }
    VFS_NAMESPACE_SCOPE(covered_guard);
    kernel_vfs_namespace_lock(parent, &covered_guard);
    struct kernel_vfs_path *container __attribute__((cleanup(release_path_pin)))=NULL;
    result=kernel_vfs_path_parent_pin(covered,&container);
    if (result) {(void)kernel_vfs_path_release(&new_root);return result;}
    if (!container) {
        if (kernel_vfs_path_acquire(covered)) __builtin_trap();
        container=covered;
    }
    VFS_NAMESPACE_SCOPE(directory_guard);
    namespace_node_lock(container->file.private_data,&directory_guard,1);
    kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
    if (covered->dentry->detached ||
        ((struct kernel_vfs_node *)covered->file.private_data)->unlinked ||
        covered->mounted_here || covered->dentry->mountpoints==UINT32_MAX || parent->child_mounts == UINT32_MAX ||
        kernel_vfs_path_acquire(covered)) {
        kernel_task_lock_release(&irq);
        kernel_vfs_namespace_guard_release(&directory_guard);
        kernel_vfs_namespace_guard_release(&covered_guard);
        (void)kernel_vfs_path_release(&new_root);
        return -KERNEL_EBUSY;
    }
    publish_mount_edge(mount,covered,new_root);
    path_topology_changed();
    kernel_task_lock_release(&irq);
    return 0;
}

static int mount_view_idle(struct kernel_vfs_mount *mount,const struct kernel_vfs_path *named)
{
    uint32_t expected=named==mount->root_path ? 2U : 1U;
    return !mount->child_mounts && mount_references(mount)==2U+mount->external_owner &&
        __atomic_load_n(&mount->root_path->references,__ATOMIC_ACQUIRE)==expected;
}
int kernel_vfs_mount_prepare_detach(struct kernel_vfs_mount *mount,const struct kernel_vfs_path *named)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if (!mount || !mount->private_data || !mount->root_path || !mount->covered_path || !mount->parent) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance=mount->private_data;
    VFS_NAMESPACE_SCOPE(namespace_guard);kernel_vfs_namespace_lock(mount,&namespace_guard);
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (mount->covered_path->mounted_here!=mount ||
            (!(__atomic_load_n(&mount->root_path->references,__ATOMIC_ACQUIRE)&VFS_PATH_CLOSING) &&
             !mount_view_idle(mount,named))) return -KERNEL_EBUSY;
        if (instance->mount_views!=1) return 0;
        instance->quiescing=1;
    }
    kernel_vfs_namespace_guard_release(&namespace_guard);
    /* 只有最后一个文件系统视图允许停止该实例的 worker 和介质 I/O。 */
    struct kernel_vfs_mount *backend=&instance->backend_mount;
    backend->root_path=mount->root_path;
    int result=instance->ops->prepare_unmount ? instance->ops->prepare_unmount(backend) : 0;
    backend->root_path=NULL;return result;
}
static int unlink_mount_edge(struct kernel_vfs_mount *mount,int lazy,const struct kernel_vfs_path *named)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_path *root=mount->root_path,*covered=mount->covered_path;
    if (!root || !covered || !mount->parent) return -KERNEL_EINVAL;
    struct kernel_vfs_mount *parent=mount->parent;
    VFS_NAMESPACE_SCOPE(namespace_guard);kernel_vfs_namespace_lock(parent,&namespace_guard);
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (covered->mounted_here!=mount || !parent->child_mounts || mount->child_mounts || (!lazy && !mount_view_idle(mount,named)))
            return -KERNEL_EBUSY;
        unpublish_mount_edge(mount);
        path_topology_changed();
    }
    kernel_vfs_namespace_guard_release(&namespace_guard);
    if (kernel_vfs_path_release(&root) || kernel_vfs_path_release(&covered)) __builtin_trap();
    return 0;
}
int kernel_vfs_mount_detach(struct kernel_vfs_mount *mount,const struct kernel_vfs_path *named)
{ return unlink_mount_edge(mount,0,named); }
static void discard_staged_mount(struct kernel_vfs_mount *root)
{
    struct kernel_vfs_mount *mount=root;
    for (;;) {
        if (mount->first_child) {mount=mount->first_child;continue;}
        struct kernel_vfs_mount *parent=mount->parent;
        int last=mount==root;
        if (parent && unlink_mount_edge(mount,0,NULL)) __builtin_trap();
        if (kernel_vfs_unmount(mount)) __builtin_trap();
        if (last) return;
        mount=parent;
    }
}

static int dentry_below_locked(const struct kernel_vfs_dentry *entry,const struct kernel_vfs_dentry *root)
{
    while (entry) {if (entry==root) return 1;entry=entry->parent;}return 0;
}
static int dentry_below(const struct kernel_vfs_dentry *entry,const struct kernel_vfs_dentry *root)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    return dentry_below_locked(entry,root);
}
int kernel_vfs_mount_reachable(struct kernel_vfs_mount *mount,const struct kernel_vfs_path *root)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    const struct kernel_vfs_dentry *entry=mount->root_dentry;
    for(;;) {
        if(mount==root->file.mount) {
            while(entry && entry!=root->dentry)entry=entry->parent;
            return entry!=NULL;
        }
        if(!mount->covered_path || !mount->parent)return 0;
        entry=mount->covered_path->dentry;mount=mount->parent;
    }
}

uint64_t kernel_vfs_mount_dominating_group(const struct kernel_vfs_mount *mount,
    const struct kernel_vfs_path *root)
{
    for (struct kernel_vfs_mount *master=mount->master;master;master=master->master) {
        if (!master->propagation_group) continue;
        struct kernel_vfs_mount *peer=master;
        do {
            if (kernel_vfs_mount_reachable(peer,root)) return master->propagation_group;
            peer=peer->peer_next;
        } while (peer!=master);
    }
    return 0;
}

/* All peer/master links are weak and belong to the topology qualification.
 * Retirement transfers downstream links before storage can lose its owner. */
static uint64_t next_propagation_group=1,propagation_visit;
#define PROP_SHARED UINT64_C(1048576)
#define PROP_PRIVATE UINT64_C(262144)
#define PROP_SLAVE UINT64_C(524288)
#define PROP_UNBINDABLE UINT64_C(131072)
#define CLONE_PROP_SLAVE 1U
#define CLONE_PROP_SHARED 2U
#define CLONE_LESS_PRIVILEGED 4U
#define CLONE_CONFIGURATION_VIEW 8U

enum {
    MOUNT_LOCK_RDONLY = 1U, MOUNT_LOCK_NOSUID = 2U,
    MOUNT_LOCK_NODEV = 4U, MOUNT_LOCK_NOEXEC = 8U,
    MOUNT_LOCK_ATIME = 16U, MOUNT_LOCK_EDGE = 32U,
};

static void lock_inherited_view(struct kernel_vfs_mount *mount, bool edge)
{
    if (kernel_vfs_mount_is_readonly(mount)) mount->read_only=1;
    mount->inherited_locks |= MOUNT_LOCK_ATIME |
        (mount->read_only ? MOUNT_LOCK_RDONLY : 0) |
        (mount->nosuid ? MOUNT_LOCK_NOSUID : 0) |
        (mount->nodev ? MOUNT_LOCK_NODEV : 0) |
        (mount->noexec ? MOUNT_LOCK_NOEXEC : 0) |
        (edge ? MOUNT_LOCK_EDGE : 0);
}

/* Mount topology and state protect the root's weak namespace pointer. */
static struct kernel_namespace *mount_tree_user_owner(struct kernel_vfs_mount *mount)
{
    while (mount->parent) mount=mount->parent;
    struct kernel_mount_namespace *ns=mount->namespace_owner;
    return ns?kernel_mount_namespace_base(ns)->user_owner:NULL;
}

static bool mount_attributes_locked(const struct kernel_vfs_mount *mount,
    uint64_t cleared, uint8_t atime)
{
    unsigned locked=mount->inherited_locks;
    return (cleared & locked & 15U) ||
        ((locked & MOUNT_LOCK_ATIME) && atime!=mount->atime_policy);
}

static void propagation_unmaster(struct kernel_vfs_mount *m)
{
    if (!m->master) return;
    if (m->previous_slave) m->previous_slave->next_slave=m->next_slave;
    else m->master->first_slave=m->next_slave;
    if (m->next_slave) m->next_slave->previous_slave=m->previous_slave;
    m->master=m->next_slave=m->previous_slave=NULL;
}
static void propagation_master(struct kernel_vfs_mount *m,struct kernel_vfs_mount *master)
{
    propagation_unmaster(m);
    if (!master) return;
    if (master==m || !master->propagation_group) __builtin_trap();
    m->master=master;m->next_slave=master->first_slave;
    if (m->next_slave) m->next_slave->previous_slave=m;
    master->first_slave=m;
}
static void propagation_unshare(struct kernel_vfs_mount *m)
{
    if (!m->propagation_group) return;
    m->peer_previous->peer_next=m->peer_next;
    m->peer_next->peer_previous=m->peer_previous;
    m->propagation_group=0;m->peer_next=m->peer_previous=NULL;
}
static void propagation_share(struct kernel_vfs_mount *m,struct kernel_vfs_mount *peer)
{
    if (peer==m) __builtin_trap();
    propagation_unshare(m);
    m->unbindable=0;
    if (!peer) {
        if (!next_propagation_group || next_propagation_group==UINT64_MAX) __builtin_trap();
        m->propagation_group=next_propagation_group++;
        m->peer_next=m->peer_previous=m;
    } else {
        if (!peer->propagation_group) __builtin_trap();
        m->propagation_group=peer->propagation_group;
        m->peer_next=peer->peer_next;m->peer_previous=peer;
        peer->peer_next->peer_previous=m;peer->peer_next=m;
    }
}
static void propagation_transfer(struct kernel_vfs_mount *m,struct kernel_vfs_mount *to)
{
    while (m->first_slave) propagation_master(m->first_slave,to);
}
static void propagation_forget(struct kernel_vfs_mount *m)
{
    struct kernel_vfs_mount *to=m->propagation_group && m->peer_next!=m ? m->peer_next : m->master;
    propagation_transfer(m,to);propagation_unshare(m);propagation_unmaster(m);m->unbindable=0;
}
static void propagation_copy(struct kernel_vfs_mount *source,struct kernel_vfs_mount *copy,unsigned flags)
{
    if ((flags&CLONE_PROP_SLAVE) ||
        ((flags&CLONE_LESS_PRIVILEGED) && source->propagation_group)) {
        propagation_master(copy,source);
        if(flags&CLONE_PROP_SHARED)propagation_share(copy,NULL);
    } else {
        propagation_master(copy,source->master);
        if(source->propagation_group)propagation_share(copy,source);
        else if(flags&CLONE_PROP_SHARED)propagation_share(copy,NULL);
        else copy->unbindable=source->unbindable;
    }
}
struct kernel_vfs_mount *kernel_vfs_mount_next(struct kernel_vfs_mount *m,struct kernel_vfs_mount *top)
{
    if(m->first_child)return m->first_child;
    while(m!=top){if(m->next_sibling)return m->next_sibling;m=m->parent;}
    return NULL;
}
static int change_propagation(struct kernel_vfs_path *root,uint64_t type,int recursive)
{
    if (!kernel_vfs_path_is_mount_root(root) || (type!=PROP_SHARED && type!=PROP_PRIVATE &&
        type!=PROP_SLAVE && type!=PROP_UNBINDABLE)) return -KERNEL_EINVAL;
    struct kernel_vfs_mount *top=root->file.mount;
    size_t groups=0;
    for(struct kernel_vfs_mount *m=top;m;m=recursive?kernel_vfs_mount_next(m,top):NULL)
        if(type==PROP_SHARED && !m->propagation_group)groups++;
    if(groups>UINT64_MAX-next_propagation_group-1)return -KERNEL_ENOSPC;
    for(struct kernel_vfs_mount *m=top;m;m=recursive?kernel_vfs_mount_next(m,top):NULL) {
        if(type==PROP_SHARED){if(!m->propagation_group)propagation_share(m,NULL);continue;}
        struct kernel_vfs_mount *master=m->master;
        if(m->propagation_group) {
            if(m->peer_next!=m)master=m->peer_next;
            propagation_transfer(m,master);propagation_unshare(m);
        }
        propagation_master(m,type==PROP_SLAVE?master:NULL);
        m->unbindable=type==PROP_UNBINDABLE;
    }
    return 0;
}

int kernel_vfs_change_propagation(struct kernel_vfs_path *root,uint64_t type,int recursive)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    return change_propagation(root,type,recursive);
}
struct mount_attribute_entry {
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_instance *instance;
    struct kernel_lock_guard guard;
};
static int mount_attribute_order(const void *a,const void *b)
{
    uintptr_t x=(uintptr_t)((const struct mount_attribute_entry *)a)->instance;
    uintptr_t y=(uintptr_t)((const struct mount_attribute_entry *)b)->instance;
    return (x>y)-(x<y);
}
static uint8_t mount_attribute_atime(uint8_t atime,uint64_t set,uint64_t clear)
{
    if(clear&0x70U)atime=(atime&VFS_ATIME_NODIR)|
        ((set&0x70U)==0x10U?VFS_ATIME_NONE:(set&0x70U)==0x20U?VFS_ATIME_STRICT:0);
    if((set|clear)&0x80U)atime=(atime&~VFS_ATIME_NODIR)|((set&0x80U)?VFS_ATIME_NODIR:0);
    return atime;
}
int kernel_vfs_set_mount_attributes(struct kernel_vfs_path *root,uint64_t set,uint64_t clear,
    uint64_t propagation,int recursive)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(!kernel_vfs_path_is_mount_root(root))return -KERNEL_EINVAL;
    struct kernel_vfs_mount *top=root->file.mount;
    struct mount_attribute_entry one={.mount=top,.instance=top->private_data},*entries=&one;
    size_t count=1;
    if (recursive) {
        for (struct kernel_vfs_mount *m=kernel_vfs_mount_next(top,top);m;m=kernel_vfs_mount_next(m,top))
            count++;
    }
    if (count>1) {
        if(count>SIZE_MAX/sizeof(*entries) ||
           kernel_heap_allocate(root->heap,count*sizeof(*entries),(void **)&entries))return -KERNEL_ENOMEM;
        size_t index=0;
        for(struct kernel_vfs_mount *m=top;m;m=kernel_vfs_mount_next(m,top))
            entries[index++]=(struct mount_attribute_entry){.mount=m,.instance=m->private_data};
        qsort(entries,count,sizeof(*entries),mount_attribute_order);
    }
    for(size_t i=0;i<count;i++)if(!i || entries[i].instance!=entries[i-1].instance)
        kernel_rwlock_write(&entries[i].instance->reconfiguration,&entries[i].guard);
    int error=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for(size_t i=0;i<count;i++) {
            struct kernel_vfs_mount *m=entries[i].mount;
            if(m->retired || m->namespace_retiring){error=-KERNEL_EINVAL;break;}
            if(mount_attributes_locked(m,clear&~set,mount_attribute_atime(m->atime_policy,set,clear))){
                error=-KERNEL_EPERM;break;
            }
            if(entries[i].instance->quiescing){error=-KERNEL_EIO;break;}
            if((set&1U) && !m->read_only && m->write_openers){error=-KERNEL_EBUSY;break;}
        }
        /* Every writer qualification is held until the full recursive change
         * is published. Propagation preflight can still reject group overflow. */
        if(!error && propagation)error=change_propagation(root,propagation,recursive);
        for(size_t i=0;i<count && !error;i++) {
            struct kernel_vfs_mount *m=entries[i].mount;
            if((set|clear)&1U)m->read_only=!!(set&1U);
            if((set|clear)&2U)m->nosuid=!!(set&2U);
            if((set|clear)&4U)m->nodev=!!(set&4U);
            if((set|clear)&8U)m->noexec=!!(set&8U);
            if ((set | clear) & VFS_MOUNT_ATTR_NOSYMFOLLOW)
                __atomic_store_n(&m->nosymfollow, !!(set & VFS_MOUNT_ATTR_NOSYMFOLLOW), __ATOMIC_RELAXED);
            m->atime_policy=mount_attribute_atime(m->atime_policy,set,clear);
        }
    }
    for(size_t i=count;i--;)kernel_lock_scope_release(&entries[i].guard);
    if (entries!=&one) kernel_heap_release(root->heap,entries);
    return error;
}

static int clone_one_view(struct kernel_vfs_mount *source,struct kernel_vfs_dentry *root,
    unsigned flags,struct kernel_vfs_mount **owner)
{
    struct kernel_vfs_instance *instance=source->private_data;
    struct kernel_vfs_mount *mount=NULL;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(instance->heap,1,sizeof(*mount),(void **)&mount);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    mount->private_data=instance;mount->id=kernel_vfs_allocate_mount_id();mount->state=VFS_MOUNT_STATE_LIVE;
    mount->dynamic_view=1;mount->references=1;mount->root_dentry=root;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (instance->mount_views==UINT32_MAX || (root && dentry_acquire(root))) __builtin_trap();
        instance->mount_views++;
        mount->instance_next=instance->views;mount->instance_previous=&instance->views;
        if (mount->instance_next) mount->instance_next->instance_previous=&mount->instance_next;
        instance->views=mount;
        mount->read_only=source->read_only;mount->nosuid=source->nosuid;mount->nodev=source->nodev;
        mount->noexec=source->noexec;mount->silent=source->silent;mount->atime_policy=source->atime_policy;mount->source_name=instance->backend_mount.source_name;
        mount->nosymfollow=source->nosymfollow;
        mount->inherited_locks=source->inherited_locks;
        if (flags&CLONE_LESS_PRIVILEGED) lock_inherited_view(mount,false);
    }
    mount->propagation_staged=1;
    if (!(flags & CLONE_CONFIGURATION_VIEW)) propagation_copy(source,mount,flags);
    *owner=mount;return 0;
}
static int remap_cloned_paths(struct kernel_vfs_mount *original,struct kernel_vfs_mount *copy,
    struct kernel_vfs_path *const source[3],struct kernel_vfs_path *destination[3])
{
    if (!source) return 0;
    for (unsigned i=0;i<3;i++)
        if (source[i]->file.mount==original) {
            int result=path_wrap(copy,source[i]->dentry,&destination[i]);
            if (result) return result;
        }
    return 0;
}
static void release_cloned_paths(struct kernel_vfs_path *destination[3])
{
    if (!destination) return;
    for (unsigned i=0;i<3;i++)
        if (destination[i] && kernel_vfs_path_release(&destination[i])) __builtin_trap();
}
static int clone_mount_view(struct kernel_vfs_mount *source,struct kernel_vfs_dentry *root,int recursive,
    unsigned flags,struct kernel_vfs_mount **owner,struct kernel_vfs_path *const paths[3],
    struct kernel_vfs_path *remapped[3])
{
    struct kernel_vfs_mount *copy_root=NULL;
    int result=clone_one_view(source,root,flags,&copy_root);if (result) return result;
    if (!paths) copy_root->inherited_locks&=~MOUNT_LOCK_EDGE;
    struct kernel_vfs_mount *cursor=recursive ? source->first_child : NULL,*parent_copy=copy_root;
    result=remap_cloned_paths(source,copy_root,paths,remapped);
    while (cursor && !result) {
        if (!paths && cursor->unbindable && (cursor->inherited_locks&MOUNT_LOCK_EDGE) &&
            dentry_below(cursor->covered_path->dentry,cursor->parent==source ? root : cursor->parent->root_dentry)) {
            result=-KERNEL_EPERM;break;
        }
        if ((paths || !cursor->unbindable) && (paths ||
            dentry_below(cursor->covered_path->dentry,cursor->parent==source ? root : cursor->parent->root_dentry))) {
            struct kernel_vfs_mount *copy=NULL;
            result=clone_one_view(cursor,cursor->root_dentry,flags,&copy);if (result) break;
            if (flags&CLONE_LESS_PRIVILEGED) copy->inherited_locks|=MOUNT_LOCK_EDGE;
            struct kernel_vfs_path *covered=NULL;
            result=path_wrap(parent_copy,cursor->covered_path->dentry,&covered);
            if (!result) result=mount_attach_one(copy,covered);
            if (covered && kernel_vfs_path_release(&covered)) __builtin_trap();
            if (result) {discard_staged_mount(copy);break;}
            result=remap_cloned_paths(cursor,copy,paths,remapped);
            if (result) break;
            if (cursor->first_child) {cursor=cursor->first_child;parent_copy=copy;continue;}
        }
        /* 源树和候选树同时升降；同点覆盖不受 PATH_MAX 限制，不能递归借内核栈。 */
        while (cursor->parent!=source && !cursor->next_sibling) {
            cursor=cursor->parent;parent_copy=parent_copy->parent;
        }
        if (cursor->next_sibling) cursor=cursor->next_sibling;
        else cursor=NULL;
    }
    if (result) {release_cloned_paths(remapped);discard_staged_mount(copy_root);return result;}
    *owner=copy_root;return 0;
}

struct propagation_target {
    struct kernel_vfs_mount *parent,*tree;
    struct kernel_vfs_path *covered,*root,*overmount_point,*old_covered;
    struct kernel_vfs_mount *overmount;
    size_t group,upstream,representative;
};
struct propagation_targets {
    struct kernel_heap *heap;
    struct propagation_target *items;
    size_t count,capacity;
    uint64_t visit;
};
static int propagation_active(struct kernel_vfs_mount *m)
{
    for(;m;m=m->parent)if(m->retired || __atomic_load_n(&m->namespace_retiring,__ATOMIC_ACQUIRE) || m->propagation_staged)return 0;
    return 1;
}
static int propagation_add_group(struct propagation_targets *set,struct kernel_vfs_mount *first,size_t upstream)
{
    if(first->propagation_visit==set->visit)return 0;
    size_t group=set->count;
    struct kernel_vfs_mount *m=first;
    do {
        if(set->count==set->capacity) {
            size_t capacity=set->capacity?set->capacity*2:8;
            if(capacity>SIZE_MAX/sizeof(*set->items))return -KERNEL_ENOMEM;
            void *resized=NULL;
            enum kernel_heap_status hs=kernel_heap_resize(set->heap,set->items,capacity*sizeof(*set->items),&resized);
            if(hs==KERNEL_HEAP_STATUS_EMPTY)return -KERNEL_ENOMEM;
            if(hs)__builtin_trap();
            set->items=resized;set->capacity=capacity;
        }
        set->items[set->count++]=(struct propagation_target){.parent=m,.group=group,
            .upstream=upstream,.representative=SIZE_MAX};
        m->propagation_visit=set->visit;
        m=m->propagation_group?m->peer_next:first;
    }while(m!=first);
    return 0;
}
static int propagation_collect(struct kernel_vfs_mount *parent,struct propagation_targets *set)
{
    set->heap=((struct kernel_vfs_instance *)parent->private_data)->heap;
    if(++propagation_visit==0)__builtin_trap();
    set->visit=propagation_visit;
    int error=propagation_add_group(set,parent,0);
    for(size_t i=0;i<set->count && !error;i++)
        for(struct kernel_vfs_mount *s=set->items[i].parent->first_slave;s && !error;s=s->next_slave)
            error=propagation_add_group(set,s,set->items[i].group);
    return error;
}
static void propagation_targets_release(struct propagation_targets *set)
{
    for(size_t i=0;i<set->count;i++) {
        struct propagation_target *t=&set->items[i];
        if(t->root && kernel_vfs_path_release(&t->root))__builtin_trap();
        if(t->covered && kernel_vfs_path_release(&t->covered))__builtin_trap();
        if(t->overmount_point && kernel_vfs_path_release(&t->overmount_point))__builtin_trap();
        if(t->old_covered && kernel_vfs_path_release(&t->old_covered))__builtin_trap();
        if(i && t->tree)discard_staged_mount(t->tree);
    }
    if(set->items)kernel_heap_release(set->heap,set->items);
}
/* Prepare every copy and path before acquiring the target directory's
 * modification qualification. Publication itself performs no allocation. */
static int mount_attach_propagated(struct kernel_vfs_mount *origin,struct kernel_vfs_path *covered,int moving,int beneath)
{
    struct propagation_targets targets={0};
    int error=propagation_collect(covered->file.mount,&targets);
    struct kernel_vfs_mount **new_groups=NULL;size_t added=0,count=0;
    struct kernel_vfs_path *old_root=NULL,*old_covered=NULL;
    if(error)goto done;
    if(!propagation_active(covered->file.mount)){error=-KERNEL_EINVAL;goto done;}
    if(covered->file.mount->propagation_group)
    for(struct kernel_vfs_mount *m=origin;m;m=kernel_vfs_mount_next(m,origin)) {
        if(m->unbindable){error=-KERNEL_EINVAL;goto done;}
        if(!m->propagation_group)count++;
    }
    if(count) {
        if(count>SIZE_MAX/sizeof(*new_groups) || count>UINT64_MAX-next_propagation_group-1){error=-KERNEL_ENOMEM;goto done;}
        enum kernel_heap_status hs=kernel_heap_allocate(targets.heap,count*sizeof(*new_groups),(void **)&new_groups);
        if(hs==KERNEL_HEAP_STATUS_EMPTY){error=-KERNEL_ENOMEM;goto done;}
        if(hs)__builtin_trap();
        for(struct kernel_vfs_mount *m=origin;m;m=kernel_vfs_mount_next(m,origin))
            if(!m->propagation_group){new_groups[added++]=m;propagation_share(m,NULL);}
    }
    for(size_t group=0;group<targets.count && !error;) {
        size_t end=group+1;while(end<targets.count && targets.items[end].group==group)end++;
        size_t representative=SIZE_MAX;
        for(size_t i=group;i<end && !error;i++) {
            struct propagation_target *t=&targets.items[i];
            if(!propagation_active(t->parent) || (i && !dentry_below(covered->dentry,t->parent->root_dentry)))continue;
            if(i==0){if(kernel_vfs_path_acquire(covered))__builtin_trap();t->covered=covered;t->tree=origin;t->overmount=beneath?covered->mounted_here:NULL;}
            else {
                error=path_wrap(t->parent,covered->dentry,&t->covered);if(error)break;
                t->overmount=t->covered->mounted_here;
                size_t from=representative;
                unsigned flags=0;
                if(from==SIZE_MAX) {
                    size_t upstream=t->upstream;
                    for(;;) {
                        from=targets.items[upstream].representative;
                        if(from!=SIZE_MAX || !upstream)break;
                        upstream=targets.items[upstream].upstream;
                    }
                    if(from==SIZE_MAX)continue;
                    flags=CLONE_PROP_SLAVE|(t->parent->propagation_group?CLONE_PROP_SHARED:0);
                }
                struct kernel_vfs_mount *source=targets.items[from].tree;
                error=clone_mount_view(source,source->root_dentry,1,flags,&t->tree,NULL,NULL);
                if(error)break;
            }
            error=kernel_vfs_path_root(t->tree,((struct kernel_vfs_instance *)t->tree->private_data)->heap,&t->root);
            if(error)break;
            if(((t->root->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)!=
               ((t->covered->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)){error=-KERNEL_ENOTDIR;break;}
            if(t->overmount && !(moving && t->overmount==origin)) {
                struct kernel_vfs_path *point=t->root;
                while(point->mounted_here)point=point->mounted_here->root_path;
                if(kernel_vfs_path_acquire(point))__builtin_trap();
                t->overmount_point=point;
            }
            if(representative==SIZE_MAX)representative=i;
        }
        targets.items[group].representative=representative;
        group=end;
    }
    if(error)goto done;
    {
        VFS_NAMESPACE_SCOPE(namespace_guard);kernel_vfs_namespace_lock(covered->file.mount,&namespace_guard);
        struct kernel_vfs_path *container __attribute__((cleanup(release_path_pin)))=NULL;
        error=kernel_vfs_path_parent_pin(covered,&container);if(error)goto done;
        if(!container){if(kernel_vfs_path_acquire(covered))__builtin_trap();container=covered;}
        VFS_NAMESPACE_SCOPE(directory_guard);namespace_node_lock(container->file.private_data,&directory_guard,1);
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for(size_t i=0;i<targets.count;i++) {
            struct propagation_target *t=&targets.items[i];
            if(!t->tree || !propagation_active(t->parent))continue;
            struct kernel_vfs_mount *parent=t->covered->file.mount;
            if(t->covered->dentry->detached || ((struct kernel_vfs_node *)t->covered->file.private_data)->unlinked) {error=-KERNEL_ENOENT;break;}
            if(t->covered->mounted_here!=t->overmount || parent->retired || parent->child_mounts==UINT32_MAX ||
                t->covered->dentry->mountpoints==UINT32_MAX){error=-KERNEL_EBUSY;break;}
            if(((struct kernel_vfs_instance *)parent->private_data)->quiescing){error=-KERNEL_EIO;break;}
            if(i || !moving) {
                if(t->tree->parent || t->tree->root_path || t->tree->covered_path){error=-KERNEL_EINVAL;break;}
            }
        }
        if(!error) {
            struct kernel_namespace *origin_user=mount_tree_user_owner(covered->file.mount);
            if(moving) {
                old_root=origin->root_path;old_covered=origin->covered_path;
                if(origin->parent)unpublish_mount_edge(origin);
                else origin->root_path=NULL;
            }
            for(size_t i=0;i<targets.count;i++) {
                struct propagation_target *t=&targets.items[i];
                if(!t->tree || !propagation_active(t->parent))continue;
                if (i && mount_tree_user_owner(t->covered->file.mount)!=origin_user)
                    for (struct kernel_vfs_mount *m=t->tree;m;m=kernel_vfs_mount_next(m,t->tree))
                        lock_inherited_view(m,m!=t->tree);
                struct kernel_vfs_path *overmount_root=NULL;
                if(t->overmount_point) {
                    t->tree->inherited_locks|=t->overmount->inherited_locks&MOUNT_LOCK_EDGE;
                    t->overmount->inherited_locks&=~MOUNT_LOCK_EDGE;
                    overmount_root=t->overmount->root_path;t->old_covered=t->overmount->covered_path;
                    unpublish_mount_edge(t->overmount);
                }
                publish_mount_edge(t->tree,t->covered,t->root);t->tree->detached_tree=0;
                /* Propagated mounts are inserted below an existing receiver
                 * overmount. Preserve its visible contents and real owner. */
                if(t->overmount_point) {
                    publish_mount_edge(t->overmount,t->overmount_point,overmount_root);
                    t->overmount_point=NULL;
                }
                t->tree=NULL;t->covered=t->root=NULL;
            }
            path_topology_changed();
        }
    }
done:
    propagation_targets_release(&targets);
    if(error)while(added)propagation_unshare(new_groups[--added]);
    if(new_groups)kernel_heap_release(targets.heap,new_groups);
    if(old_root && kernel_vfs_path_release(&old_root))__builtin_trap();
    if(old_covered && kernel_vfs_path_release(&old_covered))__builtin_trap();
    return error;
}
int kernel_vfs_mount_attach(struct kernel_vfs_mount *mount,struct kernel_vfs_path *covered)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(!mount || !covered || !covered->references || mount==covered->file.mount)return -KERNEL_EINVAL;
    if(covered->file.mount->propagation_group)return mount_attach_propagated(mount,covered,0,0);
    return mount_attach_one(mount,covered);
}

int kernel_vfs_detach_created_mount(struct kernel_vfs_mount *mount,struct kernel_heap *heap,uint64_t origin,
    struct kernel_vfs_path **owner)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(mount->root_path){if(kernel_vfs_path_acquire(mount->root_path))__builtin_trap();*owner=mount->root_path;}
    else {
        int error=kernel_vfs_path_root(mount,heap,owner);if(error)return error;
        mount->root_path=*owner;
        if(kernel_vfs_path_acquire(*owner))__builtin_trap();
        mount->detached_tree=1;
    }
    mount->detached_origin=origin;
    return 0;
}
int kernel_vfs_reuse_block_tree(uint64_t device,const char *type,int read_only,int exclusive,
    struct kernel_heap *heap,uint64_t origin,struct kernel_vfs_path **owner)
{
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    /* Mount creation/retirement is serialized here. The new view pins the
     * instance before root loading may sleep. Never create a second
     * cache/journal for a device that already has a live filesystem. */
    for(struct kernel_vfs_instance *i=active_instances;i;i=i->active_next){
        struct kernel_block_device *block=i->ops->block_device?i->ops->block_device(i):NULL;
        if(!block || block->device_number!=device)continue;
        if(!read_only && kernel_block_read_only(block))return -KERNEL_EACCES;
        if(exclusive || i->quiescing || !i->views || !!i->read_only!=read_only ||
           !i->ops->type || strcmp(type,i->ops->type))return -KERNEL_EBUSY;
        struct kernel_vfs_mount *copy=NULL;
        int error=clone_one_view(i->views,NULL,0,&copy);
        if(error)return error;
        error=kernel_vfs_detach_created_mount(copy,heap,origin,owner);
        if(error){discard_staged_mount(copy);return error;}
        copy->propagation_staged=0;
        return 0;
    }
    return 1;
}
/* cgroup2 has one hierarchy and one live inode/dentry cache across mounts.
 * Independent instances would leave positive names stale after another mount
 * removed and recreated a group. Mount views retain their own mount flags. */
int kernel_vfs_reuse_cgroup_tree(struct kernel_heap *heap,
    uint64_t origin,struct kernel_vfs_path **owner)
{
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    for(struct kernel_vfs_instance *i=active_instances;i;i=i->active_next) {
        if(!i->ops->type || strcmp(i->ops->type,"cgroup2"))continue;
        if(i->quiescing || !i->views)return -KERNEL_EBUSY;
        struct kernel_vfs_mount *copy=NULL;
        int error=clone_one_view(i->views,NULL,0,&copy);
        if(error)return error;
        error=kernel_vfs_detach_created_mount(copy,heap,origin,owner);
        if(error){discard_staged_mount(copy);return error;}
        copy->propagation_staged=0;
        return 0;
    }
    return 1;
}
static bool locked_mount_below(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *root)
{
    for (struct kernel_vfs_mount *child=mount->first_child;child;child=child->next_sibling)
        if ((child->inherited_locks&MOUNT_LOCK_EDGE) && dentry_below(child->covered_path->dentry,root))
            return true;
    return false;
}

bool kernel_vfs_proc_mount_visible(struct kernel_vfs_mount *top,struct kernel_vfs_mount *candidate)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if (kernel_procfs_mount_policy(candidate)&KERNEL_PROC_MOUNT_PIDONLY) return true;
    for (struct kernel_vfs_mount *mount=top;mount;mount=kernel_vfs_mount_next(mount,top)) {
        struct kernel_vfs_instance *instance=mount->private_data;
        if (!kernel_procfs_is_mount(mount) || mount->root_dentry!=instance->root_name ||
            (kernel_procfs_mount_policy(mount)&KERNEL_PROC_MOUNT_PIDONLY)) continue;
        bool readonly=instance->read_only || (mount->inherited_locks&MOUNT_LOCK_RDONLY);
        bool atime=mount->inherited_locks&MOUNT_LOCK_ATIME;
        if ((readonly && !kernel_vfs_mount_is_readonly(candidate)) ||
            (atime && mount->atime_policy!=candidate->atime_policy) ||
            locked_mount_below(mount,mount->root_dentry)) continue;
        candidate->inherited_locks|=(readonly?MOUNT_LOCK_RDONLY:0)|(atime?MOUNT_LOCK_ATIME:0);
        return true;
    }
    return false;
}

/* fspick needs the instance to survive unmount but never exposes a tree.
 * A private view participates in sync and last-view cleanup only. */
int kernel_vfs_pick_view(struct kernel_vfs_path *source,struct kernel_vfs_mount **owner)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_mount *mount=source->file.mount;
    if (mount->unbindable || locked_mount_below(mount,source->dentry))
        return -KERNEL_EINVAL;
    return clone_one_view(mount,source->dentry,CLONE_CONFIGURATION_VIEW,owner);
}

void kernel_vfs_drop_picked_view(struct kernel_vfs_mount *view)
{
    /* This view has no namespace edge, propagation links or root path.
     * A concurrent sync may still own the last reference. */
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        view->retired=1;
    }
    mount_put(view);
}

int kernel_vfs_clone_tree(struct kernel_vfs_path *source,int recursive,struct kernel_vfs_path **owner)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(source->file.mount->unbindable)return -KERNEL_EINVAL;
    if (!recursive && locked_mount_below(source->file.mount,source->dentry)) return -KERNEL_EINVAL;
    struct kernel_vfs_mount *tree=NULL;
    int error=clone_mount_view(source->file.mount,source->dentry,recursive,0,&tree,NULL,NULL);
    if(error)return error;
    error=kernel_vfs_path_root(tree,source->heap,owner);
    if(error){discard_staged_mount(tree);return error;}
    tree->root_path=*owner;
    if(kernel_vfs_path_acquire(*owner))__builtin_trap();
    tree->propagation_staged=0;tree->detached_tree=1;
    return 0;
}
void kernel_vfs_close_tree(struct kernel_vfs_mount *tree)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(tree->detached_tree){tree->detached_tree=0;kernel_vfs_retire_mount_tree(tree);}
}

int kernel_vfs_bind_mount(struct kernel_vfs_path *source,struct kernel_vfs_path *target,int recursive)
{
    if (!source || !target || !source->references || !target->references) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance=source->file.mount->private_data;
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if (instance->quiescing) return -KERNEL_EIO;
    if (source->file.mount->unbindable) return -KERNEL_EINVAL;
    if (!recursive && locked_mount_below(source->file.mount,source->dentry)) return -KERNEL_EINVAL;
    struct kernel_vfs_mount *mount=NULL;
    int result=clone_mount_view(source->file.mount,source->dentry,recursive,0,&mount,NULL,NULL);
    if (!result) result=kernel_vfs_mount_attach(mount,target);
    if (result && mount) discard_staged_mount(mount);
    return result;
}
int kernel_vfs_copy_mount_tree(struct kernel_vfs_mount *top,
    struct kernel_vfs_path *const source[3],struct kernel_vfs_path *destination[3],
    bool less_privileged)
{
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_mount *copy=NULL;
    int result=clone_mount_view(top,top->root_dentry,1,less_privileged?CLONE_LESS_PRIVILEGED:0,
        &copy,source,destination);
    if (result) return result;
    if (!destination[0]) __builtin_trap();
    /* chroot/cwd may retain a path from a detached or foreign mount. */
    for (unsigned i=1;i<3;i++) {
        if (destination[i]) continue;
        result=kernel_vfs_path_acquire(source[i]);
        if (result) {
            release_cloned_paths(destination);discard_staged_mount(copy);return result;
        }
        destination[i]=source[i];
    }
    copy->propagation_staged=0;
    return 0;
}

static void detach_retired_mount_tree(struct kernel_vfs_mount *top)
{
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(accounting);
    if (kernel_process_acct_lock) kernel_process_acct_lock(&accounting);
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if (top->parent) __builtin_trap();
    struct kernel_vfs_mount *view=top;
    for (;;) {
        if (view->first_child) {view=view->first_child;continue;}
        struct kernel_vfs_mount *parent=view->parent;
        if (kernel_process_acct_unmount) kernel_process_acct_unmount(view);
        if (parent && unlink_mount_edge(view,1,NULL)) __builtin_trap();
        struct kernel_vfs_path *root=view->root_path;view->root_path=NULL;
        propagation_forget(view);view->retired=1;
        (void)mount_put(view);
        if(root && kernel_vfs_path_release(&root))__builtin_trap();
        if (!parent) break;
        view=parent;
    }
}

void kernel_vfs_retire_mount_tree(struct kernel_vfs_mount *top)
{
    /* proc lookups may drop the last namespace reference while holding a
     * path lock. The tree owner survives until the safe topology reap point. */
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (top->parent || top->retired || top->namespace_retirement_next)
        __builtin_trap();
    __atomic_store_n(&top->namespace_retiring,1,__ATOMIC_RELEASE);
    top->namespace_retirement_next=__atomic_load_n(&retired_mount_trees,__ATOMIC_RELAXED);
    __atomic_store_n(&retired_mount_trees,top,__ATOMIC_RELEASE);
    __atomic_store_n(&kernel_vfs_reap_pending, 1U, __ATOMIC_RELEASE);
}
struct unmount_entry {
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_path *root,*covered,*old_cover;
    size_t next,pending;
    unsigned forced:1,selected:1,marked:1;
};
static int unmount_selected(struct kernel_vfs_mount *m,uint64_t visit,const struct unmount_entry *items)
{ return m->unmount_visit==visit && items[m->unmount_index].selected; }
static int unmount_add(struct kernel_heap *heap,struct unmount_entry **items,size_t *count,
    size_t *capacity,struct kernel_vfs_mount *m,uint64_t visit,int forced)
{
    if(m->unmount_visit==visit)return 0;
    if(*count==*capacity) {
        size_t n=*capacity?*capacity*2:8;void *allocation=NULL;
        if(n>SIZE_MAX/sizeof(**items))return -KERNEL_ENOMEM;
        enum kernel_heap_status hs=kernel_heap_resize(heap,*items,n*sizeof(**items),&allocation);
        if(hs==KERNEL_HEAP_STATUS_EMPTY)return -KERNEL_ENOMEM;
        if(hs)__builtin_trap();
        *items=allocation;*capacity=n;
    }
    m->unmount_visit=visit;m->unmount_index=*count;
    (*items)[(*count)++]=(struct unmount_entry){.mount=m,.forced=forced,.selected=1,.next=SIZE_MAX};return 0;
}
static struct kernel_vfs_mount *complete_overmount(struct kernel_vfs_mount *m)
{
    struct kernel_vfs_mount *child=m->first_child;
    return m->child_mounts==1 && child && child->covered_path==m->root_path ? child : NULL;
}
/* A surviving overmount can slide through removed roots; a surviving child
 * strictly inside a candidate prevents that candidate and its ancestors from
 * disappearing. Visit each obstacle chain once, without rescanning the set. */
static void unmount_trim(struct unmount_entry *items,size_t count,uint64_t visit)
{
    for(size_t i=0;i<count;i++) {
        struct unmount_entry *e=&items[i];if(e->forced)continue;
        int obstacle=0;
        for(struct kernel_vfs_mount *c=e->mount->first_child;c;c=c->next_sibling)
            if(!unmount_selected(c,visit,items)) {
                obstacle=1;if(c->covered_path!=e->mount->root_path)e->selected=0;
            }
        if(!obstacle)continue;
        struct kernel_vfs_mount *m=e->mount;
        while(m->unmount_visit==visit) {
            struct unmount_entry *current=&items[m->unmount_index];
            if(current->marked)break;
            current->marked=1;
            struct kernel_vfs_mount *parent=m->parent;
            if(!parent || parent->unmount_visit!=visit)break;
            struct unmount_entry *p=&items[parent->unmount_index];
            if(p->forced)__builtin_trap();
            if(m->covered_path!=parent->root_path)p->selected=0;
            m=parent;
        }
    }
}
static void unmount_reopen_paths(struct unmount_entry *items,size_t count)
{
    for(size_t i=0;i<count;i++)if(items[i].selected) {
        for(struct kernel_vfs_path *p=items[i].mount->paths;p;p=p->next)
            __atomic_fetch_and(&p->references,~VFS_PATH_CLOSING,__ATOMIC_RELEASE);
        __atomic_store_n(&items[i].mount->paths_closing,0,__ATOMIC_RELEASE);
    }
}
static int unmount_close_paths(struct unmount_entry *items,size_t count,const struct kernel_vfs_path *named)
{
    for(size_t i=0;i<count;i++)if(items[i].selected) {
        struct kernel_vfs_mount *m=items[i].mount;uint32_t locations=0;
        __atomic_store_n(&m->paths_closing,1,__ATOMIC_RELEASE);
        for(struct kernel_vfs_path *p=m->paths;p;p=p->next) {
            locations++;
            uint32_t expected=(p==m->root_path)+(p==named);
            for(struct kernel_vfs_mount *c=m->first_child;c;c=c->next_sibling)
                expected+=c->covered_path==p;
            if(!expected || !__atomic_compare_exchange_n(&p->references,&expected,
                    expected|VFS_PATH_CLOSING,0,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return -KERNEL_EBUSY;
        }
        if(mount_references(m)!=locations+1U+m->external_owner)return -KERNEL_EBUSY;
    }
    return 0;
}
int kernel_vfs_umount(struct kernel_vfs_path *root,unsigned flags)
{
    KERNEL_LOCK_SCOPE(accounting);
    if (kernel_process_acct_lock) kernel_process_acct_lock(&accounting);
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    if(!root || !root->references || (flags && flags!=KERNEL_VFS_MNT_DETACH &&
        flags!=KERNEL_VFS_MNT_EXPIRE))return -KERNEL_EINVAL;
    struct kernel_vfs_mount *origin=root->file.mount;
    if(!origin->parent || origin->root_path!=root ||
       (origin->inherited_locks&MOUNT_LOCK_EDGE))return -KERNEL_EINVAL;
    if(flags==KERNEL_VFS_MNT_EXPIRE) {
        if(!mount_view_idle(origin,root))return -KERNEL_EBUSY;
        if(!__atomic_exchange_n(&origin->expiry_mark,1U,__ATOMIC_RELAXED))return -KERNEL_EAGAIN;
        flags=0;
    }
    if(!flags && origin->child_mounts)return -KERNEL_EBUSY;
    if (!flags && !origin->parent->propagation_group &&
        (!kernel_process_acct_has_mount || !kernel_process_acct_has_mount(origin))) {
        int error=kernel_vfs_mount_prepare_detach(origin,root);if(error)return error;
        error=kernel_vfs_mount_detach(origin,root);if(error)return error;
        propagation_forget(origin);origin->retired=1;return mount_put(origin);
    }
    struct kernel_heap *heap=((struct kernel_vfs_instance *)origin->private_data)->heap;
    struct unmount_entry *items=NULL;size_t count=0,capacity=0;
    if(++propagation_visit==0)__builtin_trap();
    uint64_t visit=propagation_visit;
    int error=0,closed=0;
    if(!flags)error=unmount_add(heap,&items,&count,&capacity,origin,visit,1);
    else {
        struct kernel_vfs_mount *m=origin;
        while(m->first_child)m=m->first_child;
        for(;;) {
            error=unmount_add(heap,&items,&count,&capacity,m,visit,1);if(error || m==origin)break;
            if(m->next_sibling){m=m->next_sibling;while(m->first_child)m=m->first_child;}
            else m=m->parent;
        }
    }
    size_t forced=count;
    for(size_t i=0;i<forced && !error;i++) {
        struct kernel_vfs_mount *m=items[i].mount;
        if(!m->parent->propagation_group)continue;
        struct propagation_targets targets={0};error=propagation_collect(m->parent,&targets);
        for(size_t j=0;j<targets.count && !error;j++) {
            struct kernel_vfs_mount *parent=targets.items[j].parent;
            if(!propagation_active(parent) || !dentry_below(m->covered_path->dentry,parent->root_dentry))continue;
            struct kernel_vfs_path *point=NULL;
            error=path_wrap(parent,m->covered_path->dentry,&point);if(error)break;
            struct kernel_vfs_mount *child=point->mounted_here;
            if(kernel_vfs_path_release(&point))__builtin_trap();
            if(child)error=unmount_add(heap,&items,&count,&capacity,child,visit,0);
        }
        propagation_targets_release(&targets);
    }
    if(error)goto done;
    unmount_trim(items,count,visit);
    /* Close only selected view paths before backend preparation can stop an
     * instance. CAS shares the reference word with lock-free readers, so a
     * concurrent borrow either makes this operation busy or is refused. */
    if(!flags) {
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            closed=1;error=unmount_close_paths(items,count,root);
        }
        if(error)goto done;
    }
    if (!flags) {
        for(size_t i=0;i<count;i++)if(items[i].selected) {
            error=kernel_vfs_mount_prepare_detach(items[i].mount,items[i].mount==origin?root:NULL);
            if(error)goto done;
        }
    }
    /* Published accounting handles can survive backend preparation. Close
     * them once all selected views are ready for topology publication. */
    if (kernel_process_acct_unmount)
        for (size_t i = 0; i < count; i++)
            if (items[i].selected) kernel_process_acct_unmount(items[i].mount);
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        size_t ready=SIZE_MAX,remaining=0;
        for(size_t i=0;i<count;i++)if(items[i].selected) {
            struct kernel_vfs_mount *m=items[i].mount;remaining++;
            for(struct kernel_vfs_mount *c=m->first_child;c;c=c->next_sibling)
                items[i].pending+=unmount_selected(c,visit,items);
            if(!items[i].pending){items[i].next=ready;ready=i;}
        }
        while(ready!=SIZE_MAX) {
            size_t i=ready;struct unmount_entry *entry=&items[i];ready=entry->next;
            struct kernel_vfs_mount *m=entry->mount,*parent=m->parent,*overmount=complete_overmount(m);
            struct kernel_vfs_path *overmount_root=NULL;
            if(overmount) {
                overmount_root=overmount->root_path;entry->old_cover=overmount->covered_path;
                unpublish_mount_edge(overmount);
            }
            if(m->child_mounts)__builtin_trap();
            entry->root=m->root_path;entry->covered=m->covered_path;
            unpublish_mount_edge(m);propagation_forget(m);m->retired=1;
            if(overmount) {
                publish_mount_edge(overmount,entry->covered,overmount_root);entry->covered=NULL;
            }
            if(parent->unmount_visit==visit && items[parent->unmount_index].selected) {
                struct unmount_entry *p=&items[parent->unmount_index];
                if(!p->pending)__builtin_trap();
                if(!--p->pending){p->next=ready;ready=parent->unmount_index;}
            }
            remaining--;
        }
        if(remaining)__builtin_trap();
        if(closed){unmount_reopen_paths(items,count);closed=0;}
        path_topology_changed();
    }
    for(size_t i=0;i<count;i++)if(items[i].selected) {
        (void)mount_put(items[i].mount);
        if(kernel_vfs_path_release(&items[i].root))__builtin_trap();
        if(items[i].covered && kernel_vfs_path_release(&items[i].covered))__builtin_trap();
        if(items[i].old_cover && kernel_vfs_path_release(&items[i].old_cover))__builtin_trap();
    }
done:
    if(closed) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        unmount_reopen_paths(items,count);
    }
    if(items)kernel_heap_release(heap,items);
    return error;
}

/* Directory handle reconstruction walks the selected instance under any
 * overmounted names, then publishes a location in the supplied mount view. */
#define VFS_RESOLVE_HANDLE_DIRECTORY (1U << 31)
static int enter_mounts(struct kernel_vfs_path **owner,unsigned resolve)
{
    if (resolve & VFS_RESOLVE_HANDLE_DIRECTORY) return 0;
    struct kernel_vfs_path *current = *owner;
    for (;;) {
        struct kernel_vfs_path *next;
        kernel_task_lock_guard irq = {0};
        kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
        struct kernel_vfs_path *location=current;
        if (current->transient)
            location=current->dentry->mountpoints ? find_location(current->file.mount,current->dentry) : NULL;
        struct kernel_vfs_mount *child=location?location->mounted_here:NULL;
        if (!child) {
            kernel_task_lock_release(&irq);
            *owner = current;
            return 0;
        }
        if (resolve & KERNEL_VFS_RESOLVE_NO_XDEV) {
            kernel_task_lock_release(&irq);
            return -KERNEL_EXDEV;
        }
        next = child->root_path;
        if (((struct kernel_vfs_instance *)child->private_data)->quiescing ||
            !next || kernel_vfs_path_acquire(next)) {
            kernel_task_lock_release(&irq);
            *owner = current;
            return -KERNEL_EBUSY;
        }
        kernel_task_lock_release(&irq);
        if (kernel_vfs_path_release(&current)) __builtin_trap();
        current = next;
        *owner = current;
    }
}

/* Topology is stable; the state lock additionally stabilizes dentry ancestry. */
static int path_below(const struct kernel_vfs_path *path,const struct kernel_vfs_path *root)
{
    const struct kernel_vfs_dentry *entry=path->dentry;
    struct kernel_vfs_mount *mount=path->file.mount;
    while(mount!=root->file.mount) {
        if(!mount->parent || !mount->covered_path)return 0;
        entry=mount->covered_path->dentry;mount=mount->parent;
    }
    return dentry_below_locked(entry,root->dentry);
}
int kernel_vfs_pivot_root(const struct kernel_fs_context *fs,struct kernel_vfs_path *next,
    struct kernel_vfs_path *put_old)
{
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    KERNEL_FS_PATHS(paths,fs);
    struct kernel_vfs_path *old=paths.root;
    struct kernel_vfs_mount *a=old->file.mount,*b=next->file.mount,*c=put_old->file.mount;
    if((next->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR ||
       (put_old->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR)return -KERNEL_ENOTDIR;
    if(c->propagation_group || (b->parent && b->parent->propagation_group) ||
       (a->parent && a->parent->propagation_group))return -KERNEL_EINVAL;
    if(a==b || a==c)return -KERNEL_EBUSY;
    if(!kernel_vfs_path_is_mount_root(old) || !kernel_vfs_path_is_mount_root(next) || !b->parent ||
       (b->inherited_locks&MOUNT_LOCK_EDGE))
        return -KERNEL_EINVAL;
    int own_root=!a->root_path,error=0;
    struct kernel_vfs_path *old_root=own_root?old:a->root_path,*next_root=b->root_path,*ex_cover=b->covered_path;
    if(own_root && kernel_vfs_path_acquire(old_root))__builtin_trap();
    if(kernel_vfs_path_acquire(put_old))__builtin_trap();
    size_t replaced=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if(put_old->dentry->detached || next->dentry->detached)error=-KERNEL_ENOENT;
        else if(!path_below(next,old) || !path_below(put_old,next))error=-KERNEL_EINVAL;
        else if(put_old->mounted_here)error=-KERNEL_EBUSY;
        else if(put_old->dentry->mountpoints==UINT32_MAX || c->child_mounts==UINT32_MAX)error=-KERNEL_EOVERFLOW;
        if(!error) {
            struct kernel_vfs_path *root_cover=a->covered_path;
            b->inherited_locks|=a->inherited_locks&MOUNT_LOCK_EDGE;
            a->inherited_locks&=~MOUNT_LOCK_EDGE;
            unpublish_mount_edge(b);
            if(a->parent){unpublish_mount_edge(a);publish_mount_edge(b,root_cover,next_root);}
            else b->root_path=next_root;
            publish_mount_edge(a,put_old,old_root);
            replaced=kernel_fs_context_pivot_publish(fs,old,next);
            path_topology_changed();
        }
    }
    if(error) {
        if(own_root && kernel_vfs_path_release(&old_root))__builtin_trap();
        if(kernel_vfs_path_release(&put_old))__builtin_trap();
        return error;
    }
    while(replaced--){struct kernel_vfs_path *reference=old;if(kernel_vfs_path_release(&reference))__builtin_trap();}
    if(kernel_vfs_path_release(&ex_cover))__builtin_trap();
    return 0;
}

int kernel_vfs_move_mount(struct kernel_vfs_path *source,struct kernel_vfs_path *target,unsigned flags)
{
    if (!source || !target || !source->references || !target->references) return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_mount *mount=source->file.mount;
    if (source->dentry!=mount->root_dentry) return -KERNEL_EINVAL;
    if(flags&0x100U) {
        struct kernel_vfs_mount *to=target->file.mount;
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if(flags!=0x100U || !kernel_vfs_path_is_mount_root(target) || mount->private_data!=to->private_data ||
           !dentry_below_locked(target->dentry,source->dentry) || to->propagation_group || to->master ||
           (!mount->propagation_group && !mount->master))return -KERNEL_EINVAL;
        propagation_copy(mount,to,0);return 0;
    }
    if((flags&~0x200U) || (mount->inherited_locks&MOUNT_LOCK_EDGE))return -KERNEL_EINVAL;
    if (((source->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) !=
        ((target->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)) return -KERNEL_EINVAL;

    struct kernel_vfs_path *covered __attribute__((cleanup(release_path_pin)))=target;
    int result=kernel_vfs_path_acquire(covered);
    if (result) {covered=NULL;return result;}
    if((flags&0x200U) && !kernel_vfs_path_is_mount_root(target))return -KERNEL_EINVAL;
    result=enter_mounts(&covered,0);if (result) return result;
    struct kernel_vfs_mount *parent=covered->file.mount;
    if(flags&0x200U) {
        struct kernel_vfs_mount *over=covered->file.mount;
        if(!kernel_vfs_path_is_mount_root(covered) || !over->parent || source->mounted_here)return -KERNEL_EINVAL;
        for(struct kernel_vfs_mount *m=mount;m;m=m->parent)if(m==over)return -KERNEL_EINVAL;
        struct kernel_vfs_path *point=over->covered_path;
        if(kernel_vfs_path_acquire(point))__builtin_trap();
        if(kernel_vfs_path_release(&covered))__builtin_trap();
        covered=point;parent=point->file.mount;
        struct propagation_targets receivers={0};
        result=propagation_collect(parent,&receivers);
        for(size_t i=0;i<receivers.count && !result;i++) {
            struct kernel_vfs_mount *m=receivers.items[i].parent;
            if((m==over || (mount->parent && m==mount)) && parent->propagation_group && point->dentry==m->root_dentry)
                result=-KERNEL_EINVAL;
        }
        propagation_targets_release(&receivers);
        if(result)return result;
    }
    for(struct kernel_vfs_mount *ancestor=parent;ancestor;ancestor=ancestor->parent)
        if(ancestor==mount)return -KERNEL_ELOOP;
    if((!mount->parent && !mount->detached_tree) || (mount->parent && mount->parent->propagation_group))return -KERNEL_EINVAL;
    if(parent->propagation_group || (flags&0x200U))return mount_attach_propagated(mount,covered,1,!!(flags&0x200U));
    VFS_NAMESPACE_SCOPE(namespace_guard);kernel_vfs_namespace_lock(parent,&namespace_guard);
    struct kernel_vfs_path *container __attribute__((cleanup(release_path_pin)))=NULL;
    result=kernel_vfs_path_parent_pin(covered,&container);if (result) return result;
    if (!container) {
        if (kernel_vfs_path_acquire(covered)) __builtin_trap();
        container=covered;
    }
    VFS_NAMESPACE_SCOPE(directory_guard);
    namespace_node_lock(container->file.private_data,&directory_guard,1);
    struct kernel_vfs_path *old_covered=NULL;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (parent->retired || covered->dentry->detached ||
            ((struct kernel_vfs_node *)covered->file.private_data)->unlinked) return -KERNEL_ENOENT;
        if (mount->retired) return -KERNEL_EINVAL;
        if (((struct kernel_vfs_instance *)parent->private_data)->quiescing) return -KERNEL_EIO;
        for (struct kernel_vfs_mount *ancestor=parent;ancestor;ancestor=ancestor->parent)
            if (ancestor==mount) return -KERNEL_ELOOP;
        if ((!mount->parent && !mount->detached_tree) || mount->root_path!=source) return -KERNEL_EINVAL;
        struct kernel_vfs_path *root=mount->root_path;
        old_covered=mount->covered_path;
        if(covered->dentry->mountpoints==UINT32_MAX || parent->child_mounts==UINT32_MAX)return -KERNEL_EOVERFLOW;
        if(mount->parent)unpublish_mount_edge(mount);
        else mount->root_path=NULL;
        publish_mount_edge(mount,covered,root);covered=NULL;mount->detached_tree=0;
        path_topology_changed();
    }
    kernel_vfs_namespace_guard_release(&directory_guard);
    kernel_vfs_namespace_guard_release(&namespace_guard);
    if (old_covered && kernel_vfs_path_release(&old_covered)) __builtin_trap();
    return 0;
}

void kernel_vfs_namespace_lock(struct kernel_vfs_mount *mount, struct kernel_vfs_namespace_guard *guard)
{
    struct kernel_vfs_instance *adapter = mount->private_data;
    if (!kernel_lock_held(&adapter->namespace_lock.lock, 1))
        kernel_mutex_lock(&adapter->namespace_lock, &guard->lock);
}

static int dentry_acquire(struct kernel_vfs_dentry *);
static void dentry_release(struct kernel_vfs_dentry **);
static int dentry_put_nonfinal(struct kernel_vfs_dentry *);
static int dentry_put_locked(struct kernel_vfs_dentry *);
static struct kernel_vfs_dentry *dentry_destroy(struct kernel_vfs_dentry *);
static int path_wrap(struct kernel_vfs_mount *,struct kernel_vfs_dentry *,struct kernel_vfs_path **);
static int mount_put(struct kernel_vfs_mount *);
static unsigned path_height(const struct kernel_vfs_dentry *node)
{ return node ? node->index_height : 0; }
static void path_height_update(struct kernel_vfs_dentry *node)
{
    unsigned left = path_height(node->index_left), right = path_height(node->index_right);
    node->index_height = 1 + (left > right ? left : right);
}
static struct kernel_vfs_dentry *path_rotate_left(struct kernel_vfs_dentry *node)
{
    struct kernel_vfs_dentry *right = node->index_right;
    node->index_right = right->index_left; right->index_left = node;
    path_height_update(node); path_height_update(right); return right;
}
static struct kernel_vfs_dentry *path_rotate_right(struct kernel_vfs_dentry *node)
{
    struct kernel_vfs_dentry *left = node->index_left;
    node->index_left = left->index_right; left->index_right = node;
    path_height_update(node); path_height_update(left); return left;
}
static struct kernel_vfs_dentry *path_balance(struct kernel_vfs_dentry *node)
{
    path_height_update(node);
    int balance = (int)path_height(node->index_left) - (int)path_height(node->index_right);
    if (balance > 1) {
        if (path_height(node->index_left->index_left) < path_height(node->index_left->index_right))
            node->index_left = path_rotate_left(node->index_left);
        return path_rotate_right(node);
    }
    if (balance < -1) {
        if (path_height(node->index_right->index_right) < path_height(node->index_right->index_left))
            node->index_right = path_rotate_right(node->index_right);
        return path_rotate_left(node);
    }
    return node;
}

static int dentry_name_order(const struct kernel_vfs_dentry *left,
                             const struct kernel_vfs_dentry *right)
{
    if (left->name_hash != right->name_hash)
        return left->name_hash < right->name_hash ? -1 : 1;
    return strcmp(left->name, right->name);
}

static struct kernel_vfs_dentry *path_index_insert(struct kernel_vfs_dentry *root,
                                                 struct kernel_vfs_dentry *node)
{
    if (!root) { node->index_height = 1; return node; }
    int order=dentry_name_order(node,root);
    if (order < 0) root->index_left = path_index_insert(root->index_left, node);
    else if (order > 0) root->index_right = path_index_insert(root->index_right, node);
    else __builtin_trap();
    return path_balance(root);
}
static struct kernel_vfs_dentry *path_index_pop_min(struct kernel_vfs_dentry *root,
                                                  struct kernel_vfs_dentry **minimum)
{
    if (!root->index_left) { *minimum = root; return root->index_right; }
    root->index_left = path_index_pop_min(root->index_left, minimum);
    return path_balance(root);
}
static struct kernel_vfs_dentry *path_index_remove(struct kernel_vfs_dentry *root,
                                                 struct kernel_vfs_dentry *node)
{
    if (!root) return 0;
    int order=dentry_name_order(node,root);
    if (order < 0) root->index_left = path_index_remove(root->index_left, node);
    else if (order > 0) root->index_right = path_index_remove(root->index_right, node);
    else {
        if (root != node) __builtin_trap();
        struct kernel_vfs_dentry *replacement;
        if (!root->index_left) replacement = root->index_right;
        else if (!root->index_right) replacement = root->index_left;
        else {
            struct kernel_vfs_dentry *right = path_index_pop_min(root->index_right, &replacement);
            replacement->index_left = root->index_left; replacement->index_right = right;
            replacement = path_balance(replacement);
        }
        node->index_left = node->index_right = 0; node->index_height = 0;
        return replacement;
    }
    return path_balance(root);
}
/* The instance owns positive file/directory identities, not mount views or
 * snapshots of attributes. Index changes and cache references share state. */
static void dentry_cache_remove(struct kernel_vfs_dentry *entry)
{
    struct kernel_vfs_instance *instance=entry->file.mount->private_data;
    if (!entry->cached || !instance->dentry_cache_count) __builtin_trap();
    if (entry->cache_previous) entry->cache_previous->cache_next=entry->cache_next;
    else instance->dentry_cache_first=entry->cache_next;
    if (entry->cache_next) entry->cache_next->cache_previous=entry->cache_previous;
    else instance->dentry_cache_last=entry->cache_previous;
    entry->cache_next=entry->cache_previous=NULL;entry->cached=0;
    instance->dentry_cache_count--;
}
static void dentry_cache_append(struct kernel_vfs_dentry *entry)
{
    struct kernel_vfs_instance *instance=entry->file.mount->private_data;
    entry->cache_previous=instance->dentry_cache_last;
    if (entry->cache_previous) entry->cache_previous->cache_next=entry;
    else instance->dentry_cache_first=entry;
    instance->dentry_cache_last=entry;entry->cached=1;instance->dentry_cache_count++;
}
static void dentry_cache_trim_bounded(struct kernel_vfs_instance *instance,size_t keep,size_t budget)
{
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(&instance->backend_mount));
    size_t remaining = budget;
    unsigned second_chances=8;
    bool reclaim_idle = !keep;
    do {
        enum { TRIM_BATCH = 8 };
        struct kernel_vfs_dentry *retired[TRIM_BATCH];
        unsigned retired_count = 0;
        struct kernel_vfs_path *idle = NULL;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            size_t excess = instance->dentry_cache_count > keep ?
                instance->dentry_cache_count - keep : 0;
            if (remaining > excess) remaining = excess;
            if (reclaim_idle) {
                idle = instance->idle_path;
                instance->idle_path = NULL;
                instance->idle_path_count = 0;
                reclaim_idle = false;
            }
            for (unsigned scanned = 0; scanned < TRIM_BATCH && remaining; scanned++) {
                struct kernel_vfs_dentry *entry = instance->dentry_cache_first;
                if (keep && second_chances &&
                    __atomic_exchange_n(&entry->recently_used,0,__ATOMIC_RELAXED)) {
                    second_chances--;
                    dentry_cache_remove(entry);
                    dentry_cache_append(entry);
                    continue;
                }
                dentry_cache_remove(entry);
                remaining--;
                if (!dentry_put_nonfinal(entry) && dentry_put_locked(entry))
                    retired[retired_count++] = entry;
            }
        }
        while (idle) {
            struct kernel_vfs_path *next = idle->next;
            kernel_heap_release(instance->heap, idle);
            idle = next;
        }
        /* Closing an inode and dropping its parent can acquire other locks. */
        for (unsigned i = 0; i < retired_count; i++) {
            struct kernel_vfs_dentry *parent = dentry_destroy(retired[i]);
            dentry_release(&parent);
        }
    } while (remaining);
}

static void dentry_cache_trim(struct kernel_vfs_instance *instance,size_t keep)
{
    dentry_cache_trim_bounded(instance,keep,SIZE_MAX);
}
/* Tree writers hold VFS state and the parent's names lock. Either lock
 * suffices for lookup, and concurrent readers can update the weak hint. */
static struct kernel_vfs_dentry *find_child_name_hashed(struct kernel_vfs_dentry *parent,
    const char *name,size_t length,uint32_t *hash_out)
{
    struct kernel_vfs_dentry *path=parent->children;
    if (!path) {
        if (hash_out) *hash_out=vfs_name_hash(name,length);
        return NULL;
    }
    struct kernel_vfs_dentry *hint=__atomic_load_n(&parent->lookup_hint,__ATOMIC_RELAXED);
    if (hint && hint->name_length==length && length && !memcmp(name,hint->name,length))
        return hint;
    uint32_t hash=vfs_name_hash(name,length);
    if (hash_out) *hash_out=hash;
    while (path) {
        int order;
        if (hash != path->name_hash) order=hash < path->name_hash ? -1 : 1;
        else {
            order=strncmp(name,path->name,length);
            if (!order && path->name[length]) order=-1;
        }
        if (!order) {
            __atomic_store_n(&parent->lookup_hint,path,__ATOMIC_RELAXED);
            return path;
        }
        path = order < 0 ? path->index_left : path->index_right;
    }
    return 0;
}

static struct kernel_vfs_dentry *find_child_name(struct kernel_vfs_dentry *parent,
    const char *name,size_t length)
{
    return find_child_name_hashed(parent,name,length,NULL);
}

/* The state lock protects the tree and the returned weak entry. Wait-free
 * hint reads/writes also permit a concurrent reader using only names_lock. */
static struct kernel_vfs_dentry *find_path(struct kernel_vfs_instance *instance,
    struct kernel_vfs_dentry *parent,const char *name,size_t length)
{
    if (!parent) return instance->root_name;
    struct kernel_vfs_dentry *entry=find_child_name(parent,name,length);
    if (entry && entry->cached && entry!=instance->dentry_cache_last) {
        dentry_cache_remove(entry);dentry_cache_append(entry);
    }
    return entry;
}

/* Only insertion can invalidate a missed exact name. The directory stays
 * owned for the entire lookup; state protects the comparison and reuse. */
static inline bool name_still_missing(const struct kernel_vfs_dentry *parent,uint32_t observed)
{ return observed!=UINT32_MAX && observed==parent->names_published; }

/* Called under VFS state after checking search permission. Remember a
 * negative result only after checking the positive name index. Publishing
 * any child forces the next lookup back through that index. */
static inline bool cached_name_missing(struct kernel_vfs_instance *instance,
    struct kernel_vfs_dentry *parent, bool parallel, uint32_t serial_seq, uint32_t dir_seq,
    const char *name, size_t length, struct kernel_vfs_dentry **child)
{
    if (!vfs_negative_cache.active || !length || length>VFS_NEGATIVE_NAME_MAX) {
        *child=find_child_name(parent,name,length);
        return false;
    }
    uint32_t version = parallel ? dir_seq : serial_seq | VFS_NEGATIVE_SERIAL;
    struct vfs_negative_hint *hint=negative_hint(name,length);
    const struct vfs_negative_entry *entry = hint->entry;
    if (!entry || entry->parent != parent || entry->dir_seq != version ||
        entry->length != length || !name_still_missing(parent,hint->published) ||
        memcmp(name,entry->name,length)) {
        uint32_t hash = 0;
        *child = find_child_name_hashed(parent,name,length,&hash);
        if (*child) return false;
        entry = vfs_negative_lookup_locked(parent,version,name,length,hash);
        if (!entry) return false;
        hint->entry = entry;
        hint->published = parent->names_published;
    }
    return parallel || (!vfs_seq_read_retry(&instance->namespace_seq,serial_seq) &&
                        !namespace_is_parallel(instance));
}

static void index_path(struct kernel_vfs_instance *instance,struct kernel_vfs_dentry *path,
                       size_t name_length)
{
    struct kernel_vfs_dentry *parent=path->parent;
    if (parent) {
        /* All indexed names, including rename and exchange, are published here. */
        path->name_length=name_length<=UINT8_MAX ? (uint8_t)name_length : 0;
        path->name_hash=vfs_name_hash(path->name,name_length);
        KERNEL_TASK_LOCK_SCOPE(names,&parent->names_lock);
        parent->children=path_index_insert(parent->children,path);
        if (parent->names_published!=UINT32_MAX) parent->names_published++;
    } else {
        if (instance->root_name) __builtin_trap();
        instance->root_name=path;path->index_height=1;
    }
}

static void unindex_child(struct kernel_vfs_dentry *path)
{
    struct kernel_vfs_dentry *parent=path->parent;
    /* Directory retirement and either form of rename remove the old edge
     * here before a weak prefix can be used again. */
    if ((path->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) {
        recent_stat_prefix.directory=NULL;
        vfs_negative_scrub_parent_locked(path);
    }
    if (__atomic_load_n(&parent->lookup_hint,__ATOMIC_RELAXED)==path)
        __atomic_store_n(&parent->lookup_hint,NULL,__ATOMIC_RELAXED);
    parent->children=path_index_remove(parent->children,path);
}

static void unindex_path(struct kernel_vfs_instance *instance, struct kernel_vfs_dentry *path)
{
    if (path->parent) {
        KERNEL_TASK_LOCK_SCOPE(names,&path->parent->names_lock);
        unindex_child(path);
    } else {
        if (instance->root_name!=path) __builtin_trap();
        if ((path->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)
            vfs_negative_scrub_parent_locked(path);
        instance->root_name=NULL;path->index_height=0;
    }
}

static struct kernel_vfs_dentry *detach_path(struct kernel_vfs_dentry *path)
{
    struct kernel_vfs_instance *instance = path->file.mount->private_data;
    if (path->index_height)
        unindex_path(instance,path);
    path->detached = 1;
    if (path->cached) {
        dentry_cache_remove(path);
        uint32_t refs=__atomic_load_n(&path->references,__ATOMIC_ACQUIRE);
        while (refs>1) {
            if (__atomic_compare_exchange_n(&path->references,&refs,refs-1,1,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return NULL;
        }
        return path; /* Transfer the last cache reference to the caller. */
    }
    return NULL;
}

/* Creation is a namespace write. Bind a spare location while we still
 * know the dentry is new, then let the caller trim after ending the write. */
struct created_location {
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_path *path;
    bool trim;
};
static int register_path(struct kernel_vfs_dentry **owner,size_t name_length,uint32_t miss,
    struct created_location *created)
{
    struct kernel_vfs_dentry *path=*owner,*existing,*retired=NULL;
    struct kernel_vfs_instance *adapter = path->file.mount->private_data;
    int result=0;
    bool over_cache_limit;
    kernel_raw_lock_init(&path->names_lock,KERNEL_RAW_RANK_DIRECTORY_NAMES);
    {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        existing=name_still_missing(path->parent,miss) ? NULL :
            find_path(adapter,path->parent,path->name,name_length);
        if (existing && kernel_vfs_file_inode(&existing->file)!=kernel_vfs_file_inode(&path->file)) {
            retired=detach_path(existing);existing=NULL;
        }
        if (existing) result=dentry_acquire(existing);
        else {
            path->next = adapter->paths;
            path->previous = &adapter->paths;
            if (path->next) path->next->previous = &path->next;
            adapter->paths = path;
            index_path(adapter,path,name_length);
            if (adapter->ops->owns_dentry_names && !adapter->quiescing && adapter->mount_views &&
                path->parent && ((path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR ||
                    (path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG ||
                    (path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK)) {
                if (dentry_acquire(path)) __builtin_trap();
                dentry_cache_append(path);
            }
            if (created) created->path=reuse_path_locked(created->mount,path);
        }
        over_cache_limit=adapter->dentry_cache_count>adapter->dentry_cache_limit;
    }
    if (retired) dentry_release(&retired);
    if (created) created->trim=over_cache_limit;
    else if (over_cache_limit) dentry_cache_trim(adapter,adapter->dentry_cache_limit);
    if (existing) {
        /* Shared lookups can prepare the same name concurrently. Only the
         * selected identity is published; candidate callbacks run lock-free. */
        if (kernel_vfs_close(&path->file)) __builtin_trap();
        if (path->parent) dentry_release(&path->parent);
        kernel_heap_release(path->heap,path);
        *owner=result?NULL:existing;
    }
    return result;
}

static void unregister_path(struct kernel_vfs_dentry *path)
{
    struct kernel_vfs_instance *instance = path->file.mount->private_data;
    if (path->index_height) {
        if (path->parent) unindex_child(path);
        else unindex_path(instance,path);
    }
    if (path->children) __builtin_trap(); /* Every child owns its parent. */
    if (path->cached || !path->previous || *path->previous != path) __builtin_trap();
    *path->previous = path->next;
    if (path->next) path->next->previous = path->previous;
    path->next = 0;
    path->previous = 0;
}


static int vfs_open_inode_raw(struct kernel_vfs_mount *mount,
                              uint64_t inode, uint32_t mode,
                              struct kernel_vfs_file *file);

uint64_t kernel_vfs_path_inode(const struct kernel_vfs_path *path)
{
    const struct kernel_vfs_node *node;
    if (path == 0 || path->references == 0U ||
        path->file.private_data == 0) return 0;
    node = path->file.private_data;
    return node->inode;
}

uint32_t kernel_vfs_path_mode(const struct kernel_vfs_path *path)
{
    if (!path || !path->references || !path->file.private_data) return 0;
    const struct kernel_vfs_node *node = path->file.private_data;
    return node->mode;
}

static int path_wrap(struct kernel_vfs_mount *,struct kernel_vfs_dentry *,struct kernel_vfs_path **);
static int dentry_acquire(struct kernel_vfs_dentry *);
static void dentry_release(struct kernel_vfs_dentry **);
static int mount_put(struct kernel_vfs_mount *);
int kernel_vfs_path_parent_pin(const struct kernel_vfs_path *path,struct kernel_vfs_path **owner)
{
    struct kernel_vfs_dentry *parent;
    if (!path || !owner || *owner) return -KERNEL_EINVAL;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        parent=path->dentry->parent;
        if (parent && dentry_acquire(parent)) __builtin_trap();
    }
    if (!parent) return 0;
    int result=path_wrap(path->file.mount,parent,owner);dentry_release(&parent);return result;
}

int kernel_vfs_path_readlink(struct kernel_vfs_path *path, char *buffer,
                              size_t size, size_t *read)
{
    if (!path || !path->references) return -KERNEL_EINVAL;
    /* The owned symlink inode pins immutable link contents. Proc link queries
     * may close a foreign OFD, so they run without this namespace mutex. */
    struct kernel_vfs_instance *instance = path->file.mount->private_data;
    if ((kernel_vfs_path_mode(path) & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFLNK)
        return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(path->file.mount));
    return instance->ops->readlink(path->file.private_data, buffer, size, read);
}

static void release_path_pin(struct kernel_vfs_path **path)
{
    if (*path && kernel_vfs_path_release(path) != 0) __builtin_trap();
}
int kernel_vfs_path_stat(const struct kernel_vfs_path *path,
                         struct kernel_vfs_stat *stat)
{
    if (path == 0 || path->references == 0U)
        return -KERNEL_EINVAL;
    return kernel_vfs_fstat(&path->file, stat);
}

static void path_init(struct kernel_vfs_path *, struct kernel_vfs_mount *,
    struct kernel_vfs_dentry *, bool transient, bool borrow_mount);
static int vfs_open_owned_node(struct kernel_vfs_mount *, struct kernel_vfs_node *,
    struct kernel_vfs_file *, bool path_owns_location, bool inode_guarded);

static void path_bind_component(struct vfs_path_walk *walk, struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *entry)
{
    bool borrow_mount = (walk->start && walk->start->file.mount == mount) ||
        (walk->root && walk->root->file.mount == mount);
    if ((!borrow_mount && kernel_vfs_mount_view_acquire_locked(mount)) ||
        dentry_acquire(entry)) __builtin_trap();
    path_init(walk->component, mount, entry, true, borrow_mount);
}

/* VFS state protects the mountpoint count and view index together. A walk
 * component can use local storage when no mount edge depends on its path.
 * Preserve the canonical root so the resolver recognizes its boundary. */
static struct kernel_vfs_path *find_walk_location(struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *entry, const struct vfs_path_walk *walk)
{
    if (walk && walk->component && !entry->mountpoints && entry!=mount->root_dentry &&
        (!walk->root || entry!=walk->root->dentry || mount!=walk->root->file.mount))
        return NULL;
    return find_location(mount,entry);
}

/* Ordinary transient components already borrow a mount from an input
 * path. Name publication does not need to publish a mount location for
 * them. A name that has served as a mountpoint uses the full resolver. */
static bool lookup_walk_child(struct vfs_path_walk *walk,struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *parent,
    const char *name,size_t length,struct kernel_vfs_dentry **entry,
    struct kernel_vfs_path **owner,uint32_t *miss)
{
    if (!walk || !walk->component || walk->resolve ||
        ((!walk->start || walk->start->file.mount!=mount) &&
         (!walk->root || walk->root->file.mount!=mount))) return false;
    KERNEL_TASK_LOCK_SCOPE(names,&parent->names_lock);
    struct kernel_vfs_dentry *child=find_child_name(parent,name,length);
    if (child) {
        if (__atomic_load_n(&child->mountpoint_seen,__ATOMIC_ACQUIRE) ||
            __atomic_load_n(&mount->paths_closing,__ATOMIC_ACQUIRE) ||
            child==mount->root_dentry ||
            (walk->root && child==walk->root->dentry && mount==walk->root->file.mount))
            return false;
        path_bind_component(walk,mount,child);
        if (!__atomic_load_n(&child->recently_used,__ATOMIC_RELAXED))
            __atomic_store_n(&child->recently_used,1,__ATOMIC_RELAXED);
        *owner=walk->component;
    } else *miss=parent->names_published;
    *entry=child;
    return true;
}

struct path_component_span {
    size_t begin, end, next;
    uint32_t missing;
    struct kernel_vfs_dentry *cached_leaf;
    bool mount_edge;
};

/* The caller owns entry only when it has no path yet. Allocate outside
 * VFS state, then test for a concurrently published location and mount. */
static int finish_cached_child(struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *entry, struct kernel_vfs_path **owner,
    bool covered, bool cross_mount, unsigned resolve)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    int result=instance->ops->error ? instance->ops->error(instance) : 0;
    if (!*owner) {
        if (!result) result=path_wrap_new(mount,&entry,owner,false,&covered);
        dentry_release(&entry);
    }
    if (!result && covered && cross_mount)
        result=enter_mounts(owner,resolve);
    if (result && *owner && kernel_vfs_path_release(owner)) __builtin_trap();
    return result;
}

/* Fast POSIX search permission check for an active directory node.
 * For the owner, POSIX ACLs never override S_IXUSR, so avoid an indirect
 * backend call in the common owner-executable case. */
static inline bool vfs_dir_search_ok(struct kernel_vfs_instance *instance,
    struct kernel_vfs_node *node, const struct kernel_credentials *cred)
{
    if (__builtin_expect(*(const volatile uint8_t *)&node->unlinked, 0)) return false;
    uint32_t mode = *(const volatile uint32_t *)&node->mode;
    uint32_t uid = *(const volatile uint32_t *)&node->uid;
    if (__builtin_expect(cred->fsuid == uid && (mode & 0100U), 1)) return true;
    return instance->ops->access_cached(node, cred, KERNEL_VFS_MAY_EXEC);
}

/* VFS state pins the name index. On parallel mounts the directory writer's
 * sequence counter excludes concurrent permission/namespace mutations lock-free. */
static inline bool cached_directory_search(struct kernel_vfs_instance *instance,
    struct kernel_vfs_dentry *directory,const struct kernel_credentials *cred,
    bool parallel,uint32_t *seq_out)
{
    struct kernel_vfs_node *node=directory->file.private_data;
    if (!parallel)
        return vfs_dir_search_ok(instance, node, cred);
    const uint32_t *seq_ptr=&node->namespace_seq;
    uint32_t seq=vfs_seq_read_begin(seq_ptr);
    if (__builtin_expect(seq & 1U, 0)) return false;
    bool allowed=vfs_dir_search_ok(instance, node, cred);
    if (!allowed || vfs_seq_read_retry(seq_ptr,seq)) return false;
    if (seq_out) *seq_out=seq;
    return true;
}

/* The state lock pins an attached root for a cached open. A walker
 * continuing outside this scope needs its own reference. */
static struct kernel_vfs_path *cached_mount_edge_locked(struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *child, bool retain)
{
    struct kernel_vfs_path *edge=find_location(mount,child);
    struct kernel_vfs_mount *mounted=edge ? edge->mounted_here : NULL;
    struct kernel_vfs_path *root=mounted ? mounted->root_path : NULL;
    if (!root || root->mounted_here ||
        ((struct kernel_vfs_instance *)mounted->private_data)->quiescing) return NULL;
    if (retain) {
        if (kernel_vfs_path_acquire(root)) return NULL;
    } else if (__atomic_load_n(&root->references,__ATOMIC_ACQUIRE) & VFS_PATH_CLOSING)
        return NULL;
    return root;
}

/* Bound both the ancestor validation and the total walk under the state lock. */
enum { CACHED_DIRECTORY_DEPTH = 8 };

/* After a prefix hit the walk often resumes directly at the last name.
 * A zero leaf offset means the caller has not parsed that boundary. */
static inline size_t cached_component_end(const char *path,size_t length,size_t begin,
    size_t leaf_begin)
{
    if (leaf_begin && begin == leaf_begin) return length;
    while (begin < length && path[begin] != '/') begin++;
    return begin;
}

/* Walk cached directory levels under kernel_vfs_state_lock.
 * Returns the parent dentry for the final component, or NULL if a mount edge
 * was captured (in *edge_out) or no progress was made on a multi-level path.
 * When parent_checked_out is non-NULL and the prefix cache hits, also verifies
 * search permission on the returned parent directory in the same batched
 * seqlock fence pair and reports its validated seq in *parent_seq_out. */
static struct kernel_vfs_dentry *walk_cached_directories_locked(
    struct kernel_vfs_mount *mount,struct kernel_vfs_instance *instance,
    struct kernel_vfs_dentry *start_dentry,struct kernel_vfs_dentry *root_dentry,
    const struct kernel_credentials *cred,bool parallel,bool allow_mkdir_prefix,
    const char *path,size_t length,size_t leaf_begin,size_t *begin_io,size_t *end_io,size_t *cursor_io,
    struct kernel_vfs_path **edge_out,bool *mount_edge_out,
    bool *parent_checked_out,uint32_t *parent_seq_out, bool *missing)
{
    if (parent_checked_out) *parent_checked_out = false;
    size_t begin=*begin_io,end=*end_io,cursor=*cursor_io;
    struct kernel_vfs_dentry *parent=start_dentry;
    if (cursor>=length) return parent;
    size_t first=begin;
    unsigned count_dirs=0;
    bool search_done=false;
    uint32_t search_seq=0;
    struct kernel_vfs_dentry *recent=recent_stat_prefix.directory;
    if (recent && recent_stat_prefix.anchor==parent && recent_stat_prefix.mount_id==mount->id &&
        recent_stat_prefix.length<length-begin &&
        !memcmp(path+begin,recent_stat_prefix.name,recent_stat_prefix.length)) {
        /* The name bindings and mountpoint_seen flags are protected by
         * kernel_vfs_state_lock. Batch all ancestor (and optionally leaf-parent)
         * directory seqlock checks into a single acquire-fence pair. */
        struct kernel_vfs_node *nodes[CACHED_DIRECTORY_DEPTH+1];
        uint32_t seqs[CACHED_DIRECTORY_DEPTH+1];
        unsigned node_count = 0;
        struct kernel_vfs_dentry *child=recent;
        while (child!=parent && node_count<CACHED_DIRECTORY_DEPTH) {
            struct kernel_vfs_dentry *ancestor=child->parent;
            if (child==mount->root_dentry || child==root_dentry ||
                child->mountpoint_seen) break;
            nodes[node_count++] = ancestor->file.private_data;
            if (!child->recently_used) child->recently_used = 1;
            child=ancestor;
        }
        if (child==parent) {
            bool check_leaf_parent = parent_checked_out != NULL;
            if (check_leaf_parent)
                nodes[node_count++] = recent->file.private_data;
            bool ok = true;
            if (parallel) {
                for (unsigned i = 0; i < node_count; i++) {
                    uint32_t s = *(const volatile uint32_t *)&nodes[i]->namespace_seq;
                    if (__builtin_expect(s & 1U, 0)) { ok = false; break; }
                    seqs[i] = s;
                }
                if (ok) {
                    __atomic_thread_fence(__ATOMIC_ACQUIRE);
                    for (unsigned i = 0; i < node_count; i++) {
                        if (__builtin_expect(!vfs_dir_search_ok(instance, nodes[i], cred), 0)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok) {
                        __atomic_thread_fence(__ATOMIC_ACQUIRE);
                        for (unsigned i = 0; i < node_count; i++) {
                            if (__builtin_expect(*(const volatile uint32_t *)&nodes[i]->namespace_seq != seqs[i], 0)) {
                                ok = false;
                                break;
                            }
                        }
                    }
                }
            } else {
                for (unsigned i = 0; i < node_count; i++) {
                    if (__builtin_expect(!vfs_dir_search_ok(instance, nodes[i], cred), 0)) {
                        ok = false;
                        break;
                    }
                }
            }
            if (ok) {
                begin+=recent_stat_prefix.length;
                cursor=cached_component_end(path,length,begin,leaf_begin);
                end=cursor;
                while (cursor<length && path[cursor]=='/') cursor++;
                if (cursor==length) {
                    if (check_leaf_parent) {
                        *parent_checked_out = true;
                        if (parent_seq_out && parallel) *parent_seq_out = seqs[node_count - 1U];
                    }
                    *begin_io=begin;*end_io=end;*cursor_io=cursor;
                    return recent;
                }
                /* A longer path can continue here. The cached permission
                 * applies only to this directory, never to a descendant. */
                parent=recent;
                count_dirs=node_count-check_leaf_parent;
                search_done=check_leaf_parent;
                if (search_done && parallel) search_seq=seqs[node_count-1U];
            }
        }
    }
    for (;count_dirs<CACHED_DIRECTORY_DEPTH && cursor<length;count_dirs++) {
        size_t count=end-begin;
        if (count>255U || (path[begin]=='.' && (count==1 || (count==2 && path[begin+1]=='.'))) ||
            (parent->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) break;
        if (!search_done && !cached_directory_search(instance,parent,cred,parallel,&search_seq)) break;
        search_done=false;
        struct kernel_vfs_dentry *child=NULL;
        if (missing && parallel && count<=VFS_NEGATIVE_NAME_MAX) {
            if (cached_name_missing(instance,parent,true,0,search_seq,path+begin,count,&child)) {
                /* Search permission and the negative name share one version. */
                struct kernel_vfs_node *node=parent->file.private_data;
                if (vfs_seq_read_retry(&node->namespace_seq,search_seq)) break;
                clear_mount_expiry(mount);
                *missing=true;
                return NULL;
            }
        } else child=find_child_name(parent,path+begin,count);
        if (!child || (child->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR ||
            child==mount->root_dentry || child==root_dentry) break;
        if (child->mountpoint_seen) {
            if (edge_out) {
                struct kernel_vfs_path *mounted_root=cached_mount_edge_locked(mount,child,
                    mount_edge_out != NULL);
                if (mounted_root) {
                    *end_io=end;
                    *cursor_io=cursor;
                    if (mount_edge_out) *mount_edge_out=true;
                    *edge_out=mounted_root;
                    return NULL;
                }
            }
            break;
        }
        if (!child->recently_used) child->recently_used = 1;
        parent=child;
        begin=cursor;
        cursor=cached_component_end(path,length,begin,leaf_begin);
        end=cursor;
        while (cursor<length && path[cursor]=='/') cursor++;
    }
    if (parent==start_dentry) return NULL;
    if (count_dirs>=2 && (end==length || (allow_mkdir_prefix && cursor==length)) &&
        begin-first<=sizeof(recent_stat_prefix.name)) {
        recent_stat_prefix.directory=parent;
        recent_stat_prefix.anchor=start_dentry;
        recent_stat_prefix.mount_id=mount->id;
        recent_stat_prefix.length=begin-first;
        memcpy(recent_stat_prefix.name,path+first,begin-first);
    }
    *begin_io=begin;*end_io=end;*cursor_io=cursor;
    return parent;
}

/* The state lock protects the weak dentries until a path owner is taken. */
static struct kernel_vfs_dentry *cached_path_prefix(struct vfs_path_walk *walk,
    struct kernel_vfs_path *start,const char *path,size_t length,
    struct path_component_span *part,bool *existing_directory,bool *missing_cached,
    struct kernel_vfs_path **leaf)
{
    struct kernel_vfs_mount *mount=start->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    size_t begin=part->begin,end=part->end,cursor=part->next;
    bool parallel=namespace_is_parallel(instance);
    if ((parallel && (walk->final_write || walk->mkdir || walk->resolve)) ||
        !instance->ops->owns_dentry_names ||
        !instance->ops->access_cached || length-begin>256U ||
        (instance->ops->error && instance->ops->error(instance))) return NULL;

    const struct kernel_credentials *cred=kernel_credentials_current();
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (mount->paths_closing) return NULL;
    struct kernel_vfs_dentry *parent=walk_cached_directories_locked(
        mount,instance,start->dentry,walk->root->dentry,cred,parallel,walk->mkdir,
        path,length,0,&begin,&end,&cursor,leaf,&part->mount_edge,NULL,NULL,
        !walk->mkdir && !walk->create_parent ? missing_cached : NULL);
    if (!parent) {
        if (part->mount_edge) { part->end=end;part->next=cursor; }
        return NULL;
    }
    if (!walk->final_write && (parallel || !walk->terminal) &&
        cursor==length && end>begin && end-begin<=255U &&
        !(path[begin]=='.' && (end-begin==1 || (end-begin==2 && path[begin+1]=='.')))) {
        uint32_t dir_seq=0;
        if (cached_directory_search(instance,parent,cred,parallel,&dir_seq)) {
            uint32_t hash=0;
            size_t leaf_len=end-begin;
            struct kernel_vfs_dentry *child=find_child_name_hashed(parent,path+begin,leaf_len,&hash);
            if (!child) {
                if (parallel && missing_cached && !walk->mkdir && !walk->create_parent &&
                    vfs_negative_lookup_locked(parent,dir_seq,path+begin,leaf_len,hash) &&
                    !vfs_seq_read_retry(&((struct kernel_vfs_node *)parent->file.private_data)->namespace_seq,dir_seq)) {
                    clear_mount_expiry(mount);
                    *missing_cached=true;
                    return NULL;
                }
                if (!parallel) part->missing=parent->names_published;
            }
            if (child && child->mountpoint_seen && !walk->resolve && !walk->stat &&
                !walk->mkdir && !walk->create_parent && child!=mount->root_dentry &&
                child!=walk->root->dentry && (child->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) {
                *leaf=cached_mount_edge_locked(mount,child,true);
                if (*leaf) {
                    part->mount_edge=true;
                    part->end=end;
                    part->next=cursor;
                    return NULL;
                }
            }
            if (end==length && child && (child->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
                child!=mount->root_dentry && child!=walk->root->dentry &&
                !__atomic_load_n(&child->mountpoint_seen,__ATOMIC_ACQUIRE)) {
                if (walk->terminal && !dentry_acquire(child)) {
                    path_init(walk->terminal,mount,child,true,true);
                    if (!__atomic_load_n(&child->recently_used,__ATOMIC_RELAXED))
                        __atomic_store_n(&child->recently_used,1,__ATOMIC_RELAXED);
                    *leaf=walk->terminal;
                    return NULL;
                }
                struct kernel_vfs_path *location=find_location(mount,child);
                if (!location) {
                    location=reuse_path_locked(mount,child);
                    if (!location && !dentry_acquire(child)) {
                        if (!__atomic_load_n(&child->recently_used,__ATOMIC_RELAXED))
                            __atomic_store_n(&child->recently_used,1,__ATOMIC_RELAXED);
                        part->cached_leaf=child;
                        return NULL;
                    }
                } else if (kernel_vfs_path_acquire(location)) location=NULL;
                if (location) {
                    if (!__atomic_load_n(&child->recently_used,__ATOMIC_RELAXED))
                        __atomic_store_n(&child->recently_used,1,__ATOMIC_RELAXED);
                    *leaf=location;
                    return NULL;
                }
            }
        }
    }
    if (parent==start->dentry) return NULL;
    if (walk->mkdir && cursor==length && end>begin && end-begin<=255U) {
        struct kernel_vfs_node *node=parent->file.private_data;
        if (!node->unlinked && instance->ops->access_cached(node,cred,KERNEL_VFS_MAY_EXEC)) {
            struct kernel_vfs_dentry *child=find_child_name(parent,path+begin,end-begin);
            if (child && (child->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR &&
                child!=mount->root_dentry && child!=walk->root->dentry &&
                !__atomic_load_n(&child->mountpoint_seen,__ATOMIC_ACQUIRE)) {
                /* Existence was established under the namespace guard.
                 * There is no write to qualify and no path to export. */
                if (!__atomic_load_n(&child->recently_used,__ATOMIC_RELAXED))
                    __atomic_store_n(&child->recently_used,1,__ATOMIC_RELAXED);
                clear_mount_expiry(mount);
                *existing_directory=true;
                return NULL;
            }
        }
    }
    if (dentry_acquire(parent)) __builtin_trap();
    part->begin=begin;
    part->end=end;
    part->next=cursor;
    return parent;
}

/* The directory qualification spans lookup and publication. The caller
 * receives a dentry reference, including when another reader won the race. */
static int publish_lookup_child(struct kernel_vfs_dentry *parent,const char *name,size_t length,
    uint64_t inode,uint32_t mode,uint32_t miss,struct kernel_vfs_dentry **owner)
{
    struct kernel_vfs_node *directory=parent->file.private_data;
    struct kernel_vfs_instance *instance=directory->instance;
    struct kernel_vfs_dentry *entry=NULL;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(instance->heap,1,
        sizeof(*entry)+length+1,(void **)&entry);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    entry->heap=instance->heap;entry->references=1;entry->parent=parent;
    if (dentry_acquire(parent)) __builtin_trap();
    entry->name=entry->initial_name;
    memcpy(entry->name,name,length);
    entry->name[length]=0;
    int result=instance->ops->lookup_open ?
        instance->ops->lookup_open(directory,name,length,&entry->file) :
        vfs_open_inode_raw(&instance->backend_mount,inode,mode,&entry->file);
    if (result) {dentry_release(&entry->parent);kernel_heap_release(entry->heap,entry);return result;}
    result=register_path(&entry,length,miss,NULL);
    if (!result) *owner=entry;
    return result;
}

struct cached_open_parent {
    struct kernel_vfs_path *anchor;
    struct kernel_vfs_dentry *directory;
    size_t leaf;
    uint32_t serial_seq, dir_seq;
    bool parallel, checked;
};

static inline int cached_leaf_locked(struct kernel_vfs_path *,struct kernel_vfs_path *,
    const struct kernel_credentials *,const char *,size_t,size_t,size_t,size_t,unsigned,size_t,
    struct cached_open_parent *,struct kernel_vfs_dentry **);

static inline bool cached_parent_changed(const struct cached_open_parent *parent)
{
    struct kernel_vfs_node *dir = parent->directory->file.private_data;
    struct kernel_vfs_instance *instance = dir->instance;
    return parent->parallel ? vfs_seq_read_retry(&dir->namespace_seq, parent->dir_seq) :
        vfs_seq_read_retry(&instance->namespace_seq, parent->serial_seq) || namespace_is_parallel(instance);
}

/* Follow one immutable terminal link without restarting the walk. Both
 * lookups run under the same name protection. Neither the borrowed string
 * nor the temporary relative anchor may escape to backend lookup. */
static __attribute__((noinline)) int cached_stat_link_locked(struct kernel_vfs_path *root,
    const struct kernel_credentials *cred, const char *path, struct cached_open_parent *parent,
    struct kernel_vfs_dentry **child)
{
    struct kernel_vfs_path *anchor = parent->anchor;
    struct kernel_vfs_mount *mount = anchor->file.mount;
    struct kernel_vfs_instance *instance = mount->private_data;
    if (!instance->ops->cached_link || instance->ops->follow_link ||
        (*child)->mountpoint_seen || *child == root->dentry || *child == mount->root_dentry ||
        __atomic_load_n(&mount->nosymfollow, __ATOMIC_RELAXED) || cached_parent_changed(parent))
        return 0;
    size_t length = 0;
    const char *target = instance->ops->cached_link((*child)->file.private_data, &length);
    if (!target || !length || length > 256U) return 0;
    /* A sibling lookup can keep the original search permission and mount.
     * An absolute target must repeat the entire prefix, including the last
     * slash. The caller revalidates the same parent after sampling the inode. */
    size_t prefix = target[0] == '/' ? parent->leaf : 0;
    if ((!prefix || (length > prefix && !memcmp(target,path,prefix))) &&
        length - prefix <= 255 && cached_component_end(target,length,prefix,0) == length) {
        const char *name = target + prefix;
        size_t count = length - prefix;
        if (name[0] == '.' && (count == 1 || (count == 2 && name[1] == '.'))) return 0;
        *child = find_child_name(parent->directory,name,count);
        return *child != NULL;
    }
    size_t begin = 0;
    while (begin < length && target[begin] == '/') begin++;
    if (begin == length) return 0;
    size_t end = begin;
    while (end < length && target[end] != '/') end++;
    size_t cursor = end;
    while (cursor < length && target[cursor] == '/') cursor++;
    struct kernel_vfs_path relative;
    relative.dentry = parent->directory;
    relative.file.mount = mount;
    *child = NULL;
    int hit = cached_leaf_locked(begin ? root : &relative, root, cred, target, length,
                                 begin, end, cursor, 0, 0, parent, child);
    if (hit <= 0) return hit;
    if (!*child) return 0;
    if (parent->anchor == &relative) parent->anchor = anchor;
    clear_mount_expiry(mount);
    return 1;
}

int kernel_vfs_statx_fast(const struct kernel_fs_context *fs, struct kernel_vfs_path *directory_path,
    const char *path, size_t length, int follow_final,
    struct kernel_vfs_stat *stat, struct kernel_vfs_statx_extra *extra)
{
    if (!length || length > 256U || (extra && (extra->request & KERNEL_VFS_STATX_DIOALIGN)))
        return 0;
    bool absolute = path[0] == '/';
    size_t cursor = 0;
    while (cursor < length && path[cursor] == '/') cursor++;
    if (cursor == length) return 0;
    size_t begin = cursor;
    while (cursor < length && path[cursor] != '/') cursor++;
    size_t end = cursor;
    while (cursor < length && path[cursor] == '/') cursor++;

    /* Locate the leaf in the immutable input before taking the state lock.
     * This also covers a deep cached prefix and a final mount crossing. */
    size_t leaf_begin = cursor < length ? length : 0;
    while (leaf_begin > cursor && path[leaf_begin - 1] != '/') leaf_begin--;

    const struct kernel_credentials *cred = kernel_credentials_current();
    struct kernel_vfs_dentry *miss_parent = NULL, *pinned_child = NULL;
    struct kernel_vfs_mount *pinned_mount = NULL;
    uint32_t miss_published = UINT32_MAX;
    uint32_t saved_seq = 0;
    bool miss_parallel = false;
    size_t leaf_len = 0;
    {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        struct kernel_vfs_path *root = NULL, *cwd = NULL;
        if (!kernel_fs_context_borrow_locked(fs, &root, &cwd, NULL)) return 0;
        struct kernel_vfs_path *start = absolute ? root : directory_path ? directory_path : cwd;
        if (!start || !start->file.mount || !start->file.mount->private_data) return 0;
        struct cached_open_parent result;
        struct kernel_vfs_dentry *child = NULL;
        int hit = cached_leaf_locked(start,root,cred,path,length,begin,end,cursor,0,
                                     leaf_begin,&result,&child);
        if (hit <= 0) return hit;
        if (child && follow_final && (child->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK) {
            hit = cached_stat_link_locked(root, cred, path, &result, &child);
            if (hit <= 0) return hit;
        }
        struct kernel_vfs_mount *mount = result.anchor->file.mount;
        struct kernel_vfs_instance *instance = mount->private_data;
        struct kernel_vfs_dentry *parent = result.directory;
        if (kernel_vfs_namespace_requires_cpu0(mount)) return 0;
        if (child) {
            if (((child->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK && follow_final) ||
                child == mount->root_dentry || child == root->dentry || child->mountpoint_seen)
                return 0;
            bool snapshot = false;
            if (instance->ops->stat_cached) {
                struct kernel_vfs_file tmp = child->file;
                tmp.mount = mount;
                snapshot = instance->ops->stat_cached(&tmp, stat);
            }
            if (cached_parent_changed(&result)) return 0;
            if (!child->recently_used) child->recently_used = 1;
            if (snapshot) {
                if (extra) statx_mount_info(mount, stat, extra);
                clear_mount_expiry(mount);
                return 1;
            }
        } else {
            if (!instance->ops->stat_inode || !instance->ops->lookup_node ||
                instance->ops->entry_name) return 0;
            begin = result.leaf;
            leaf_len = length - begin;
            miss_published = parent->names_published;
            miss_parallel = result.parallel;
            saved_seq = result.parallel ? result.dir_seq : result.serial_seq;
            miss_parent = parent;
        }
        /* The name may be evicted, renamed or unmounted after dropping state.
         * Hold its inode through the dentry and retain the selected mount view. */
        struct kernel_vfs_dentry *pin = child ? child : parent;
        if ((mount->root_path &&
             (__atomic_load_n(&mount->root_path->references, __ATOMIC_ACQUIRE) & VFS_PATH_CLOSING)) ||
            dentry_acquire(pin)) return 0;
        if (kernel_vfs_mount_view_acquire_locked(mount)) {
            if (!dentry_put_nonfinal(pin)) __builtin_trap();
            return 0;
        }
        pinned_child = child;
        pinned_mount = mount;
    }
    if (pinned_child) {
        /* tmpfs takes its inode metadata lock here, outside the global lock.
         * A backend that declined a lock-free snapshot can also resume here. */
        struct kernel_vfs_file file = pinned_child->file;
        file.mount = pinned_mount;
        int status = kernel_vfs_fstat(&file, stat);
        if (!status && extra) statx_mount_info(pinned_mount,stat,extra);
        clear_mount_expiry(pinned_mount);
        dentry_release(&pinned_child);
        (void)mount_put(pinned_mount);
        return status ? status : 1;
    }

    /* Keep one-pass scans out of the dentry cache. A repeated lookup can
     * reuse the normal name index without caching a snapshot of attributes. */
    struct kernel_vfs_instance *instance = pinned_mount->private_data;
    struct kernel_vfs_node *directory = miss_parent->file.private_data;
    int fast_result = 0;
    {
        VFS_NAMESPACE_SCOPE(dir_guard);
        namespace_node_lock(directory, &dir_guard, 0);
        /* The caller already checked the entire prefix and search access.
         * On a serial mount the mount-wide sequence protects that snapshot.
         * A switch to per-directory writers invalidates the serial proof. */
        const uint32_t *seq = miss_parallel ? &directory->namespace_seq : &instance->namespace_seq;
        if (!instance->quiescing && !directory->unlinked &&
            namespace_is_parallel(instance) == miss_parallel &&
            !vfs_seq_read_retry(seq, saved_seq)) {
            uint64_t inode = 0;
            bool cached = false;
            int lookup = instance->ops->lookup_node(directory, path + begin, leaf_len, &inode,
                                                    NULL, &cached);
            if (lookup == -KERNEL_ENOENT) {
                vfs_negative_insert(miss_parent, miss_parallel ? saved_seq : saved_seq | VFS_NEGATIVE_SERIAL,
                                    path + begin, leaf_len);
                clear_mount_expiry(pinned_mount);
                fast_result = -KERNEL_ENOENT;
            } else if (!lookup) {
                struct kernel_vfs_dentry *existing = NULL;
                struct kernel_vfs_node *stat_node = NULL;
                uint64_t node_publications = 0;
                bool stat_leaf = false;
                {
                    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
                    if (!name_still_missing(miss_parent, miss_published))
                        existing = find_path(instance, miss_parent, path + begin, leaf_len);
                    stat_leaf = !existing && !__atomic_load_n(&pinned_mount->paths_closing, __ATOMIC_ACQUIRE);
                    if (stat_leaf) {
                        stat_node = find_stat_node(instance, inode);
                        node_publications = __atomic_load_n(&instance->node_publications, __ATOMIC_RELAXED);
                        if (stat_node && kernel_vfs_node_acquire(stat_node)) {
                            stat_leaf = false;
                            stat_node = NULL;
                        }
                    }
                }
                if (stat_leaf) {
                    /* An open alias already has a live inode. Otherwise the
                     * backend name hit warrants one normal dentry. If storage
                     * is unavailable, the metadata-only read still works. */
                    struct kernel_vfs_dentry *retained = NULL;
                    if (cached && !stat_node)
                        (void)publish_lookup_child(miss_parent,path+begin,leaf_len,inode,0,
                                                   miss_published,&retained);
                    *stat = (struct kernel_vfs_stat){0};
                    int sr = instance->ops->stat_inode(pinned_mount, directory, inode,
                        retained ? retained->file.private_data : stat_node, node_publications, stat);
                    if (retained) dentry_release(&retained);
                    else release_node_pin(&stat_node);
                    if (!sr) {
                        if (extra) statx_mount_info(pinned_mount, stat, extra);
                        clear_mount_expiry(pinned_mount);
                        fast_result = 1;
                    } else if (sr != -KERNEL_ENOTSUP) {
                        fast_result = sr;
                    }
                }
            } else {
                fast_result = lookup;
            }
        }
    }
    dentry_release(&miss_parent);
    (void)mount_put(pinned_mount);
    return fast_result;
}

/* VFS state protects the cached mount edge and all weak directory names.
 * A read-only walk may check the last directory here. A name mutation
 * checks it under the final directory guard together with the leaf lookup. */
static inline __attribute__((always_inline)) bool cached_open_parent_locked(struct kernel_vfs_path *start,
    const struct kernel_vfs_path *root, const struct kernel_credentials *cred,
    const char *path, size_t length, size_t begin, size_t end, size_t cursor,
    bool mutation, size_t leaf_begin, struct cached_open_parent *out, bool *missing)
{
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_instance *instance;
    struct kernel_vfs_dentry *parent;
    bool parallel, parent_checked = false;
    uint32_t serial_seq, dir_seq = 0;
    /* Continue across one cached mount edge while the topology is pinned.
     * Validate the source namespace before switching to the mounted view. */
    for (bool crossed = false; ; crossed = true) {
        mount = start->file.mount;
        instance = mount->private_data;
        if (mount->paths_closing ||
            instance->quiescing || !instance->ops->owns_dentry_names ||
            !instance->ops->access_cached || instance->ops->permission ||
            instance->ops->prepare_access ||
            (kernel_vfs_namespace_requires_cpu0(mount) && kernel_cpu_logical_id()) ||
            (instance->ops->error && instance->ops->error(instance)))
            return false;

        parallel = namespace_is_parallel(instance);
        serial_seq = 0;
        if (!parallel) {
            serial_seq = vfs_seq_read_begin(&instance->namespace_seq);
            if (serial_seq & 1U) return false;
        }

        /* A terminal name, including one reached across a mount or via a
         * relative symlink, has no intermediate directories to validate. */
        if (cursor == length) {
            parent = start->dentry;
            parent_checked = false;
            break;
        }

        /* A single directory edge can use the existing positive hint.
         * State protects its binding through rename, exchange and reclaim.
         * Search the anchor here and check the parent in cached_leaf_locked. */
        if (leaf_begin == cursor && !crossed &&
            (start->dentry->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) {
            struct kernel_vfs_dentry *hint =
                __atomic_load_n(&start->dentry->lookup_hint,__ATOMIC_RELAXED);
            size_t count = end - begin;
            if (hint && hint->name_length == count &&
                !(path[begin]=='.' && (count==1 || (count==2 && path[begin+1]=='.'))) &&
                (hint->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR &&
                !hint->mountpoint_seen && hint != root->dentry && hint != mount->root_dentry &&
                !memcmp(path + begin,hint->name,count)) {
                if (!cached_directory_search(instance,start->dentry,cred,parallel,NULL))
                    return false;
                if (!hint->recently_used) hint->recently_used = 1;
                parent = hint;
                begin = cursor;
                end = length;
                break;
            }
        }

        struct kernel_vfs_path *edge = NULL;
        parent = walk_cached_directories_locked(
            mount, instance, start->dentry, root->dentry, cred, parallel, false,
            path, length, leaf_begin, &begin, &end, &cursor, crossed ? NULL : &edge, NULL,
            mutation ? NULL : &parent_checked, &dir_seq, missing);
        if (missing && *missing) return false;
        if (!edge) break;
        if (!parallel && (vfs_seq_read_retry(&instance->namespace_seq,serial_seq) ||
                          namespace_is_parallel(instance))) return false;
        start = edge;
        begin = cursor;
        cursor = cached_component_end(path,length,begin,leaf_begin);
        end = cursor;
        while (cursor < length && path[cursor] == '/') cursor++;
    }
    if (!parent || end != length || end <= begin || end - begin > 255U) return false;
    size_t leaf_len = end - begin;
    if (path[begin] == '.' && (leaf_len == 1 || (leaf_len == 2 && path[begin + 1] == '.')))
        return false;

    *out=(struct cached_open_parent){start,parent,begin,serial_seq,dir_seq,parallel,parent_checked};
    return true;
}

static struct kernel_vfs_path *cached_mutation_parent(struct vfs_path_walk *walk,
    struct kernel_vfs_path *storage, struct kernel_vfs_path *start,
    const char *path, size_t length, size_t *begin,
    size_t end, size_t cursor)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    struct cached_open_parent result;
    if (!cached_open_parent_locked(start,walk->root,cred,path,length,*begin,end,cursor,true,0,&result,NULL))
        return NULL;
    struct kernel_vfs_mount *mount=result.anchor->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    if (!result.parallel && (vfs_seq_read_retry(&instance->namespace_seq,result.serial_seq) ||
                             namespace_is_parallel(instance))) return NULL;
    /* Pin the resolved parent before dropping state. A rename or unlink
     * after this point follows the same rules as a component-by-component walk. */
    struct kernel_vfs_path *parent=result.anchor;
    if (parent->dentry==result.directory) {
        if (kernel_vfs_path_acquire(parent)) return NULL;
    } else {
        walk->component=storage;
        path_bind_component(walk,mount,result.directory);
        parent=walk->component;
        walk->component=NULL;
    }
    if (mount!=start->file.mount) clear_mount_expiry(start->file.mount);
    clear_mount_expiry(mount);
    *begin=result.leaf;
    return parent;
}

/* A positive return qualifies the parent and reports its child, if cached.
 * An absent child is conclusive only on a verified negative cache hit.
 * A positive name still needs the final directory sequence check. */
static inline int cached_leaf_locked(struct kernel_vfs_path *start,struct kernel_vfs_path *root,
    const struct kernel_credentials *cred,const char *path,size_t length,size_t begin,
    size_t end,size_t cursor,unsigned resolve,size_t leaf_begin,struct cached_open_parent *result,
    struct kernel_vfs_dentry **child)
{
    bool missing=false;
    if (!cached_open_parent_locked(start,root,cred,path,length,begin,end,cursor,false,leaf_begin,result,
                                   resolve ? NULL : &missing))
        return missing ? -KERNEL_ENOENT : 0;
    struct kernel_vfs_mount *mount=result->anchor->file.mount;
    if ((resolve & KERNEL_VFS_RESOLVE_NO_XDEV) && mount!=start->file.mount)
        return -KERNEL_EXDEV;
    struct kernel_vfs_instance *instance=mount->private_data;
    if (!result->checked && !cached_directory_search(instance,result->directory,cred,
                                                      result->parallel,&result->dir_seq))
        return 0;
    if (cached_name_missing(instance,result->directory,result->parallel,result->serial_seq,
                            result->dir_seq,path+result->leaf,length-result->leaf,child)) {
        struct kernel_vfs_node *parent=result->directory->file.private_data;
        if (result->parallel && vfs_seq_read_retry(&parent->namespace_seq,result->dir_seq))
            return 0;
        clear_mount_expiry(mount);
        return -KERNEL_ENOENT;
    }
    return 1;
}

/* Access and readlink can answer under the name protection alone. Only
 * open needs to retain the location and acquire an open-file reference. */
enum cached_intent { CACHED_OPEN, CACHED_ACCESS, CACHED_READLINK };
static int cached_lookup(const struct kernel_fs_context *fs, struct kernel_vfs_path *directory,
    const char *path, size_t length, unsigned access,
    struct kernel_vfs_file *file, enum cached_intent intent)
{
    if (!length || length > 256U) return 0;
    bool absolute = path[0] == '/';
    size_t cursor = 0;
    while (cursor < length && path[cursor] == '/') cursor++;
    if (cursor == length) return 0;
    size_t begin = cursor;
    while (cursor < length && path[cursor] != '/') cursor++;
    size_t end = cursor;
    while (cursor < length && path[cursor] == '/') cursor++;

    const struct kernel_credentials *cred = kernel_credentials_current();
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    struct kernel_vfs_path *root = NULL, *cwd = NULL;
    if (!kernel_fs_context_borrow_locked(fs, &root, &cwd, NULL)) return 0;
    struct kernel_vfs_path *start = absolute ? root : directory ? directory : cwd;
    if (!start || !start->file.mount || !start->file.mount->private_data) return 0;
    struct cached_open_parent result;
    struct kernel_vfs_dentry *child = NULL;
    int hit=cached_leaf_locked(start,root,cred,path,length,begin,end,cursor,0,0,&result,&child);
    if (hit<=0) return hit;
    if (!child) return 0;
    struct kernel_vfs_mount *mount=result.anchor->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_dentry *parent=result.directory;
    bool parallel=result.parallel;
    uint32_t serial_seq=result.serial_seq, dir_seq=result.dir_seq;
    uint32_t type=child->file.mode & KERNEL_VFS_S_IFMT;
    if ((type!=KERNEL_VFS_S_IFREG && (type!=KERNEL_VFS_S_IFDIR ||
                                     (access && intent==CACHED_OPEN))) ||
        child == mount->root_dentry || child == root->dentry ||
        child->mountpoint_seen)
        return 0;
    if ((access & KERNEL_VFS_MAY_EXEC) && type==KERNEL_VFS_S_IFREG && mount->noexec)
        return 0;

    struct kernel_vfs_node *node = child->file.private_data;
    uint32_t attr_seq = *(const volatile uint32_t *)&node->attr_seq;
    uint32_t node_ns_seq = parallel ? *(const volatile uint32_t *)&node->namespace_seq : 0;
    if ((attr_seq & 1U) || (node_ns_seq & 1U)) return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (*(const volatile uint8_t *)&node->unlinked) return 0;
    if ((access & KERNEL_VFS_MAY_WRITE) &&
        (kernel_vfs_mount_is_readonly(mount) ||
         (kernel_vfs_node_attributes(node) & KERNEL_VFS_INODE_PROTECTED)))
        return 0;
    if (access && !instance->ops->access_cached(node, cred, access))
        return 0;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (*(const volatile uint32_t *)&node->attr_seq != attr_seq ||
        (parallel && *(const volatile uint32_t *)&node->namespace_seq != node_ns_seq))
        return 0;
    if (!parallel && *(const volatile uint32_t *)&instance->namespace_seq != serial_seq)
        return 0;

    if (intent!=CACHED_OPEN) {
        if (parallel ? vfs_seq_read_retry(&((struct kernel_vfs_node *)parent->file.private_data)->namespace_seq,dir_seq)
                     : namespace_is_parallel(instance)) return 0;
        clear_mount_expiry(mount);
        return intent==CACHED_ACCESS ? 1 : -KERNEL_EINVAL;
    }
    if (access && (__atomic_load_n(&node->references, __ATOMIC_RELAXED) == UINT32_MAX ||
        __atomic_load_n(&node->open_files, __ATOMIC_RELAXED) == UINT32_MAX ||
        __atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) == UINT32_MAX))
        return 0;
    struct kernel_vfs_path *location = find_location(mount, child);
    if (!location) {
        location = reuse_path_locked(mount, child);
        if (!location) return 0;
    } else if (kernel_vfs_path_acquire(location)) {
        return 0;
    }
    if (!__atomic_load_n(&child->recently_used, __ATOMIC_RELAXED))
        __atomic_store_n(&child->recently_used, 1, __ATOMIC_RELAXED);
    if (!access) {
        /* O_PATH owns the location alone. Search permission on each parent
         * has already been checked; the leaf needs no read or write access. */
        *file=(struct kernel_vfs_file){.path=location,.mount=mount,.mode=location->file.mode};
        clear_mount_expiry(mount);
        return 1;
    }
    if (kernel_vfs_node_acquire(node)) {
        /* Extremely rare overflow: release path outside state lock on fallback. */
        __builtin_trap();
    }
    __atomic_fetch_add(&node->open_files, 1U, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&instance->external_files, 1U, __ATOMIC_RELAXED);
    *file = (struct kernel_vfs_file){
        .private_data = node,
        .mount = mount,
        .path = location,
        .size = __atomic_load_n(&node->size, __ATOMIC_ACQUIRE),
        .mode = node->mode,
        .state = VFS_FILE_STATE_LIVE,
    };
    clear_mount_expiry(mount);
    return 1;
}

int kernel_vfs_open_cached_fast(const struct kernel_fs_context *fs, struct kernel_vfs_path *directory,
    const char *path, size_t length, unsigned access, struct kernel_vfs_file *file)
{ return cached_lookup(fs,directory,path,length,access,file,CACHED_OPEN); }

int kernel_vfs_access_cached(const struct kernel_fs_context *fs, struct kernel_vfs_path *directory,
    const char *path, size_t length, unsigned mode)
{ return cached_lookup(fs,directory,path,length,mode,NULL,CACHED_ACCESS); }

int kernel_vfs_cached_readlink_error(const struct kernel_fs_context *fs,
    const char *path, size_t length)
{ return cached_lookup(fs,NULL,path,length,0,NULL,CACHED_READLINK); }

/* RESOLVE_CACHED constrains the name walk. Once the name is pinned, file
 * access, leases, descriptor installation and notifications run normally. */
static int resolve_cached_name(struct kernel_vfs_path *start,struct kernel_vfs_path *root,
    const char *path,size_t length,unsigned resolve,int follow,struct kernel_vfs_path **owner)
{
    if (length>256U) return -KERNEL_EAGAIN;
    size_t cursor=0;
    while (cursor<length && path[cursor]=='/') cursor++;
    if (cursor==length) {
        int error=kernel_vfs_path_acquire(start);
        if (!error) *owner=start;
        return error;
    }
    size_t begin=cursor;
    while (cursor<length && path[cursor]!='/') cursor++;
    size_t end=cursor;
    while (cursor<length && path[cursor]=='/') cursor++;
    const struct kernel_credentials *cred=kernel_credentials_current();
    struct kernel_vfs_mount *mount;
    struct kernel_vfs_dentry *child=NULL;
    bool covered=false;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        struct cached_open_parent result;
        int hit=cached_leaf_locked(start,root,cred,path,length,begin,end,cursor,
                                   resolve,0,&result,&child);
        if (hit<0) return hit;
        if (!hit || !child) return -KERNEL_EAGAIN;
        mount=result.anchor->file.mount;
        struct kernel_vfs_instance *instance=mount->private_data;
        struct kernel_vfs_node *directory=result.directory->file.private_data;
        if (result.parallel ? vfs_seq_read_retry(&directory->namespace_seq,result.dir_seq) :
            (vfs_seq_read_retry(&instance->namespace_seq,result.serial_seq) ||
             namespace_is_parallel(instance))) return -KERNEL_EAGAIN;
        if (follow && (child->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK)
            return ((resolve & KERNEL_VFS_RESOLVE_NO_SYMLINKS) || mount->nosymfollow) ?
                -KERNEL_ELOOP : -KERNEL_EAGAIN;
        struct kernel_vfs_path *existing=find_location(mount,child);
        if (existing) {
            if (kernel_vfs_path_acquire(existing)) return -KERNEL_EAGAIN;
            *owner=existing;
            covered=existing->mounted_here!=NULL;
        } else {
            *owner=reuse_path_locked(mount,child);
            if (!*owner) {
                if (kernel_vfs_mount_view_acquire_locked(mount)) return -KERNEL_EAGAIN;
                if (dentry_acquire(child)) __builtin_trap();
            }
        }
        clear_mount_expiry(mount);
    }
    bool pinned=!*owner;
    int error=finish_cached_child(mount,child,owner,covered,true,resolve);
    if (pinned) mount_put(mount);
    return error;
}

static int lookup_named_child(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *parent,
    const char *name,size_t name_length,struct kernel_vfs_path **owner,
    struct vfs_path_walk *walk,bool parsed,bool cross_mount,const struct vfs_walk_stat *query,
    uint32_t miss)
{
    struct kernel_vfs_node *directory=parent->file.private_data;
    if (directory->unlinked) return -KERNEL_ENOENT;
    if (!parsed) for (size_t i=0;i<name_length;i++)
        if (name[i]=='/' || !name[i]) return -KERNEL_EINVAL;
    int result;
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_dentry *entry=NULL;
    if (instance->ops->owns_dentry_names && miss==UINT32_MAX) {
        /* The held parent qualification spans backend mutation and dentry
         * publication. A retained positive name needs no second disk lookup;
         * pseudo-filesystems with independent name changes still revalidate. */
        bool covered = false;
        if (!lookup_walk_child(walk,mount,parent,name,name_length,&entry,owner,&miss)) {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            entry=find_path(instance,parent,name,name_length);
            if (entry) {
                if (mount->root_path &&
                    (__atomic_load_n(&mount->root_path->references,__ATOMIC_ACQUIRE) & VFS_PATH_CLOSING))
                    return -KERNEL_EBUSY;
                struct kernel_vfs_path *location = find_walk_location(mount, entry, walk);
                if (location) {
                    result = kernel_vfs_path_acquire(location);
                    if (result) return result;
                    *owner = location;
                    covered = location->mounted_here != NULL;
                } else if (walk && walk->component) {
                    if (walk->component->references) __builtin_trap();
                    path_bind_component(walk, mount, entry);
                    *owner = walk->component;
                } else {
                    *owner = reuse_path_locked(mount, entry);
                    if (!*owner && dentry_acquire(entry)) __builtin_trap();
                }
            } else miss=parent->names_published;
        }
        if (entry) return finish_cached_child(mount,entry,owner,covered,cross_mount,
            walk ? walk->resolve : 0);
    }
    uint64_t inode=0;uint32_t mode=0;
    struct kernel_vfs_node *stat_node=NULL;
    uint64_t node_publications=0;
    bool stat_leaf=false;
    /* Owned names retain real positive objects. A backend that initializes
     * the inode itself needs no speculative child mode read before opening. */
    char canonical[256];
    if (!instance->ops->lookup_open) {
        uint32_t *lookup_mode=instance->ops->owns_dentry_names ? NULL : &mode;
        if (instance->ops->lookup_node)
            result=instance->ops->lookup_node(directory,name,name_length,&inode,lookup_mode,NULL);
        else result=instance->ops->lookup(instance,directory->inode,name,name_length,&inode,lookup_mode);
        if (result==-KERNEL_ENOENT && walk && walk->create_parent)
            walk->missing_observed=miss;
        if (result == -KERNEL_ENOENT && instance->ops->owns_dentry_names &&
            instance->ops->access_cached && !instance->ops->entry_name) {
            /* Keep the same namespace lock from lookup through publication.
             * A create holding the write side has no stable miss to cache. */
            bool parallel = namespace_is_parallel(instance);
            uint32_t seq = vfs_seq_read_begin(parallel ? &directory->namespace_seq :
                                                         &instance->namespace_seq);
            if (!(seq & 1U))
                vfs_negative_insert(parent, parallel ? seq : seq | VFS_NEGATIVE_SERIAL,
                                    name, name_length);
        }
        if (result) return result;
        if (instance->ops->entry_name) {
            result=instance->ops->entry_name(instance,inode,canonical,sizeof(canonical));
            if (result) return result;
            name=canonical;name_length=strlen(name);
            miss=UINT32_MAX;
        }
        struct kernel_vfs_dentry *retired=NULL;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            if (!name_still_missing(parent,miss))
                entry=find_path(instance,parent,name,name_length);
            if (entry && kernel_vfs_file_inode(&entry->file)!=inode) {retired=detach_path(entry);entry=NULL;}
            if (entry && dentry_acquire(entry)) __builtin_trap();
            if (!entry) miss=parent->names_published;
            /* A published mountpoint retains its dentry. An unrepresented
             * name can complete a metadata query without a new path owner. */
            stat_leaf=!entry && query && instance->ops->stat_inode &&
                !__atomic_load_n(&mount->paths_closing,__ATOMIC_ACQUIRE);
            if (stat_leaf) {
                stat_node=find_stat_node(instance,inode);
                node_publications=__atomic_load_n(&instance->node_publications,__ATOMIC_RELAXED);
                if (stat_node && kernel_vfs_node_acquire(stat_node)) {
                    stat_leaf=false;
                    stat_node=NULL;
                }
            }
        }
        if (retired) dentry_release(&retired);
    }
    if (!entry) {
        if (walk && walk->readlink && walk->readlink_terminal &&
            instance->ops->readlink_inode && (mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK &&
            !__atomic_load_n(&mount->paths_closing, __ATOMIC_ACQUIRE)) {
            /* Lookup established the name and found no published mountpoint.
             * The walk keeps the mount alive while the generated link reads
             * its live target outside the directory qualification. */
            return readlink_walk_inode(walk, mount, inode);
        }
        if (stat_leaf) {
            result=instance->ops->stat_inode(mount,directory,inode,stat_node,
                node_publications,query->stat);
            release_node_pin(&stat_node);
            if (result!=-KERNEL_ENOTSUP) {
                if (!result && query->extra) statx_mount_info(mount,query->stat,query->extra);
                if (!result) clear_mount_expiry(mount);
                return result;
            }
        }
        result=publish_lookup_child(parent,name,name_length,inode,mode,miss,&entry);
        if (result) return result;
    }
    result=path_walk_wrap(mount,entry,owner,walk);
    dentry_release(&entry);
    if (!result && cross_mount) {result=enter_mounts(owner,walk ? walk->resolve : 0);if (result) (void)kernel_vfs_path_release(owner);}
    return result;
}

static int path_lookup_locked_mode(struct kernel_vfs_path *parent,
    const char *name,size_t name_length,struct kernel_vfs_path **owner,int search,
    struct vfs_path_walk *walk,bool parsed,bool cross_mount,const struct vfs_walk_stat *query)
{
    if (!parent || !parent->references || !name || !name_length || !owner || *owner) return -KERNEL_EINVAL;
    if (name_length>255U) return -KERNEL_ENAMETOOLONG;
    if ((parent->file.mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    int result=search ? inode_permission(parent->file.private_data,KERNEL_VFS_MAY_EXEC,1,false) : 0;
    if (result) return result;
    if (name_length==1 && name[0]=='.') {
        result=kernel_vfs_path_acquire(parent);if (!result) *owner=parent;return result;
    }
    struct kernel_vfs_mount *mount=parent->file.mount;
    if (name_length==2 && name[0]=='.' && name[1]=='.') {
        struct kernel_vfs_dentry *ancestor=parent->dentry;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            int scoped=walk && (walk->resolve & KERNEL_VFS_RESOLVE_SCOPED);
            if (scoped && walk->topology_generation!=path_topology_generation)
                return -KERNEL_EAGAIN;
            while (cross_mount && ancestor==mount->root_dentry && mount->covered_path) {
                if (walk && (walk->resolve & KERNEL_VFS_RESOLVE_NO_XDEV))
                    return -KERNEL_EXDEV;
                ancestor=mount->covered_path->dentry;mount=mount->parent;
                if (scoped && mount==walk->root->file.mount && ancestor==walk->root->dentry)
                    break;
            }
            if (scoped && mount==walk->root->file.mount && ancestor==walk->root->dentry) {
                if (walk->resolve & KERNEL_VFS_RESOLVE_BENEATH) return -KERNEL_EXDEV;
            } else if (ancestor!=mount->root_dentry && ancestor->parent) ancestor=ancestor->parent;
            if (dentry_acquire(ancestor)) __builtin_trap();
        }
        result=path_walk_wrap(mount,ancestor,owner,walk);dentry_release(&ancestor);return result;
    }
    return lookup_named_child(mount,parent->dentry,name,name_length,owner,walk,parsed,cross_mount,
        query,UINT32_MAX);
}

static int path_lookup_locked(struct kernel_vfs_path *parent,const char *name,size_t length,struct kernel_vfs_path **owner)
{ return path_lookup_locked_mode(parent,name,length,owner,1,NULL,false,true,NULL); }
int kernel_vfs_path_lookup_object(struct kernel_vfs_path *parent,const char *name,size_t length,struct kernel_vfs_path **owner)
{
    KERNEL_SERVICE_SCOPE_IF(service,parent && kernel_vfs_namespace_requires_cpu0(parent->file.mount));
    if (!parent || !parent->file.mount || !parent->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_NAMESPACE_SCOPE(guard);namespace_node_lock(parent->file.private_data,&guard,0);
    if (((struct kernel_vfs_instance *)parent->file.mount->private_data)->quiescing) return -KERNEL_EIO;
    return path_lookup_locked_mode(parent,name,length,owner,0,NULL,false,true,NULL);
}

int kernel_vfs_path_lookup_layer(struct kernel_vfs_path *parent,const char *name,size_t length,
    struct kernel_vfs_path **owner)
{
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(parent->file.mount));
    VFS_NAMESPACE_SCOPE(guard);
    namespace_node_lock(parent->file.private_data,&guard,0);
    if (((struct kernel_vfs_instance *)parent->file.mount->private_data)->quiescing) return -KERNEL_EIO;
    return path_lookup_locked_mode(parent,name,length,owner,1,NULL,false,false,NULL);
}

int kernel_vfs_path_lookup(struct kernel_vfs_path *parent,
                           const char *name,size_t length,struct kernel_vfs_path **owner)
{
    KERNEL_SERVICE_SCOPE_IF(service,parent && kernel_vfs_namespace_requires_cpu0(parent->file.mount));
    if (!parent || !parent->file.mount || !parent->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_NAMESPACE_SCOPE(guard);
    namespace_node_lock(parent->file.private_data,&guard,0);
    if (((struct kernel_vfs_instance *)parent->file.mount->private_data)->quiescing) return -KERNEL_EIO;
    return path_lookup_locked(parent,name,length,owner);
}

static int scoped_path_check(const struct vfs_path_walk *walk,
                             const struct kernel_vfs_path *path)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (walk->topology_generation!=path_topology_generation) return -KERNEL_EAGAIN;
    const struct kernel_vfs_mount *mount=path->file.mount;
    const struct kernel_vfs_dentry *entry=path->dentry;
    for (;;) {
        if (mount==walk->root->file.mount && entry==walk->root->dentry) return 0;
        if (entry!=mount->root_dentry) {
            if (!entry->parent) return -KERNEL_EXDEV;
            entry=entry->parent;
        } else if (mount->covered_path) {
            entry=mount->covered_path->dentry;
            mount=mount->parent;
        } else return -KERNEL_EXDEV;
    }
}

/* A local component already owns the directory while the walk takes its
 * namespace guard. If resolving the next component consumes this slot,
 * move that ownership to the guard until it is unlocked. Published paths
 * and paths in other mounts retain the independent ownership rules. */
static void release_walk_path(struct vfs_path_walk *walk, struct kernel_vfs_path **owner)
{
    struct kernel_vfs_path *path=*owner;
    if (path==walk->local_directory && path->references==1) {
        walk->local_directory=NULL;
        walk->directory_owner=path->dentry;
        path->references=0;
        *owner=NULL;
    } else if (kernel_vfs_path_release(owner)) __builtin_trap();
}

static inline void advance_walk_path(struct vfs_path_walk *walk,
    struct kernel_vfs_path **current,bool *borrowed,struct kernel_vfs_path *next)
{
    if (!*borrowed) release_walk_path(walk,current);
    *current=next;
    *borrowed=false;
}

/* A repeated mkdir can finish under the same name and search-permission
 * snapshot as a cached lookup. Only a miss needs a directory writer. */
static bool cached_directory_exists(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root,const char *input,size_t length,
    size_t begin,size_t end,size_t cursor)
{
    if (length>256U || !namespace_is_parallel(start->file.mount->private_data)) return false;
    while (length && input[length-1]=='/') length--;
    if (cursor>length) cursor=length;
    const struct kernel_credentials *cred=kernel_credentials_current();
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    struct cached_open_parent parent;
    struct kernel_vfs_dentry *child=NULL;
    if (cached_leaf_locked(start,root,cred,input,length,begin,end,cursor,0,0,&parent,&child)!=1 ||
        !child || !parent.parallel || child->mountpoint_seen || child==root->dentry ||
        (child->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR)
        return false;
    struct kernel_vfs_node *dir=parent.directory->file.private_data;
    if (vfs_seq_read_retry(&dir->namespace_seq,parent.dir_seq)) return false;
    clear_mount_expiry(parent.anchor->file.mount);
    return true;
}

static int resolve_object(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root,
                          const char *path, size_t length, int follow_final,
                          int allow_missing_final,
                          int allow_missing_trailing,
                          enum vfs_trailing_policy follow_trailing_final,
                          struct kernel_vfs_path **owner,
                          char missing_name[256], struct vfs_path_walk *walk)
{
    struct kernel_vfs_path *current;
    bool borrowed=true;
    /* Only the reference count is read before path_init fills a local slot.
     * The mount location's index, list and child-mount fields stay unused. */
    struct kernel_vfs_path components[2];
    components[0].references=0;
    components[1].references=0;
    struct kernel_vfs_instance *adapter;
    char *work = 0;
    const char *pending=path;
    char *target=NULL;
    size_t cursor = 0U;
    uint32_t follows = 0U;
    enum kernel_heap_status allocation;
    int result = 0;

    if (start == 0 || root == 0 || path == 0 || owner == 0 ||
        *owner != 0 || start->file.mount == 0 ||
        start->file.mount->private_data == 0)
        return -KERNEL_EINVAL;
    if (!length) return -KERNEL_ENOENT;
    if (walk->resolve & KERNEL_VFS_RESOLVE_SCOPED) {
        if (path[0]=='/' && (walk->resolve & KERNEL_VFS_RESOLVE_BENEATH))
            return -KERNEL_EXDEV;
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        walk->topology_generation=path_topology_generation;
    }
    adapter = start->file.mount->private_data;
    if (length >= KERNEL_FS_PATH_MAX) return -KERNEL_ENAMETOOLONG;
    /* The caller holds both anchors through the walk. Acquire a separate
     * reference only when exporting an anchor as the accepted result. */
    current = pending[0] == '/' ? root : start;
    if (walk->resolve & KERNEL_VFS_RESOLVE_CACHED) {
        result=walk->final_write ? -KERNEL_EAGAIN :
            resolve_cached_name(current,root,path,length,walk->resolve,follow_final,owner);
        goto Finish;
    }
    while (cursor<length) {
        struct kernel_vfs_path *next = 0;
        size_t begin, end, component_length;
        int suffix;
        int trailing_only;

        while (cursor<length && pending[cursor] == '/') cursor++;
        if (cursor==length) break;
        begin = cursor;
        while (cursor<length && pending[cursor] != '/') cursor++;
        end = cursor;
        component_length = end - begin;
        suffix = end<length;
        walk->readlink_terminal = !suffix;
        while (cursor<length && pending[cursor] == '/') cursor++;
        trailing_only = cursor==length;
        if (walk->mkdir && borrowed && pending==path &&
            cached_directory_exists(current,root,path,length,begin,end,cursor)) {
            result=-KERNEL_EEXIST;
            goto Finish;
        }
        if (walk->create_parent && borrowed && pending==path && walk->cached_prefix &&
            !trailing_only && length<=256U) {
            struct kernel_vfs_path *parent=cached_mutation_parent(walk,walk->create_parent,
                current,path,length,&begin,end,cursor);
            if (parent) {
                current=parent;
                borrowed=false;
                end=cursor=length;
                component_length=end-begin;
                suffix=0;
                trailing_only=1;
                walk->readlink_terminal=true;
            }
        }
        /* Parallel mounts verify directory search lock-free under VFS state.
         * Try the cached walk before acquiring the starting directory's rwlock. */
        if (borrowed && pending==path && walk->cached_prefix &&
            !walk->final_write && !walk->mkdir && !walk->resolve &&
            namespace_is_parallel(current->file.mount->private_data) &&
            ((suffix && !trailing_only) || (!suffix && !walk->stat))) {
            struct path_component_span part={.begin=begin,.end=end,.next=cursor,
                .missing=UINT32_MAX};
            bool existing_directory=false,missing_cached=false;
            struct kernel_vfs_dentry *prefix=cached_path_prefix(walk,current,pending,length,&part,
                &existing_directory,&missing_cached,&next);
            if (part.mount_edge) {
                clear_mount_expiry(current->file.mount);
                end=part.end;
                cursor=part.next;
                goto HaveComponent;
            }
            if (next || part.cached_leaf) {
                struct kernel_vfs_mount *mount=current->file.mount;
                result=finish_cached_child(mount,part.cached_leaf,&next,false,true,walk->resolve);
                if (!result) {
                    clear_mount_expiry(mount);
                    *owner=next;
                }
                goto Finish;
            }
            if (missing_cached) {
                result=-KERNEL_ENOENT;
                goto Finish;
            }
            if (prefix) {
                struct kernel_vfs_mount *mount=current->file.mount;
                path_init(&components[0],mount,prefix,true,true);
                current=&components[0];
                borrowed=false;
                cursor=part.begin;
                continue;
            }
        }
        result=path_walk_select_mode(walk,current,
            walk->final_write && (!suffix || trailing_only),
            current==&components[0] || current==&components[1]);
        if (result) goto Finish;
        if (walk->readlink && suffix && !trailing_only &&
            current->dentry == current->file.mount->root_dentry) {
            struct kernel_vfs_mount *mount = current->file.mount;
            struct kernel_vfs_instance *instance = mount->private_data;
            if (instance->ops->lookup_readlink) {
                bool unobstructed;
                {
                    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
                    unobstructed = !mount->child_mounts && !mount->nosymfollow;
                }
                if (unobstructed) {
                    struct kernel_vfs_node *directory = current->file.private_data;
                    uint64_t inode;
                    result = inode_permission(directory, KERNEL_VFS_MAY_EXEC, 1, false);
                    if (result) goto Finish;
                    result = instance->ops->lookup_readlink(instance, directory->inode,
                        pending + begin, length - begin, &inode);
                    if (result != -KERNEL_ENOTSUP) {
                        if (!result) result = readlink_walk_inode(walk, mount, inode);
                        goto Finish;
                    }
                    result = 0;
                }
            }
        }
        /* open(O_CREAT)拒绝最后的斜杠；此前父路径的错误仍先返回。 */
        if (suffix && trailing_only && follow_trailing_final==VFS_TRAILING_CREATE) {
            result=-KERNEL_EISDIR;
            goto Finish;
        }
        if (component_length > 255U) {
            result = -KERNEL_ENAMETOOLONG;
            goto Finish;
        }
        if (component_length==1U && !trailing_only && pending[begin]=='.') {
            if ((current->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) {
                result=-KERNEL_ENOTDIR;
                goto Finish;
            }
            result=inode_permission(current->file.private_data,KERNEL_VFS_MAY_EXEC,1,false);
            if (result) goto Finish;
            /* The walk already owns this directory. Keep its anchor so
             * the next component can still use the cached prefix. */
            continue;
        }
        if (borrowed && pending==path && walk->cached_prefix && suffix && !trailing_only &&
            !namespace_is_parallel(current->file.mount->private_data)) {
            struct path_component_span part={.begin=begin,.end=end,.next=cursor,
                .missing=UINT32_MAX};
            bool existing_directory=false,missing_cached=false;
            struct kernel_vfs_dentry *prefix=cached_path_prefix(walk,current,pending,length,&part,
                &existing_directory,&missing_cached,&next);
            if (part.mount_edge) {
                clear_mount_expiry(current->file.mount);
                end=part.end;
                cursor=part.next;
                goto HaveComponent;
            }
            if (next || part.cached_leaf) {
                struct kernel_vfs_mount *mount=current->file.mount;
                result=finish_cached_child(mount,part.cached_leaf,&next,false,true,walk->resolve);
                if (!result) {
                    clear_mount_expiry(mount);
                    *owner=next;
                }
                goto Finish;
            }
            if (existing_directory) {
                result=-KERNEL_EEXIST;
                goto Finish;
            }
            if (prefix) {
                struct kernel_vfs_mount *mount=current->file.mount;
                if (namespace_is_parallel(mount->private_data)) {
                    /* A cache miss needs the final parent's regular read
                     * qualification throughout backend lookup. */
                    path_init(&components[0],mount,prefix,true,true);
                    current=&components[0];
                    borrowed=false;
                    cursor=part.begin;
                    continue;
                }
                const char *leaf=pending+part.begin;
                size_t count=part.end-part.begin;
                if (!walk->final_write && part.end==length && count<=255U &&
                    !(leaf[0]=='.' && (count==1 || (count==2 && leaf[1]=='.')))) {
                    /* A prefix walk already checked search permission and
                     * sampled this exact absent name under the name index. */
                    result=part.missing==UINT32_MAX ?
                        inode_permission(prefix->file.private_data,KERNEL_VFS_MAY_EXEC,1,false) : 0;
                    if (!result) {
                        walk->component=walk->terminal;
                        result=lookup_named_child(mount,prefix,leaf,count,&next,walk,true,true,
                            walk->stat,part.missing);
                        walk->component=NULL;
                    }
                    if (result || !next || next->file.mount!=mount || !follow_final ||
                        (next->file.mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFLNK) {
                        clear_mount_expiry(mount);
                        dentry_release(&prefix);
                        if (!result) *owner=next;
                        goto Finish;
                    }
                }
                path_init(&components[0],mount,prefix,true,true);
                current=&components[0];
                borrowed=false;
                if (!next) { cursor=part.begin;continue; }
                cursor=part.next;
                end=part.end;
                suffix=0;
                trailing_only=1;
                goto HaveComponent;
            }
        }
        if (current == root && component_length == 2U &&
            pending[begin] == '.' && pending[begin + 1U] == '.') {
            result = inode_permission(current->file.private_data,KERNEL_VFS_MAY_EXEC,1,false);
            if (!result && (walk->resolve & KERNEL_VFS_RESOLVE_BENEATH))
                result=-KERNEL_EXDEV;
            if (!result) result = kernel_vfs_path_acquire(root);
            if (!result) next = root;
        } else {
            walk->component=NULL;
            if (suffix && !trailing_only) {
                for (unsigned i=0;i<2;i++) if (!components[i].references) {
                    walk->component=&components[i];break;
                }
                if (!walk->component) __builtin_trap();
            } else if (walk->terminal) {
                if (walk->terminal->references) __builtin_trap();
                walk->component=walk->terminal;
            }
            /* The original C string has already been split at slashes.
             * A length-delimited symlink target can contain invalid bytes. */
            result=path_lookup_locked_mode(current,pending+begin,component_length,&next,1,walk,
                                           pending==path,true,suffix ? NULL : walk->stat);
            walk->component=NULL;
        }
        if (result == -KERNEL_ENOENT && allow_missing_final &&
            (!suffix || (allow_missing_trailing && trailing_only)) &&
            missing_name != 0) {
            memcpy(missing_name, pending + begin, component_length);
            missing_name[component_length] = '\0';
            if (borrowed && (result=kernel_vfs_path_acquire(current))) goto Finish;
            if (walk->create_parent && current!=walk->create_parent && current->transient && current->references==1 &&
                current!=walk->local_directory) {
                /* The caller uses this parent until creation finishes. Move
                 * the walk's dentry and mount ownership to caller storage. */
                path_init(walk->create_parent,current->file.mount,current->dentry,
                    true,current->borrow_mount);
                current->references=0;
                current=walk->create_parent;
            }
            *owner = current;
            current = 0;
            result = 0;
            goto Finish;
        }
HaveComponent:
        if (result != 0 || !next) goto Finish;
        if (next->file.mount!=current->file.mount) {
            if (suffix && (next->file.mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR &&
                !(trailing_only && follow_trailing_final==VFS_TRAILING_PRESERVE)) {
                result=-KERNEL_ENOTDIR;(void)kernel_vfs_path_release(&next);goto Finish;
            }
            /* 挂载根及向上的跨挂载目标是目录；先在旧执行域归还旧分量，
             * 下一轮或返回前再切换保护，切换时始终持有next。 */
            advance_walk_path(walk,&current,&borrowed,next);
            continue;
        }
        if ((next->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK &&
            ((suffix && (!trailing_only || follow_trailing_final == VFS_TRAILING_FOLLOW)) ||
             follow_final)) {
            size_t target_length = 0U;
            size_t remainder = length-end;
            int backend;
            if ((walk->resolve & KERNEL_VFS_RESOLVE_NO_SYMLINKS) ||
                __atomic_load_n(&next->file.mount->nosymfollow, __ATOMIC_RELAXED) ||
                ++follows > VFS_SYMLINK_MAX_FOLLOWS) {
                result = -KERNEL_ELOOP;
                (void)kernel_vfs_path_release(&next);
                goto Finish;
            }
            /* next/current own their inodes while the callback acquires and
             * releases foreign objects. Drop names and the old execution
             * scope before choosing the callback's actual backend domain. */
            path_walk_release(walk);
            KERNEL_SERVICE_SCOPE_IF(link_service, kernel_vfs_namespace_requires_cpu0(next->file.mount));
            struct kernel_vfs_instance *target_instance =
                next->file.mount->private_data;
            if (target_instance->ops->follow_link) {
                struct kernel_vfs_path *linked = 0;
                backend = target_instance->ops->follow_link(
                    next->file.private_data, walk->resolve, &linked);
                if (backend == 0) {
                    if (linked && (walk->resolve & KERNEL_VFS_RESOLVE_NO_XDEV) &&
                        linked->file.mount!=current->file.mount) {
                        if (kernel_vfs_path_release(&linked)) __builtin_trap();
                        if (kernel_vfs_path_release(&next)) __builtin_trap();
                        result=-KERNEL_EXDEV;
                        goto Finish;
                    }
                    (void)kernel_vfs_path_release(&next);
                    advance_walk_path(walk,&current,&borrowed,linked);
                    if (!current) { result = -KERNEL_EIO; goto Finish; }
                    continue;
                }
                if (backend != -KERNEL_ENOTSUP) {
                    result = backend;
                    /* Only a final object-link failure can name an object
                     * outside the path tree. Lend that exact identity to the
                     * operation instead of resolving its name a second time. */
                    if (!suffix && walk->pathless_link &&
                        (backend == -KERNEL_ENOENT || backend == -KERNEL_ENXIO)) {
                        *walk->pathless_link=next;
                        next=NULL;
                    }
                    if (next) (void)kernel_vfs_path_release(&next);
                    goto Finish;
                }
            }
            if (!work) {
                allocation=kernel_heap_allocate(adapter->heap,2U*KERNEL_FS_PATH_MAX,(void **)&work);
                if (allocation!=KERNEL_HEAP_STATUS_OK) {
                    result=allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
                    if (kernel_vfs_path_release(&next)) __builtin_trap();
                    goto Finish;
                }
                target=work+KERNEL_FS_PATH_MAX;
            }
            backend = target_instance->ops->readlink(next->file.private_data,
                         target, KERNEL_FS_PATH_MAX - 1U, &target_length);
            (void)kernel_vfs_path_release(&next);
            if (backend != 0) {
                result = backend;
                goto Finish;
            }
            if (target_length == 0U) {
                result = -KERNEL_ENOENT;
                goto Finish;
            }
            if (target_length + remainder >= KERNEL_FS_PATH_MAX) {
                result = -KERNEL_ENAMETOOLONG;
                goto Finish;
            }
            memmove(work+target_length,pending+end,remainder);
            memcpy(work,target,target_length);
            length=target_length+remainder;
            work[length]=0;
            pending=work;
            if (target[0] == '/') {
                if ((walk->resolve & KERNEL_VFS_RESOLVE_BENEATH) ||
                    ((walk->resolve & KERNEL_VFS_RESOLVE_NO_XDEV) &&
                     current->file.mount!=root->file.mount)) {
                    result=-KERNEL_EXDEV;
                    goto Finish;
                }
                advance_walk_path(walk,&current,&borrowed,root);
                borrowed=true;
            }
            cursor = 0U;
            continue;
        }
        if (suffix && (next->file.mode & KERNEL_VFS_S_IFMT) !=
                          KERNEL_VFS_S_IFDIR &&
            !(trailing_only && follow_trailing_final == VFS_TRAILING_PRESERVE)) {
            result = -KERNEL_ENOTDIR;
            (void)kernel_vfs_path_release(&next);
            goto Finish;
        }
        advance_walk_path(walk,&current,&borrowed,next);
    }
    if (borrowed && (result=kernel_vfs_path_acquire(current))) goto Finish;
    *owner = current;
    current = 0;
Finish:
    if (!result && *owner && (*owner)->transient && *owner!=walk->terminal &&
        *owner!=walk->create_parent) {
        struct kernel_vfs_path *accepted=NULL;
        result=path_wrap((*owner)->file.mount,(*owner)->dentry,&accepted);
        release_walk_path(walk,owner);
        if (!result) *owner=accepted;
    }
    if (!result && *owner && (walk->mount!=(*owner)->file.mount || !walk->guard.lock.lock)) {
        result=path_walk_select(walk,*owner);
        if (result && kernel_vfs_path_release(owner)) __builtin_trap();
    }
    if (!result && *owner && (walk->resolve & KERNEL_VFS_RESOLVE_SCOPED)) {
        /* This is the open's lookup linearization point. No target has been
         * opened or created if the authorized ancestry cannot be established. */
        result=scoped_path_check(walk,*owner);
        if (result && kernel_vfs_path_release(owner)) __builtin_trap();
    }
    if (current && !borrowed) release_walk_path(walk,&current);
    if (work) kernel_heap_release(adapter->heap, work);
    return result;
}

static int path_resolve(struct kernel_vfs_path *start,
                            struct kernel_vfs_path *root,
                            const char *path, size_t length, int follow_final,
                            struct kernel_vfs_path **owner,
                            struct kernel_vfs_path **pathless_link,
                            struct kernel_vfs_path *terminal,const struct vfs_walk_stat *query)
{
    if (!path || !start || !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);
    walk.pathless_link=pathless_link;walk.terminal=terminal;walk.stat=query;
    walk.cached_prefix=true;
    return resolve_object(start, root, path, length, follow_final, 0, 0, VFS_TRAILING_FOLLOW,
                          owner, 0, &walk);
}

int kernel_vfs_path_resolve(struct kernel_vfs_path *start,
                            struct kernel_vfs_path *root,
                            const char *path, int follow_final,
                            struct kernel_vfs_path **owner)
{ return path_resolve(start,root,path,path ? strlen(path) : 0,follow_final,owner,NULL,NULL,NULL); }

static int location_key_compare(const struct kernel_vfs_dentry *entry,const struct kernel_vfs_path *path)
{ return ((uintptr_t)entry>(uintptr_t)path->dentry)-((uintptr_t)entry<(uintptr_t)path->dentry); }
static unsigned location_height(const struct kernel_vfs_path *node)
{ return node ? node->index_height : 0; }
static void location_height_update(struct kernel_vfs_path *node)
{
    unsigned left = location_height(node->index_left), right = location_height(node->index_right);
    node->index_height = 1 + (left > right ? left : right);
}
static struct kernel_vfs_path *location_rotate_left(struct kernel_vfs_path *node)
{
    struct kernel_vfs_path *right = node->index_right;
    node->index_right = right->index_left; right->index_left = node;
    location_height_update(node); location_height_update(right); return right;
}
static struct kernel_vfs_path *location_rotate_right(struct kernel_vfs_path *node)
{
    struct kernel_vfs_path *left = node->index_left;
    node->index_left = left->index_right; left->index_right = node;
    location_height_update(node); location_height_update(left); return left;
}
static struct kernel_vfs_path *location_balance(struct kernel_vfs_path *node)
{
    location_height_update(node);
    int balance = (int)location_height(node->index_left) - (int)location_height(node->index_right);
    if (balance > 1) {
        if (location_height(node->index_left->index_left) < location_height(node->index_left->index_right))
            node->index_left = location_rotate_left(node->index_left);
        return location_rotate_right(node);
    }
    if (balance < -1) {
        if (location_height(node->index_right->index_right) < location_height(node->index_right->index_left))
            node->index_right = location_rotate_right(node->index_right);
        return location_rotate_left(node);
    }
    return node;
}
static struct kernel_vfs_path *location_index_insert(struct kernel_vfs_path *root,
    struct kernel_vfs_path *node, struct kernel_vfs_path **existing)
{
    if (!root) { node->index_height = 1; return node; }
    int order=location_key_compare(node->dentry,root);
    if (!order) {
        *existing=root;
        return root;
    }
    struct kernel_vfs_path **child=order<0 ? &root->index_left : &root->index_right;
    struct kernel_vfs_path *updated=location_index_insert(*child,node,existing);
    if (*existing) return root;
    *child=updated;
    return location_balance(root);
}
static struct kernel_vfs_path *location_index_pop_min(struct kernel_vfs_path *root,
                                                  struct kernel_vfs_path **minimum)
{
    if (!root->index_left) { *minimum = root; return root->index_right; }
    root->index_left = location_index_pop_min(root->index_left, minimum);
    return location_balance(root);
}
static struct kernel_vfs_path *location_index_remove(struct kernel_vfs_path *root,
                                                 struct kernel_vfs_path *node)
{
    if (!root) return 0;
    if (location_key_compare(node->dentry, root) < 0) root->index_left = location_index_remove(root->index_left, node);
    else if (location_key_compare(node->dentry, root) > 0) root->index_right = location_index_remove(root->index_right, node);
    else {
        if (root != node) __builtin_trap();
        struct kernel_vfs_path *replacement;
        if (!root->index_left) replacement = root->index_right;
        else if (!root->index_right) replacement = root->index_left;
        else {
            struct kernel_vfs_path *right = location_index_pop_min(root->index_right, &replacement);
            replacement->index_left = root->index_left; replacement->index_right = right;
            replacement = location_balance(replacement);
        }
        node->index_left = node->index_right = 0; node->index_height = 0;
        return replacement;
    }
    return location_balance(root);
}
static struct kernel_vfs_path *find_location(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *entry)
{
    bool regular=(entry->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG;
    if (regular && entry->location_hint && entry->location_hint->file.mount==mount)
        return entry->location_hint;
    struct kernel_vfs_path *path=mount->path_index;
    while (path) {
        int order=location_key_compare(entry,path);
        if (!order) {
            if (regular) entry->location_hint=path;
            return path;
        }
        path=order<0 ? path->index_left : path->index_right;
    }
    return NULL;
}
static int dentry_acquire(struct kernel_vfs_dentry *entry)
{
    uint32_t refs=__atomic_load_n(&entry->references,__ATOMIC_ACQUIRE);
    for (;;) {
        if (!refs || refs==UINT32_MAX) return -KERNEL_EOVERFLOW;
        if (__atomic_compare_exchange_n(&entry->references,&refs,refs+1,1,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    }
}
static int dentry_put_nonfinal(struct kernel_vfs_dentry *entry)
{
    /* An owned non-final reference changes no namespace or cache state. */
    uint32_t refs=__atomic_load_n(&entry->references,__ATOMIC_ACQUIRE);
    while (refs>1) {
        if (__atomic_compare_exchange_n(&entry->references,&refs,refs-1,1,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 1;
    }
    return 0;
}
/* VFS state is held. Return a retired entry for destruction outside the lock. */
static int dentry_put_locked(struct kernel_vfs_dentry *entry)
{
    if (!entry->references) __builtin_trap();
    if (entry->parent && entry->index_height) {
        /* A reader may promote a weak name while holding this lock.
         * The final decrement and unindex must be indivisible to it. */
        KERNEL_TASK_LOCK_SCOPE(names,&entry->parent->names_lock);
        if (__atomic_fetch_sub(&entry->references,1,__ATOMIC_ACQ_REL)!=1) return 0;
        unregister_path(entry);
    } else {
        if (__atomic_fetch_sub(&entry->references,1,__ATOMIC_ACQ_REL)!=1) return 0;
        /* Anonymous dentries use their parent only for ancestry. */
        if (entry->previous) unregister_path(entry);
        else if (!entry->detached) __builtin_trap();
    }
    return 1;
}
static struct kernel_vfs_dentry *dentry_destroy(struct kernel_vfs_dentry *entry)
{
    struct kernel_vfs_dentry *parent=entry->parent;
    if (kernel_vfs_close(&entry->file)) __builtin_trap();
    if (entry->name!=entry->initial_name) kernel_heap_release(entry->heap,entry->name);
    kernel_heap_release(entry->heap,entry);
    return parent;
}
static void dentry_release(struct kernel_vfs_dentry **owner)
{
    struct kernel_vfs_dentry *entry=*owner;*owner=NULL;
    while (entry) {
        if (dentry_put_nonfinal(entry)) return;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            if (!dentry_put_locked(entry)) return;
        }
        entry=dentry_destroy(entry);
    }
}
/* A fresh persistent location starts zeroed for index/list insertion.
 * Resolver slots are private and only their owned fields are initialized.
 * The caller transfers the dentry and, unless borrowed, the mount reference. */
static void path_init(struct kernel_vfs_path *path,struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *entry,bool transient,bool borrow_mount)
{
    path->file=entry->file;
    path->file.mount=mount;path->file.location_owner=0;
    path->heap=((struct kernel_vfs_instance *)mount->private_data)->heap;
    path->dentry=entry;
    path->references=1;
    path->transient=transient;
    path->borrow_mount=borrow_mount;
}
static int path_walk_wrap(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *entry,
    struct kernel_vfs_path **owner,struct vfs_path_walk *walk)
{
    if (!walk || !walk->component)
        return path_wrap(mount,entry,owner);
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (mount->root_path && (mount->root_path->references&VFS_PATH_CLOSING)) return -KERNEL_EBUSY;
    struct kernel_vfs_path *existing=find_walk_location(mount,entry,walk);
    if (existing) {
        int result=kernel_vfs_path_acquire(existing);
        if (!result) *owner=existing;
        return result;
    }
    if (walk->component->references) __builtin_trap();
    path_bind_component(walk,mount,entry);*owner=walk->component;
    return 0;
}

static void bind_indexed_path_locked(struct kernel_vfs_path *path,
    struct kernel_vfs_mount *mount, struct kernel_vfs_dentry *entry)
{
    if (kernel_vfs_mount_view_acquire_locked(mount)) __builtin_trap();
    path_init(path, mount, entry, false, false);
    if ((entry->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG)
        entry->location_hint=path;
    path->next = mount->paths;
    path->previous = &mount->paths;
    if (path->next) path->next->previous = &path->next;
    mount->paths = path;
}

/* The name match and absence from the location index are already protected.
 * An idle allocation has no owners in either the directory or the mount. */
static struct kernel_vfs_path *reuse_path_locked(struct kernel_vfs_mount *mount,
    struct kernel_vfs_dentry *entry)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    struct kernel_vfs_path *path = instance->idle_path;
    if (!path || (entry->file.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG ||
        (mount->root_path &&
         (__atomic_load_n(&mount->root_path->references, __ATOMIC_ACQUIRE) & VFS_PATH_CLOSING)))
        return NULL;
    instance->idle_path = path->next;
    instance->idle_path_count--;
    if (dentry_acquire(entry)) __builtin_trap();
    path->dentry = entry;
    struct kernel_vfs_path *existing = NULL;
    mount->path_index = location_index_insert(mount->path_index, path, &existing);
    if (existing) __builtin_trap();
    bind_indexed_path_locked(path, mount, entry);
    return path;
}

static int path_wrap_new(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry **entry_owner,
    struct kernel_vfs_path **owner,bool nosleep,bool *covered)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_path *path=NULL;
    enum kernel_heap_status allocation = nosleep
        ? kernel_heap_allocate_zeroed_nosleep(instance->heap,1,sizeof(*path),(void **)&path)
        : kernel_heap_allocate_zeroed(instance->heap,1,sizeof(*path),(void **)&path);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    struct kernel_vfs_path *existing=NULL;
    path->dentry=*entry_owner;
    int result=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (mount->root_path &&
            (__atomic_load_n(&mount->root_path->references,__ATOMIC_ACQUIRE)&VFS_PATH_CLOSING))
            result=-KERNEL_EBUSY;
        else {
            mount->path_index=location_index_insert(mount->path_index,path,&existing);
            if (existing) {
                result=kernel_vfs_path_acquire(existing);
                if (!result && covered) *covered=existing->mounted_here!=NULL;
            } else {
                bind_indexed_path_locked(path,mount,*entry_owner);
                *entry_owner=NULL;
                if (covered) *covered=false;
            }
        }
    }
    if (existing || result) kernel_heap_release(instance->heap,path);
    if (!result) *owner=existing ? existing : path;
    return result;
}
static int path_wrap_borrowed(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *entry,
    struct kernel_vfs_path **owner,bool nosleep)
{
    if (dentry_acquire(entry)) __builtin_trap();
    int result=path_wrap_new(mount,&entry,owner,nosleep,NULL);
    dentry_release(&entry);
    return result;
}
static int path_wrap(struct kernel_vfs_mount *mount,struct kernel_vfs_dentry *entry,struct kernel_vfs_path **owner)
{
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if(mount->root_path && (__atomic_load_n(&mount->root_path->references,__ATOMIC_ACQUIRE)&VFS_PATH_CLOSING))return -KERNEL_EBUSY;
        struct kernel_vfs_path *existing=find_location(mount,entry);
        if (existing) {int result=kernel_vfs_path_acquire(existing);if (!result) *owner=existing;return result;}
        struct kernel_vfs_path *reused = reuse_path_locked(mount, entry);
        if (reused) { *owner = reused; return 0; }
    }
    return path_wrap_borrowed(mount,entry,owner,false);
}

static int prepare_unnamed_entry(struct kernel_vfs_instance *instance, const char *name,
    struct kernel_vfs_dentry **owner, struct kernel_vfs_path **location)
{
    size_t length=strlen(name)+1;
    struct kernel_vfs_dentry *entry;
    /* A memfd's initial location can only live while it pins its nameless
     * dentry. Other mount views still allocate independent locations. */
    const size_t align = _Alignof(struct kernel_vfs_path);
    size_t path_offset = (sizeof(*entry) + length + align - 1) & ~(align - 1);
    size_t bytes = location ? path_offset + sizeof(struct kernel_vfs_path) : sizeof(*entry)+length;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(instance->heap,1,
        bytes,(void **)&entry);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    entry->heap=instance->heap;
    entry->references=1;
    entry->detached=1;
    entry->name=entry->initial_name;
    memcpy(entry->name,name,length);
    if (location) {
        *location=(void *)((unsigned char *)entry+path_offset);
        (*location)->embedded=true;
        (*location)->dentry=entry;
    }
    *owner=entry;
    return 0;
}

static int attach_unnamed_path_at(struct kernel_vfs_file *file,const char *name,
    struct kernel_vfs_dentry *parent)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || file->path) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance=node->instance;
    struct kernel_vfs_dentry *entry;
    int result=prepare_unnamed_entry(instance,name,&entry,NULL);
    if (result) return result;
    {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,1);
        if (__atomic_load_n(&node->open_files,__ATOMIC_RELAXED)==UINT32_MAX || kernel_vfs_node_acquire(node)) {
            kernel_heap_release(entry->heap,entry);
            return -KERNEL_EOVERFLOW;
        }
        __atomic_fetch_add(&node->open_files,1U,__ATOMIC_ACQ_REL);
        if (__atomic_fetch_add(&instance->external_files,1,__ATOMIC_RELAXED)==UINT32_MAX)
            __builtin_trap();
        entry->file=*file;
        entry->file.mount=&instance->backend_mount;
        entry->file.location_owner=0;
    }
    if (parent) {
        if (dentry_acquire(parent)) __builtin_trap();
        entry->parent=parent;
    }
    /* A new disconnected dentry has no previous location. Transfer its
     * reference directly to the path on successful publication. */
    result=path_wrap_new(file->mount,&entry,&file->path,false,NULL);
    dentry_release(&entry);
    return result;
}

int kernel_vfs_path_root(struct kernel_vfs_mount *mount,struct kernel_heap *heap,struct kernel_vfs_path **owner)
{
    if (!mount || !mount->private_data || !heap || !owner || *owner || (mount->retired && !mount_references(mount))) return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(mount));
    VFS_NAMESPACE_SCOPE(namespace_guard);kernel_vfs_namespace_lock(mount,&namespace_guard);
    struct kernel_vfs_instance *instance=mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    struct kernel_vfs_dentry *entry=NULL;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        entry=mount->root_dentry ? mount->root_dentry : find_path(instance,NULL,"/",1);
        if (entry && dentry_acquire(entry)) __builtin_trap();
    }
    if (!entry) {
        uint64_t inode;uint32_t mode;
        int result=instance->ops->root(instance,&inode,&mode);if (result) return result;
        enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(heap,1,sizeof(*entry)+2,(void **)&entry);
        if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        entry->heap=heap;entry->references=1;entry->name=entry->initial_name;entry->name[0]='/';
        result=vfs_open_inode_raw(&instance->backend_mount,inode,mode,&entry->file);
        if (result) {kernel_heap_release(heap,entry);return result;}
        result=register_path(&entry,1,UINT32_MAX,NULL);if (result) return result;
    }
    /* 视图独立保留根目录项，旧子路径在摘树后仍按同一根解释相对路径。 */
    if (!mount->root_dentry) {if (dentry_acquire(entry)) __builtin_trap();mount->root_dentry=entry;}
    int result=path_wrap(mount,entry,owner);dentry_release(&entry);return result;
}
int kernel_vfs_path_acquire(struct kernel_vfs_path *path)
{
    if (!path) return -KERNEL_EINVAL;
    if (path->transient) {
        if (!path->references || path->references>=VFS_PATH_CLOSING-1U) return -KERNEL_EOVERFLOW;
        path->references++;
        return 0;
    }
    uint32_t refs=__atomic_load_n(&path->references,__ATOMIC_ACQUIRE);
    for (;;) {
        if(refs&VFS_PATH_CLOSING)return -KERNEL_EBUSY;
        if (!refs || refs>=VFS_PATH_CLOSING-1U) return -KERNEL_EOVERFLOW;
        if (__atomic_compare_exchange_n(&path->references,&refs,refs+1,1,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    }
}
static int path_release(struct kernel_vfs_path **owner, bool keep_location, bool preserve_expiry)
{
    if (!owner || !*owner) return -KERNEL_EINVAL;
    struct kernel_vfs_path *path=*owner;*owner=NULL;
    if (keep_location && (path->transient || path->borrow_mount)) __builtin_trap();
    struct kernel_vfs_mount *mount=path->file.mount;
    struct kernel_heap *heap = path->heap;
    struct kernel_vfs_dentry *entry = path->dentry;
    bool borrow_mount = path->borrow_mount;
    struct kernel_vfs_path *retire = NULL;
    /* Clear the mark before dropping the reference that makes expiry busy. */
    if (!preserve_expiry) clear_mount_expiry(mount);
    if (path->transient) {
        /* Resolver-local storage is never in the mount's weak path index. */
        if (!path->references) __builtin_trap();
        if (--path->references) return 0;
    } else {
        uint32_t refs=__atomic_load_n(&path->references,__ATOMIC_ACQUIRE);
        while (!keep_location && refs>1 && !(refs&VFS_PATH_CLOSING)) {
            if (__atomic_compare_exchange_n(&path->references,&refs,refs-1,1,
                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
        }
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (!path->references) __builtin_trap();
        if (__atomic_fetch_sub(&path->references,1,__ATOMIC_ACQ_REL)!=1) {
            /* Another path owner still needs its reference. Final path
             * removal is excluded until the closing file owns the view. */
            if (keep_location && kernel_vfs_mount_view_acquire_locked(path->file.mount)) __builtin_trap();
            return 0;
        }
        if ((entry->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG && entry->location_hint==path)
            entry->location_hint=NULL;
        path->file.mount->path_index=location_index_remove(path->file.mount->path_index,path);
        *path->previous=path->next;
        if (path->next) path->next->previous=path->previous;
        struct kernel_vfs_instance *instance = mount->private_data;
        /* Retain at most one page of path objects per instance. The list
         * owns no dentry or mount references and is drained on trim. */
        if (!entry->detached && !path->embedded &&
            instance->idle_path_count < BOAROS_PAGE_SIZE / sizeof(*path) &&
            !instance->quiescing &&
            instance->ops->owns_dentry_names &&
            (path->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG) {
            /* Subsequent opens may already be using this storage while
             * the current caller returns its original references. */
            path->next = instance->idle_path;
            instance->idle_path = path;
            instance->idle_path_count++;
        } else if (!path->embedded) retire = path;
    }
    /* A memfd dentry has no parent or tmpfs namespace index to update. */
    const struct kernel_vfs_node *node = entry->file.private_data;
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(mount) &&
        !(node && node->memfd && !entry->parent));
    dentry_release(&entry);
    if (retire) kernel_heap_release(heap,retire);
    if (!borrow_mount && !keep_location) (void)mount_put(mount);
    return 0;
}

int kernel_vfs_fanotify_acquire_path(const struct kernel_vfs_path *path,
    struct kernel_vfs_path **owner)
{
    if (path->transient || path->borrow_mount)
        return path_wrap_borrowed(path->file.mount, path->dentry, owner, true);
    struct kernel_vfs_path *persistent = (struct kernel_vfs_path *)path;
    int result = kernel_vfs_path_acquire(persistent);
    if (!result) *owner = persistent;
    return result;
}

int kernel_vfs_path_release(struct kernel_vfs_path **owner)
{ return path_release(owner,false,false); }

int kernel_vfs_umount_path_release(struct kernel_vfs_path **owner)
{ return path_release(owner,false,true); }

struct kernel_vfs_mount *kernel_vfs_path_mount(
    const struct kernel_vfs_path *path)
{
    return path != 0 && path->references != 0U ? path->file.mount : 0;
}

int kernel_vfs_path_is_mount_root(const struct kernel_vfs_path *path)
{ return path && path->references && path->dentry==path->file.mount->root_dentry; }

int kernel_vfs_mount_is_readonly(const struct kernel_vfs_mount *mount)
{
    if (mount == 0 || mount->private_data == 0) {
        return 0;
    }
    const struct kernel_vfs_instance *adapter = mount->private_data;
    return adapter->read_only || mount->read_only;
}

int kernel_vfs_path_set_times(struct kernel_vfs_path *path,
                              const struct kernel_vfs_timespec times[2])
{
    KERNEL_SERVICE_SCOPE_IF(service, path && kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if (!path || !path->file.mount || !path->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_MUTATION_SCOPE(mutation,path->file.mount);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    namespace_node_lock(path->file.private_data, &namespace_guard, 1);

    if (!path || !path->references) return -KERNEL_EINVAL;
    return set_file_times(&path->file,path,times);
}

int kernel_vfs_path_set_mode(struct kernel_vfs_path *path, uint32_t mode)
{
    KERNEL_SERVICE_SCOPE_IF(service, path && kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if (!path || !path->file.mount || !path->file.mount->private_data) return -KERNEL_EINVAL;
    if (!path || !path->references) return -KERNEL_EINVAL;
    return set_file_mode(&path->file,path,mode);
}

static int vfs_open_inode_raw(struct kernel_vfs_mount *mount,
                              uint64_t inode, uint32_t mode,
                              struct kernel_vfs_file *file)
{
    return vfs_open_raw(mount, 0, inode, mode, file);
}

static int path_string(const struct kernel_vfs_path *path,const struct kernel_vfs_path *root,
    char *buffer,size_t capacity,int display,int cwd,int filesystem)
{
    if (!path || !root || !buffer || capacity<2) return -KERNEL_ERANGE;
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    const struct kernel_vfs_dentry *entry=path->dentry;
    struct kernel_vfs_mount *mount=path->file.mount;
    size_t position=capacity-1;int deleted=0,result=0,unreachable=0;buffer[position]=0;
    if (entry->detached && !entry->parent) {
        static const char suffix[]=" (deleted)";
        size_t length=strlen(entry->name);
        if (!display) return -KERNEL_ENOENT;
        if (capacity<1+length+sizeof(suffix)) return -KERNEL_ERANGE;
        buffer[0]='/';
        memcpy(buffer+1,entry->name,length);
        memcpy(buffer+1+length,suffix,sizeof(suffix));
        return 0;
    }
    if (entry->detached || ((struct kernel_vfs_node *)entry->file.private_data)->unlinked) {
        if (cwd) return -KERNEL_ENOENT;
        if (display) deleted=1;
    }
    while (filesystem ? entry->parent!=NULL : (entry!=root->dentry || mount!=root->file.mount)) {
        if (!entry->parent && entry!=mount->root_dentry) {result=-KERNEL_ENOENT;break;}
        if (!filesystem && entry==mount->root_dentry) {
            if (!mount->covered_path) {
                /* proc 展示可越过进程根，或以摘树后的视图根为起点；
                 * 只有实际 getcwd 对外部的活路径加 unreachable 前缀。 */
                if (display) break;
                if (cwd && !mount->retired) {unreachable=1;break;}
                result=-KERNEL_ENOENT;break;
            }
            entry=mount->covered_path->dentry;mount=mount->parent;continue;
        }
        if (entry->detached || ((struct kernel_vfs_node *)entry->file.private_data)->unlinked) {
            if (!display) {result=-KERNEL_ENOENT;break;} deleted=1;
        }
        size_t length=strlen(entry->name);
        if (!length || length>=position) {result=-KERNEL_ERANGE;break;}
        position-=length;memcpy(buffer+position,entry->name,length);buffer[--position]='/';entry=entry->parent;
    }
    if (!result) {
        if (position==capacity-1) buffer[--position]='/';
        if (unreachable) {
            const char prefix[]="(unreachable)";
            if (position<sizeof(prefix)-1) return -KERNEL_ERANGE;
            position-=sizeof(prefix)-1;memcpy(buffer+position,prefix,sizeof(prefix)-1);
        }
        memmove(buffer,buffer+position,capacity-position);
        if (deleted) {
            const char suffix[]=" (deleted)";size_t length=strlen(buffer);
            if (length+sizeof(suffix)>capacity) return -KERNEL_ERANGE;
            memcpy(buffer+length,suffix,sizeof(suffix));
        }
    }
    return result;
}

int kernel_vfs_path_string(const struct kernel_vfs_path *path,
                           const struct kernel_vfs_path *root,
                           char *buffer, size_t capacity)
{
    return path_string(path, root, buffer, capacity, 0, 0,0);
}

int kernel_vfs_path_filesystem_string(const struct kernel_vfs_path *path,char *buffer,size_t capacity)
{ return path_string(path,path,buffer,capacity,1,0,1); }

int kernel_vfs_mount_root_string(const struct kernel_vfs_mount *mount,
    const struct kernel_vfs_path *root,char *buffer,size_t capacity)
{
    struct kernel_vfs_path path={
        .file.mount=(struct kernel_vfs_mount *)mount,
        .dentry=mount->root_dentry,
    };
    return path_string(&path,root?root:&path,buffer,capacity,0,0,!root);
}

int kernel_vfs_path_cwd_string(const struct kernel_vfs_path *path,
                               const struct kernel_vfs_path *root,
                               char *buffer,size_t capacity)
{ return path_string(path,root,buffer,capacity,0,1,0); }

int kernel_vfs_path_link_string(const struct kernel_vfs_path *path,
                                const struct kernel_vfs_path *root,
                                char *buffer, size_t capacity)
{
    return path_string(path, root, buffer, capacity, 1, 0,0);
}

int kernel_vfs_path_copy_name(const struct kernel_vfs_path *path, char *buffer, size_t capacity)
{
    if (!path || !buffer || !capacity) return -KERNEL_EINVAL;
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    size_t length = strlen(path->dentry->name);
    if (length >= capacity) length = capacity - 1U;
    memcpy(buffer, path->dentry->name, length);
    buffer[length] = '\0';
    return 0;
}

static int path_open_locked(struct kernel_vfs_path *path,
    struct kernel_vfs_file *file,struct kernel_vfs_path **resolved_owner,bool inode_guarded)
{
    if (!path || !file || file->path || file->private_data ||
        file->state != VFS_FILE_STATE_EMPTY) return -KERNEL_EINVAL;
    if ((path->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFSOCK)
        return -KERNEL_ENXIO;
    int result = resolved_owner ? 0 : kernel_vfs_path_acquire(path);
    if (result) return result;
    struct kernel_vfs_mount *mount = path->file.mount;
    struct kernel_vfs_instance *instance = mount->private_data;
    if (instance->ops->owns_dentry_names) {
        struct kernel_vfs_node *node = path->file.private_data;
        result = instance->quiescing ? -KERNEL_EIO :
            instance->ops->error ? instance->ops->error(instance) : 0;
        if (!result) result = kernel_vfs_node_acquire(node);
        if (!result) {
            result = vfs_open_owned_node(mount, node, file, !path->transient,inode_guarded);
            if (result && kernel_vfs_node_release(&node)) __builtin_trap();
        }
    } else {
        result = vfs_open_inode_raw(mount, kernel_vfs_path_inode(path), path->file.mode, file);
    }
    if (result) {
        if (!resolved_owner) (void)kernel_vfs_path_release(&path);
    } else {
        file->path=path;
        if (resolved_owner) *resolved_owner=NULL;
    }
    return result;
}

static int path_open_checked(struct kernel_vfs_path **owner,
    struct kernel_vfs_file *file,const struct kernel_vfs_open_request *request)
{
    struct kernel_vfs_path *path=*owner;
    struct kernel_vfs_node *node=path->file.private_data;
    const struct kernel_vfs_backend *ops=node->instance->ops;
#if BOAROS_MAX_CPUS == 1
    if ((path->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG && !path->transient &&
        request->access && !(request->flags & KERNEL_VFS_OPEN_NOATIME) &&
        ops->owns_dentry_names && ops->access_cached && !ops->permission && !ops->prepare_access) {
        const struct kernel_credentials *cred = kernel_credentials_current();
        KERNEL_IRQ_SCOPE(irq);
        /* The owned path and an idle inode let permission and open counts
         * be committed together on the only processor. */
        bool writable = !(request->access & KERNEL_VFS_MAY_WRITE) ||
            (!kernel_vfs_mount_is_readonly(path->file.mount) &&
             !(kernel_vfs_node_attributes(node) & KERNEL_VFS_INODE_PROTECTED));
        if (writable && !kernel_rwlock_busy_locked(&node->io_lock, 1) &&
            ops->access_cached(node, cred, request->access))
            return path_open_locked(path, file, owner, true);
    }
#endif
    KERNEL_LOCK_SCOPE(inode);
    if ((path->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
        ops->owns_dentry_names && !ops->permission && !ops->prepare_access) {
        /* The open already needs this writer for its new inode lease.
         * Reuse it for the permission snapshot. Non-owner ACL lookup may
         * read metadata, so leave it on the ordinary inode reader path. */
        kernel_vfs_node_lock(node,&inode,1);
        if (ops->acl_permission && (node->mode&0070U) &&
            kernel_credentials_current()->fsuid!=node->uid)
            kernel_lock_scope_release(&inode);
    }
    bool inode_guarded=inode.lock!=NULL;
    int result=path_permission(path,request->access,inode_guarded);
    if (!result && (request->access&2U) && !(request->flags&KERNEL_VFS_OPEN_APPEND) &&
        !kernel_vfs_file_noappend_allowed(&path->file)) result=-KERNEL_EPERM;
    if (!result && (request->flags&KERNEL_VFS_OPEN_NOATIME) &&
        !file_noatime_allowed(&path->file,inode_guarded)) result=-KERNEL_EPERM;
    if (!result && ops->prepare_access)
        result=ops->prepare_access(path,request->access);
    return result ? result : path_open_locked(path,file,owner,inode_guarded);
}

int kernel_vfs_path_open(struct kernel_vfs_path *path,struct kernel_vfs_file *file)
{
    KERNEL_SERVICE_SCOPE_IF(service,path && kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if (!path || !path->file.mount || !path->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_NAMESPACE_SCOPE(guard);
    namespace_node_lock(path->file.private_data,&guard,0);
    return path_open_locked(path,file,NULL,false);
}

int kernel_vfs_fanotify_open(struct kernel_vfs_path **owner, bool take_path,
                            struct kernel_vfs_file *file, uint8_t *vfs_closed)
{
    /* A queued path already owns this dentry and node. Complete the
     * sleepable qualifications before taking the new file's references. */
    struct kernel_vfs_path *path = *owner;
    struct kernel_vfs_node *node = path->file.private_data;
    struct kernel_vfs_mount *mount = path->file.mount;
    struct kernel_vfs_instance *instance = node->instance;
#if BOAROS_MAX_CPUS == 1
    if (take_path && !path->transient && (path->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG &&
        instance->ops->owns_dentry_names && instance->ops->access_cached) {
        KERNEL_IRQ_SCOPE(irq);
        if (!kernel_rwlock_busy_locked(&instance->namespace_lock.lock, 1) &&
            !kernel_rwlock_busy_locked(&node->io_lock, 1)) {
            int error = path_open_locked(path, file, owner, true);
            if (!error) {
                file->notify_suppressed = 1;
                *vfs_closed = 0;
                clear_mount_expiry(mount);
            }
            return error;
        }
    }
#endif
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(mount));
    VFS_NAMESPACE_SCOPE(namespace_guard);
    namespace_node_lock(node, &namespace_guard, 0);
    if (instance->quiescing) return -KERNEL_EIO;
    int result = instance->ops->error ? instance->ops->error(instance) : 0;
    if (result) return result;
    KERNEL_LOCK_SCOPE(inode_guard);
    kernel_vfs_node_lock(node, &inode_guard, 1);
    if (__atomic_load_n(&node->open_files, __ATOMIC_RELAXED) == UINT32_MAX ||
        __atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) == UINT32_MAX)
        return -KERNEL_EOVERFLOW;
    if (!take_path) {
        result = kernel_vfs_path_acquire(path);
        if (result) return result;
    }
    result = kernel_vfs_node_acquire(node);
    if (result) {
        if (!take_path) (void)kernel_vfs_path_release(&path);
        return result;
    }
    result = vfs_open_owned_node(mount, node, file, true, true);
    if (result) {
        if (kernel_vfs_node_release(&node)) __builtin_trap();
        if (!take_path) (void)kernel_vfs_path_release(&path);
        return result;
    }
    file->path = path;
    file->notify_suppressed = 1;
    *vfs_closed = 0;
    if (take_path) {
        *owner = NULL;
        clear_mount_expiry(mount);
    }
    return 0;
}

static int path_open_executable_locked(struct kernel_vfs_path *path,struct kernel_vfs_file *file,unsigned access)
{
    uint32_t type=path->file.mode & KERNEL_VFS_S_IFMT;
    if (type==KERNEL_VFS_S_IFLNK) return -KERNEL_ELOOP;
    if (type!=KERNEL_VFS_S_IFREG || path->file.mount->noexec) return -KERNEL_EACCES;
    int result=kernel_vfs_path_permission(path,access|KERNEL_VFS_MAY_EXEC);
    const struct kernel_vfs_backend *ops=((struct kernel_vfs_node *)path->file.private_data)->instance->ops;
    if (!result && ops->prepare_access)
        result=ops->prepare_access(path,access|KERNEL_VFS_MAY_EXEC);
    return result ? result : path_open_locked(path,file,NULL,false);
}

int kernel_vfs_path_open_executable(struct kernel_vfs_path *path,struct kernel_vfs_file *file)
{
    if (!path || !path->references || !path->file.mount || !path->file.mount->private_data ||
        !file || file->state || file->private_data || file->path) return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(path->file.mount));
    int result;
    {
        VFS_NAMESPACE_SCOPE(guard);namespace_node_lock(path->file.private_data,&guard,0);
        result=((struct kernel_vfs_instance *)path->file.mount->private_data)->quiescing ? -KERNEL_EIO :
            path_open_executable_locked(path,file,0);
    }
    return finish_executable_open(file,result);
}

static int create_at_parent(struct kernel_vfs_path **owner,const char *name,uint32_t mode,
    struct kernel_vfs_file *file,struct kernel_vfs_path **path_owner,uint32_t umask,uint32_t miss,
    struct vfs_path_walk *walk)
{
    struct kernel_vfs_path *parent=*owner;
    struct kernel_vfs_mount *mount=parent->file.mount;
    struct kernel_vfs_instance *instance=mount->private_data;
    if (kernel_vfs_mount_is_readonly(mount) || !instance->ops->create) return -KERNEL_EROFS;
    if (((struct kernel_vfs_node *)parent->file.private_data)->unlinked) return -KERNEL_ENOENT;
    int result=directory_mutation_allowed(parent,NULL);if (result) return result;
    struct kernel_vfs_dentry *entry=NULL;
    size_t name_length=strlen(name);
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(instance->heap,1,sizeof(*entry)+name_length+1,(void **)&entry);
    if (allocation) return allocation==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    entry->heap=instance->heap;entry->references=1;entry->parent=parent->dentry;
    if (dentry_acquire(entry->parent)) __builtin_trap();
    entry->name=entry->initial_name;memcpy(entry->name,name,name_length+1);
    struct kernel_vfs_file *created=file ? file : &entry->file;
    result=vfs_create_raw(mount,parent->file.private_data,name,mode,created,umask);
    if (result) {dentry_release(&entry->parent);kernel_heap_release(entry->heap,entry);return result;}
    notify_child(parent,name,VFS_NOTIFY_CREATE |
        (((mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)?VFS_NOTIFY_ISDIR:0),created,NULL);
    if (file) {
        struct kernel_vfs_node *node=file->private_data;
        entry->file=*file;__atomic_fetch_add(&node->open_files,1U,__ATOMIC_ACQ_REL);
        if (kernel_vfs_node_acquire(node)) __builtin_trap();
        __atomic_fetch_add(&instance->external_files,1,__ATOMIC_RELAXED);
    } else if (entry->file.location_owner) mount_put(mount);
    entry->file.mount=&instance->backend_mount;entry->file.location_owner=0;
    struct created_location created_location={.mount=mount};
    result=register_path(&entry,name_length,miss,&created_location);
    if (!result) {
        if (!created_location.path)
            result=path_wrap_new(mount,&entry,&created_location.path,false,NULL);
        if (!result) {
            if (file) file->path=created_location.path;
            else *path_owner=created_location.path;
        }
    }
    /* The inode, name and notification are published and the caller owns
     * the parent. Evicting unrelated entries may close files and block. */
    kernel_vfs_namespace_guard_release(&walk->guard);
    if (created_location.trim) dentry_cache_trim(instance,instance->dentry_cache_limit);
    if (entry)
        dentry_release(&entry);
    if (result && file && kernel_vfs_close(file)) __builtin_trap();
    return result;
}

static int open_existing_path(struct kernel_vfs_path **owner, struct kernel_vfs_file *file,
    const struct kernel_vfs_open_request *request)
{
    struct kernel_vfs_path *path = *owner;
    unsigned type = path->file.mode & KERNEL_VFS_S_IFMT;
    unsigned flags = request->flags;
    if ((flags & KERNEL_VFS_OPEN_CREATE) && type == KERNEL_VFS_S_IFDIR) return -KERNEL_EISDIR;
    if ((flags & KERNEL_VFS_OPEN_REGULAR) && type != KERNEL_VFS_S_IFREG) return -KERNEL_EFTYPE;
    if ((flags & KERNEL_VFS_OPEN_DIRECTORY) && type != KERNEL_VFS_S_IFDIR) return -KERNEL_ENOTDIR;
    if (flags & KERNEL_VFS_OPEN_PATH_ONLY) {
        file->path = path;
        file->mount = path->file.mount;
        file->mode = path->file.mode;
        *owner = NULL;
        return 0;
    }
    if (type == KERNEL_VFS_S_IFLNK) return -KERNEL_ELOOP;
    if ((request->access & KERNEL_VFS_MAY_WRITE) && type == KERNEL_VFS_S_IFDIR) return -KERNEL_EISDIR;
    if (flags & KERNEL_VFS_OPEN_EXECUTABLE) return path_open_executable_locked(path,file,request->access);
    if (path->file.mount->nodev && (type == KERNEL_VFS_S_IFCHR || type == KERNEL_VFS_S_IFBLK))
        return -KERNEL_EACCES;
    return path_open_checked(owner, file, request);
}

int kernel_vfs_open_resolved(struct kernel_vfs_path *path, struct kernel_vfs_file *file,
    const struct kernel_vfs_open_request *request)
{
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(path->file.mount));
    int result = kernel_vfs_path_acquire(path);
    if (result) return result;
    struct kernel_vfs_path *owner __attribute__((cleanup(release_path_pin))) = path;
    if (((struct kernel_vfs_instance *)path->file.mount->private_data)->quiescing) return -KERNEL_EIO;
    result = open_existing_path(&owner, file, request);
    return result;
}

int kernel_vfs_open_at(struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *path,
                       const struct kernel_vfs_open_request *request,
                       struct kernel_vfs_file *file, struct kernel_vfs_open_result *opened)
{
    if (opened) *opened=(struct kernel_vfs_open_result){0};
    if (!start || !root || !path || !request || !file || file->state || file->private_data || file->path ||
        !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    size_t length=request->path_length ? request->path_length : strlen(path);
    unsigned flags=request->flags;
    int temporary=!!(flags & KERNEL_VFS_OPEN_TMPFILE);
    int create=!!(flags & KERNEL_VFS_OPEN_CREATE);
    int exclusive=create && (flags & KERNEL_VFS_OPEN_EXCLUSIVE);
    int follow=!!(flags & KERNEL_VFS_OPEN_FOLLOW);
    int result;
    {
        VFS_PATH_WALK(walk,start,root);
        struct kernel_vfs_path create_parent;
        walk.create_parent=create ? &create_parent : NULL;
        walk.missing_observed=UINT32_MAX;
        walk.final_write=create || temporary;
        walk.resolve=request->resolve;
        walk.cached_prefix=!request->resolve;
        if (opened) walk.pathless_link=&opened->pathless_link;
        struct kernel_vfs_path *resolved=NULL;
        char missing[256];
        missing[0]=0;
        result=resolve_object(start,root,path,length,follow,create,1,
            create?VFS_TRAILING_CREATE:VFS_TRAILING_FOLLOW,&resolved,missing,&walk);
        if (result) goto Complete;
        if (((struct kernel_vfs_instance *)resolved->file.mount->private_data)->quiescing)
            result=-KERNEL_EIO;
        else if (temporary) {
            struct kernel_vfs_instance *instance=resolved->file.mount->private_data;
            if ((resolved->file.mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFDIR) result=-KERNEL_ENOTDIR;
            else if (kernel_vfs_mount_is_readonly(resolved->file.mount)) result=-KERNEL_EROFS;
            else if ((result=directory_mutation_allowed(resolved,NULL))) {}
            else if (!instance->ops->tmpfile) result=-KERNEL_EOPNOTSUPP;
            else {
                result=instance->ops->tmpfile(resolved->file.mount,kernel_vfs_path_inode(resolved),
                    KERNEL_VFS_S_IFREG|(request->mode&07777U),file,request->umask);
                if (!result) {
                    struct kernel_vfs_node *node=file->private_data;
                    node->unlinked=1;
                    node->tmpfile_linkable=!(flags & KERNEL_VFS_OPEN_EXCLUSIVE);
                    char name[22];size_t pos=sizeof(name)-1;name[pos]=0;
                    uint64_t inode=node->inode;
                    do { name[--pos]=(char)('0'+inode%10);inode/=10; } while (inode);
                    name[--pos]='#';
                    result=attach_unnamed_path_at(file,name+pos,resolved->dentry);
                    if (!result) result=sync_directory_change(&walk,resolved->file.mount);
                    if (result && kernel_vfs_close(file)) __builtin_trap();
                    if (!result && opened) opened->created=1;
                }
            }
        }
        else if (!missing[0]) {
            if (create && path[length-1U]=='/') result=-KERNEL_EISDIR;
            else if (exclusive) result=-KERNEL_EEXIST;
            else result=open_existing_path(&resolved,file,request);
        } else {
            if (path[length-1U]=='/') result=-KERNEL_EISDIR;
            else {
                result=create_at_parent(&resolved,missing,
                    KERNEL_VFS_S_IFREG|(request->mode&07777U),file,NULL,request->umask,
                    walk.missing_observed,&walk);
                if (!result) {
                    result=sync_directory_change(&walk,resolved->file.mount);
                    if (result && kernel_vfs_close(file)) __builtin_trap();
                }
                if (!result && opened) opened->created=1;
            }
        }
        if (resolved && kernel_vfs_path_release(&resolved)) __builtin_trap();
Complete:;
    }
    /* 路径资格在此结束，再取得可执行文件的写入排斥资格。 */
    return flags & KERNEL_VFS_OPEN_EXECUTABLE ? finish_executable_open(file,result) : result;
}

int kernel_vfs_acct_open(struct kernel_vfs_path *cwd, struct kernel_vfs_path *root,
                         const char *path, struct kernel_vfs_file *file)
{
    struct kernel_vfs_open_request request = {
        .flags = KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_APPEND,
        .access = KERNEL_VFS_MAY_WRITE,
    };
    int error = kernel_vfs_open_at(cwd, root, path, &request, file, NULL);
    if (error) return error;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if ((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) error = -KERNEL_EACCES;
    else if (!node->memory && !node->instance->page_cache && !node->instance->ops->copy_up)
        error = -KERNEL_EINVAL;
    else error = kernel_vfs_file_acquire_write(file);
    if (!error) error = kernel_vfs_lease_open(file, 1 /* O_WRONLY */, 0);
    if (error) (void)kernel_vfs_close(file);
    return error;
}

int kernel_vfs_acct_publish(struct kernel_vfs_file *file)
{
    struct kernel_vfs_mount *mount = file->mount;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    KERNEL_LOCK_SCOPE(topology);
    mount_topology_lock(&topology);
    if (!propagation_active(mount)) return -KERNEL_ENOENT;
    if (node->instance->quiescing) return -KERNEL_EIO;
    /* The candidate's regular mount ownership spans the lease wait.
     * Publication holds accounting_lock, which makes the tree owner
     * responsible for closing the pathless handle before disconnecting. */
    if (file->path && kernel_vfs_path_release(&file->path)) __builtin_trap();
    if (file->location_owner) {
        file->location_owner = 0;
        (void)mount_put(mount);
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        if (node->instance->accounting_files == UINT32_MAX) __builtin_trap();
        node->instance->accounting_files++;
        file->accounting = 1U;
    }
    return 0;
}

int kernel_vfs_reopen_link(struct kernel_vfs_path *resolved, struct kernel_heap *heap,
    uint32_t flags, struct kernel_open_file_description **owner)
{
    if (!resolved || !resolved->references || !heap || !owner || *owner)
        return -KERNEL_EINVAL;
    COST_SCOPE(fallback_cost, PATH_FALLBACK_TICKS);
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(resolved->file.mount));
    struct kernel_vfs_instance *instance = resolved->file.mount->private_data;
    return (resolved->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFLNK &&
             instance->ops->reopen_link
        ? instance->ops->reopen_link(resolved->file.private_data, heap,
                                     flags, owner)
        : -KERNEL_ENOTSUP;
}

static int mount_root_path(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_path **root)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    return kernel_vfs_path_root(mount,
               ((struct kernel_vfs_instance *)mount->private_data)->heap, root);
}

static int vfs_open_resolved(struct kernel_vfs_mount *mount,
                             const char *path,
                             struct kernel_vfs_file *file,
                             unsigned flags)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    const struct kernel_vfs_open_request request={.flags=flags};
    result = kernel_vfs_open_at(root, root, path, &request, file, NULL);
    (void)kernel_vfs_path_release(&root);
    return result;
}

int kernel_vfs_open(struct kernel_vfs_mount *mount,
                    const char *path,
                    struct kernel_vfs_file *file)
{
    return vfs_open_resolved(mount, path, file, KERNEL_VFS_OPEN_FOLLOW);
}

int kernel_vfs_open_nofollow(struct kernel_vfs_mount *mount,
                             const char *path,
                             struct kernel_vfs_file *file)
{
    return vfs_open_resolved(mount, path, file, 0);
}

/* Keep the resolved identity alive until namespace mutation has committed. */
static int mutation_path(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root, const char *input,
                          int follow, int missing, int trailing,
                          int follow_trailing, struct kernel_vfs_path **path,
                          char missing_name[256],
                          struct vfs_path_walk *walk)
{
    if (!start || !root || !input) return -KERNEL_EINVAL;
    walk->final_write=1;
    return resolve_object(start, root, input, strlen(input), follow, missing, trailing,
                          follow_trailing, path, missing_name, walk);
}

int kernel_vfs_create_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *input,
                         uint32_t mode, struct kernel_vfs_file *file,uint32_t umask)
{
    const struct kernel_vfs_open_request request={.flags=KERNEL_VFS_OPEN_FOLLOW |
        KERNEL_VFS_OPEN_CREATE | KERNEL_VFS_OPEN_EXCLUSIVE,.mode=mode,.umask=umask};
    return kernel_vfs_open_at(start,root,input,&request,file,NULL);
}

int kernel_vfs_create(struct kernel_vfs_mount *mount, const char *path,
                      uint32_t mode, struct kernel_vfs_file *file)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_create_at(root, root, path, mode, file,0);
    (void)kernel_vfs_path_release(&root);
    return result;
}

static int finish_executable_open(struct kernel_vfs_file *file, int result)
{
    if (result == -KERNEL_EISDIR) {
        return -KERNEL_EACCES;
    }
    if (result != 0) {
        return result;
    }
    if ((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG ||
        (file->mode & (KERNEL_VFS_S_IXUSR |
                       KERNEL_VFS_S_IXGRP |
                       KERNEL_VFS_S_IXOTH)) == 0U) {
        return kernel_vfs_close(file) == 0 ? -KERNEL_EACCES
                                           : -KERNEL_EIO;
    }
    result = kernel_vfs_fanotify_permission(file,
        VFS_NOTIFY_OPEN_EXEC_PERM | VFS_NOTIFY_OPEN_PERM, &file->notify_access_perm);
    if (result) {
        (void)kernel_vfs_close(file);
        return result;
    }
    result=kernel_vfs_lease_open(file,0,0);
    if (result) {
        (void)kernel_vfs_close(file);
        return result;
    }
    struct kernel_vfs_node *node = file->private_data;
    int lease_error = 0;
    {
        KERNEL_LOCK_SCOPE(node_guard);
        kernel_vfs_node_lock(node, &node_guard, 1);
        lease_error=node_dac_permission(node,kernel_credentials_current(),1U);
        if (lease_error) {}
        else if (node->write_openers > 0U) lease_error = -KERNEL_ETXTBSY;
        else if (node->exec_users == UINT32_MAX) lease_error = -KERNEL_EOVERFLOW;
        else {
            node->exec_users++;
            file->exec_lease = 1U;
        }
    }
    if (lease_error) {
        (void)kernel_vfs_close(file);
        return lease_error;
    }
    return 0;
}

int kernel_vfs_open_executable(struct kernel_vfs_mount *mount,
                               const char *path, struct kernel_vfs_file *file)
{
    return vfs_open_resolved(mount,path,file,KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_EXECUTABLE);
}

static int file_enroll_writer(struct kernel_vfs_file *file, struct kernel_vfs_node *node)
{
    if (node->instance != 0 && kernel_vfs_mount_is_readonly(file->mount)) {
        return -KERNEL_EROFS;
    }
    if (node->swap_active || node->exec_users > 0U) {
        return -KERNEL_ETXTBSY;
    }
    if (file->write_lease == 0U) {
        if (node->write_openers == UINT32_MAX) {
            return -KERNEL_EOVERFLOW;
        }
        node->write_openers++;
        {KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
         if (file->mount->write_openers==UINT32_MAX) __builtin_trap();
         file->mount->write_openers++;}
        file->write_lease = 1U;
    }
    return 0;
}

int kernel_vfs_file_acquire_write(struct kernel_vfs_file *file)
{
    if (!file || file->state != VFS_FILE_STATE_LIVE || !file->private_data)
        return -KERNEL_EINVAL;
    struct kernel_vfs_node *node = file->private_data;
#if BOAROS_MAX_CPUS == 1
    if ((file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG) {
        struct kernel_vfs_instance *instance = file->mount->private_data;
        KERNEL_IRQ_SCOPE(irq);
        if (!kernel_rwlock_busy_locked(&instance->reconfiguration, 0) &&
            !kernel_rwlock_busy_locked(&node->io_lock, 1))
            return file_enroll_writer(file, node);
    }
#endif
    VFS_MUTATION_SCOPE(mutation,file->mount);
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    return file_enroll_writer(file, node);
}

int kernel_vfs_bmap(struct kernel_vfs_file *file,int32_t *block)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    uint32_t index=*block;
    *block=0;
    if(!node || !node->instance || !node->instance->ops->bmap)return -KERNEL_EINVAL;
    uint64_t physical=0;
    uint64_t offset=(uint64_t)index*node->instance->writeback_block_size;
    int error=kernel_page_cache_writeback_range(node->instance->page_cache,node,
        offset,offset+node->instance->writeback_block_size);
    if(error)return error;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,0);
    if((uint64_t)index*node->instance->writeback_block_size>=node->size)return 0;
    error=node->instance->ops->bmap(node,index,&physical);
    if(error)return error;
    if(physical>INT32_MAX)return -KERNEL_ERANGE;
    *block=physical;
    return 0;
}

void *kernel_vfs_swap_identity(struct kernel_vfs_path *path)
{return path->file.private_data;}

/* The retained writer pins the mount and prevents a read-only remount.
 * Reject existing writers before freezing the layout: even an old writable
 * mapping can otherwise overwrite a slot after the page table is revoked. */
int kernel_vfs_swap_pin(struct kernel_vfs_path *path,struct kernel_vfs_file *file,
                        struct kernel_block_device **device,uint64_t **map)
{
    struct kernel_vfs_node *node=path->file.private_data;
    const struct kernel_vfs_backend *ops=node->instance->ops;
    if(!ops->swap_map || !ops->block_device)return -KERNEL_EINVAL;
    int error=kernel_vfs_path_permission(path,KERNEL_VFS_MAY_READ|KERNEL_VFS_MAY_WRITE);
    if(error)return error;
    error=kernel_vfs_path_open(path,file);
    if(error)return error;
    error=kernel_vfs_file_acquire_write(file);
    if(error==-KERNEL_ETXTBSY)error=-KERNEL_EBUSY;
    if(!error) {
        KERNEL_LOCK_SCOPE(operation);
        kernel_vfs_file_write_lock(file,&operation);
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,1);
        if(node->write_openers!=1 || node->unlinked || node->swap_active ||
           node->shared_write_bytes || kernel_file_mapping_has_mappings(node))error=-KERNEL_EBUSY;
        else if(node->size<2*BOAROS_PAGE_SIZE || node->size/BOAROS_PAGE_SIZE>UINT32_MAX)
            error=-KERNEL_EINVAL;
        else {
            file->size=node->size;
            node->swap_active=true;
        }
    }
    if(error) {
        kernel_vfs_close(file);
        return error;
    }
    uint64_t observed=0;
    error=kernel_vfs_sync(file,0,&observed);
    uint32_t pages=file->size/BOAROS_PAGE_SIZE;
    if(!error && kernel_heap_allocate(node->instance->heap,(size_t)pages*sizeof(**map),(void **)map))
        error=-KERNEL_ENOMEM;
    if(!error) {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,1);
        kernel_page_cache_invalidate_range(node->instance->page_cache,node,0,UINT64_MAX);
        error=ops->swap_map(node,*map,pages);
        if(error)kernel_heap_release(node->instance->heap,*map);
        else *device=ops->block_device(node->instance);
    }
    if(error)kernel_vfs_swap_unpin(file);
    return error;
}

void kernel_vfs_swap_unpin(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=file->private_data;
    {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,1);
        node->swap_active=false;
    }
    kernel_vfs_close(file);
}

/* Kernel-side writes can operate on a borrowed read handle rather than an
 * OFD already opened for writing. Reuse the same writer lifetime while the
 * data path lends only its existing write-operation qualification to CPU0. */
struct temporary_writer { struct kernel_vfs_file *file; };
static int temporary_writer_begin(struct kernel_vfs_file *file, struct temporary_writer *owner)
{
    if (file->write_lease) return 0;
    int result=kernel_vfs_file_acquire_write(file);
    if (!result) owner->file=file;
    return result;
}
static void temporary_writer_end(struct temporary_writer *owner)
{
    if (!owner->file) return;
    struct kernel_vfs_file *file=owner->file;
    VFS_MUTATION_SCOPE(mutation,file->mount);
    struct kernel_vfs_node *node=file->private_data;
    KERNEL_LOCK_SCOPE(io);kernel_vfs_node_lock(node,&io,1);
    if (!file->write_lease || !node->write_openers) __builtin_trap();
    node->write_openers--;
    {KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);if (!file->mount->write_openers) __builtin_trap();file->mount->write_openers--;}
    file->write_lease=0;
}
#define VFS_TEMPORARY_WRITER(name, file) \
    struct temporary_writer name __attribute__((cleanup(temporary_writer_end)))={0}; \
    do { int error=temporary_writer_begin(file,&name); if (error) return error; } while (0)

int kernel_vfs_pread(struct kernel_vfs_file *file,
                     uint64_t offset,
                     void *buffer,
                     size_t size,
                     size_t *bytes_read, struct kernel_vfs_read_options *options)
{
    if (file == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0 || bytes_read == 0 ||
        (buffer == 0 && size != 0U)) {
        return -KERNEL_EINVAL;
    }
    const struct kernel_vfs_file *backing=kernel_vfs_data_file(file);
    if (backing!=file) {
        struct kernel_vfs_file selected=*backing;
        return kernel_vfs_pread(&selected,offset,buffer,size,bytes_read,options);
    }
    struct kernel_vfs_node *node = file->private_data;
    struct kernel_page_cache *cache = node->instance->page_cache;
    *bytes_read = 0;
    if (options) options->cache_miss=0;
    if (offset > INT64_MAX) return -KERNEL_EOVERFLOW;
    if (node->memory || node->hugetlb) {
        KERNEL_LOCK_SCOPE(node_guard);
        kernel_vfs_node_lock(node, &node_guard, 0);
        return node->instance->ops->pread(node, offset, buffer, size, bytes_read);
    }
    struct kernel_page_cache_read_page single, *pages = &single;
    size_t capacity = 1;
    int result = 0, done = 0;
    while (*bytes_read < size && !done) {
        /* Sizing only plans the batch; the page cache checks current EOF again. */
        uint64_t end=kernel_vfs_node_size(node);
        if (offset>=end) break;
        size_t start = offset & BOAROS_PAGE_MASK;
        size_t window = BOAROS_PAGE_SIZE * KERNEL_PAGE_CACHE_READ_BATCH_MAX - start;
        if (window > size - *bytes_read) window = size - *bytes_read;
        if (window > end - offset) window = end - offset;
        size_t count = (start + window + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
        if (count > capacity) {
            struct kernel_page_cache_read_page *larger;
            if (kernel_heap_allocate(node->instance->heap, count * sizeof(*pages), (void **)&larger)) {
                result = -KERNEL_ENOMEM;
                break;
            }
            if (pages != &single) kernel_heap_release(node->instance->heap, pages);
            pages = larger;
            capacity = count;
        }
        if (kernel_page_cache_get_batch(cache, file, offset >> BOAROS_PAGE_SHIFT, pages, count, options && options->no_reuse) ==
            KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT) __builtin_trap();
        int error = 0;
        for (size_t i = 0; i < count; i++) {
            if (pages[i].status == KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE) { done=1; break; }
            if (pages[i].status) {
                error = pages[i].status == KERNEL_PAGE_CACHE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
                break;
            }
            size_t valid = pages[i].valid_bytes;
            if (valid <= start) { done=1; break; }
            const unsigned char *page=kernel_page_cache_read_data(&pages[i]);
            size_t copied = valid - start;
            if (copied > size - *bytes_read) copied = size - *bytes_read;
            memcpy((unsigned char *)buffer + *bytes_read, page + start, copied);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            if (copied && options && pages[i].cache_miss) options->cache_miss=1;
#endif
            *bytes_read += copied; offset += copied; start = 0;
        }
        kernel_page_cache_put_batch(cache, pages, count);
        if (error) { result = error; break; }
    }
    if (pages != &single) kernel_heap_release(node->instance->heap, pages);
    return result;
}

static void apply_truncated_size(struct kernel_vfs_node *node,
                                 struct kernel_vfs_file *file, uint64_t size)
{
    uint64_t old_size = node->size;
    __atomic_store_n(&node->size,size,__ATOMIC_RELEASE);
    file->size = size;
    if (size < old_size && !node->memory && !node->hugetlb) {
        kernel_file_mapping_notify(node, size);
    }
    if (size < old_size && node->instance->page_cache)
        kernel_page_cache_truncate(node->instance->page_cache, node, size);
}

#if ARCH_UACCESS_NATIVE
struct resident_write {
    struct kernel_mm *mm;
    uint64_t user;
#if BOAROS_MAX_CPUS > 1
    const unsigned char *pages[2];
#endif
};

#if BOAROS_MAX_CPUS > 1
/* Page preparation can sleep with the object index held. Retain physical
 * pages, never user pins or an address-space lock, across that operation. */
static void release_resident_write(struct resident_write *span,struct kernel_heap *heap)
{
    for (unsigned i=0;i<2 && span->pages[i];i++) {
        uint64_t address;
        if (!heap->physical_address(span->pages[i],&address) ||
            physical_page_release(heap->page_allocator,address)) __builtin_trap();
    }
}

static bool retain_resident_write(struct resident_write *span,struct kernel_heap *heap,size_t length)
{
    if (span->mm->allocator!=heap->page_allocator || kernel_user_range_check(span->user,length))
        return false;
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active() || span->user >> 56) return false;
#endif
    span->pages[0]=kernel_mm_retain_ready_read_page(span->mm,span->user);
    if (!span->pages[0]) return false;
    size_t first=BOAROS_PAGE_SIZE-(span->user&BOAROS_PAGE_MASK);
    if (length<=first) return true;
    span->pages[1]=kernel_mm_retain_ready_read_page(span->mm,span->user+first);
    if (span->pages[1]) return true;
    release_resident_write(span,heap);
    return false;
}
#endif

static int copy_resident_write(void *context,void *target,uint64_t physical,size_t length)
{
    struct resident_write *span=context;
#if BOAROS_MAX_CPUS > 1
    (void)physical;
    size_t start=span->user&BOAROS_PAGE_MASK;
    size_t first=BOAROS_PAGE_SIZE-start;
    if (first>length) first=length;
    memmove(target,span->pages[0]+start,first);
    if (first<length) memmove((unsigned char *)target+first,span->pages[1],length-first);
    return 1;
#else
    return memory_file_copy_ready(span->mm,span->user,target,physical,length,KERNEL_MM_READ);
#endif
}
#endif

static __attribute__((noinline)) int memory_write_source(struct kernel_vfs_node *node,uint64_t offset,
    struct kernel_vfs_write_source *source,size_t size,size_t *written,struct kernel_lock_guard *io)
{
    struct physical_page_allocator *allocator=node->instance->heap->page_allocator;
    *written=0;
    struct kernel_vfs_write_view view={0};
    while (*written<size) {
        size_t start=offset&BOAROS_PAGE_MASK;
        size_t count=BOAROS_PAGE_SIZE-start;
        if (count>size-*written) count=size-*written;
        /* The initial writer also covers the first page preparation.
         * Subsequent pages reacquire it after returning the previous page. */
        if (!io->lock) kernel_vfs_node_lock(node,io,1);
        if ((node->file_seals&KERNEL_SEAL_GROW) &&
            (offset>node->size || count>node->size-offset)) return -KERNEL_EPERM;
        uint64_t address,index=offset>>BOAROS_PAGE_SHIFT; int created;
        enum kernel_memory_object_status status;
#if ARCH_UACCESS_NATIVE
        struct resident_write span={.mm=source->mm};
        if (span.mm && !source->direct &&
            kernel_uaccess_iov_contiguous(&source->user,count,&span.user)==count
#if BOAROS_MAX_CPUS > 1
            && retain_resident_write(&span,node->instance->heap,count)
#endif
            ) {
            struct kernel_memory_page_write write={start,count,copy_resident_write,&span,0};
            status=kernel_memory_object_prepare_write(node->memory,index,&address,&write);
#if BOAROS_MAX_CPUS > 1
            release_resident_write(&span,node->instance->heap);
#endif
            if (!status && write.copied) {
                kernel_vfs_write_source_advance(source,count);
                COST_ADD(COPY_FROM_USER,count);
                COST_IO_ADD(3,count);
                offset+=count; *written+=count;
                node->instance->ops->memory_written(node,offset);
                kernel_lock_release(io);
                continue;
            }
        } else
#endif
            status=kernel_memory_object_prepare_page(node->memory,index,&address,&created);
        if (status==KERNEL_MEMORY_OBJECT_NO_SPACE) return -KERNEL_ENOSPC;
        if (status==KERNEL_MEMORY_OBJECT_NO_MEMORY) return -KERNEL_ENOMEM;
        if (status) __builtin_trap();
        void *page;
        if (physical_page_map_owned(allocator,address,&page)) __builtin_trap();
        unsigned char *target=(unsigned char *)page+start;
        kernel_lock_release(io);
        if (!kernel_vfs_write_source_prepare(source,count,&view)) {
            kernel_memory_object_finish_page(node->memory,index,address,0);
            return source->staging_error;
        }
        count=view.size;
        kernel_vfs_node_lock(node,io,1);
        kernel_vfs_write_source_copy_view(source,target,&view);
        physical_page_mark_memory_dirty(allocator,address);
        node->instance->ops->memory_written(node,offset+count);
        kernel_lock_release(io);
        kernel_vfs_write_source_finish(source,&view);
        kernel_memory_object_finish_page(node->memory,index,address,1);
        if (physical_page_release(allocator,address)) __builtin_trap();
        offset+=count; *written+=count;
    }
    return 0;
}

#if defined(__riscv) || defined(__loongarch__)
int kernel_vfs_write_source_prepare_secret(struct kernel_vfs_write_source *source,uint64_t address,
    struct kernel_vfs_write_view *view)
{
    if (source->direct || !kernel_mm_local_secret_address(source->mm,address)) return 0;
    if (kernel_task_io_buffer_acquire(&view->staging,source->mm->allocator)) {
        source->staging_error = -KERNEL_ENOMEM;
        return 0;
    }
    /* The buffered write imports just its admitted fragment. The task
     * buffer owner also erases it if forced exit interrupts the operation. */
    view->staging.wipe_bytes = (uint32_t)view->first;
    size_t imported = 0;
    source->access = kernel_copy_from_user(source->mm,view->staging.data,address,view->first,&imported);
    if (!imported) {
        kernel_task_io_buffer_release(&view->staging);
        return 0;
    }
    view->size = view->first = imported;
    source->data = view->staging.data;
    return 1;
}
#endif

int kernel_vfs_check_write_limit(struct kernel_vfs_size_limit *limit,
    uint64_t offset, size_t *size)
{
    if (!limit || limit->maximum == UINT64_MAX) return 0;
    if (offset >= limit->maximum) {
        limit->exceeded = 1;
        return -KERNEL_EFBIG;
    }
    if (*size > limit->maximum - offset) *size = (size_t)(limit->maximum - offset);
    return 0;
}

size_t kernel_vfs_direct_alignment(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    return node && (node->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
        node->instance->ops->direct_alignment ?
        node->instance->ops->direct_alignment(node) : 0;
}

int kernel_vfs_seek_sparse(struct kernel_vfs_file *file, uint64_t offset, bool seek_hole, uint64_t *position)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(kernel_vfs_data_file(file));
    KERNEL_LOCK_SCOPE(io);
    /* Writeback may publish mappings under the I/O read qualification and
     * then retire dirty entries. Exclude that handoff while querying both. */
    kernel_vfs_node_lock(node, &io, node->instance->ops->seek_sparse != NULL);
    uint64_t size = node->size;
    if (offset >= size) return -KERNEL_ENXIO;
    if (node->memory)
        return kernel_memory_object_seek_sparse(node->memory, offset, size, seek_hole, position);
    if (node->instance->ops->seek_sparse)
        return node->instance->ops->seek_sparse(node, offset, size, seek_hole, position);
    /* The generic rule treats a regular file as data up to its implicit EOF hole. */
    *position = seek_hole ? size : offset;
    return 0;
}

void kernel_vfs_statx_extra(const struct kernel_vfs_file *file, const struct kernel_vfs_path *path,
    struct kernel_vfs_stat *stat, struct kernel_vfs_statx_extra *extra)
{
    /* A bind may expose the same inode as both an ordinary entry and a root. */
    if (!path && file) path = file->path;
    if (path) file = &path->file;
    struct kernel_vfs_mount *mount = file ? file->mount : NULL;
    statx_mount_info(mount,stat,extra);
    if (kernel_vfs_path_is_mount_root(path))
        stat->attributes |= KERNEL_VFS_STATX_ATTR_MOUNT_ROOT;
    if (file && (extra->request & KERNEL_VFS_STATX_DIOALIGN))
        extra->dio_alignment = kernel_vfs_direct_alignment(file);
}

/* No user mapping or pin may be held here: revocation can wait for those
 * pins, including a caller whose buffer maps this same inode. */
static int direct_transfer(struct kernel_vfs_file *file,uint64_t offset,
    void *buffer,size_t size,int writing,size_t *done,
    const struct kernel_lock_guard *operation,uint16_t ioprio)
{
    struct kernel_vfs_node *node=file->private_data;
    struct kernel_page_cache *cache=node->instance->page_cache;
    *done=0;
    if (!operation || !operation->lock) {
        operation=kernel_io_context_current()->locks;
        while (operation && operation->lock!=&node->write_operation.lock)
            operation=operation->previous;
        if (!operation || !operation->write) __builtin_trap();
    }
    KERNEL_LOCK_SCOPE(io); kernel_vfs_node_lock(node,&io,1);
    int error=kernel_file_mapping_prepare(node);
    if (error) return error;
    kernel_file_mapping_close(node);
    kernel_lock_release(&io);
    uint64_t first=offset&~BOAROS_PAGE_MASK;
    uint64_t last=(offset+size+BOAROS_PAGE_MASK)&~BOAROS_PAGE_MASK;
    kernel_file_mapping_invalidate_range(node,first,last);
    error=kernel_page_cache_writeback_range_borrowing(cache,node,first,last,operation,false);
    kernel_vfs_node_lock(node,&io,1);
    if (!error) {
        if (node->instance->ops->direct_io)
            error=node->instance->ops->direct_io(node,offset,buffer,size,writing,done,ioprio);
        else if (writing>0) {
            struct file_write_span span={.offset=offset,.buffer=buffer,.size=size};
            error=node->instance->ops->writeback(node,&span,1,NULL);
            *done=span.written;
        } else if (!writing) error=node->instance->ops->pread(node,offset,buffer,size,done);
        if (writing>0 && *done) {
            kernel_task_account_write(*done);
            if (offset+*done>node->size) {
                __atomic_store_n(&node->size,offset+*done,__ATOMIC_RELEASE);
                file->size=node->size;
            }
        }
        /* Even an error may have changed media. No clean cached preimage may
         * survive and later hide a device-completed prefix. */
        kernel_page_cache_invalidate_range(cache,node,first,last);
    }
    kernel_file_mapping_open(node);
    return error;
}

int kernel_vfs_direct_pread_ioprio(struct kernel_vfs_file *file,uint64_t offset,
    void *buffer,size_t size,size_t *done,uint16_t ioprio)
{
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(file->mount));
    *done=0;
    size_t align=kernel_vfs_direct_alignment(file);
    if (!align || offset>INT64_MAX || size>INT64_MAX-offset) return -KERNEL_EINVAL;
    if (!size) return 0;
    KERNEL_LOCK_SCOPE(operation); kernel_vfs_file_write_lock(file,&operation);
    if (offset>=kernel_vfs_node_size(file->private_data)) return 0;
    if (offset%align || size%align) return -KERNEL_EINVAL;
    return direct_transfer(file,offset,buffer,size,0,done,&operation,ioprio);
}

int kernel_vfs_direct_pread(struct kernel_vfs_file *file,uint64_t offset,
    void *buffer,size_t size,size_t *done)
{
    return kernel_vfs_direct_pread_ioprio(file,offset,buffer,size,done,0);
}

static __attribute__((noinline)) int direct_write_source(struct kernel_vfs_file *file,uint64_t offset,
    struct kernel_vfs_write_source *source,size_t size,size_t *written)
{
    struct kernel_vfs_node *node=file->private_data;
    size_t alignment=kernel_vfs_direct_alignment(file);
    if (!alignment || offset%alignment || size%alignment) return -KERNEL_EINVAL;
    if (source->pinned) {
        if (source->cached_offset % alignment || BOAROS_PAGE_SIZE % alignment)
            return -KERNEL_EINVAL;
        while (*written < size) {
            size_t bytes = BOAROS_PAGE_SIZE - source->cached_offset;
            if (bytes > size - *written) bytes = size - *written;
            size_t done = 0;
            int error = direct_transfer(file, offset + *written,
                (unsigned char *)source->pinned->page + source->cached_offset,
                bytes, 1, &done, source->operation,0);
            *written += done;
            if (error || done != bytes) return error;
            source->pinned++;
            source->cached_offset = 0;
        }
        return 0;
    }
    /* Kernel/pipe/loop owners already lend stable bytes through synchronous
     * completion. Only faultable user mappings need the bounded staging copy. */
    if (!source->mm)
        return direct_transfer(file,offset,(void *)source->data,size,1,written,source->operation,0);
    size_t remaining=size;
    struct kernel_uaccess_iov_cursor check=source->user;
    while (source->mm && remaining) {
        uint64_t address;size_t n=kernel_uaccess_iov_span(&check,remaining,&address);
        if (!n || address%alignment || n%alignment) return -KERNEL_EINVAL;
        check.offset+=n;remaining-=n;
    }
    unsigned char *staging;
    if (kernel_heap_allocate(node->instance->heap,BOAROS_PAGE_SIZE,(void **)&staging)) return -KERNEL_ENOMEM;
    int error=0;
    while (*written<size) {
        size_t n=size-*written,copied=0,done=0;
        if (n>BOAROS_PAGE_SIZE) n=BOAROS_PAGE_SIZE;
        while (copied<n) {
            struct kernel_vfs_write_view view={0};
            if (!kernel_vfs_write_source_prepare(source,n-copied,&view)) break;
            kernel_vfs_write_source_copy_view(source,staging+copied,&view);
            copied+=view.size;
            kernel_vfs_write_source_finish(source,&view);
        }
        copied-=copied%alignment;
        if (copied) error=direct_transfer(file,offset+*written,staging,copied,1,&done,source->operation,0);
        *written+=done;
        if (error || source->access || done<n) break;
    }
    kernel_heap_release(node->instance->heap,staging);
    return error;
}

/* 写入口持有整次请求的rank15；内部来源循环只借用同一个owner。 */
static int vfs_write_source_locked(struct kernel_vfs_file *file,uint64_t offset,uint64_t *append_position,
    struct kernel_vfs_write_source *source,size_t size,
    struct kernel_vfs_size_limit *limit,size_t *bytes_written)
{
    struct kernel_vfs_node *node=file->private_data;
    size_t written = 0U;
    int result;

    *bytes_written=0;
    if (node->hugetlb) return -KERNEL_EINVAL;
    if (node->instance->ops->copy_up) {
        if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
        uint32_t denied=KERNEL_VFS_INODE_IMMUTABLE |
            (append_position ? 0 : KERNEL_VFS_INODE_APPEND);
        if (kernel_vfs_node_attributes(node)&denied) return -KERNEL_EPERM;
        result=node->instance->ops->copy_up(file);
        if (result) return result;
        struct kernel_vfs_file selected=*kernel_vfs_data_file(file);
        selected.notify_suppressed=1;
        KERNEL_LOCK_SCOPE(operation);
        kernel_vfs_file_write_lock(&selected,&operation);
        VFS_TEMPORARY_WRITER(writer,&selected);
        const struct kernel_lock_guard *previous=source->operation;
        source->operation=&operation;
        result=vfs_write_source_locked(&selected,offset,append_position,source,size,limit,bytes_written);
        source->operation=previous;
        if (*bytes_written) kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
        return result;
    }
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if (append_position) *append_position=offset=node->size;
    if ((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) {
        return -KERNEL_EINVAL;
    }
    if (node->instance == 0 || kernel_vfs_mount_is_readonly(file->mount)) {
        return -KERNEL_EROFS;
    }
    /* ext4 checks immutable on every write_iter; shmem keeps the write
     * permission acquired by the OFD. O_APPEND is an open/IOCB property. */
    if (!node->memory && (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_IMMUTABLE)) return -KERNEL_EPERM;
    result = node->instance->ops->error(node->instance);
    if (result) return result;
    if (size == 0U) {
        *bytes_written = 0U;
        return 0;
    }

    /* 追加写的实际EOF已在写操作保护内确定；在时间戳、复制和分配前接纳范围。 */
    result = kernel_vfs_check_write_limit(limit, offset, &size);
    if (result) return result;
    if (offset >= node->max_size) return -KERNEL_EFBIG;
    if (size > node->max_size - offset)
        size = (size_t)(node->max_size - offset);
    if (node->instance->ops->killpriv) {
#if BOAROS_MAX_CPUS > 1
        uint32_t mode=node->mode;
        if (mode&06000U)
            mode=kernel_vfs_write_mode(mode,node->gid);
        result=node->instance->ops->killpriv(node,mode);
#else
        result=node->instance->ops->killpriv(node,kernel_vfs_write_mode(node->mode,node->gid));
#endif
        if (result) return result;
    }
    if (source->mm || source->user_payload) {
        /* 首字节用户fault仍保留修改时间；限额拒绝则没有这项副作用。 */
        result = file->write_lease && node->instance->ops->write_timestamps
            ? node->instance->ops->write_timestamps(node)
            : kernel_vfs_file_modified(file, offset, 0);
        if (result) return result;
    }
    if (node->file_seals&KERNEL_SEAL_WRITES) return -KERNEL_EPERM;
    size_t requested = size;
#if ARCH_UACCESS_NATIVE && (BOAROS_USER_SMP || BOAROS_MAX_CPUS == 1)
    const struct kernel_vfs_backend *backend = node->instance->ops;
    /* A filesystem block can start inside a larger cache page. It still
     * needs a reservation, but the inode writer already covers admission. */
    bool block_append = BOAROS_USER_SMP && BOAROS_PAGE_SIZE > 4096U &&
        size == 4096U && !(offset & (4096U - 1U));
    if (source->mm && source->user.count == 1 && !source->user.index && !source->direct &&
        offset == node->size && (block_append ||
            (BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_SIZE == 4096U && size <= BOAROS_PAGE_SIZE) ||
            ((size <= 1024U || size == BOAROS_PAGE_SIZE) && !(offset & BOAROS_PAGE_MASK))) &&
        !node->memory && backend->reserve_write &&
        backend->file_operation_execution == KERNEL_VFS_EXECUTION_CALLER) {
        result = kernel_page_cache_write_source(node->instance->page_cache, file, offset,
            source, size, &written, &node_guard);
        goto WriteFinished;
    }
#endif
    source->overwrite_mapped = (BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP || size <= BOAROS_PAGE_SIZE) &&
        node->instance->ops->overwrite_mapped &&
        node->instance->ops->overwrite_mapped(node, offset, size);
    bool notify_dirty = false;
    size_t resident_limit = BOAROS_MAX_CPUS > 1 ? 4096U : 1024U;
    if (size <= resident_limit && source->mm && source->user.count == 1 && !source->user.index && !source->direct &&
        ((source->overwrite_mapped && offset <= node->size && size <= node->size - offset) ||
         (offset == node->size && node->instance->ops->extend_reserved &&
          node->instance->ops->extend_reserved(node, offset, size)))) {
        size_t fast_written = kernel_page_cache_try_write_resident(node->instance->page_cache,
            node, offset, source, size, &notify_dirty);
        if (fast_written) {
            if (offset + fast_written > node->size) kernel_vfs_node_written(node, offset + fast_written);
            if (fast_written == size) {
                kernel_lock_release(&node_guard);
                if (notify_dirty) kernel_page_cache_notify_dirty_node(node->instance->page_cache, node);
                written = size;
                result = 0;
                goto WriteFinished;
            }
            /* Partial no-fault copy (e.g. mid-page tag fault): continue the tail normally. */
            offset += fast_written;
            size -= fast_written;
            written = fast_written;
        }
    }
    if (!node->memory || source->direct) kernel_lock_release(&node_guard);
    int direct=0;
    if (source->direct && node->instance->ops->direct_write_limit) {
        uint64_t frontier=node->instance->ops->direct_write_limit(node);
        direct=offset<=frontier && size<=frontier-offset;
    }
    size_t tail_written = 0;
    result = direct ? direct_write_source(file,offset,source,size,&tail_written) : node->memory
        ? memory_write_source(node,offset,source,size,&tail_written,&node_guard)
        : kernel_page_cache_write_source(node->instance->page_cache,file,offset,source,size,&tail_written,NULL);
    kernel_lock_scope_release(&node_guard);
    written += tail_written;
    if (written && notify_dirty && !tail_written)
        kernel_page_cache_notify_dirty_node(node->instance->page_cache, node);
    if (source->direct && !direct && written) {
        size_t ignored;
        int flush=direct_transfer(file,offset,NULL,written,-1,&ignored,source->operation,0);
        if (flush) {
            /* Linux direct_write_fallback does not count uncertain buffered
             * completion or advance the OFD, although inode/cache changes stay. */
            kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
            written=0; result=flush;
        }
    }
WriteFinished:
    file->size = node->size;
    *bytes_written = written;
    if (written) kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
    if (written > requested) {
        return -KERNEL_EIO;
    }
    return result;
}

void kernel_vfs_write_source_copy_cached(struct kernel_vfs_write_source *source,
    void *destination,size_t size)
{
    unsigned char *out=destination;
    size_t remaining=size;
    while (remaining) {
        const struct kernel_page_cache_read_page *page=source->cached;
        size_t offset=source->cached_offset;
        if (page->status || offset>=page->valid_bytes) __builtin_trap();
        size_t n=page->valid_bytes-offset;
        if (n>remaining) n=remaining;
        const unsigned char *data=kernel_page_cache_read_data(page);
        memcpy(out,data+offset,n);
        out+=n;remaining-=n;
        if (offset+n==page->valid_bytes) {
            source->cached++;
            source->cached_offset=0;
        } else source->cached_offset=offset+n;
    }
    COST_ADD(CACHE_COPY,size);
}

static int pwrite_source(struct kernel_vfs_file *file,uint64_t offset,
    struct kernel_vfs_write_source *source,size_t size,size_t *bytes_written)
{
    if (!bytes_written) return -KERNEL_EINVAL;
    *bytes_written=0;
    if (!file || file->state!=VFS_FILE_STATE_LIVE || !file->private_data)
        return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(operation);
    if (!source->operation) kernel_vfs_file_write_lock(file,&operation);
    if ((file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
    VFS_TEMPORARY_WRITER(writer,file);
    size_t written=0;
    int error=vfs_write_source_locked(file,offset,NULL,source,size,NULL,&written);
    *bytes_written=written;
    return written?0:error;
}

int kernel_vfs_pwrite(struct kernel_vfs_file *file,uint64_t offset,
    const void *buffer,size_t size,size_t *bytes_written)
{
    if (!buffer && size) return -KERNEL_EINVAL;
    struct kernel_vfs_write_source source={.data=buffer};
    return pwrite_source(file,offset,&source,size,bytes_written);
}

static int ftruncate_borrowing(struct kernel_vfs_file *, uint64_t,
    const struct kernel_lock_guard *, struct kernel_vfs_size_limit *);

int kernel_vfs_append_record(struct kernel_vfs_file *file, const void *buffer, size_t size)
{
    /* Failed unmount preparation can leave the instance quiesced and its
     * backend handles closed while the accounting registration is retained. */
    if (((struct kernel_vfs_instance *)file->mount->private_data)->quiescing)
        return -KERNEL_EIO;
    KERNEL_LOCK_SCOPE(operation);
    kernel_vfs_file_write_lock(file, &operation);
    uint64_t offset = 0;
    size_t written = 0;
    struct kernel_vfs_write_source source = {.data = buffer, .operation = &operation};
    int error = vfs_write_source_locked(file, 0, &offset, &source, size, NULL, &written);
    if (written == size) return 0;
    if (written) {
        int rollback = ftruncate_borrowing(file, offset, &operation, NULL);
        if (rollback) return rollback;
    }
    return error ? error : -KERNEL_EIO;
}

int kernel_vfs_pwrite_direct(struct kernel_vfs_file *file,uint64_t offset,
    const void *buffer,size_t size,size_t *written,const struct kernel_lock_guard *operation)
{
    struct kernel_vfs_write_source source={.data=buffer,.direct=1,.operation=operation};
    VFS_TEMPORARY_WRITER(writer,file);
    return vfs_write_source_locked(file,offset,NULL,&source,size,NULL,written);
}

int kernel_vfs_aio_direct_write(struct kernel_vfs_file *file,uint64_t offset,
    const void *data,size_t size,size_t *written,const struct kernel_lock_guard *operation)
{
    struct kernel_vfs_write_source source={.data=data,.user_payload=1,.direct=1,.operation=operation};
    VFS_TEMPORARY_WRITER(writer,file);
    return vfs_write_source_locked(file,offset,NULL,&source,size,NULL,written);
}

int kernel_vfs_pwrite_cached(struct kernel_vfs_file *file,uint64_t offset,
    const struct kernel_page_cache_read_page *pages,size_t source_offset,size_t size,size_t *written,
    const struct kernel_lock_guard *operation)
{
    struct kernel_vfs_write_source source={.cached=pages,.cached_offset=source_offset,.operation=operation};
    return pwrite_source(file,offset,&source,size,written);
}

#if BOAROS_MAX_CPUS == 1
bool kernel_vfs_try_write_cached_user_irqs_off(struct kernel_vfs_file *file, struct kernel_mm *mm,
    uint64_t user_buffer, size_t count, uint64_t *offset_in_out, uint64_t fsize_limit,
    bool *notify_dirty_out, struct kernel_page_cache **cache_out,
    struct kernel_vfs_node **node_out)
{
    if (__builtin_expect(!file, 0)) return false;
    struct kernel_vfs_node *node = file->private_data;
    uint64_t file_bad = (uint64_t)(file->state != VFS_FILE_STATE_LIVE) |
                        (uint64_t)(node == NULL) |
                        (uint64_t)(file->write_lease == 0) |
                        (uint64_t)((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG);
    if (__builtin_expect(file_bad != 0U, 0)) return false;
    struct kernel_vfs_instance *instance = node->instance;
    const struct kernel_vfs_mount *mount = file->mount;
    uint64_t node_bad = (uint64_t)((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) |
                        (uint64_t)(node->hugetlb != 0) |
                        (uint64_t)(node->memory != 0) |
                        (uint64_t)(instance == NULL) |
                        (uint64_t)(mount == NULL);
    if (__builtin_expect(node_bad != 0U, 0)) return false;
    const struct kernel_vfs_backend *ops = instance->ops;
    const struct kernel_vfs_instance *mount_instance = mount->private_data;
    uint64_t state_bad = (uint64_t)(ops->copy_up != NULL) |
                         (uint64_t)(ops->prepare_resident_write == NULL) |
                         (uint64_t)(mount_instance == NULL) |
                         (uint64_t)(mount->read_only != 0) |
                         (uint64_t)(kernel_rwlock_busy_locked(&node->write_operation.lock, 1) != 0) |
                         (uint64_t)(kernel_rwlock_busy_locked(&node->io_lock, 1) != 0) |
                         (uint64_t)((node->attributes & KERNEL_VFS_INODE_IMMUTABLE) != 0U) |
                         (uint64_t)((node->file_seals & KERNEL_SEAL_WRITES) != 0U);
    if (__builtin_expect(state_bad != 0U, 0)) return false;
    uint64_t offset = *offset_in_out;
    uint64_t mount_limit_bad = (uint64_t)(mount_instance->read_only != 0) |
                               (uint64_t)((mount_instance->sync_flags & VFS_MS_SYNCHRONOUS) != 0U) |
                               (uint64_t)(offset >= node->max_size) |
                               (uint64_t)(count > node->max_size - offset);
    if (__builtin_expect(mount_limit_bad != 0U, 0)) return false;
    if (__builtin_expect(fsize_limit != UINT64_MAX, 0) &&
        (offset >= fsize_limit || count > fsize_limit - offset))
        return false;
    if (__builtin_expect(!kernel_page_cache_try_write_resident_user_irqs_off(instance->page_cache, node, offset,
            mm, user_buffer, count, notify_dirty_out), 0))
        return false;
    if (__builtin_expect(offset + count > node->size, 0))
        kernel_vfs_node_written(node, offset + count);
    file->size = node->size;
    *offset_in_out = offset + count;
    *cache_out = instance->page_cache;
    *node_out = node;
    return true;
}
#else
size_t kernel_vfs_try_write_cached_user_smp(struct kernel_vfs_file *file, struct kernel_mm *mm,
    uint64_t user_buffer, size_t count, uint64_t *offset_in_out, uint64_t fsize_limit,
    bool *notify_dirty_out, struct kernel_page_cache **cache_out,
    struct kernel_vfs_node **node_out, enum kernel_cache_write_mode mode)
{
    if (__builtin_expect(!file, 0)) return 0;
    struct kernel_vfs_node *node = file->private_data;
    uint64_t file_bad = (uint64_t)(file->state != VFS_FILE_STATE_LIVE) |
                        (uint64_t)(node == NULL) |
                        (uint64_t)(file->write_lease == 0) |
                        (uint64_t)((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG);
    if (__builtin_expect(file_bad != 0U, 0)) return 0;
    uint64_t offset = *offset_in_out;
    uint64_t approx_size = __atomic_load_n(&node->size, __ATOMIC_RELAXED);
    /* A new filesystem block goes through space admission and page setup. */
    if (offset >= approx_size && (offset != approx_size || !(offset & 4095U)))
        return 0;
    struct kernel_vfs_instance *instance = node->instance;
    const struct kernel_vfs_mount *mount = file->mount;
    uint64_t node_bad = (uint64_t)((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) |
                        (uint64_t)(node->hugetlb != 0) |
                        (uint64_t)(node->memory != 0) |
                        (uint64_t)(instance == NULL) |
                        (uint64_t)(mount == NULL);
    if (__builtin_expect(node_bad != 0U, 0)) return 0;
    const struct kernel_vfs_backend *ops = instance->ops;
    const struct kernel_vfs_instance *mount_instance = mount->private_data;
    uint64_t pre_bad = (uint64_t)(ops->copy_up != NULL) |
                       (uint64_t)(ops->prepare_resident_write == NULL) |
                       (uint64_t)(mount_instance == NULL) |
                       (uint64_t)(mount->read_only != 0) |
                       (uint64_t)(mount_instance->read_only != 0) |
                       (uint64_t)((mount_instance->sync_flags & VFS_MS_SYNCHRONOUS) != 0U);
    if (__builtin_expect(pre_bad != 0U, 0)) return 0;
    uint64_t limit_bad = (uint64_t)(offset >= node->max_size) |
                         (uint64_t)(count > node->max_size - offset);
    if (__builtin_expect(limit_bad != 0U, 0)) return 0;
    if (__builtin_expect(fsize_limit != UINT64_MAX, 0) &&
        (offset >= fsize_limit || count > fsize_limit - offset))
        return 0;
    /* Acquire only node->io_lock for a non-blocking resident copy. Checking
     * write_operation after acquiring io_lock excludes any writer that paused
     * io_lock across space reservation or user-page pinning. */
    KERNEL_LOCK_SCOPE(node_guard);
    if (mode!=CACHE_WRITE_LOCK) {
        if (!kernel_rwlock_try_write(&node->io_lock, &node_guard)) return 0;
    } else kernel_vfs_node_lock(node, &node_guard, 1);
    uint64_t state_bad =
        (uint64_t)(__atomic_load_n(&node->write_operation.lock.writer, __ATOMIC_ACQUIRE) != NULL) |
        (uint64_t)(__atomic_load_n(&node->write_operation.lock.pending_head, __ATOMIC_ACQUIRE) != NULL) |
        (uint64_t)((node->attributes & KERNEL_VFS_INODE_IMMUTABLE) != 0U) |
        (uint64_t)((node->file_seals & KERNEL_SEAL_WRITES) != 0U) |
        (uint64_t)(mount->read_only != 0) |
        (uint64_t)(mount_instance->read_only != 0);
    if (__builtin_expect(state_bad != 0U, 0)) return 0;
#if defined(__loongarch__) && BOAROS_USER_SMP
    bool range = count > 4096U;
    if (range && (offset > node->size || count > node->size - offset)) return 0;
#endif
    if (mode==CACHE_WRITE_WORKER && (offset>=node->size || count>node->size-offset)) return 0;
    if (__builtin_expect(!ops->prepare_resident_write(node, offset, count), 0)) return 0;
    struct kernel_uaccess_iovec iov = {user_buffer, count};
    struct kernel_vfs_write_source source = {.mm = mm, .user = {&iov, 1U, 0U, 0U},
        .worker_copy=mode==CACHE_WRITE_WORKER};
#if defined(__loongarch__) && BOAROS_USER_SMP
    source.overwrite_mapped = range;
#endif
    size_t written = kernel_page_cache_try_write_resident(instance->page_cache, node, offset,
        &source, count, notify_dirty_out);
    if (!written) return 0;
    if (__builtin_expect(offset + written > node->size, 0))
        kernel_vfs_node_written(node, offset + written);
    file->size = node->size;
    *offset_in_out = offset + written;
    *cache_out = instance->page_cache;
    *node_out = node;
    return written;
}
#endif

int kernel_vfs_write_user_mode(struct kernel_vfs_file *file,struct kernel_mm *mm,
    const struct kernel_uaccess_iovec *iov,size_t iov_count,size_t count,
    uint64_t offset,int append,int direct,struct kernel_vfs_size_limit *limit,
    struct kernel_vfs_user_write_result *result)
{
    if (!file || file->state!=VFS_FILE_STATE_LIVE || !file->private_data ||
        !mm || !iov || !result) return -KERNEL_EINVAL;
    *result=(struct kernel_vfs_user_write_result){.end_offset=offset};
    KERNEL_LOCK_SCOPE(operation);
    struct kernel_vfs_write_source source={.mm=mm,.user={iov,iov_count,0,0},.direct=direct,.operation=&operation};
#if CACHE_WRITE_PREFILL
    /* A contended explicit range can prepare private pages before it queues.
     * Permission checks, space reservation, EOF and visibility stay under
     * the ordinary writer, including the partial and faulting paths. */
    struct kernel_cache_write_batch batch __attribute__((cleanup(release_prefill)));
    batch.cache = NULL;
    struct kernel_vfs_node *node = file->private_data;
    if (count >= 2 * BOAROS_PAGE_SIZE && !append && !direct && iov_count == 1 &&
        !(offset & BOAROS_PAGE_MASK) && file->write_lease &&
        (file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG &&
        __atomic_load_n(&node->write_operation.lock.writer,__ATOMIC_ACQUIRE) &&
        node->instance->ops->reserve_write && !node->instance->ops->copy_up &&
        !node->memory && !kernel_vfs_mount_is_readonly(file->mount) &&
        offset < node->max_size && count <= node->max_size-offset &&
        (!limit || (offset < limit->maximum && count <= limit->maximum-offset)))
        kernel_page_cache_prefill(node,offset,count,&source,&batch);
#endif
    kernel_vfs_file_write_lock(file,&operation);
    if ((file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
    VFS_TEMPORARY_WRITER(writer,file);
    int error=vfs_write_source_locked(file,offset,append?&offset:NULL,&source,count,limit,&result->written);
    result->end_offset=offset+result->written;
    result->access=source.access;
    result->chunks=source.chunks;
    return error;
}

int kernel_vfs_write_user(struct kernel_vfs_file *file,struct kernel_mm *mm,
    const struct kernel_uaccess_iovec *iov,size_t iov_count,size_t count,
    uint64_t offset,int append,struct kernel_vfs_size_limit *limit,
    struct kernel_vfs_user_write_result *result)
{ return kernel_vfs_write_user_mode(file,mm,iov,iov_count,count,offset,append,0,limit,result); }

int kernel_vfs_write_long_pins(struct kernel_vfs_file *file, const struct kernel_mm_long_pin *pins,
    size_t first, size_t count, uint64_t position, int append, int direct,
    struct kernel_vfs_size_limit *limit, struct kernel_vfs_user_write_result *result)
{
    *result = (struct kernel_vfs_user_write_result){.end_offset=position};
    KERNEL_LOCK_SCOPE(operation);
    kernel_vfs_file_write_lock(file, &operation);
    if ((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
    VFS_TEMPORARY_WRITER(writer, file);
    struct kernel_vfs_write_source source = {
        .pinned=pins, .cached_offset=first, .user_payload=1, .direct=direct, .operation=&operation,
    };
    int error = vfs_write_source_locked(file, position, append ? &position : NULL,
        &source, count, limit, &result->written);
    result->end_offset = position + result->written;
    return error;
}

static int ftruncate_borrowing(struct kernel_vfs_file *,uint64_t,
    const struct kernel_lock_guard *,struct kernel_vfs_size_limit *);
int kernel_vfs_path_truncate(struct kernel_vfs_path *path, uint64_t size,
    struct kernel_vfs_size_limit *limit)
{
    KERNEL_SERVICE_SCOPE_IF(service, path && kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if (!path || !path->references) return -KERNEL_EINVAL;
    uint32_t type=kernel_vfs_path_mode(path)&KERNEL_VFS_S_IFMT;
    if (type!=KERNEL_VFS_S_IFREG) return type==KERNEL_VFS_S_IFDIR ? -KERNEL_EISDIR : -KERNEL_EINVAL;
    int allowed=kernel_vfs_path_permission(path,KERNEL_VFS_MAY_WRITE);
    if (allowed) return allowed;
    struct kernel_vfs_file file=path->file;
    if (kernel_vfs_mount_is_readonly(file.mount)) return -KERNEL_EROFS;
    if (kernel_vfs_node_attributes(file.private_data)&KERNEL_VFS_INODE_APPEND) return -KERNEL_EPERM;
    VFS_TEMPORARY_WRITER(writer,&file);
    int result=kernel_vfs_lease_open(&file,1,0);
    if (!result) result=ftruncate_borrowing(&file,size,NULL,limit);
    lease_drop_access(&file,file.private_data);
    if (!result) {
        notify_file_at(&file,path,VFS_NOTIFY_MODIFY);
        result=sync_changed_metadata(file.mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

struct kernel_block_device *kernel_vfs_file_block_device(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if (!node || !node->instance || !node->instance->ops->block_device) return NULL;
    return node->instance->ops->block_device(node->instance);
}

static int fallocate_borrowing(struct kernel_vfs_file *file, unsigned mode,
    uint64_t offset, uint64_t length, const struct kernel_lock_guard *borrowed,
    struct kernel_vfs_size_limit *limit)
{
    if (!file || file->state != VFS_FILE_STATE_LIVE || !file->private_data) return -KERNEL_EINVAL;
    if (!length || offset > INT64_MAX || length > INT64_MAX) return -KERNEL_EINVAL;
    if (length > INT64_MAX - offset) return -KERNEL_EFBIG;
    if (!kernel_vfs_fallocate_mode_supported(mode)) return -KERNEL_EOPNOTSUPP;
    int punch = mode & KERNEL_VFS_FALLOC_PUNCH_HOLE;
    int zero = mode & KERNEL_VFS_FALLOC_ZERO_RANGE;
    int changes_data = punch || zero;
    struct kernel_vfs_node *node = file->private_data;
    KERNEL_LOCK_SCOPE(operation);
    if (borrowed) {
        if (borrowed->lock != &node->write_operation.lock || !borrowed->write || !borrowed->owner) __builtin_trap();
    } else kernel_vfs_file_write_lock(file,&operation);
    if (node->instance->ops->copy_up) {
        if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
        uint32_t denied=(mode&~KERNEL_VFS_FALLOC_KEEP_SIZE) ? KERNEL_VFS_INODE_PROTECTED :
            KERNEL_VFS_INODE_IMMUTABLE;
        if (kernel_vfs_node_attributes(node)&denied) return -KERNEL_EPERM;
        int error=node->instance->ops->copy_up(file);
        if (error) return error;
        struct kernel_vfs_file selected=*kernel_vfs_data_file(file);
        selected.notify_suppressed=1;
        int result=fallocate_borrowing(&selected,mode,offset,length,NULL,limit);
        if (!result && changes_data) kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
        return result;
    }
    if ((file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return (file->mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR?-KERNEL_EISDIR:-KERNEL_ENODEV;
    VFS_TEMPORARY_WRITER(writer,file);
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,1);
    if ((node->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR) return -KERNEL_EISDIR;
    if ((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) return -KERNEL_ENODEV;
    if (!node->instance || kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    if (node->swap_active || node->exec_users) return -KERNEL_ETXTBSY;
    uint32_t denied=(mode & ~KERNEL_VFS_FALLOC_KEEP_SIZE) ? KERNEL_VFS_INODE_PROTECTED : KERNEL_VFS_INODE_IMMUTABLE;
    if (kernel_vfs_node_attributes(node)&denied) return -KERNEL_EPERM;
    if (!node->instance->ops->fallocate || (zero && !node->instance->ops->fallocate_zero_range))
        return -KERNEL_EOPNOTSUPP;
    uint64_t end = offset + length, old_size = node->size;
    /* vfs_fallocate先拒绝文件系统上限，后端的进程限额检查才可能发信号。 */
    if (end > node->max_size) return -KERNEL_EFBIG;
    /* ext4 file_modified precedes its new-size/FSIZE and allocation checks.
     * A later space failure preserves this already accepted privilege removal. */
    if (!node->hugetlb) {
        if (node->instance->ops->killpriv) {
            int privilege=node->instance->ops->killpriv(node,kernel_vfs_write_mode(node->mode,node->gid));
            if (privilege) return privilege;
        }
        int modified=kernel_vfs_file_modified(file,offset,0);
        if (modified) return modified;
    }
    /* shmem validates reservations beyond EOF against FSIZE even KEEP_SIZE;
     * disk allocation retains the existing size-changing-only check. */
    if ((!(mode & KERNEL_VFS_FALLOC_KEEP_SIZE) ||
         ((node->memory || node->hugetlb) && mode==KERNEL_VFS_FALLOC_KEEP_SIZE)) &&
        end > old_size && limit && end > limit->maximum) {
        limit->exceeded = 1;
        return -KERNEL_EFBIG;
    }
    if (changes_data && (node->file_seals&KERNEL_SEAL_WRITES)) return -KERNEL_EPERM;
    if (!punch && (node->file_seals&KERNEL_SEAL_GROW) && end>old_size) return -KERNEL_EPERM;
    struct kernel_page_cache *cache = node->instance->page_cache;
    if (cache && !changes_data && end <= old_size && node->instance->ops->range_unchanged &&
        !kernel_vfs_error_sequence(file)) {
        int stable = node->instance->ops->range_unchanged(node, offset, length);
        if (stable) return stable < 0 ? stable : 0; /* file_modified already updated times. */
    }
    bool within_size = end <= old_size;
    bool preserve = cache && !mode && (within_size ||
        (offset >= old_size && !((old_size | offset) & BOAROS_PAGE_MASK))) &&
        node->instance->ops->fallocate_preserves_outside &&
        node->instance->ops->fallocate_preserves_outside(node, within_size);
    if (preserve && within_size && !kernel_vfs_error_sequence(file)) {
        /* The backend converts delayed reservations to unwritten extents.
         * Neither the logical contents nor EOF change. Keep the inode
         * writer through acceptance so writeback cannot spend them twice. */
        uint64_t actual;
        int changed;
        return node->instance->ops->fallocate(node,mode,offset,length,&actual,&changed);
    }
    int result = kernel_file_mapping_prepare(node);
    if (result) return result;
    kernel_file_mapping_close(node);
    kernel_lock_release(&io);
    uint64_t first = offset & ~BOAROS_PAGE_MASK;
    uint64_t last = (end + BOAROS_PAGE_MASK) & ~BOAROS_PAGE_MASK;
    if (node->hugetlb) {
        first = (offset + ARCH_MMU_HUGE_SIZE - 1U) & ~(ARCH_MMU_HUGE_SIZE - 1U);
        last = end & ~(ARCH_MMU_HUGE_SIZE - 1U);
    }
    if (changes_data && first<last) kernel_file_mapping_invalidate_range(node,first,last);
    result = cache && (!preserve || within_size) ?
        kernel_page_cache_writeback_range_borrowing(cache, node, 0, UINT64_MAX,
            borrowed ? borrowed : &operation, false) : 0;
    struct kernel_page_cache_resize resize = {0};
    if (!result && cache && !(mode & KERNEL_VFS_FALLOC_KEEP_SIZE) && end > old_size)
        result = kernel_page_cache_resize_prepare(cache,node,old_size,end,&resize);
    kernel_vfs_node_lock(node,&io,1);
    int changed = 0;
    if (!result) {
        uint64_t actual;
        result = node->instance->ops->fallocate(node,mode,offset,length,&actual,&changed);
        if (changed) {
            __atomic_store_n(&node->size,actual,__ATOMIC_RELEASE);
            file->size = actual;
        }
    }
    kernel_page_cache_resize_finish(&resize,node->size);
    /* The inode writer publishes mappings, size and cache retirement together.
     * Finish the resize's boundary-page borrow before retiring that entry. */
    if (changed && changes_data && cache)
        kernel_page_cache_invalidate_range(cache,node,first,last);
    kernel_file_mapping_open(node);
    return result;
}

int kernel_vfs_fallocate_borrowing(struct kernel_vfs_file *file,unsigned mode,
    uint64_t offset,uint64_t length,const struct kernel_lock_guard *borrowed,
    struct kernel_vfs_size_limit *limit)
{
    int result=fallocate_borrowing(file,mode,offset,length,borrowed,limit);
    if (!result) {
        kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

int kernel_vfs_fallocate(struct kernel_vfs_file *file, unsigned mode,
    uint64_t offset, uint64_t length)
{ return kernel_vfs_fallocate_borrowing(file,mode,offset,length,NULL,NULL); }

static int ftruncate_borrowing(struct kernel_vfs_file *file,
    uint64_t size, const struct kernel_lock_guard *borrowed,
    struct kernel_vfs_size_limit *limit)
{
    struct kernel_vfs_node *node;
    int result;

    if (file == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0) {
        return -KERNEL_EINVAL;
    }
    node = file->private_data;
    KERNEL_LOCK_SCOPE(operation_guard);
    if (borrowed) {
        if (borrowed->lock != &node->write_operation.lock || !borrowed->write || !borrowed->owner)
            __builtin_trap();
    } else kernel_vfs_file_write_lock(file, &operation_guard);
    if (node->instance->ops->copy_up) {
        if ((file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
        if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
        if (node->swap_active || node->exec_users) return -KERNEL_ETXTBSY;
        if (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_PROTECTED) return -KERNEL_EPERM;
        result=node->instance->ops->copy_up(file);
        if (result) return result;
        struct kernel_vfs_file selected=*kernel_vfs_data_file(file);
        selected.notify_suppressed=1;
        return ftruncate_borrowing(&selected,size,NULL,limit);
    }
    if ((file->mode&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG) return -KERNEL_EINVAL;
    VFS_TEMPORARY_WRITER(writer,file);
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 1);
    if ((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG) {
        return -KERNEL_EINVAL;
    }
    if (node->instance == 0 || kernel_vfs_mount_is_readonly(file->mount)) {
        return -KERNEL_EROFS;
    }
    if (node->swap_active || node->exec_users > 0U) {
        return -KERNEL_ETXTBSY;
    }

    uint32_t denied=node->memory ? KERNEL_VFS_INODE_APPEND : KERNEL_VFS_INODE_PROTECTED;
    if (kernel_vfs_node_attributes(node)&denied) return -KERNEL_EPERM;
    if (size > node->size && limit && size > limit->maximum) {
        limit->exceeded = 1;
        return -KERNEL_EFBIG;
    }
    /* Even a same-size ftruncate updates mtime/ctime. Reconciliation also
     * preserves visible inode mutations when the backend reports an error. */
    if (size > node->max_size) return -KERNEL_EFBIG;
    if (node->hugetlb && (size & (ARCH_MMU_HUGE_SIZE - 1U))) return -KERNEL_EINVAL;
    if ((size<node->size && (node->file_seals&KERNEL_SEAL_SHRINK)) ||
        (size>node->size && (node->file_seals&KERNEL_SEAL_GROW))) return -KERNEL_EPERM;
    if (node->memory || node->hugetlb) {
        /* 关闭旧候选的发布，释放inode锁后才逐MM撤销。登记/OFD覆盖回调
         * 寿命；缺页最终校验取得IO读锁，因此关闭与提交有唯一先后关系。 */
        uint64_t old_size = node->size;
        /* 首次状态发布同样取得 I/O 读保护。没有状态时保持写保护直到
         * 后备提交，禁止在旧尺寸和新登记之间形成未关闭的窗口。 */
        if (!__atomic_load_n(&node->mapping_state, __ATOMIC_ACQUIRE)) {
            uint64_t actual;
            int changed;
            result = node->instance->ops->truncate(node, size, &actual, &changed);
            if (changed) apply_truncated_size(node, file, actual);
            return result;
        }
        kernel_file_mapping_close(node);
        kernel_lock_release(&node_guard);
        if (size < old_size || node->hugetlb) kernel_file_mapping_notify(node, size);
        kernel_vfs_node_lock(node, &node_guard, 1);
        uint64_t actual;
        int changed;
        result = node->instance->ops->truncate(node, size, &actual, &changed);
        if (changed) apply_truncated_size(node, file, actual);
        kernel_file_mapping_open(node);
        return result;
    }
    if (node->instance->page_cache != NULL) {
        if (node->instance->ops->file_operation_execution == KERNEL_VFS_EXECUTION_CPU0)
            kernel_assert_service_context();
        struct kernel_page_cache *cache = node->instance->page_cache;
        uint64_t old_size = node->size;
        if (size == old_size && !(size & BOAROS_PAGE_MASK) &&
            node->instance->ops->range_unchanged && !kernel_vfs_error_sequence(file)) {
            int stable = node->instance->ops->range_unchanged(node, size, 0);
            if (stable) return stable < 0 ? stable : node->instance->ops->write_timestamps(node);
        }
        uint64_t writeback_start = 0;
        if (size <= old_size && node->instance->ops->truncate_preserves_dirty_prefix &&
            node->instance->ops->truncate_preserves_dirty_prefix(node, size) &&
            !kernel_vfs_error_sequence(file)) {
            /* Retained whole pages keep their ordinary writeback owner.
             * Reconcile the retained part of a partial EOF page before trim. */
            writeback_start = size & ~BOAROS_PAGE_MASK;
        }
        result = kernel_file_mapping_prepare(node);
        if (result) return result;
        /* 写操作门保留，inode保护必须在MM回调、pin排空和磁盘等待前释放。 */
        kernel_lock_release(&node_guard);
        result = writeback_start < size ? kernel_page_cache_writeback_range_borrowing(cache,node,writeback_start,size,
            borrowed ? borrowed : &operation_guard, false) : 0;
        if (result) return result;
        kernel_vfs_node_lock(node, &node_guard, 1);
        kernel_file_mapping_close(node);
        kernel_lock_release(&node_guard);
        struct kernel_page_cache_resize resize = {0};
        result = kernel_page_cache_resize_prepare(cache,node,old_size,size,&resize);
        if (result) {
            kernel_vfs_node_lock(node,&node_guard,1);
            kernel_file_mapping_open(node);
            return result;
        }
        if (size < old_size) kernel_file_mapping_notify(node,size);
        uint64_t actual;
        int changed;
        kernel_vfs_node_lock(node,&node_guard,1);
        result = node->instance->ops->truncate(node,size,&actual,&changed);
        /* 后端映射、缓存退休和尺寸必须在同一次 inode 写保护内发布。
         * MM 关闭代次不排斥写回；提前解锁会按旧 EOF 重建刚删除的映射。 */
        if (changed) {
            __atomic_store_n(&node->size,actual,__ATOMIC_RELEASE); file->size=actual;
            if (actual < old_size) kernel_page_cache_truncate(cache,node,actual);
        }
        if (changed && actual != size) {
            kernel_page_cache_resize_finish(&resize,old_size);
            kernel_lock_release(&node_guard);
            if (actual < size) kernel_file_mapping_notify(node,actual);
            if (kernel_page_cache_resize_prepare(cache,node,old_size,actual,&resize))
                __builtin_trap();
            kernel_vfs_node_lock(node,&node_guard,1);
        }
        /* 无变化失败保留原脏页；部分变化已先发布实际 EOF，再重取尾页资格。 */
        kernel_page_cache_resize_finish(&resize,changed ? actual : old_size);
        kernel_file_mapping_open(node);
        return result;
    }
    result = node->memory || !size ? 0 : kernel_page_cache_writeback_range_borrowing(
        node->instance->page_cache,node,0,size,borrowed ? borrowed : &operation_guard,false);
    if (result != 0) return result;
    uint64_t actual;
    int changed;
    result = node->instance->ops->truncate(node, size, &actual, &changed);
    if (changed) apply_truncated_size(node, file, actual);
    if (result) return result;
    return 0;
}

static int vfs_source_read_at(void *context,
                              uint64_t offset,
                              void *buffer,
                              size_t size)
{
    struct kernel_vfs_file *file = context;
    size_t bytes_read = 0U;
    int result = kernel_vfs_pread(file,
                                  offset,
                                  buffer,
                                  size,
                                  &bytes_read, NULL);

    if (result != 0) {
        return result;
    }
    return bytes_read == size ? 0 : -KERNEL_EIO;
}

int kernel_vfs_file_read_source(struct kernel_vfs_file *file,
                                struct kernel_read_source *source)
{
    if (file == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0 || source == 0) {
        return -KERNEL_EINVAL;
    }
    source->context = file;
    source->size = file->size;
    source->read_at = vfs_source_read_at;
    return 0;
}

int kernel_vfs_ftruncate_borrowing(struct kernel_vfs_file *file,uint64_t size,
    const struct kernel_lock_guard *borrowed,struct kernel_vfs_size_limit *limit)
{
    int result=ftruncate_borrowing(file,size,borrowed,limit);
    if (!result) {
        kernel_vfs_notify_file(file,VFS_NOTIFY_MODIFY);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

int kernel_vfs_ftruncate(struct kernel_vfs_file *file, uint64_t size)
{ return kernel_vfs_ftruncate_borrowing(file, size, NULL, NULL); }

int kernel_vfs_open_truncate(struct kernel_vfs_file *file)
{
    /* O_RDONLY keeps read-side break semantics, but the actual truncate
     * temporarily excludes new read leases on the original inode. */
    if ((file->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG || file->lease_access == 2U)
        return kernel_vfs_ftruncate(file, 0);
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    __atomic_fetch_add(&node->lease_access, LEASE_WRITER, __ATOMIC_ACQ_REL);
    int result = kernel_vfs_ftruncate(file, 0);
    __atomic_fetch_sub(&node->lease_access, LEASE_WRITER, __ATOMIC_RELEASE);
    return result;
}

static void file_drop_writer(struct kernel_vfs_file *file, struct kernel_vfs_node *node)
{
    if (!node->write_openers) __builtin_trap();
    node->write_openers--;
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    if (!file->mount->write_openers) __builtin_trap();
    file->mount->write_openers--;
    file->write_lease = 0;
}

int kernel_vfs_close(struct kernel_vfs_file *file)
{
    struct kernel_vfs_instance *adapter;
    struct kernel_vfs_node *node;

    if (file == 0 || file->private_data == 0 || file->mount == 0 ||
        (file->state != VFS_FILE_STATE_LIVE &&
         file->state != VFS_FILE_STATE_CLEANUP)) {
        return -KERNEL_EINVAL;
    }
    node = file->private_data;
    adapter = file->mount->private_data;
    if (adapter == 0) {
        return -KERNEL_EIO;
    }
    lease_drop_access(file,node);
#if BOAROS_MAX_CPUS == 1
    /* Mirror file_enroll_writer when neither lock can have a conflicting
     * owner. The linked file still pins both its inode and its mount. */
    if (file->write_lease && file->path &&
        (file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG) {
        KERNEL_IRQ_SCOPE(irq);
        if (!node->unlinked && !kernel_rwlock_busy_locked(&adapter->reconfiguration, 0) &&
            !kernel_rwlock_busy_locked(&node->io_lock, 1))
            file_drop_writer(file, node);
    }
#endif
    if (__builtin_expect(!file->write_lease && !file->exec_lease &&
                         (node->memfd || !__atomic_load_n(&node->unlinked, __ATOMIC_ACQUIRE)) &&
                         !file->accounting && file->path != NULL, 1)) {
        uint32_t opens = __atomic_load_n(&node->open_files, __ATOMIC_ACQUIRE);
        while (opens > 1U) {
            if (__atomic_compare_exchange_n(&node->open_files, &opens, opens - 1U, 1,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                struct kernel_vfs_path *held_path = file->path;
                struct kernel_vfs_mount *location=file->location_owner ? file->mount : NULL;
                file->location_owner=0;
                file->path = NULL;
                file->state = VFS_FILE_STATE_CLEANUP;
                if (kernel_vfs_node_release(&node) != 0) return -KERNEL_EIO;
                __atomic_fetch_sub(&adapter->external_files, 1U, __ATOMIC_RELEASE);
                file->private_data = 0;
                file->mount = 0;
                file->size = 0U;
                file->mode = 0U;
                file->state = VFS_FILE_STATE_EMPTY;
                if (path_release(&held_path, false, false)) __builtin_trap();
                if (location) (void)mount_put(location);
                return 0;
            }
        }
    }
    KERNEL_LOCK_SCOPE(mutation);
    if (file->write_lease || (node->unlinked && !node->retired && !node->memfd))
        kernel_vfs_mutation_lock(file->mount,&mutation);
    if (file->path) {
        bool keep_location=!file->location_owner && !file->mount->backend_owner;
        if (path_release(&file->path,keep_location,false)) __builtin_trap();
        if (keep_location) file->location_owner=1;
    }
#if BOAROS_MAX_CPUS == 1
    bool dropped_open = false;
    if (!file->write_lease && !file->exec_lease && !node->unlinked) {
        KERNEL_IRQ_SCOPE(irq);
        if (!node->unlinked && !kernel_rwlock_busy_locked(&node->io_lock, 1)) {
            if (!__atomic_fetch_sub(&node->open_files, 1U, __ATOMIC_ACQ_REL)) __builtin_trap();
            dropped_open = true;
        }
    }
    if (!dropped_open)
#endif
    {
        KERNEL_LOCK_SCOPE(node_guard);
        kernel_vfs_node_lock(node, &node_guard, 1);
        if (file->write_lease) file_drop_writer(file, node);
        if (file->exec_lease != 0U) {
            if (node->exec_users == 0U) __builtin_trap();
            node->exec_users--;
            file->exec_lease = 0U;
        }
        uint32_t before = __atomic_fetch_sub(&node->open_files, 1U, __ATOMIC_ACQ_REL);
        if (before == 0U) __builtin_trap();
        if (before == 1U && node->unlinked) {
            if (!node->retired)
                notify_self(file,VFS_NOTIFY_DELETE_SELF);
            const struct kernel_fanotify_ops *fanotify = fanotify_ops(node->instance);
            if (fanotify) fanotify->retire_inode(node, false);
            /* A memfd lives on a private tmpfs with no name to detach or
             * journal orphan to drop. This is the same last-open check as
             * tmpfs release_unlinked(), under the same inode write lock. */
            if (node->memfd && !node->exec_users) node->retired = 1;
        }
    }

    if (node->unlinked && !node->retired && !node->memfd) {
        VFS_NAMESPACE_SCOPE(namespace_guard);
        if (!namespace_is_parallel(node->instance))
            kernel_vfs_namespace_lock(node->mount, &namespace_guard);
        (void)kernel_vfs_try_release_orphan(node);
    }

    file->state = VFS_FILE_STATE_CLEANUP;
    if (kernel_vfs_node_release(&node) != 0) {
        return -KERNEL_EIO;
    }
    if (adapter->external_files == 0U) {
        return -KERNEL_EIO;
    }
    if (file->accounting) {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        if (!adapter->accounting_files) __builtin_trap();
        adapter->accounting_files--;
        file->accounting = 0;
        __atomic_fetch_sub(&adapter->external_files, 1, __ATOMIC_RELEASE);
    } else {
        __atomic_fetch_sub(&adapter->external_files, 1, __ATOMIC_RELEASE);
    }
    struct kernel_vfs_mount *location=file->location_owner ? file->mount : NULL;
    file->location_owner=0;
    file->private_data = 0;
    file->mount = 0;
    file->size = 0U;
    file->mode = 0U;
    file->state = VFS_FILE_STATE_EMPTY;
    kernel_lock_scope_release(&mutation);
    if (location) (void)mount_put(location);
    return 0;
}

uint64_t kernel_vfs_file_inode(const struct kernel_vfs_file *file)
{
    const struct kernel_vfs_node *node;

    if (file == 0 || file->private_data == 0 ||
        file->state != VFS_FILE_STATE_LIVE) {
        return 0U;
    }
    node = file->private_data;
    return node->inode;
}

int kernel_vfs_namespace_requires_cpu0(const struct kernel_vfs_mount *mount)
{
    const struct kernel_vfs_instance *instance = mount ? mount->private_data : 0;
    return instance && (instance->ops->namespace_execution == KERNEL_VFS_EXECUTION_CPU0 ||
                        instance->namespace_cpu0_backing);
}

int kernel_vfs_file_metadata_requires_cpu0(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    return node && node->instance->ops->file_operation_execution == KERNEL_VFS_EXECUTION_CPU0 &&
        kernel_page_cache_needs_cpu0(node->instance->page_cache);
}

uint64_t kernel_vfs_file_size(const struct kernel_vfs_file *file)
{
    const struct kernel_vfs_node *node;

    if (file == 0 || file->private_data == 0 ||
        file->state != VFS_FILE_STATE_LIVE) {
        return 0U;
    }
    node = kernel_vfs_data_file(file)->private_data;
    return __atomic_load_n(&node->size,__ATOMIC_ACQUIRE);
}

/* The caller's terminal storage survives the returned target through access
 * checks; only metadata-only operations use it. All object/mount refs remain
 * real. A pathless link's mount must not stand in for a missing target mount. */
static int stat_at_resolved(struct kernel_vfs_path *start,
                            struct kernel_vfs_path *root, const char *path,
                            size_t length, int follow_final, struct kernel_vfs_stat *stat,
                            struct kernel_vfs_path **target,struct kernel_vfs_path *terminal,
                            struct kernel_vfs_statx_extra *extra)
{
    struct kernel_vfs_path *resolved __attribute__((cleanup(release_path_pin))) = 0;
    struct kernel_vfs_path *link __attribute__((cleanup(release_path_pin))) = 0;
    struct vfs_walk_stat query={stat,extra};
    bool needs_path=target || (extra && (extra->request&KERNEL_VFS_STATX_DIOALIGN));
    int result=path_resolve(start,root,path,length,follow_final,&resolved,&link,terminal,
        needs_path ? NULL : &query);
    if (!result && resolved) {
        result = kernel_vfs_path_stat(resolved, stat);
        if (!result && extra) kernel_vfs_statx_extra(NULL, resolved, stat, extra);
        if (target) { *target=resolved;resolved=NULL; }
    } else if (link) {
        COST_SCOPE(fallback_cost, PATH_FALLBACK_TICKS);
        int original = result;
        KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(link->file.mount));
        struct kernel_vfs_instance *instance=link->file.mount->private_data;
        result=instance->ops->stat_link ?
            instance->ops->stat_link(link->file.private_data,stat) : -KERNEL_ENOTSUP;
        if (result == -KERNEL_ENOTSUP) result = original;
        if (!result && extra) kernel_vfs_statx_extra(NULL, NULL, stat, extra);
    }
    return result;
}

int kernel_vfs_stat_at(struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *path,
                       int follow_final, struct kernel_vfs_stat *stat)
{
    return kernel_vfs_statx_at(start,root,path,path ? strlen(path) : 0,follow_final,stat,NULL);
}

int kernel_vfs_statx_at(struct kernel_vfs_path *start, struct kernel_vfs_path *root,
    const char *path, size_t length, int follow_final, struct kernel_vfs_stat *stat,
    struct kernel_vfs_statx_extra *extra)
{
    struct kernel_vfs_path terminal;
    terminal.references=0;
    return stat_at_resolved(start,root,path,length,follow_final,stat,NULL,&terminal,extra);
}

static int access_check(const struct kernel_vfs_stat *stat,
    const struct kernel_vfs_mount *mount,struct kernel_vfs_node *node,unsigned mode)
{
    KERNEL_SERVICE_SCOPE_IF(service,node && mount && kernel_vfs_namespace_requires_cpu0(mount));
    if (mode & ~7U) return -KERNEL_EINVAL;
    /* 目录的执行位用于搜索；NOEXEC只限制普通文件的执行请求。 */
    if ((mode & KERNEL_VFS_MAY_EXEC) &&
        (stat->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG && mount && mount->noexec)
        return -KERNEL_EACCES;
    int result;
    if (node) {
        KERNEL_LOCK_SCOPE(io);
        kernel_vfs_node_lock(node,&io,0);
        result=node_dac_permission(node,kernel_credentials_current(),mode);
    } else result=kernel_vfs_dac_permission(stat->mode,stat->uid,stat->gid,mode,
                                          kernel_credentials_current());
    if (result) return result;
    uint32_t type=stat->mode & KERNEL_VFS_S_IFMT;
    if ((type==KERNEL_VFS_S_IFCHR || type==KERNEL_VFS_S_IFBLK) && kernel_bpf_device_active())
        return device_permission(stat,mode);
    int special=type==KERNEL_VFS_S_IFCHR || type==KERNEL_VFS_S_IFBLK ||
                type==KERNEL_VFS_S_IFIFO || type==KERNEL_VFS_S_IFSOCK;
    if ((mode & 2U) && mount && !special &&
        kernel_vfs_mount_is_readonly(mount)) return -KERNEL_EROFS;
    return 0;
}

int kernel_vfs_access_check(const struct kernel_vfs_stat *stat,
                             const struct kernel_vfs_mount *mount,unsigned mode)
{ return access_check(stat,mount,NULL,mode); }
int kernel_vfs_file_access_check(const struct kernel_vfs_file *file,
                                  const struct kernel_vfs_stat *stat,unsigned mode)
{
    if (!file) return access_check(stat,NULL,NULL,mode);
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node && file->path) node=file->path->file.private_data;
    return access_check(stat,file->mount,node,mode);
}

int kernel_vfs_access_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *path,
                         unsigned mode, int follow_final)
{ return kernel_vfs_access_at_length(start,root,path,path ? strlen(path) : 0,mode,follow_final); }

int kernel_vfs_access_at_length(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path, size_t length, unsigned mode, int follow_final)
{
    struct kernel_vfs_path *target __attribute__((cleanup(release_path_pin))) = 0;
    struct kernel_vfs_stat stat;
    struct kernel_vfs_path terminal;
    terminal.references=0;
    int result=stat_at_resolved(start,root,path,length,follow_final,
        &stat,&target,&terminal,NULL);
    return result ? result : access_check(&stat,target ? target->file.mount : NULL,
                         target ? target->file.private_data : NULL,mode);
}

int kernel_vfs_stat_path(struct kernel_vfs_mount *mount, const char *path,
                         int follow_final, struct kernel_vfs_stat *stat)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_stat_at(root, root, path, follow_final, stat);
    (void)kernel_vfs_path_release(&root);
    return result;
}

int kernel_vfs_mknod_at(struct kernel_vfs_path *start,
                        struct kernel_vfs_path *root, const char *input,
                        uint32_t mode, uint32_t device,uint32_t umask)
{
    if (!start || !start->file.mount || !start->file.mount->private_data)
        return -KERNEL_EINVAL;
    uint32_t type = mode & KERNEL_VFS_S_IFMT;
    if (type == KERNEL_VFS_S_IFDIR) return -KERNEL_EPERM;
    if (type != 0 && type != KERNEL_VFS_S_IFREG && type != KERNEL_VFS_S_IFCHR &&
        type != KERNEL_VFS_S_IFBLK && type != KERNEL_VFS_S_IFIFO && type != KERNEL_VFS_S_IFSOCK)
        return -KERNEL_EINVAL;
    if (!type) type = KERNEL_VFS_S_IFREG;
    VFS_PATH_WALK(walk,start,root);
    struct kernel_vfs_path *path = 0;
    char name[256] = {0};
    int result = mutation_path(start, root, input, 0, 1, 0, 2,
                                &path, name, &walk);
    if (result) return result;
    if (!name[0]) {
        result = -KERNEL_EEXIST;
    } else {
        struct kernel_vfs_instance *instance = path->file.mount->private_data;
        result = kernel_vfs_mount_is_readonly(path->file.mount) ? -KERNEL_EROFS : directory_mutation_allowed(path,NULL);
        if (!result && (type==KERNEL_VFS_S_IFCHR || type==KERNEL_VFS_S_IFBLK) &&
            !kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_MKNOD)) result=-KERNEL_EPERM;
        if (!result && (type==KERNEL_VFS_S_IFBLK || (type==KERNEL_VFS_S_IFCHR && device)) &&
            kernel_bpf_device_active())
            result=kernel_bpf_device_check(type==KERNEL_VFS_S_IFCHR ? KERNEL_DEVICE_CHAR : KERNEL_DEVICE_BLOCK,
                device,KERNEL_DEVICE_MKNOD);
        if (!result && !instance->ops->mknod) result = -KERNEL_ENOTSUP;
        if (!result && capture_create_handle(instance)) {
            result = create_notified_entry(path,name,type|(mode&07777U),device,NULL,umask);
        } else if (!result) {
            result = instance->ops->mknod(instance, kernel_vfs_path_inode(path), name, type, mode, device,umask);
            if (!result) notify_child(path,name,VFS_NOTIFY_CREATE,NULL,NULL);
        }
    }
    if (!result) result=sync_directory_change(&walk,path->file.mount);
    (void)kernel_vfs_path_release(&path);
    return result;
}

struct bpf_object;
int kernel_bpffs_pin_inode(struct kernel_vfs_instance *,uint64_t,const char *,struct bpf_object *,uint32_t);
int kernel_vfs_bpf_pin_at(struct kernel_vfs_path *start,struct kernel_vfs_path *root,
    const char *input,struct bpf_object *object,uint32_t umask)
{
    VFS_PATH_WALK(walk,start,root);
    struct kernel_vfs_path *parent=0;
    char name[256]={0};
    int result=mutation_path(start,root,input,0,1,0,2,&parent,name,&walk);
    if(result)return result;
    result=!name[0]?-KERNEL_EEXIST:
        kernel_vfs_mount_is_readonly(parent->file.mount)?-KERNEL_EROFS:
        directory_mutation_allowed(parent,NULL);
    if(!result)result=kernel_bpffs_pin_inode(parent->file.mount->private_data,
        kernel_vfs_path_inode(parent),name,object,umask);
    if(!result)notify_child(parent,name,VFS_NOTIFY_CREATE,NULL,NULL);
    if(kernel_vfs_path_release(&parent))__builtin_trap();
    return result;
}

int kernel_vfs_socket_bind_at(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *input, uint32_t mode,
    struct kernel_vfs_path **owner,uint32_t umask)
{
    if (!start || !root || !input || !owner || *owner ||
        !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);
    struct kernel_vfs_path *parent=NULL;
    char name[256]={0};
    int result=mutation_path(start,root,input,0,1,0,2,&parent,name,&walk);
    if (!result) {
        if (!name[0]) result=-KERNEL_EEXIST;
        else result=create_at_parent(&parent,name,KERNEL_VFS_S_IFSOCK|(mode&07777U),NULL,owner,
            umask,UINT32_MAX,&walk);
    }
    if (!result) {
        result=sync_directory_change(&walk,parent->file.mount);
        if (result && kernel_vfs_path_release(owner)) __builtin_trap();
    }
    if (parent && kernel_vfs_path_release(&parent)) __builtin_trap();
    return result;
}

int kernel_vfs_socket_lookup_at(struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *input, struct kernel_vfs_path **owner)
{
    if (!owner || *owner) return -KERNEL_EINVAL;
    struct kernel_vfs_path *path=NULL;
    int result=kernel_vfs_path_resolve(start,root,input,1,&path);
    if (!result) result=kernel_vfs_path_permission(path,KERNEL_VFS_MAY_WRITE);
    if (!result && (kernel_vfs_path_mode(path)&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFSOCK)
        result=-KERNEL_ECONNREFUSED;
    if (!result) *owner=path;
    else if (path && kernel_vfs_path_release(&path)) __builtin_trap();
    return result;
}

int kernel_vfs_mkdir_at(struct kernel_vfs_path *start,
                        struct kernel_vfs_path *root, const char *input,
                        uint32_t mode,uint32_t umask)
{
    if (!start || !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);
    walk.cached_prefix=true;
    walk.mkdir=true;

    struct kernel_vfs_path *path = 0;
    char name[256] = {0};
    int result = mutation_path(start, root, input, 0, 1, 1, 2,
                                &path, name, &walk);
    if (result) return result;
    result = !name[0] ? -KERNEL_EEXIST :
                 kernel_vfs_mount_is_readonly(path->file.mount) ? -KERNEL_EROFS :
                 directory_mutation_allowed(path,NULL);
    struct kernel_vfs_instance *instance = path->file.mount->private_data;
    if (!result && capture_create_handle(instance)) {
        result = create_notified_entry(path,name,KERNEL_VFS_S_IFDIR|(mode&07777U),0,NULL,umask);
    } else if (!result) {
        result=vfs_mkdir_raw(path->file.mount,kernel_vfs_path_inode(path),name,mode,umask);
        if (!result) notify_child(path,name,VFS_NOTIFY_CREATE|VFS_NOTIFY_ISDIR,NULL,NULL);
    }
    if (!result) result=sync_directory_change(&walk,path->file.mount);
    (void)kernel_vfs_path_release(&path);
    return result;
}

int kernel_vfs_mkdir(struct kernel_vfs_mount *mount, const char *path,
                     uint32_t mode)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_mkdir_at(root, root, path, mode,0);
    (void)kernel_vfs_path_release(&root);
    return result;
}

static int path_is_mountpoint(const struct kernel_vfs_path *path)
{
    /* A file mount sets this sticky bit under the parent writer.
     * Directory edges can also move during pivot_root. */
    if ((path->file.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR &&
        !__atomic_load_n(&path->dentry->mountpoint_seen,__ATOMIC_ACQUIRE)) return 0;
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    return path->dentry->mountpoints!=0;
}
struct unlink_lookup {
    struct kernel_vfs_path storage;
    size_t name_length;
};
static int rename_parent(struct kernel_vfs_path *, struct kernel_vfs_path *,
    const char *, struct kernel_vfs_path **, char [256], int *, int *,
    struct vfs_path_walk *, struct unlink_lookup *);

/* Parent and inode writers stabilize the name and its embedded open file.
 * The backend must still account for internal inode owners. */
static bool unlink_exclusive_name_locked(struct kernel_vfs_path *path)
{
    struct kernel_vfs_dentry *entry = path->dentry;
    return __atomic_load_n(&path->references, __ATOMIC_ACQUIRE) == 1 &&
        __atomic_load_n(&entry->references, __ATOMIC_ACQUIRE) == 1U + entry->cached &&
        !entry->mountpoints;
}

static bool unlink_sole_opener(struct kernel_vfs_node *node)
{
    return __atomic_load_n(&node->open_files, __ATOMIC_ACQUIRE)==1 &&
        !node->exec_users && !node->write_openers;
}

static bool unlink_exclusive_name(struct kernel_vfs_path *path, struct kernel_vfs_node *node)
{
    if (!kernel_lock_held(&node->io_lock, 1) || !unlink_sole_opener(node) ||
        __atomic_load_n(&node->instance->notify_ops, __ATOMIC_ACQUIRE) ||
        fanotify_ops(node->instance)) return false;
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    return unlink_exclusive_name_locked(path);
}

#if BOAROS_USER_SMP
/* An observer may have registered since admission. The callers still
 * own their individual identities until we complete their offers. */
static void notify_unlink_batch(struct vfs_unlink_item *first,
    struct kernel_lock_offer **offers,unsigned count)
{
    struct kernel_io_context *io=kernel_io_context_inline();
    const struct kernel_file_io_actor *saved=io->file_actor;
    struct kernel_file_io_actor actor={0};
    for (unsigned i=0;i<count;i++) {
        struct vfs_unlink_item *item=i ? (struct vfs_unlink_item *)offers[i-1] : first;
        struct kernel_task *caller=item->caller;
        actor.task=caller;
        actor.pid=caller->group_leader->identities[KERNEL_PID_TGID].identity;
        actor.tid=caller->identities[KERNEL_PID_TID].identity;
        io->file_actor=&actor;
        notify_child(item->parent,item->name,VFS_NOTIFY_DELETE,&item->leaf->file,NULL);
    }
    io->file_actor=saved;
}

/* The waiters already resolved and pinned their parents. Borrow only a
 * consecutive prefix of plain removals from this writer's FIFO. All
 * credentials, names and victim pins survive until the caller wakes. */
static __attribute__((noinline)) bool unlink_waiting_names(
    struct kernel_lock_guard *writer,struct vfs_unlink_item *first)
{
    struct kernel_lock_offer *offers[VFS_UNLINK_BATCH-1];
    unsigned waiting=kernel_rwlock_peek_offers(writer,offers,VFS_UNLINK_BATCH-1);
    if (!waiting) return false;
    struct kernel_vfs_path *parent=first->parent;
    struct kernel_vfs_node *dir=parent->file.private_data;
    struct kernel_vfs_instance *instance=dir->instance;
    if (dir->unlinked || kernel_vfs_mount_is_readonly(parent->file.mount) ||
        __atomic_load_n(&instance->notify_ops,__ATOMIC_ACQUIRE) || fanotify_ops(instance) ||
        inode_permission(dir,KERNEL_VFS_MAY_EXEC|KERNEL_VFS_MAY_WRITE,1,false)) return false;
    struct vfs_unlink_item *batch[VFS_UNLINK_BATCH];
    unsigned count=0, locked=0;
    bool done=false;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for (unsigned i=0;i<=waiting;i++) {
            struct vfs_unlink_item *item=i ? (struct vfs_unlink_item *)offers[i-1] : first;
            if (item->parent->file.mount!=parent->file.mount ||
                item->parent->dentry!=parent->dentry || item->credentials!=first->credentials)
                break;
            struct kernel_vfs_dentry *entry=find_child_name(parent->dentry,item->name,item->length);
            if (!entry || !entry->cached || entry->mountpoints ||
                (entry->file.mode & KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG ||
                __atomic_load_n(&entry->references,__ATOMIC_ACQUIRE)!=1 || dentry_acquire(entry))
                break;
            path_init(item->leaf,parent->file.mount,entry,true,true);
            /* I/O lock order follows node address. A duplicate inode is never
             * eligible for exclusive retirement, including two hard links. */
            uintptr_t key=(uintptr_t)entry->file.private_data;
            unsigned j=count;
            while (j && (uintptr_t)batch[j-1]->leaf->file.private_data>key) {
                batch[j]=batch[j-1];
                j--;
            }
            batch[j]=item;
            count++;
        }
    }
    if (count<2) goto out;
    for (unsigned i=0;i<count;i++) {
        struct vfs_unlink_item *item=batch[i];
        struct kernel_vfs_node *node=item->leaf->file.private_data;
        if ((i && kernel_vfs_file_inode(&batch[i-1]->leaf->file)==node->inode) ||
            !kernel_rwlock_try_write(&node->io_lock,item->inode)) goto out;
        locked++;
        if (!unlink_sole_opener(node) || directory_target_allowed(parent,item->leaf)) goto out;
    }
    /* All targets now have an I/O writer. Check the remaining path
     * references in one snapshot after the last lock acquisition. */
    if (__atomic_load_n(&instance->notify_ops,__ATOMIC_ACQUIRE) || fanotify_ops(instance)) goto out;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for (unsigned i=0;i<count;i++)
            if (!unlink_exclusive_name_locked(batch[i]->leaf)) goto out;
    }
    if (!instance->ops->remove_batch(batch,count,writer)) goto out;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for (unsigned i=0;i<count;i++)
            if (detach_path(batch[i]->leaf->dentry)) __builtin_trap();
    }
    done=true;
out:
    while (locked) kernel_lock_scope_release(batch[--locked]->inode);
    if (done) {
        if (__atomic_load_n(&instance->notify_ops,__ATOMIC_ACQUIRE) || fanotify_ops(instance))
            notify_unlink_batch(first,offers,count);
        kernel_rwlock_complete_offers(writer,offers,count-1);
    }
    else for (unsigned i=0;i<count;i++) {
        struct kernel_vfs_path *leaf=batch[i]->leaf;
        dentry_release(&leaf->dentry);
        leaf->references=0;
    }
    return done;
}
#endif

int kernel_vfs_unlink_at(struct kernel_vfs_path *start,
                         struct kernel_vfs_path *root, const char *input,
                         int directory)
{
    if (!start || !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);
    struct namespace_guards directories __attribute__((cleanup(namespace_guards_release)))={0};
    KERNEL_LOCK_SCOPE(inode_guard);
    struct kernel_vfs_path *parent = 0, *path = 0;
    struct kernel_vfs_path leaf = {0};
    struct kernel_page_cache_disposal disposal;
    disposal.node=NULL;
    char name[256];
    int special, trailing;
    const char *non_slash=input;
    while (*non_slash=='/') ++non_slash;
    if (non_slash!=input && !*non_slash)
        return directory ? -KERNEL_EBUSY : -KERNEL_EISDIR;
    /* Only resolve the parent here. The final name remains protected by
     * the same namespace writer from lookup through removal. */
    walk.cached_prefix=true;
    struct unlink_lookup lookup;
    int result = rename_parent(start, root, input, &parent, name, &special, &trailing, &walk, &lookup);
    if (result) return result;
    if (special) {
        (void)kernel_vfs_path_release(&parent);
        return !directory ? -KERNEL_EISDIR : special == 1 ? -KERNEL_EINVAL : -KERNEL_ENOTEMPTY;
    }
#if BOAROS_USER_SMP
    struct kernel_vfs_node *dir=parent->file.private_data;
    struct kernel_task *caller=arch_current_thread_get();
    if (!directory && !trailing && dir->instance->ops->remove_batch &&
        caller && caller->arch.user_mode && !caller->io_context.file_actor &&
        namespace_is_parallel(dir->instance) && !kernel_lock_held(&dir->namespace_lock,0)) {
        struct vfs_unlink_item item={.caller=caller,.parent=parent,.leaf=&leaf,.credentials=kernel_credentials_current(),
            .name=name,.length=lookup.name_length,.inode=&inode_guard,.disposal=&disposal};
        result=path_walk_change_mode(&walk,parent,1,0,1,&item.offer);
        if (!result && (item.offer.completed ||
            (item.offer.queued && unlink_waiting_names(&walk.guard.lock,&item)))) {
            path=&leaf;
            goto Finish;
        }
    } else
#endif
        result=path_walk_select_mode(&walk,parent,1,0);
    if (result) goto Finish;
    if (!directory && kernel_vfs_mount_is_readonly(parent->file.mount)) {
        result = -KERNEL_EROFS;
        goto Finish;
    }
    /* Keep basename lookup and removal in one namespace operation; a racing
     * rename must not redirect unlink to the object's new name. */
    if (!directory) walk.component = &leaf;
    result = path_lookup_locked_mode(parent, name, lookup.name_length, &path, 1, &walk, true, true, NULL);
    walk.component = NULL;
    if (result) goto Finish;
    if (directory && namespace_is_parallel(parent->file.mount->private_data) &&
        path->file.mount==parent->file.mount) {
        struct kernel_vfs_node *pnode=parent->file.private_data;
        struct kernel_vfs_node *child=path->file.private_data;
        /* A parent held exclusively in inode order already stabilizes this
         * name. Only the reverse order needs a drop, reacquire and rewalk. */
        if (pnode->inode < child->inode && walk.guard.lock.write &&
            walk.guard.lock.lock==&pnode->namespace_lock) {
            namespace_node_lock(child,&directories.guard[0],1);
            directories.count=1;
        } else for (;;) {
            /* Replace only directory qualification; the mount mutation owner
             * spans both the old and ordered multi-directory lock sets. */
            kernel_vfs_namespace_guard_release(&walk.guard);
            struct kernel_vfs_node *nodes[2]={parent->file.private_data,path->file.private_data};
            result=namespace_nodes_lock(&directories,nodes,2);
            if (result) goto Finish;
            struct kernel_vfs_path *verified=NULL;
            result=path_lookup_locked(parent,name,lookup.name_length,&verified);
            if (result) goto Finish;
            if (verified==path) { (void)kernel_vfs_path_release(&verified);break; }
            namespace_guards_release(&directories);
            (void)kernel_vfs_path_release(&path);path=verified;
            if (path->file.mount!=parent->file.mount) { result=-KERNEL_EBUSY;goto Finish; }
        }
    }
    if (path->file.mount != parent->file.mount || path_is_mountpoint(path)) result = -KERNEL_EBUSY;
    else if (trailing && (path->file.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR)
        result = -KERNEL_ENOTDIR;
    else if (directory && kernel_vfs_mount_is_readonly(parent->file.mount)) result = -KERNEL_EROFS;
    else {
        struct kernel_vfs_node *node = path->file.private_data;
        const struct kernel_vfs_backend *ops = node->instance->ops;
        namespace_inode_lock(node, &inode_guard);
        result = directory_mutation_allowed(parent,path);
        if (!result) {
            uint64_t directory_inode = kernel_vfs_path_inode(parent);
            if (ops->remove_resolved)
                result = ops->remove_resolved(parent->file.mount, directory_inode, name,
                    node, directory, unlink_exclusive_name(path, node), &disposal);
            else result = directory ? vfs_rmdir_raw(parent->file.mount, directory_inode, name)
                                    : vfs_unlink_raw(parent->file.mount, directory_inode, name);
        }
    }
    if (!result) {
        {
            KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
            if (detach_path(path->dentry)) __builtin_trap();
        }
        struct kernel_vfs_node *node=path->file.private_data;
        if (!directory && !node->retired)
            notify_link_count(path);
        notify_child(parent,name,VFS_NOTIFY_DELETE|(directory?VFS_NOTIFY_ISDIR:0),&path->file,NULL);
    }
Finish:
    kernel_lock_scope_release(&inode_guard);
    namespace_guards_release(&directories);
    /* The name and its notification are final. Last-close cleanup needs
     * the pinned victim and mount, not the parent directory writer. */
    if (!result) {
        kernel_vfs_namespace_guard_release(&walk.guard);
        if (disposal.node) kernel_page_cache_dispose(&disposal);
        result=sync_changed_metadata(parent->file.mount,VFS_MS_SYNC_FLAGS);
    }
    if (path) (void)kernel_vfs_path_release(&path);
    (void)kernel_vfs_path_release(&parent);
    return result;
}

static int unlink_root(struct kernel_vfs_mount *mount, const char *path,
                        int directory)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_unlink_at(root, root, path, directory);
    (void)kernel_vfs_path_release(&root);
    return result;
}

int kernel_vfs_unlink(struct kernel_vfs_mount *mount, const char *path)
{
    return unlink_root(mount, path, 0);
}

int kernel_vfs_rmdir(struct kernel_vfs_mount *mount, const char *path)
{
    return unlink_root(mount, path, 1);
}

int kernel_vfs_link_at(struct kernel_vfs_path *source,
                       struct kernel_vfs_path *start,
                       struct kernel_vfs_path *root, const char *input)
{
    if (!start || !start->file.mount || !start->file.mount->private_data)
        return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);
    KERNEL_LOCK_SCOPE(inode_guard);
    struct kernel_vfs_path *parent = 0;
    char name[256] = {0};
    int result = mutation_path(start, root, input, 0, 1, 0, 2,
                                &parent, name, &walk);
    if (result) return result;
    struct kernel_vfs_instance *instance = parent->file.mount->private_data;
    /* 目标存在优先于跨挂载；NULL 源表示已 pin 的无路径 pipe/socket OFD。 */
    if (!name[0]) result = -KERNEL_EEXIST;
    else if (kernel_vfs_mount_is_readonly(parent->file.mount)) result = -KERNEL_EROFS;
    else if ((result=directory_mutation_allowed(parent,NULL))) {}
    else if (!source || source->file.mount != parent->file.mount)
        result = -KERNEL_EXDEV;
    else if ((source->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ||
             !instance->ops->link) result = -KERNEL_EPERM;
    else {
        struct kernel_vfs_node *node = source->file.private_data;
        namespace_inode_lock(node, &inode_guard);
        /* dentry 可已摘除但 inode 仍有别名；只有最后链接消失才禁止复活。 */
        if (node->unlinked && (!node->tmpfile_linkable || !instance->ops->link_tmpfile)) result=-KERNEL_ENOENT;
        else if (kernel_vfs_node_attributes(node)&KERNEL_VFS_INODE_PROTECTED) result=-KERNEL_EPERM;
        else {
            result=node->unlinked ? instance->ops->link_tmpfile(node,
                    kernel_vfs_path_inode(parent),name) :
                instance->ops->link(instance,node->inode,kernel_vfs_path_inode(parent),name);
            if (!result) { node->unlinked=0; node->tmpfile_linkable=0; }
        }
    }
    if (!result) {
        notify_link_count(source);
        notify_child(parent,name,VFS_NOTIFY_CREATE,&source->file,NULL);
    }
    kernel_lock_scope_release(&inode_guard);
    if (!result) result=sync_directory_change(&walk,parent->file.mount);
    (void)kernel_vfs_path_release(&parent);
    return result;
}

int kernel_vfs_symlink_at(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root, const char *target,
                          const char *input)
{
    if (!start || !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,start,root);

    struct kernel_vfs_path *path = 0;
    char name[256] = {0};
    if (!start || !target || !target[0]) return -KERNEL_EINVAL;
    int result = mutation_path(start, root, input, 0, 1, 0, 2,
                                &path, name, &walk);
    if (result) return result;
    struct kernel_vfs_instance *instance = path->file.mount->private_data;
    result = !name[0] ? -KERNEL_EEXIST :
             kernel_vfs_mount_is_readonly(path->file.mount) || !instance->ops->symlink ? -KERNEL_EROFS :
             directory_mutation_allowed(path,NULL);
    if (!result && capture_create_handle(instance)) {
        result = create_notified_entry(path,name,KERNEL_VFS_S_IFLNK|0777U,0,target,0);
    } else if (!result) {
        result=instance->ops->symlink(instance,kernel_vfs_path_inode(path),target,name);
        if (!result) notify_child(path,name,VFS_NOTIFY_CREATE,NULL,NULL);
    }
    if (!result) result=sync_directory_change(&walk,path->file.mount);
    (void)kernel_vfs_path_release(&path);
    return result;
}

int kernel_vfs_symlink(struct kernel_vfs_mount *mount, const char *target,
                       const char *path)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_symlink_at(root, root, target, path);
    (void)kernel_vfs_path_release(&root);
    return result;
}

int kernel_vfs_readlink_at(struct kernel_vfs_path *start,
                           struct kernel_vfs_path *root, const char *path,
                           char *buffer, size_t size, size_t *bytes_read)
{
    if (!start || !start->file.mount || !start->file.mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_path terminal;
    terminal.references=0;
    struct kernel_vfs_path *resolved = 0;
    if (!path || !buffer || !bytes_read || !size) return -KERNEL_EINVAL;
    const struct vfs_walk_readlink link = {buffer, size, bytes_read};
    VFS_PATH_WALK(walk,start,root);
    walk.terminal = &terminal;
    walk.readlink = &link;
    walk.cached_prefix = true;
    int result = resolve_object(start, root, path, strlen(path), 0, 0, 0, VFS_TRAILING_FOLLOW,
                                &resolved, NULL, &walk);
    path_walk_release(&walk);
    if (!result && resolved) {
        result = kernel_vfs_path_readlink(resolved, buffer, size, bytes_read);
        (void)kernel_vfs_path_release(&resolved);
    }
    return result;
}

int kernel_vfs_readlink(struct kernel_vfs_mount *mount, const char *path,
                        char *buffer, size_t size, size_t *bytes_read)
{
    struct kernel_vfs_path *root = 0;
    int result = mount_root_path(mount, &root);
    if (result) return result;
    result = kernel_vfs_readlink_at(root, root, path, buffer, size, bytes_read);
    (void)kernel_vfs_path_release(&root);
    return result;
}

static int rename_parent(struct kernel_vfs_path *start,
                          struct kernel_vfs_path *root, const char *input,
                          struct kernel_vfs_path **parent, char name[256],
                          int *special, int *trailing, struct vfs_path_walk *walk,
                          struct unlink_lookup *removing)
{
    if (!input[0]) return -KERNEL_ENOENT;
    size_t length = strlen(input), end = length, begin;
    if (length >= KERNEL_FS_PATH_MAX) return -KERNEL_ENAMETOOLONG;
    *trailing = input[length - 1U] == '/';
    while (end && input[end - 1U] == '/') end--;
    begin = end;
    while (begin && input[begin - 1U] != '/') begin--;
    if (end - begin > 255U) return -KERNEL_ENAMETOOLONG;
    if (removing) removing->name_length=end-begin;
    memcpy(name, input + begin, end - begin);
    name[end - begin] = 0;
    *special = end==0 ? 3 : name[0]!='.' ? 0 :
        name[1]==0 ? 1 : name[1]=='.' && !name[2] ? 2 : 0;
    if (!begin) {
        struct kernel_vfs_path *base = end ? start : root;
        int result = kernel_vfs_path_acquire(base);
        if (!result) {
            *parent=base;
            if (!removing || *special) result=path_walk_select_mode(walk,base,0,0);
            if (result && kernel_vfs_path_release(parent)) __builtin_trap();
        }
        return result;
    }
    if (removing && root && !*special && !*trailing && length<=256U) {
        size_t first=0;
        while (first<begin && input[first]=='/') first++;
        size_t last=first;
        while (last<begin && input[last]!='/') last++;
        size_t next=last;
        while (next<begin && input[next]=='/') next++;
        if (first<last) {
            *parent=cached_mutation_parent(walk,&removing->storage,input[0]=='/' ? root : start,
                input,length,&first,last,next);
            if (*parent) return 0;
        }
    }
    return resolve_object(start,root,input,begin,1,0,0,VFS_TRAILING_FOLLOW,parent,NULL,walk);
}

static void notify_move_pair(struct kernel_vfs_instance *instance,
    const struct kernel_vfs_path *old_parent,const struct kernel_vfs_path *new_parent,
    const struct kernel_vfs_path *moved,const char *old_name,const char *new_name)
{
    uint32_t dir=(moved->file.mode&KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR?VFS_NOTIFY_ISDIR:0;
    const struct kernel_fanotify_ops *fanotify = fanotify_interest(instance,
        VFS_NOTIFY_RENAME | VFS_NOTIFY_MOVED_FROM | VFS_NOTIFY_MOVED_TO);
    if (fanotify)
        fanotify->notify_entry(old_parent, old_name, &moved->file, NULL,
                               new_parent, new_name, dir);
    if (!__atomic_load_n(&instance->notify_ops, __ATOMIC_ACQUIRE)) return;
    static uint32_t rename_cookie;
    uint32_t cookie=__atomic_add_fetch(&rename_cookie,1,__ATOMIC_RELAXED);
    if (!cookie) cookie=__atomic_add_fetch(&rename_cookie,1,__ATOMIC_RELAXED);
    notify_inode(instance,kernel_vfs_path_inode(old_parent),VFS_NOTIFY_MOVED_FROM|dir,cookie,old_name,0);
    notify_inode(instance,kernel_vfs_path_inode(new_parent),VFS_NOTIFY_MOVED_TO|dir,cookie,new_name,0);
}

static int vfs_rename_at(struct kernel_vfs_path *old_start,
                         struct kernel_vfs_path *new_start,
                         struct kernel_vfs_path *root,
                         const char *old_input, const char *new_input,
                         unsigned flags,char (*components)[256],int *sync_error)
{
    if (!old_start || !old_start->file.mount || !old_start->file.mount->private_data) return -KERNEL_EINVAL;
    VFS_PATH_WALK(walk,old_start,root);
    VFS_NAMESPACE_SCOPE(topology_guard);
    struct namespace_guards directories __attribute__((cleanup(namespace_guards_release)))={0};
    KERNEL_LOCK_SCOPE(inode_guard);
    KERNEL_LOCK_SCOPE(source_inode_guard);

    struct kernel_vfs_path *source = 0, *target = 0, *new_parent = 0;
    struct kernel_vfs_path *source_parent = 0;
    const char *old_component=old_input,*missing=new_input;
    char *new_name = 0;
    char *exchange_name = NULL;
    struct kernel_vfs_rename_result renamed = {0};
    int old_special=0,new_special=0,old_trailing=0,new_trailing=0;
    int result;
    bool exchange=(flags&2U)!=0;
    if ((flags & ~7U) || ((flags & 2U) && (flags & 5U))) return -KERNEL_EINVAL;
    if (components && (flags & KERNEL_VFS_LAYER_WHITEOUT)) return -KERNEL_ENOTSUP;
    if (!old_start || !new_start || !root || !old_input || !new_input)
        return -KERNEL_EINVAL;
    if (components) {
        result=rename_parent(old_start,root,old_input,&source_parent,components[0],
            &old_special,&old_trailing,&walk,NULL);
        if (result) goto Finish;
        result=rename_parent(new_start,root,new_input,&new_parent,components[1],
            &new_special,&new_trailing,&walk,NULL);
        if (result) goto Finish;
        old_component=components[0];
        missing=components[1];
    } else {
        /* OverlayFS has already resolved the directories and final names. */
        result=kernel_vfs_path_acquire(old_start);
        if (result) goto Finish;
        source_parent=old_start;
        result=kernel_vfs_path_acquire(new_start);
        if (result) goto Finish;
        new_parent=new_start;
    }
    if (source_parent->file.mount != new_parent->file.mount) {
        result = -KERNEL_EXDEV;
        goto Finish;
    }
    struct kernel_vfs_instance *adapter = source_parent->file.mount->private_data;
    if ((flags & KERNEL_VFS_LAYER_WHITEOUT) && !adapter->layer_whiteout) {
        result=-KERNEL_EXDEV;goto Finish;
    }
    if (exchange && (adapter->ops->exchange_support==KERNEL_VFS_EXCHANGE_NONE ||
        (components && adapter->ops->exchange_support==KERNEL_VFS_EXCHANGE_LAYER))) {
        result=-KERNEL_EOPNOTSUPP;goto Finish;
    }
    if (old_special) { result = -KERNEL_EBUSY; goto Finish; }
    if (new_special) { result = flags & 1U ? -KERNEL_EEXIST : -KERNEL_EBUSY; goto Finish; }
    result=path_walk_select_mode(&walk,source_parent,1,0);
    if (result) goto Finish;
    if (kernel_vfs_mount_is_readonly(source_parent->file.mount) || !adapter->ops->rename) {
        result = -KERNEL_EROFS;
        goto Finish;
    }
    if (namespace_is_parallel(adapter)) {
        /* No directory guard crosses the topology acquisition. The stable
         * parent owners survive this handoff and are rechecked below. */
        kernel_vfs_namespace_guard_release(&walk.guard);
        kernel_vfs_namespace_lock(source_parent->file.mount,&topology_guard);
        struct kernel_vfs_node *nodes[2]={source_parent->file.private_data,new_parent->file.private_data};
        result=namespace_nodes_lock(&directories,nodes,2);
        if (result) goto Finish;
    }
LookupNames:
    result = path_lookup_locked(source_parent, old_component,
                                    strlen(old_component), &source);
    if (result) goto Finish;
    if (source->file.mount != source_parent->file.mount) {
        result = -KERNEL_EBUSY;
        goto Finish;
    }
    result = path_lookup_locked(new_parent, missing, strlen(missing), &target);
    if (result && result != -KERNEL_ENOENT) goto Finish;
    if (target && target->file.mount != new_parent->file.mount) {
        result = -KERNEL_EBUSY;
        goto Finish;
    }
    if (namespace_is_parallel(adapter) &&
        (((source->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR) ||
         (target && (target->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR))) {
        struct kernel_vfs_node *nodes[4]={source_parent->file.private_data,new_parent->file.private_data};
        unsigned count=2;
        if ((source->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)
            nodes[count++]=source->file.private_data;
        if (target && (target->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)
            nodes[count++]=target->file.private_data;
        namespace_guards_release(&directories);
        result=namespace_nodes_lock(&directories,nodes,count);
        if (result) goto Finish;
        struct kernel_vfs_path *verified_source=NULL,*verified_target=NULL;
        result=path_lookup_locked(source_parent,old_component,strlen(old_component),&verified_source);
        if (!result) {
            result=path_lookup_locked(new_parent,missing,strlen(missing),&verified_target);
            if (result==-KERNEL_ENOENT) result=0;
        }
        int same=!result && verified_source==source && verified_target==target;
        if (verified_target) (void)kernel_vfs_path_release(&verified_target);
        if (verified_source) (void)kernel_vfs_path_release(&verified_source);
        if (result) goto Finish;
        if (!same) {
            namespace_guards_release(&directories);
            if (target) (void)kernel_vfs_path_release(&target);
            (void)kernel_vfs_path_release(&source);
            struct kernel_vfs_node *parents[2]={source_parent->file.private_data,new_parent->file.private_data};
            result=namespace_nodes_lock(&directories,parents,2);
            if (result) goto Finish;
            goto LookupNames;
        }
    }
    if ((flags & 1U) && target) { result = -KERNEL_EEXIST; goto Finish; }
    if (exchange && !target) { result=-KERNEL_ENOENT;goto Finish; }
    if (path_is_mountpoint(source) || (target && path_is_mountpoint(target))) {
        result=-KERNEL_EBUSY;goto Finish;
    }
    if (((old_trailing || (new_trailing && !exchange)) &&
         (source->file.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) ||
        (new_trailing && exchange &&
         (target->file.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR)) {
        result = -KERNEL_ENOTDIR;
        goto Finish;
    }
    if (((struct kernel_vfs_node *)new_parent->file.private_data)->unlinked) {
        result = -KERNEL_ENOENT;
        goto Finish;
    }
    /* Moving a name preserves source EOF and mapping. Its path reference
     * retains the object; the backend owns ctime. Only a replaced inode can
     * become unlinked and race the last FD's data/cache cleanup. */
    struct kernel_vfs_node *source_node=source->file.private_data;
    struct kernel_vfs_node *target_node=target ? target->file.private_data : NULL;
    if (source_node==target_node) {result=0;goto Finish;}
    const struct kernel_credentials *actor=kernel_credentials_current();
    int source_identity=((struct kernel_vfs_node *)source_parent->file.private_data)->mode & 01000U;
    source_identity=source_identity && !kernel_credentials_capable(actor,KERNEL_CAP_FOWNER);
    source_identity=source_identity || adapter->ops->set_flags;
    if (source_identity && target_node && target_node!=source_node && (uintptr_t)target_node<(uintptr_t)source_node) {
        namespace_inode_lock(target_node,&inode_guard);
        namespace_inode_lock(source_node,&source_inode_guard);
    } else {
        if (source_identity) namespace_inode_lock(source_node,&source_inode_guard);
        if (target_node && target_node!=source_node) namespace_inode_lock(target_node,&inode_guard);
    }
    result=directory_mutation_allowed(source_parent,source);
    if (!result) result=directory_mutation_allowed(new_parent,target);
    if (!result && source_parent!=new_parent &&
        (source_node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)
        result=node_dac_permission(source_node,actor,2U);
    if (!result && exchange && source_parent!=new_parent &&
        (target_node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR)
        result=node_dac_permission(target_node,actor,2U);
    if (result) goto Finish;
    size_t new_length=strlen(missing);
    size_t exchange_length=exchange ? strlen(old_component) : 0;
    enum kernel_heap_status allocation = kernel_heap_allocate(source->heap,
                                  new_length + 1U, (void **)&new_name);
    if (allocation != KERNEL_HEAP_STATUS_OK) {
        result = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM
                                                        : -KERNEL_EIO;
        goto Finish;
    }
    memcpy(new_name, missing, new_length + 1U);
    if (exchange) {
        allocation=kernel_heap_allocate(target->heap,exchange_length+1U,(void **)&exchange_name);
        if (allocation) {
            result=allocation==KERNEL_HEAP_STATUS_EMPTY?-KERNEL_ENOMEM:-KERNEL_EIO;
            goto Finish;
        }
        memcpy(exchange_name,old_component,exchange_length+1U);
    }
    /* Parent and moved-directory qualifications span the backend transaction
     * and publication of dentry identity, including device sleeps. */
    result = adapter->ops->rename(adapter,
                 kernel_vfs_path_inode(source_parent), old_component,
                 kernel_vfs_path_inode(new_parent), new_name, flags, &renamed);
    if (result || !renamed.changed) goto Finish;
    if (exchange) {
        struct kernel_vfs_dentry *from=source->dentry,*to=target->dentry;
        struct kernel_vfs_dentry *parent=from->parent;
        char *from_name=from->name,*to_name=to->name;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            unindex_path(adapter,from);
            unindex_path(adapter,to);
            from->parent=to->parent;
            to->parent=parent;
            if (from->parent!=parent) path_topology_changed();
            from->name=new_name;
            to->name=exchange_name;
            index_path(adapter,from,new_length);
            index_path(adapter,to,exchange_length);
        }
        new_name=exchange_name=NULL;
        if (from_name!=from->initial_name) release_path(source->heap,from_name);
        if (to_name!=to->initial_name) release_path(target->heap,to_name);
        notify_move_pair(adapter,source_parent,new_parent,source,old_component,missing);
        notify_move_pair(adapter,new_parent,source_parent,target,missing,old_component);
        notify_self(&source->file,VFS_NOTIFY_MOVE_SELF);
        notify_self(&target->file,VFS_NOTIFY_MOVE_SELF);
        goto Finish;
    }
    if (target && target != source && renamed.replaced_inode !=
                      kernel_vfs_path_inode(target)) __builtin_trap();
    if ((!target || target == source) && renamed.replaced_inode) __builtin_trap();
    struct kernel_vfs_dentry *old_parent = source->dentry->parent;
    char *old_name = source->dentry->name;
    kernel_task_lock_guard irq = {0};
    kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
    if (target && target != source) {
        struct kernel_vfs_node *node = target->file.private_data;
        if (detach_path(target->dentry)) __builtin_trap();
        if (renamed.replaced_last_link) node->unlinked = 1U;
    }
    unindex_path(adapter,source->dentry);
    source->dentry->parent = new_parent->dentry;
    if (old_parent!=new_parent->dentry) path_topology_changed();
    if (dentry_acquire(new_parent->dentry)) __builtin_trap();
    source->dentry->name = new_name;
    index_path(adapter,source->dentry,new_length);
    kernel_task_lock_release(&irq);
    notify_move_pair(adapter,source_parent,new_parent,source,old_component,missing);
    if (target && target!=source)
        notify_link_count(target);
    notify_self(&source->file,VFS_NOTIFY_MOVE_SELF);
    new_name = 0;
    if (old_name != source->dentry->initial_name) release_path(source->heap, old_name);
    dentry_release(&old_parent);
Finish:
    if (inode_guard.lock && source_inode_guard.lock && inode_guard.previous==&source_inode_guard) {
        kernel_lock_scope_release(&inode_guard);kernel_lock_scope_release(&source_inode_guard);
    } else {
        kernel_lock_scope_release(&source_inode_guard);kernel_lock_scope_release(&inode_guard);
    }
    namespace_guards_release(&directories);
    kernel_vfs_namespace_guard_release(&topology_guard);
    if (!result && renamed.changed) {
        /* A dirsync error cannot undo a committed name. Let stacked callers
         * finish publishing the matching dentry before returning the error. */
        int error=sync_directory_change(&walk,source_parent->file.mount);
        if (renamed.sync_error) error=renamed.sync_error;
        if (sync_error) *sync_error=error;
        else result=error;
    }
    if (source_parent && walk.mount!=source_parent->file.mount) path_walk_release(&walk);
    if (new_name) release_path(source->heap, new_name);
    if (exchange_name) release_path(target->heap,exchange_name);
    if (new_parent) (void)kernel_vfs_path_release(&new_parent);
    if (target) (void)kernel_vfs_path_release(&target);
    if (source) (void)kernel_vfs_path_release(&source);
    if (source_parent) (void)kernel_vfs_path_release(&source_parent);
    return result;
}

int kernel_vfs_rename_at(struct kernel_vfs_path *old_start,struct kernel_vfs_path *new_start,
    struct kernel_vfs_path *root,const char *old_input,const char *new_input,unsigned flags)
{
    char components[2][256];
    return vfs_rename_at(old_start,new_start,root,old_input,new_input,flags,components,NULL);
}

int kernel_vfs_rename_layer_entries(struct kernel_vfs_path *old_parent,
    struct kernel_vfs_path *new_parent,const char *old_name,const char *new_name,unsigned flags)
{
    return kernel_vfs_rename_layer_commit(old_parent,new_parent,old_name,new_name,flags,NULL);
}

int kernel_vfs_rename_layer_commit(struct kernel_vfs_path *old_parent,
    struct kernel_vfs_path *new_parent,const char *old_name,const char *new_name,
    unsigned flags,int *sync_error)
{
    return vfs_rename_at(old_parent,new_parent,old_parent,old_name,new_name,flags,NULL,sync_error);
}

/* The identity index borrows registered nodes. Its embedded links require no
 * allocation; the list remains the bounded full-instance enumeration order. */
static unsigned node_height(const struct kernel_vfs_node *node)
{ return node ? node->index_height : 0; }
static void node_height_update(struct kernel_vfs_node *node)
{
    unsigned left = node_height(node->index_left), right = node_height(node->index_right);
    node->index_height = 1 + (left > right ? left : right);
}
static struct kernel_vfs_node *node_rotate_left(struct kernel_vfs_node *node)
{
    struct kernel_vfs_node *right = node->index_right;
    node->index_right = right->index_left; right->index_left = node;
    node_height_update(node); node_height_update(right); return right;
}
static struct kernel_vfs_node *node_rotate_right(struct kernel_vfs_node *node)
{
    struct kernel_vfs_node *left = node->index_left;
    node->index_left = left->index_right; left->index_right = node;
    node_height_update(node); node_height_update(left); return left;
}
static struct kernel_vfs_node *node_balance(struct kernel_vfs_node *node)
{
    node_height_update(node);
    int balance = (int)node_height(node->index_left) - (int)node_height(node->index_right);
    if (balance > 1) {
        if (node_height(node->index_left->index_left) < node_height(node->index_left->index_right))
            node->index_left = node_rotate_left(node->index_left);
        return node_rotate_right(node);
    }
    if (balance < -1) {
        if (node_height(node->index_right->index_right) < node_height(node->index_right->index_left))
            node->index_right = node_rotate_right(node->index_right);
        return node_rotate_left(node);
    }
    return node;
}
static struct kernel_vfs_node *node_index_insert(struct kernel_vfs_node *root,
    struct kernel_vfs_node *node, struct kernel_vfs_node **existing)
{
    if (!root) { node->index_height = 1; return node; }
    if (node->inode == root->inode) {
        if (!root->retired && !root->closed) {
            *existing = root;
            return root;
        }
        /* Disk inode reuse replaces only the index entry. The retired node
         * keeps its actual file/cache owners and enumeration link. */
        node->index_left = root->index_left; node->index_right = root->index_right;
        root->index_left = root->index_right = 0; root->index_height = 0;
        return node_balance(node);
    }
    struct kernel_vfs_node **child = node->inode < root->inode ?
        &root->index_left : &root->index_right;
    struct kernel_vfs_node *updated = node_index_insert(*child, node, existing);
    if (*existing) return root;
    *child = updated;
    return node_balance(root);
}
static struct kernel_vfs_node *node_index_pop_min(struct kernel_vfs_node *root,
                                                  struct kernel_vfs_node **minimum)
{
    if (!root->index_left) { *minimum = root; return root->index_right; }
    root->index_left = node_index_pop_min(root->index_left, minimum);
    return node_balance(root);
}
static struct kernel_vfs_node *node_index_remove(struct kernel_vfs_node *root,
                                                 struct kernel_vfs_node *node)
{
    if (!root) return 0;
    if (node->inode < root->inode) root->index_left = node_index_remove(root->index_left, node);
    else if (node->inode > root->inode) root->index_right = node_index_remove(root->index_right, node);
    else {
        if (root != node) return root; /* A newer incarnation owns this key. */
        struct kernel_vfs_node *replacement;
        if (!root->index_left) replacement = root->index_right;
        else if (!root->index_right) replacement = root->index_left;
        else {
            struct kernel_vfs_node *right = node_index_pop_min(root->index_right, &replacement);
            replacement->index_left = root->index_left; replacement->index_right = right;
            replacement = node_balance(replacement);
        }
        node->index_left = node->index_right = 0; node->index_height = 0;
        return replacement;
    }
    return node_balance(root);
}
static inline struct kernel_vfs_node *find_inode_node(struct kernel_vfs_instance *instance,
    uint64_t inode,bool remember_gap)
{
    uint64_t first=0,end=UINT64_MAX;
    struct kernel_vfs_node *node = instance->node_index;
    while (node) {
        if (inode == node->inode) return node->retired || node->closed ? 0 : node;
        if (inode<node->inode) {
            if (remember_gap) end=node->inode;
            node=node->index_left;
        } else {
            if (remember_gap) first=node->inode+1;
            node=node->index_right;
        }
    }
    if (remember_gap) {
        instance->stat_gap_first=first;
        instance->stat_gap_end=end;
    }
    return 0;
}

struct kernel_vfs_node *kernel_vfs_node_find(struct kernel_vfs_instance *instance,uint64_t inode)
{ return find_inode_node(instance,inode,false); }

/* The VFS state lock covers both the interval and inode publication.
 * Unlinking an index entry cannot add an inode to the interval. */
static struct kernel_vfs_node *find_stat_node(struct kernel_vfs_instance *instance,uint64_t inode)
{
    if (inode>=instance->stat_gap_first && inode<instance->stat_gap_end) return NULL;
    return find_inode_node(instance,inode,true);
}

struct kernel_vfs_node *kernel_vfs_node_pin(struct kernel_vfs_instance *instance, uint64_t inode)
{
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    struct kernel_vfs_node *node = kernel_vfs_node_find(instance, inode);
    if (node && kernel_vfs_node_acquire(node)) __builtin_trap();
    return node;
}

void kernel_vfs_cleanup_node(struct kernel_vfs_node *node)
{
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    node->next = node->instance->cleanup_nodes;
    node->instance->cleanup_nodes = node;
}

uint32_t kernel_vfs_internal_file_count(struct kernel_vfs_instance *instance)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    uint32_t count=instance->accounting_files;
    for (struct kernel_vfs_dentry *entry=instance->paths;entry;entry=entry->next) {
        if (count==UINT32_MAX) __builtin_trap();
        count++;
    }
    return count;
}
int kernel_vfs_nodes_internal_idle(struct kernel_vfs_instance *instance)
{
    KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
    if (instance->transient_owners) return 0;
    /* Preparation already counted canonical dentries and accounting handles.
     * Check for additional node owners such as cache and retirement callbacks. */
    for (struct kernel_vfs_node *node=instance->nodes;node;node=node->next) {
        unsigned pins = __atomic_load_n(&node->fanotify_pins, __ATOMIC_ACQUIRE);
        if (node->references != __atomic_load_n(&node->open_files, __ATOMIC_ACQUIRE) + pins) return 0;
    }
    return 1;
}
int kernel_vfs_nodes_idle(struct kernel_vfs_instance *instance, struct kernel_vfs_node *root)
{
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    return !instance->transient_owners && instance->nodes == root && (!root || !root->next);
}

static void node_retirement_end(struct kernel_vfs_instance *instance)
{
    KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
    if (!instance->transient_owners) __builtin_trap();
    instance->transient_owners--;
}

struct kernel_vfs_node *kernel_vfs_file_node(
    const struct kernel_vfs_file *file)
{
    if (file == 0 || file->state != VFS_FILE_STATE_LIVE ||
        file->private_data == 0) {
        return 0;
    }
    return file->private_data;
}

struct kernel_record_lock_state *kernel_vfs_node_record_locks(
    struct kernel_vfs_node *node)
{
    return node ? &node->record_locks : 0;
}

int kernel_vfs_node_acquire_refs(struct kernel_vfs_node *node,unsigned count)
{
    if (!node || node->closed) return -KERNEL_EINVAL;
    uint32_t references=__atomic_load_n(&node->references,__ATOMIC_ACQUIRE);
    for (;;) {
        if (!references || count>UINT32_MAX-references) return -KERNEL_EINVAL;
        if (__atomic_compare_exchange_n(&node->references,&references,references+count,1,
            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    }
}

int kernel_vfs_node_acquire(struct kernel_vfs_node *node)
{
    return kernel_vfs_node_acquire_refs(node,1U);
}

static void release_node_pin(struct kernel_vfs_node **owner)
{
    if (*owner && kernel_vfs_node_release(owner)) __builtin_trap();
}

void kernel_vfs_node_release_pinned_refs(struct kernel_vfs_node *node,unsigned count)
{
    if (__atomic_fetch_sub(&node->references,count,__ATOMIC_ACQ_REL)<=count) __builtin_trap();
}

unsigned kernel_vfs_node_release_nonfinal_refs(struct kernel_vfs_node *node,unsigned count)
{
    uint32_t references=__atomic_load_n(&node->references,__ATOMIC_RELAXED);
    for (;;) {
        if (references<count) __builtin_trap();
        unsigned released=count-(references==count);
        if (!released || __atomic_compare_exchange_n(&node->references,&references,
                references-released,1,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED))
            return released;
    }
}

int kernel_vfs_node_release(struct kernel_vfs_node **owner)
{
    struct kernel_vfs_node *node;
    int result;

    if (owner == 0 || *owner == 0) {
        return -KERNEL_EINVAL;
    }
    node = *owner;
    for (;;) {
        uint32_t references = __atomic_load_n(&node->references, __ATOMIC_ACQUIRE);
        if (references > 1U) {
            if (__atomic_compare_exchange_n(&node->references, &references, references - 1, 1,
                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { *owner = 0; return 0; }
            continue;
        }
        if (references != 1U) __builtin_trap();
        /* Weak lookup+pin and the final transition share the same protection. */
        kernel_task_lock_guard irq = {0};
        kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
        if (!__atomic_compare_exchange_n(&node->references, &references, 0, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) { kernel_task_lock_release(&irq); continue; }
        if (!kernel_file_mapping_empty(node) || node->fifo_pipe || node->cache_pages.rbh_root ||
            __atomic_load_n(&node->shared_write_bytes,__ATOMIC_ACQUIRE) ||
            node->dirty_cache_pages.tree.rbh_root || node->dirty_cache_pages.count ||
#if BOAROS_MAX_CPUS > 1
            node->dirty_cache_pages.staged ||
#endif
            node->dirty_cache_pages.queue_next || node->dirty_cache_pages.queue_previous ||
            !kernel_record_lock_state_empty(&node->record_locks)) __builtin_trap();
        if (!node->previous || *node->previous != node || !node->instance->node_count)
            __builtin_trap();
        node->instance->node_index = node_index_remove(node->instance->node_index, node);
        *node->previous = node->next;
        if (node->next) node->next->previous = node->previous;
        node->previous = 0; node->next = 0;
        node->instance->node_count--;
        if (node->instance->transient_owners == SIZE_MAX) __builtin_trap();
        node->instance->transient_owners++;
        kernel_task_lock_release(&irq);
        break;
    }
    struct kernel_vfs_instance *instance = node->instance;
    if (__atomic_load_n(&node->cache_shadow_count, __ATOMIC_ACQUIRE))
        instance->ops->forget_cache_shadows(instance->page_cache, node);
    const struct kernel_fanotify_ops *fanotify = fanotify_ops(instance);
    if (fanotify) fanotify->retire_inode(node, true);
    kernel_flock_destroy(&node->flock_identity);
    lease_destroy(node);
    if (node->unlinked && !node->retired) {
        kernel_vfs_cleanup_node(node);
        node_retirement_end(instance);
        *owner = 0;
        return 0;
    }
    /* 摘出弱索引后，close 和 heap 释放仍持有实例；卸载必须看到这个 owner。 */
    if (!node->closed) {
        result = node->instance->ops->close_node(node);
        if (result != 0) {
            kernel_vfs_cleanup_node(node);
            node_retirement_end(instance);
            *owner = 0;
            return 0;
        }
        node->closed = 1U;
    }
    kernel_file_mapping_destroy(node);
    kernel_heap_release(node->instance->heap, node);
    node_retirement_end(instance);
    *owner = 0;
    return 0;
}

uint64_t kernel_vfs_node_size(const struct kernel_vfs_node *node)
{
    return __atomic_load_n(&node->size,__ATOMIC_ACQUIRE);
}

int kernel_vfs_node_cache_reporting(const struct kernel_vfs_node *node)
{
    return node && node->instance->page_cache && node->instance->ops->accessed_nowait &&
        (node->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG;
}

struct kernel_page_cache_dirty *kernel_vfs_node_dirty_pages(struct kernel_vfs_node *node)
{ return &node->dirty_cache_pages; }

void kernel_vfs_node_written(struct kernel_vfs_node *node, uint64_t end)
{
    if (end > node->size) __atomic_store_n(&node->size,end,__ATOMIC_RELEASE);
}

int kernel_vfs_node_writeback_allowed(const struct kernel_vfs_node *node)
{
    return node != 0 && node->instance->ops->writeback_allowed(node->instance);
}

static void record_writeback_error(struct kernel_vfs_instance *instance,
                                   struct kernel_vfs_node *node, int error)
{
    KERNEL_TASK_LOCK_SCOPE(guard, &instance->error_lock);
    if (node) {
        node->writeback_error = error;
        if (++node->writeback_error_sequence == 0) __builtin_trap();
    }
    /* 内存不足不是已发生的设备写回失败，不污染后续独立打开的错误游标。 */
    if (error == -KERNEL_EIO || error == -KERNEL_ENOSPC) {
        instance->writeback_error = error;
        if (++instance->writeback_error_sequence == 0) __builtin_trap();
    }
}

void kernel_vfs_record_writeback_error(struct kernel_vfs_node *node, int error)
{
    record_writeback_error(node->instance, node, error);
}

void kernel_vfs_record_mount_writeback_error(struct kernel_vfs_mount *mount, int error)
{
    VFS_NAMESPACE_SCOPE(namespace_guard);
    kernel_vfs_namespace_lock(mount, &namespace_guard);
    /* The mount reference protects an already published root dentry. A sync
     * error needs a filesystem error cursor even if no root has been opened. */
    struct kernel_vfs_dentry *root = mount->root_dentry;
    record_writeback_error(mount->private_data, root ? root->file.private_data : NULL, error);
}

uint64_t kernel_vfs_mount_error_sequence(const struct kernel_vfs_mount *mount)
{
    if (!mount || !mount->private_data) return 0;
    struct kernel_vfs_instance *instance = mount->private_data;
    KERNEL_TASK_LOCK_SCOPE(guard, &instance->error_lock);
    return instance->writeback_error_sequence;
}

struct sync_nodes {
    struct kernel_heap *heap;
    struct kernel_vfs_node **nodes;
    size_t count;
    struct kernel_vfs_node *local[8];
};

static void release_sync_nodes(struct sync_nodes *snapshot)
{
    for (size_t i = 0; i < snapshot->count; i++)
        if (kernel_vfs_node_release(&snapshot->nodes[i])) __builtin_trap();
    if (snapshot->nodes && snapshot->nodes != snapshot->local)
        kernel_heap_release(snapshot->heap, snapshot->nodes);
    snapshot->count = 0;
    snapshot->nodes = NULL;
}

static int snapshot_sync_nodes(struct kernel_vfs_instance *instance,
                                struct sync_nodes *snapshot)
{
    if (!instance->page_cache) return 0;
    snapshot->heap = instance->heap;
    snapshot->nodes = snapshot->local;
    size_t capacity = sizeof(snapshot->local) / sizeof(snapshot->local[0]);
    for (;;) {
        size_t required = 0;
        int result = kernel_page_cache_pin_dirty_nodes(instance->page_cache, instance,
            snapshot->nodes, capacity, &snapshot->count, &required);
        if (result <= 0) return result;
        release_sync_nodes(snapshot);
        size_t limit = SIZE_MAX / sizeof(*snapshot->nodes);
        if (required > limit) return -KERNEL_ENOMEM;
        size_t growth = capacity <= limit / 2 ? capacity * 2 : limit;
        capacity = required > growth ? required : growth;
        enum kernel_heap_status allocation = kernel_heap_allocate(instance->heap,
                   capacity * sizeof(*snapshot->nodes), (void **)&snapshot->nodes);
        if (allocation != KERNEL_HEAP_STATUS_OK) {
            if (allocation != KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
            return -KERNEL_ENOMEM;
        }
    }
}

int kernel_vfs_sync_mount(struct kernel_vfs_mount *mount, uint64_t *observed_error)
{
    if (!mount || mount->state != VFS_MOUNT_STATE_LIVE || !mount->private_data)
        return -KERNEL_EBADF;
    struct kernel_vfs_instance *instance = mount->private_data;
    KERNEL_SERVICE_SCOPE_IF(service, instance->ops->sync_filesystem &&
        instance->ops->file_operation_execution == KERNEL_VFS_EXECUTION_CPU0);
    KERNEL_LOCK_SCOPE(configuration);
    struct sync_nodes snapshot __attribute__((cleanup(release_sync_nodes))) = {0};
    int result = 0;
    if (!instance->page_cache && !instance->ops->sync_filesystem) goto observe;
    kernel_vfs_mutation_lock(mount, &configuration);
    if (instance->quiescing) { result = -KERNEL_EIO; goto observe; }
    if (instance->read_only) goto observe;
    result = snapshot_sync_nodes(instance, &snapshot);
    if (result) goto observe;
    if (instance->ops->sync_drain) instance->ops->sync_drain(instance,true);
    result=kernel_page_cache_writeback_mount(instance->page_cache,snapshot.nodes,snapshot.count);
    /* 捕获此前数据交接与namespace修改的durable目标一次，不等待checkpoint。 */
    if (instance->ops->sync_filesystem) {
        int error = instance->ops->sync_filesystem(mount);
        if (error && !result) result = error;
    } else if (instance->page_cache) __builtin_trap();
    if (instance->ops->sync_drain) instance->ops->sync_drain(instance,false);
observe:
    if (observed_error) {
        KERNEL_TASK_LOCK_SCOPE(guard, &instance->error_lock);
        if (*observed_error != instance->writeback_error_sequence) {
            if (!result) result = instance->writeback_error;
            *observed_error = instance->writeback_error_sequence;
        }
    }
    return result;
}

int kernel_vfs_mount_reconfigure(struct kernel_vfs_path *root,uint64_t flags,uint64_t mask,const char *options)
{
    if (!kernel_vfs_path_is_mount_root(root)) return -KERNEL_EINVAL;
    return kernel_vfs_reconfigure_view(root->file.mount,flags,mask,options);
}

int kernel_vfs_reconfigure_view(struct kernel_vfs_mount *mount,uint64_t flags,uint64_t mask,const char *options)
{
    if (mask != UINT64_MAX && (mask & VFS_MS_DIRSYNC)) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance=mount->private_data;
    bool cgroup=!(flags&4096U) && instance->ops->type && !strcmp(instance->ops->type,"cgroup2");
    bool proc_options = options && *options && kernel_procfs_is_mount &&
        kernel_procfs_is_mount(mount) && !(flags & 4096U);
    bool abort = options && *options && !proc_options && !cgroup;
    bool delegate=false;
    if(cgroup) {
        int error=kernel_cgroup_parse_options(options,&delegate);
        if(error)return error;
    }
    if (abort) {
        if (!instance->ops->abort_mount || strcmp(options,"abort") ||
            (flags & 4096U)) return -KERNEL_ENOTSUP;
        flags |= 1U;
        mask |= 1U;
    }
    KERNEL_SERVICE_SCOPE(service);
    KERNEL_LOCK_SCOPE(configuration);
    kernel_rwlock_write(&instance->reconfiguration,&configuration);
    if (instance->quiescing) return -KERNEL_EIO;
    uint64_t proc_policy=0;
    if (proc_options) {
        proc_policy=kernel_procfs_mount_policy(mount);
        uint64_t original=proc_policy;
        int error=kernel_procfs_parse_options(&proc_policy,options);
        if (error) return error;
        if ((original^proc_policy)&KERNEL_PROC_MOUNT_PIDONLY) return -KERNEL_EINVAL;
    }
    int read_only=(mask&1U)?!!(flags&1U):instance->read_only, result=0;
    if (mask==UINT64_MAX &&
        mount_attributes_locked(mount,~flags,
            kernel_vfs_atime_policy(flags,mount->atime_policy,1))) return -KERNEL_EPERM;
    if (flags & 4096U) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (read_only && !mount->read_only && mount->write_openers) return -KERNEL_EBUSY;
        mount->read_only=read_only;
        mount->atime_policy=kernel_vfs_atime_policy(flags,mount->atime_policy,1);
        mount->nosuid=!!(flags&2U);mount->nodev=!!(flags&4U);mount->noexec=!!(flags&8U);mount->silent=!!(flags&32768U);
        __atomic_store_n(&mount->nosymfollow, !!(flags & VFS_MS_NOSYMFOLLOW), __ATOMIC_RELAXED);
        return 0;
    }
    if (read_only && !instance->read_only) {
        /* Read-only mappings retain their OFD too; unlinked readers retain
         * an eventual inode deletion which still needs a writable backend. */
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (instance->cleanup_nodes || instance->transient_owners) return -KERNEL_EBUSY;
        for (struct kernel_vfs_node *node=instance->nodes;node;node=node->next)
            if (node->write_openers || node->unlinked) return -KERNEL_EBUSY;
    }
    if (read_only!=instance->read_only) {
        struct kernel_block_device *block=instance->ops->block_device ? instance->ops->block_device(instance) : NULL;
        if (!read_only && block && kernel_block_read_only(block)) return -KERNEL_EACCES;
        if (instance->page_cache && !instance->ops->remount) return -KERNEL_ENOTSUP;
        if (read_only) result=kernel_vfs_sync_mount(mount,NULL);
        if (!result && instance->ops->remount) result=instance->ops->remount(&instance->backend_mount,read_only);
        if (result) return result;
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        instance->read_only=read_only;
        if (mask & VFS_MS_SYNCHRONOUS) {
            uint8_t sync = (kernel_vfs_super_sync_flags(instance) & VFS_MS_DIRSYNC) |
                (flags & VFS_MS_SYNCHRONOUS);
            __atomic_store_n(&instance->sync_flags, sync, __ATOMIC_RELAXED);
        }
        /* fsconfig changes the instance; legacy remount also changes this
         * mount view. A view's explicit RDONLY must survive a later fsconfig rw. */
        if(mask==UINT64_MAX){
            mount->read_only=read_only;
            mount->atime_policy=kernel_vfs_atime_policy(flags,mount->atime_policy,1);
            mount->nosuid=!!(flags&2U);mount->nodev=!!(flags&4U);mount->noexec=!!(flags&8U);
            __atomic_store_n(&mount->nosymfollow, !!(flags & VFS_MS_NOSYMFOLLOW), __ATOMIC_RELAXED);
            mount->silent=!!(flags&32768U);
        }
    }
    if (proc_options) kernel_procfs_publish_policy(mount,proc_policy);
    if (cgroup) kernel_cgroup_apply_options(delegate);
    if (abort) instance->ops->abort_mount(instance);
    return 0;
}

int kernel_vfs_remount(struct kernel_vfs_path *root,uint64_t flags,const char *options)
{ return kernel_vfs_mount_reconfigure(root,flags,UINT64_MAX,options); }

static struct kernel_vfs_mount *sync_view_pin(struct kernel_vfs_instance *instance)
{
    if (instance->quiescing || instance->backend_mount.state!=VFS_MOUNT_STATE_LIVE || !instance->views) return NULL;
    struct kernel_vfs_mount *view=instance->views;
    if (kernel_vfs_mount_view_acquire_locked(view)) __builtin_trap();
    return view;
}
static void sync_instances_without_array(uint64_t limit)
{
    uint64_t last=0;
    for (;;) {
        struct kernel_vfs_mount *view=NULL;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            struct kernel_vfs_instance *selected=NULL;
            for (struct kernel_vfs_instance *it=active_instances;it;it=it->active_next) {
                uint64_t id=it->backend_mount.id;
                if (id<=last || id>limit || it->quiescing || !it->views) continue;
                if (!selected || id<selected->backend_mount.id) selected=it;
            }
            if (!selected) break;
            last=selected->backend_mount.id;view=sync_view_pin(selected);
        }
        if (view) {(void)kernel_vfs_sync_mount(view,NULL);(void)mount_put(view);}
    }
}
void kernel_vfs_sync_all(struct kernel_vfs_path *root)
{
    if (!root || !root->references) return;
    struct kernel_heap *heap=((struct kernel_vfs_instance *)root->file.mount->private_data)->heap;
    uint64_t limit=0;size_t capacity=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        for (struct kernel_vfs_instance *it=active_instances;it;it=it->active_next) {
            capacity++;if (it->backend_mount.id>limit) limit=it->backend_mount.id;
        }
    }
    if (!capacity) {(void)kernel_vfs_reap_mounts();return;}
    struct kernel_vfs_mount **views=NULL;
    enum kernel_heap_status allocation=capacity>SIZE_MAX/sizeof(*views) ? KERNEL_HEAP_STATUS_EMPTY :
        kernel_heap_allocate(heap,capacity*sizeof(*views),(void **)&views);
    if (allocation) {
        if (allocation!=KERNEL_HEAP_STATUS_EMPTY) __builtin_trap();
        sync_instances_without_array(limit);
    } else {
        size_t count=0;struct kernel_vfs_mount *overflow=NULL;
        {
            KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
            for (struct kernel_vfs_instance *it=active_instances;it;it=it->active_next) {
                if (it->backend_mount.id>limit) continue;
                struct kernel_vfs_mount *view=sync_view_pin(it);
                if (view) {
                    if (count==capacity) {overflow=view;break;}
                    views[count++]=view;
                }
            }
        }
        /* 慢构造者可持更早的 id 在分配期间发布；容量不足时还未开始实际同步。 */
        if (!overflow) for (size_t i=0;i<count;i++) (void)kernel_vfs_sync_mount(views[i],NULL);
        for (size_t i=0;i<count;i++) (void)mount_put(views[i]);
        kernel_heap_release(heap,views);
        if (overflow) {(void)mount_put(overflow);sync_instances_without_array(limit);}
    }
    (void)kernel_vfs_reap_mounts();
}

uint64_t kernel_vfs_error_sequence(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = file ? kernel_vfs_file_node(kernel_vfs_data_file(file)) : NULL;
    if (!node) return 0;
    KERNEL_TASK_LOCK_SCOPE(guard, &node->instance->error_lock);
    return node->writeback_error_sequence;
}

int kernel_vfs_node_complete_data_range(struct kernel_vfs_node *node, uint64_t start, uint64_t end)
{
    if (!node->instance->ops->complete_data_range || start >= end)
        return 0;
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node, &io, 0);
    int result = node->instance->ops->complete_data_range(node, start, end);
    if (result) kernel_vfs_record_writeback_error(node, result);
    return result;
}

static int observe_node_writeback_error(struct kernel_vfs_node *node,
    uint64_t *observed_error, int result)
{
    KERNEL_TASK_LOCK_SCOPE(error, &node->instance->error_lock);
    if (*observed_error != node->writeback_error_sequence) {
        if (!result) result = node->writeback_error;
        *observed_error = node->writeback_error_sequence;
    }
    return result;
}

int kernel_vfs_stage_layer_copy(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=file->private_data;
    uint64_t observed=0;
    if (node->instance->ops->stage_layer_copy) {
        KERNEL_LOCK_SCOPE(configuration);
        kernel_vfs_mutation_lock(file->mount,&configuration);
        int error=node->instance->ops->stage_layer_copy(file);
        if (error!=-KERNEL_EOPNOTSUPP)
            return observe_node_writeback_error(node,&observed,error);
    }
    return kernel_vfs_sync(file,0,&observed);
}

int kernel_vfs_sync_file_range(struct kernel_vfs_file *file, uint64_t start,
    uint64_t end, unsigned flags, uint64_t *observed_error)
{
    struct kernel_vfs_node *node = file ? kernel_vfs_file_node(kernel_vfs_data_file(file)) : NULL;
    if (!node) return -KERNEL_EBADF;
    struct kernel_page_cache *cache = node->instance->page_cache;
    if (!flags || !cache) return 0;
    int result = 0;
    if (flags & KERNEL_SYNC_FILE_RANGE_WAIT_BEFORE) {
        kernel_page_cache_wait_range(cache, node, start, end);
        result = kernel_vfs_node_complete_data_range(node, start, end);
        result = observe_node_writeback_error(node, observed_error, result);
    }
    if (!result && (flags & KERNEL_SYNC_FILE_RANGE_WRITE) && !node->instance->read_only)
        result = flags == KERNEL_SYNC_FILE_RANGE_ALL ?
            kernel_page_cache_writeback_range(cache, node, start, end) :
            kernel_page_cache_submit_range(cache, node, start, end,
                flags == KERNEL_SYNC_FILE_RANGE_WRITE);
    if (!result && (flags & KERNEL_SYNC_FILE_RANGE_WAIT_AFTER)) {
        kernel_page_cache_wait_range(cache, node, start, end);
        result = kernel_vfs_node_complete_data_range(node, start, end);
        result = observe_node_writeback_error(node, observed_error, result);
    }
    return result;
}

static void vfs_sync_observe_complete(struct kernel_vfs_sync_request *request, int result)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(request->file);
    /* 完成可来自任一CPU；错误与共享OFD游标在通知前成对消费。 */
    result = observe_node_writeback_error(node, request->observed_error, result);
    {
        KERNEL_RAW_SCOPE(guard, &request->metadata);
        if (request->done || request->index_height) __builtin_trap();
        request->result = result;
        request->done = 1;
        if (request->changed.initialized)
            (void)kernel_wait_queue_wake_all(&request->changed);
        /* request can retire once this raw lock is released. */
    }
}

void kernel_vfs_sync_complete(struct kernel_vfs_sync_request *request, int result)
{
    if (result) kernel_vfs_record_writeback_error(kernel_vfs_file_node(request->file), result);
    vfs_sync_observe_complete(request, result);
}

static int vfs_sync_wait(struct kernel_vfs_sync_request *request)
{
    int result;
    for (;;) {
        struct kernel_wait_token token = {0};
        {
            KERNEL_RAW_SCOPE(guard, &request->metadata);
            if (request->done) { result = request->result; break; }
            if (!request->changed.initialized) kernel_wait_queue_init(&request->changed);
            if (kernel_wait_prepare(&request->changed, 0, 0, &token)) __builtin_trap();
        }
        enum kernel_wait_wake_reason reason;
        if (kernel_wait_park(&token, &reason) || kernel_wait_finish(&token)) __builtin_trap();
    }
    if (request->changed.initialized && (kernel_wait_queue_close(&request->changed) ||
        kernel_wait_queue_destroy(&request->changed))) __builtin_trap();
    return result;
}

struct vfs_sync_call {
    struct kernel_vfs_sync_request *request;
    int result, data_only;
};

static void vfs_sync_prepare(void *argument)
{
    struct vfs_sync_call *call = argument;
    struct kernel_vfs_sync_request *request = call->request;
    VFS_FILE_MUTATION_SCOPE(mutation,request->file);
    struct kernel_vfs_node *node = kernel_vfs_file_node(request->file);
    if (call->result || node->instance->read_only) {
        /* 数据交接失败已由写回路径记录；这里只观察，不能再递增序号。 */
        vfs_sync_observe_complete(request, call->result);
        return;
    }
    KERNEL_LOCK_SCOPE(node_guard);
    kernel_vfs_node_lock(node, &node_guard, 0);
    if (node->instance->ops->sync_prepare)
        node->instance->ops->sync_prepare(node, call->data_only, request);
    else
        kernel_vfs_sync_complete(request, 0);
}

int kernel_vfs_sync_range_borrowing(struct kernel_vfs_file *file,
    uint64_t start, uint64_t end, int data_only, uint64_t *observed_error,
    const struct kernel_lock_guard *borrowed)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if (!node || !observed_error) return -KERNEL_EBADF;
    if (start >= end) return -KERNEL_EINVAL;
    if ((node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG &&
        (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) return -KERNEL_EINVAL;
    const struct kernel_vfs_file *backing=kernel_vfs_data_file(file);
    if (backing!=file) {
        struct kernel_vfs_file selected=*backing;
        return kernel_vfs_sync_range_borrowing(&selected,start,end,data_only,observed_error,NULL);
    }
    struct kernel_page_cache *cache = node->instance->page_cache;
    struct kernel_vfs_sync_request request = {.file = file, .observed_error = observed_error};
    struct vfs_sync_call call = {.request = &request,
        .data_only = data_only && (node->mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR};
    if (!node->instance->read_only)
        /* Both sync operations can persist initialized blocks through the
         * device epoch. Metadata preparation still uses its own target. */
        call.result = cache ? kernel_page_cache_writeback_range_borrowing(
            cache, node, start, end, borrowed, true) : 0;
    kernel_raw_lock_init(&request.metadata, KERNEL_RAW_RANK_OBJECT);
    if (kernel_vfs_file_metadata_requires_cpu0(file)) {
        enum kernel_page_cache_status status = kernel_page_cache_run_cpu0_borrowing(
            cache, vfs_sync_prepare, &call, borrowed);
        if (status) return status == KERNEL_PAGE_CACHE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    } else vfs_sync_prepare(&call);
    int result = vfs_sync_wait(&request);
    if (!result && request.writeback_epoch) {
        struct kernel_block_device *device = node->instance->ops->block_device(node->instance);
        if (kernel_block_flush_through(device, request.writeback_epoch)) {
            result = -KERNEL_EIO;
            kernel_vfs_record_writeback_error(node, result);
            result = observe_node_writeback_error(node, observed_error, result);
        }
    }
    return result;
}

int kernel_vfs_sync(struct kernel_vfs_file *file, int datasync,
                    uint64_t *observed_error)
{
    return kernel_vfs_sync_borrowing(file, datasync, observed_error, NULL);
}

int kernel_vfs_sync_borrowing(struct kernel_vfs_file *file, int datasync,
    uint64_t *observed_error, const struct kernel_lock_guard *borrowed)
{ return kernel_vfs_sync_range_borrowing(file, 0U, UINT64_MAX, datasync, observed_error, borrowed); }

int kernel_vfs_sync_range(struct kernel_vfs_file *file, uint64_t start,
    uint64_t end, uint64_t *observed_error)
{ return kernel_vfs_sync_range_borrowing(file, start, end, 0, observed_error, NULL); }

const struct kernel_vfs_mount *kernel_vfs_node_mount(
    const struct kernel_vfs_node *node)
{
    return node != 0 ? node->mount : 0;
}

int kernel_vfs_files_share_node(const struct kernel_vfs_file *left,
                                const struct kernel_vfs_file *right)
{
    struct kernel_vfs_node *left_node = kernel_vfs_file_node(left);

    return left_node != 0 && left_node == kernel_vfs_file_node(right);
}

int kernel_vfs_copy_range_files(const struct kernel_vfs_file *input,
    const struct kernel_vfs_file *output, const struct kernel_vfs_file **source,
    const struct kernel_vfs_file **target)
{
    const struct kernel_vfs_instance *in = input->mount->private_data;
    const struct kernel_vfs_instance *out = output->mount->private_data;
    *source = input;
    *target = output;
    if (!out->ops->copy_range_backing)
        return in == out ? 0 : -KERNEL_EXDEV;
    if (in->ops->copy_range_backing != out->ops->copy_range_backing)
        return -KERNEL_EXDEV;
    *source = in->ops->copy_range_backing(input->private_data);
    *target = out->ops->copy_range_backing(output->private_data);
    return 0;
}

uint64_t kernel_vfs_file_max_size(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    return node != 0 ? node->max_size : 0U;
}

struct kernel_page_cache *kernel_vfs_file_page_cache(
    const struct kernel_vfs_file *file)
{
    const struct kernel_vfs_node *node = file ? kernel_vfs_data_file(file)->private_data : NULL;

    return node != 0 ? node->instance->page_cache : 0;
}

const struct kernel_vfs_file *kernel_vfs_data_file(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=file->private_data;
    if (!node || !node->instance->ops->data_file) return file;
    return node->instance->ops->data_file(node);
}

int kernel_vfs_file_mount_synchronous(const struct kernel_vfs_file *file)
{
    return file->mount && file->mount->private_data &&
        (kernel_vfs_super_sync_flags(file->mount->private_data) & VFS_MS_SYNCHRONOUS);
}

struct kernel_vfs_path *kernel_vfs_backing_path(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node || !node->instance->ops->event_backing) return NULL;
    struct kernel_vfs_path *path=node->instance->ops->event_backing(node);
    return path && !kernel_vfs_path_acquire(path) ? path : NULL;
}

int kernel_vfs_node_try_read(struct kernel_vfs_node *node, struct kernel_lock_guard *guard)
{ return kernel_rwlock_try_read(&node->io_lock, guard); }

void kernel_vfs_file_write_lock(struct kernel_vfs_file *file, struct kernel_lock_guard *guard)
{
    if (!file || file->state != VFS_FILE_STATE_LIVE || !file->private_data) __builtin_trap();
    struct kernel_vfs_node *node = file->private_data;
    /* 内部调用可以借用已有owner，不能递归取得同一锁。 */
    if (kernel_lock_held(&node->write_operation.lock, 1)) return;
    kernel_mutex_lock(&node->write_operation, guard);
}

void kernel_vfs_node_lock(struct kernel_vfs_node *node, struct kernel_lock_guard *guard, int write)
{
    if (!node || !__atomic_load_n(&node->references,__ATOMIC_ACQUIRE)) __builtin_trap();
    if (kernel_lock_held(&node->io_lock, write)) return;
    if (write) kernel_rwlock_write(&node->io_lock, guard);
    else kernel_rwlock_read(&node->io_lock, guard);
}

int kernel_vfs_unmount(struct kernel_vfs_mount *mount)
{
    if (!mount) return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(topology);mount_topology_lock(&topology);
    struct kernel_vfs_instance *instance;
    int retry=0,external=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        instance=mount->private_data;
        if (!instance) return -KERNEL_EINVAL;
        if (!mount->retired && instance->mount_views==1 && instance->transient_owners) return -KERNEL_EBUSY;
        if (mount->retired) {
            if(instance->mount_views) {
                /* A pivoted boot root can retire its namespace connection
                 * before shutdown drops the separate external view owner. */
                if(!mount->external_owner)return 0;
                if(mount_references(mount)!=1 || mount->root_path ||
                   mount->covered_path || mount->child_mounts)return -KERNEL_EBUSY;
                external=1;
            } else if (instance->cleanup_running) return -KERNEL_EBUSY;
            /* 读取真实清理 owner 与取得释放资格必须同步，不能离锁后再复活裸指针。 */
            if(!external){instance->cleanup_running=1;unqueue_instance(instance);retry=1;}
        }
    }
    if (retry) return release_instance_owned(instance);
    if(external) {
        struct kernel_vfs_instance *cleanup=NULL;
        (void)mount_release(mount,&cleanup);
        return cleanup?release_instance_owned(cleanup):0;
    }
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        if (mount->covered_path || mount->child_mounts || mount->root_path || mount_references(mount)!=1) return -KERNEL_EBUSY;
        propagation_forget(mount);mount->retired=1;
    }
    struct kernel_vfs_instance *cleanup=NULL;
    (void)mount_release(mount,&cleanup);
    return cleanup ? release_instance_owned(cleanup) : 0;
}

int kernel_vfs_mount_statfs(struct kernel_vfs_mount *mount,
                            struct kernel_vfs_statfs *stat)
{
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(mount));
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    int result=instance->ops->statfs(&instance->backend_mount, stat);
    if (!result) {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        stat->flags=(stat->flags & ~UINT64_C(1)) | (kernel_vfs_mount_is_readonly(mount) ? 1U : 0U);
        stat->flags|=VFS_ST_VALID;
        if (mount->nosuid) stat->flags |= 2U;
        if (mount->nodev) stat->flags |= 4U;
        if (mount->noexec) stat->flags |= 8U;
        stat->flags |= kernel_vfs_super_sync_flags(instance) & VFS_MS_SYNCHRONOUS;
        if (mount->nosymfollow) stat->flags |= VFS_ST_NOSYMFOLLOW;
        uint8_t policy=mount->atime_policy;
        stat->flags&=~UINT64_C(7168);
        if(policy&VFS_ATIME_NONE)stat->flags|=1024U;
        if(policy&VFS_ATIME_NODIR)stat->flags|=2048U;
        if(!(policy&(VFS_ATIME_NONE|VFS_ATIME_STRICT)))stat->flags|=4096U;
    }
    return result;
}

static int set_file_times(struct kernel_vfs_file *file,struct kernel_vfs_path *path,
    const struct kernel_vfs_timespec times[2])
{
    KERNEL_SERVICE_SCOPE_IF(service, file && kernel_vfs_namespace_requires_cpu0(file->mount));
    if (!file || !file->mount || !file->mount->private_data) return -KERNEL_EINVAL;
    /* Match vfs_utimes: lookup errors precede timestamp validation, but
     * malformed nanoseconds precede mount writability and ownership. */
    if (times) for (unsigned i = 0; i < 2; i++) {
        int64_t nsec = times[i].nanoseconds;
        if (nsec != KERNEL_VFS_UTIME_NOW && nsec != KERNEL_VFS_UTIME_OMIT &&
            (nsec < 0 || nsec >= 1000000000)) return -KERNEL_EINVAL;
    }
    VFS_FILE_MUTATION_SCOPE(mutation,file);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    namespace_node_lock(file->private_data,&namespace_guard,1);
    struct kernel_vfs_instance *instance = file->mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    int result=instance->ops->set_times(file,times);
    if (!result) {
        notify_file_at(file,path,VFS_NOTIFY_ATTRIB);
        kernel_vfs_namespace_guard_release(&namespace_guard);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

int kernel_vfs_file_set_times(struct kernel_vfs_file *file,const struct kernel_vfs_timespec times[2])
{
    return set_file_times(file,file?file->path:NULL,times);
}

int kernel_vfs_file_attributes(struct kernel_vfs_file *file,int set,uint32_t *flags)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    if (!node) return -KERNEL_ENOTTY;
    const struct kernel_vfs_backend *ops=node->instance->ops;
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(file->mount));
    KERNEL_LOCK_SCOPE(operation);
    if (set) kernel_vfs_file_write_lock(file,&operation);
    KERNEL_LOCK_SCOPE(mutation);
    if (set && !file->write_lease) kernel_vfs_mutation_lock(file->mount,&mutation);
    if (set && kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    uint32_t type=node->mode&KERNEL_VFS_S_IFMT;
    if (!ops->get_flags || (type!=KERNEL_VFS_S_IFREG && type!=KERNEL_VFS_S_IFDIR)) return -KERNEL_ENOTTY;
    VFS_NAMESPACE_SCOPE(directory);
    if (set && (type==KERNEL_VFS_S_IFDIR || !namespace_is_parallel(node->instance)))
        namespace_node_lock(node,&directory,1);
    KERNEL_LOCK_SCOPE(io);
    kernel_vfs_node_lock(node,&io,set);
    if (node->instance->quiescing) return -KERNEL_EIO;
    if (!set) return ops->get_flags(node,flags);
    const struct kernel_credentials *cred=kernel_credentials_current();
    if (cred->fsuid!=node->uid && !kernel_credentials_capable(cred,KERNEL_CAP_FOWNER)) return -KERNEL_EPERM;
    uint32_t old;
    int result=ops->get_flags(node,&old);
    if (result) return result;
    uint32_t changed=old^*flags;
    if ((changed&KERNEL_VFS_INODE_PROTECTED) && !kernel_credentials_capable(cred,KERNEL_CAP_LINUX_IMMUTABLE))
        return -KERNEL_EPERM;
    if (changed&~KERNEL_VFS_INODE_ATTRIBUTES) return -KERNEL_EOPNOTSUPP;
    /* A cache writeback closes each dirty page to writers, write-protects its
     * shared aliases, completes TLB invalidation and drains accepted user pins.
     * The mapping epoch keeps subsequent faults out until the flag is visible. */
    int flush=type==KERNEL_VFS_S_IFREG && node->instance->page_cache &&
        (changed & *flags & KERNEL_VFS_INODE_IMMUTABLE);
    if (flush) {
        result=kernel_file_mapping_prepare(node);
        if (result) return result;
        kernel_file_mapping_close(node);
        kernel_lock_release(&io);
        result=kernel_page_cache_writeback_range_borrowing(node->instance->page_cache,node,0,UINT64_MAX,&operation,false);
        kernel_vfs_node_lock(node,&io,1);
    }
    if (!result) {
        vfs_seq_write_begin(&node->attr_seq);
        result=ops->set_flags(node,*flags&KERNEL_VFS_INODE_ATTRIBUTES);
        vfs_seq_write_end(&node->attr_seq);
    }
    if (flush) kernel_file_mapping_open(node);
    if (!result) {
        notify_file_at(file,file->path,VFS_NOTIFY_ATTRIB);
        kernel_lock_scope_release(&io);
        kernel_vfs_namespace_guard_release(&directory);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

static int set_file_mode(struct kernel_vfs_file *file,struct kernel_vfs_path *path,
    uint32_t mode)
{
    KERNEL_SERVICE_SCOPE_IF(service, file && kernel_vfs_namespace_requires_cpu0(file->mount));
    if (!file || !file->mount || !file->mount->private_data) return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(operation);
    kernel_vfs_file_write_lock(file,&operation);
    VFS_FILE_MUTATION_SCOPE(mutation,file);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    namespace_node_lock(file->private_data,&namespace_guard,1);
    struct kernel_vfs_instance *instance = file->mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    if (kernel_vfs_node_attributes(file->private_data)&KERNEL_VFS_INODE_PROTECTED) return -KERNEL_EPERM;
    int result=instance->ops->set_mode(file, mode);
    if (!result) {
        notify_file_at(file,path,VFS_NOTIFY_ATTRIB);
        kernel_vfs_namespace_guard_release(&namespace_guard);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

int kernel_vfs_file_set_mode(struct kernel_vfs_file *file,uint32_t mode)
{
    return set_file_mode(file,file?file->path:NULL,mode);
}

static int set_file_owner(struct kernel_vfs_file *file,struct kernel_vfs_path *path,
    uint32_t uid, uint32_t gid)
{
    KERNEL_SERVICE_SCOPE_IF(service, file && kernel_vfs_namespace_requires_cpu0(file->mount));
    if (!file || !file->mount || !file->mount->private_data) return -KERNEL_EINVAL;
    KERNEL_LOCK_SCOPE(operation);
    kernel_vfs_file_write_lock(file,&operation);
    VFS_FILE_MUTATION_SCOPE(mutation,file);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    namespace_node_lock(file->private_data,&namespace_guard,1);
    struct kernel_vfs_instance *instance = file->mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    if (kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    if (!instance->ops->set_owner) return -KERNEL_ENOTSUP;
    if (kernel_vfs_node_attributes(file->private_data)&KERNEL_VFS_INODE_PROTECTED) return -KERNEL_EPERM;
    int result=instance->ops->set_owner(file, uid, gid);
    if (!result) {
        notify_file_at(file,path,VFS_NOTIFY_ATTRIB);
        kernel_vfs_namespace_guard_release(&namespace_guard);
        result=sync_changed_metadata(file->mount,VFS_MS_SYNCHRONOUS);
    }
    return result;
}

int kernel_vfs_file_set_owner(struct kernel_vfs_file *file,uint32_t uid, uint32_t gid)
{
    return set_file_owner(file,file?file->path:NULL,uid, gid);
}

int kernel_vfs_path_set_owner(struct kernel_vfs_path *path, uint32_t uid, uint32_t gid)
{
    KERNEL_SERVICE_SCOPE_IF(service, path && kernel_vfs_namespace_requires_cpu0(path->file.mount));
    if (!path || !path->file.mount || !path->file.mount->private_data) return -KERNEL_EINVAL;
    return set_file_owner(&path->file,path,uid, gid);
}

/* The caller has a real inode reference. Success transfers it to the file. */
static int vfs_open_owned_node(struct kernel_vfs_mount *mount,
    struct kernel_vfs_node *node, struct kernel_vfs_file *file,bool path_owns_location,
    bool inode_guarded)
{
    struct kernel_vfs_instance *instance = node->instance;
    KERNEL_LOCK_SCOPE(node_guard);
    if (!inode_guarded) kernel_vfs_node_lock(node, &node_guard, 1);
    if (__atomic_load_n(&node->open_files, __ATOMIC_RELAXED) == UINT32_MAX ||
        __atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) == UINT32_MAX) return -KERNEL_EOVERFLOW;
    /* 已有 owner 保证 inode 有效；新 file 只取得资格，不再临时打开后端。 */
    __atomic_fetch_add(&node->open_files, 1U, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&instance->external_files, 1, __ATOMIC_RELAXED);
    file->private_data = node;
    file->mount = mount;
    file->size = node->size;
    file->mode = node->mode;
    file->state = VFS_FILE_STATE_LIVE;
    file->write_lease = file->exec_lease = 0;
    /* The open description receives the path reference before publication.
     * Close takes its view reference before dropping the directory entry. */
    if (path_owns_location) file->location_owner=0;
    else file_location_acquire(file);
    return 0;
}
static int vfs_open_raw(struct kernel_vfs_mount *mount,
                        const char *path, uint64_t inode_number,
                        uint32_t inode_mode,
                        struct kernel_vfs_file *file)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    if (!file || file->state != VFS_FILE_STATE_EMPTY || file->private_data)
        return -KERNEL_EINVAL;
    VFS_NAMESPACE_SCOPE(namespace_guard);
    if (!namespace_is_parallel(instance))
        kernel_vfs_namespace_lock(mount, &namespace_guard);
    if (!path) {
        int error = instance->ops->error ? instance->ops->error(instance) : 0;
        if (error) return error;
        kernel_task_lock_guard irq = {0};
        kernel_task_lock_acquire(&kernel_vfs_state_lock, &irq);
        struct kernel_vfs_node *node = kernel_vfs_node_find(instance, inode_number);
        int pinned = node ? (__atomic_load_n(&node->references, __ATOMIC_ACQUIRE) == UINT32_MAX
            ? -KERNEL_EOVERFLOW : kernel_vfs_node_acquire(node)) : 0;
        kernel_task_lock_release(&irq);
        if (pinned) return pinned;
        if (node) {
            struct kernel_vfs_node *pin __attribute__((cleanup(release_node_pin))) = node;
            int result = vfs_open_owned_node(mount, node, file, false, false);
            if (!result) pin = NULL;
            return result;
        }
    }
    return instance->ops->open(mount, path, inode_number, inode_mode, file);
}

static int vfs_create_raw(struct kernel_vfs_mount *mount,
                          struct kernel_vfs_node *parent, const char *path,
                          uint32_t mode,
                          struct kernel_vfs_file *file,uint32_t umask)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    if (instance->quiescing) return -KERNEL_EIO;
    return instance->ops->create(mount, parent, path, mode, file,umask);
}

static inline struct kernel_vfs_instance *file_atime_instance(const struct kernel_vfs_file *file)
{
    if (__builtin_expect(!file, 0)) return NULL;
    const struct kernel_vfs_mount *mount=file->mount;
    if (__builtin_expect(!mount, 0)) return NULL;
    struct kernel_vfs_instance *instance=mount->private_data;
    uint8_t policy=__atomic_load_n(&mount->atime_policy,__ATOMIC_RELAXED);
    uint64_t skip = (uint64_t)(instance == NULL) |
                    (uint64_t)(mount->read_only != 0) |
                    (uint64_t)((policy & VFS_ATIME_NONE) != 0U) |
                    ((uint64_t)((policy & VFS_ATIME_NODIR) != 0U) &
                     (uint64_t)((file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR));
    if (__builtin_expect(skip != 0U, 0) || __builtin_expect(instance->read_only != 0, 0))
        return NULL;
    return instance;
}

int kernel_vfs_file_atime_enabled(const struct kernel_vfs_file *file)
{ return file_atime_instance(file)!=NULL; }

static void file_accessed(struct kernel_vfs_file *file,uint32_t open_flags,bool relatime_expired)
{
    if (open_flags&01000000U) return;
    struct kernel_vfs_instance *instance=file_atime_instance(file);
    if (!instance) return;
    if (relatime_expired && instance->ops->accessed_after_relatime)
        instance->ops->accessed_after_relatime(file);
    else instance->ops->accessed(file);
}
void kernel_vfs_file_accessed(struct kernel_vfs_file *file,uint32_t open_flags)
{
    file_accessed(file,open_flags,false);
}
void kernel_vfs_file_accessed_nowait(struct kernel_vfs_file *file, uint32_t open_flags)
{
    if (open_flags&01000000U) return;
    struct kernel_vfs_instance *instance=file_atime_instance(file);
    if (instance) instance->ops->accessed_nowait(file);
}

int kernel_vfs_file_modified(struct kernel_vfs_file *file,
                              uint64_t offset, int append)
{
    if (!file || !file->mount || !file->mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = file->mount->private_data;
    VFS_FILE_MUTATION_SCOPE(mutation,file);
    return instance->ops->modified(file, offset, append);
}

int kernel_vfs_fstat(const struct kernel_vfs_file *file,
                     struct kernel_vfs_stat *stat)
{
    if (__builtin_expect(!file || !file->mount || !file->mount->private_data, 0))
        return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = file->mount->private_data;
    if (__builtin_expect(instance->quiescing, 0)) return -KERNEL_EIO;
    if (__builtin_expect(instance->ops->stat_cached &&
        !kernel_vfs_namespace_requires_cpu0(file->mount) &&
        instance->ops->stat_cached(file, stat), 1))
        return 0;
    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(file->mount));
    if (stat) *stat = (struct kernel_vfs_stat){0};
    return instance->ops->stat(file, stat);
}

static int vfs_mkdir_raw(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path,
                         uint32_t mode,uint32_t umask)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    return instance->ops->mkdir(mount, parent_inode, path, mode,umask);
}

static int vfs_unlink_raw(struct kernel_vfs_mount *mount,
                          uint64_t parent_inode, const char *path)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    return instance->ops->unlink(mount, parent_inode, path);
}

static int vfs_rmdir_raw(struct kernel_vfs_mount *mount,
                         uint64_t parent_inode, const char *path)
{
    if (!mount || !mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = mount->private_data;
    return instance->ops->rmdir(mount, parent_inode, path);
}

static void kernel_vfs_try_release_orphan(struct kernel_vfs_node *node)
{
    if (!node || !node->mount || !node->mount->private_data) return;
    struct kernel_vfs_instance *instance = node->mount->private_data;
    instance->ops->release_unlinked(node);
}

int kernel_vfs_dir_emit(struct kernel_vfs_dir_batch *batch, uint64_t next_position,
    uint64_t inode, uint8_t type, const char *name, size_t name_length)
{
    size_t length = (19U + name_length + 1U + 7U) & ~(size_t)7U;
    if (length > batch->capacity - batch->used) return 0;
    unsigned char *record = batch->data + batch->used;
    /* Both supported Linux ABIs are little endian; keep the wire format
     * explicit, including padding, without unaligned native stores. */
    for (unsigned byte = 0; byte < 8; byte++) {
        record[byte] = (unsigned char)(inode >> (8U * byte));
        record[8U + byte] = (unsigned char)(next_position >> (8U * byte));
    }
    record[16] = (unsigned char)length;
    record[17] = (unsigned char)(length >> 8);
    record[18] = type;
    memcpy(record + 19, name, name_length);
    memset(record + 19 + name_length, 0, length - 19 - name_length);
    batch->used += length;
    batch->position = next_position;
    return batch->used == batch->capacity ? 2 : 1;
}

/* Keep the fallback name buffer off the specialized ext4/tmpfs call stack. */
static __attribute__((noinline)) int vfs_read_directory_entries(struct kernel_vfs_file *file,
    struct kernel_vfs_dir_batch *batch, const struct kernel_vfs_backend *ops)
{
    for (;;) {
        char name[256];
        uint64_t next = batch->position, inode;
        uint8_t type;
        int result = ops->dir_entry(file, batch->position, &next,
            &inode, &type, name, sizeof(name));
        if (result <= 0) {
            if (!result) batch->position = next;
            return result;
        }
        if (kernel_vfs_dir_emit(batch, next, inode, type, name, strlen(name)) != 1)
            return 1;
    }
}

int kernel_vfs_read_directory(struct kernel_vfs_file *file,
    struct kernel_vfs_dir_batch *batch, const uint32_t *open_flags)
{
    if (!file || !file->mount || !file->mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = file->mount->private_data;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    int accessed = open_flags && !(*open_flags & 01000000U) && kernel_vfs_file_atime_enabled(file);
    batch->check_relatime = accessed &&
        !(__atomic_load_n(&file->mount->atime_policy,__ATOMIC_RELAXED) & VFS_ATIME_STRICT);
    batch->relatime = KERNEL_VFS_DIR_RELATIME_UNCHECKED;
    int result;
    {
        VFS_NAMESPACE_SCOPE(namespace_guard);
        namespace_node_lock(file->private_data, &namespace_guard, 0);
        if (node && node->unlinked && (node->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR)
            result = -KERNEL_ENOENT;
        else if (instance->ops->read_directory) result = instance->ops->read_directory(file, batch);
        else result = vfs_read_directory_entries(file, batch, instance->ops);
    }
    if (accessed && (batch->relatime!=KERNEL_VFS_DIR_RELATIME_CURRENT ||
        (__atomic_load_n(&file->mount->atime_policy,__ATOMIC_RELAXED) & VFS_ATIME_STRICT)))
        file_accessed(file,*open_flags,batch->relatime==KERNEL_VFS_DIR_RELATIME_EXPIRED);
    return result;
}

int kernel_vfs_handle_type(const struct kernel_vfs_path *path,int fid_only)
{
    if (!path) return -KERNEL_EOPNOTSUPP;
    const struct kernel_vfs_instance *instance = path->file.mount->private_data;
    const struct kernel_vfs_export_ops *ops=instance->ops->export;
    return ops && (fid_only || ops->open) ? ops->type : -KERNEL_EOPNOTSUPP;
}

static int encode_inode_handle(struct kernel_vfs_node *node, struct kernel_vfs_handle *handle)
{
    const struct kernel_vfs_export_ops *ops = node->instance->ops->export;
    if (!ops) return -KERNEL_EOPNOTSUPP;
    *handle = (struct kernel_vfs_handle){.inode=node->inode,.generation=ops->generation(node)};
    ops->filesystem(node->instance, handle->filesystem);
    return ops->type;
}

void kernel_vfs_encode_handle(const struct kernel_vfs_path *path, struct kernel_vfs_handle *handle)
{
    (void)encode_inode_handle(path->file.private_data, handle);
}

int kernel_vfs_fanotify_encode_handle(const struct kernel_vfs_file *file,
    struct kernel_vfs_handle *handle)
{
    struct kernel_vfs_node *node = file->private_data;
    return node ? encode_inode_handle(node, handle) : -KERNEL_EOPNOTSUPP;
}

static int handle_directory_parent(struct kernel_vfs_file *directory,
    struct kernel_vfs_dir_batch *batch, uint64_t *inode)
{
    /* "." and ".." are the first two 24-byte linux_dirent64 records. In
     * indexed ext4 directories those entries live in the index root, outside
     * the hash lookup used for ordinary names. */
    const size_t record = 24U;
    batch->position = 0;
    batch->used = 0;
    batch->capacity = 2U * record;
    int result = kernel_vfs_read_directory(directory, batch, NULL);
    batch->capacity = KERNEL_FS_PATH_MAX;
    if (result < 0) return result;
    if (batch->used != 2U * record || strcmp((const char *)batch->data+19, ".") ||
        strcmp((const char *)batch->data+record+19, "..")) return -KERNEL_ESTALE;
    memcpy(inode, batch->data+record, sizeof(*inode));
    return 0;
}

static int handle_directory_name(struct kernel_vfs_file *parent, uint64_t child,
    struct kernel_vfs_dir_batch *batch, char **start, const char *base)
{
    batch->position = 0;
    for (;;) {
        batch->used = 0;
        int result = kernel_vfs_read_directory(parent, batch, NULL);
        if (result < 0) return result;
        for (size_t offset = 0; offset < batch->used;) {
            unsigned char *entry = batch->data + offset;
            uint64_t inode;
            memcpy(&inode, entry, sizeof(inode));
            size_t record = (unsigned)entry[16] | (unsigned)entry[17] << 8;
            const char *name = (const char *)entry + 19;
            if (inode == child && strcmp(name, ".") && strcmp(name, "..")) {
                size_t length = strlen(name);
                if ((size_t)(*start - base) <= length) return -KERNEL_ENAMETOOLONG;
                *start -= length;
                memcpy(*start, name, length);
                *--*start = '/';
                return 0;
            }
            offset += record;
        }
        if (!result) return -KERNEL_ESTALE;
    }
}

static int reconnect_handle_directory(struct kernel_vfs_mount *mount,
    struct kernel_vfs_file *file, struct kernel_vfs_path **owner)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    struct kernel_vfs_dentry *entry;
    {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        if (file->private_data == mount->root_dentry->file.private_data)
            entry = mount->root_dentry;
        else entry = instance->root_name;
        if (entry && dentry_acquire(entry)) return -KERNEL_EOVERFLOW;
    }
    if (!entry) return -KERNEL_ESTALE;
    struct kernel_vfs_path *root __attribute__((cleanup(release_path_pin))) = NULL;
    int result = path_wrap(mount, entry, &root);
    dentry_release(&entry);
    if (result) return result;
    if (root->file.private_data == file->private_data) {
        *owner = root;
        root = NULL;
        return 0;
    }
    unsigned char *storage;
    if (kernel_heap_allocate(instance->heap, 2U * KERNEL_FS_PATH_MAX, (void **)&storage))
        return -KERNEL_ENOMEM;
    char *base = (char *)storage;
    char *path = base + KERNEL_FS_PATH_MAX - 1U;
    *path = 0;
    struct kernel_vfs_dir_batch batch = {.data=storage+KERNEL_FS_PATH_MAX,.capacity=KERNEL_FS_PATH_MAX};
    uint64_t root_inode = kernel_vfs_path_inode(root);
    struct kernel_vfs_file parent = {0};
    struct kernel_vfs_node *node = file->private_data;
    while (node->inode != root_inode) {
        uint64_t inode = node->inode, parent_inode;
        result = handle_directory_parent(parent.private_data ? &parent : file, &batch, &parent_inode);
        if (parent.private_data && kernel_vfs_close(&parent)) __builtin_trap();
        if (result) break;
        if (parent_inode == inode) { result = -KERNEL_ESTALE; break; }
        result = vfs_open_inode_raw(mount, parent_inode, KERNEL_VFS_S_IFDIR, &parent);
        if (result) break;
        if ((parent.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) {result=-KERNEL_ESTALE;break;}
        result = handle_directory_name(&parent, inode, &batch, &path, base);
        if (result) break;
        node = parent.private_data;
    }
    if (parent.private_data && kernel_vfs_close(&parent)) __builtin_trap();
    if (!result) {
        VFS_PATH_WALK(walk, root, root);
        walk.resolve = VFS_RESOLVE_HANDLE_DIRECTORY;
        char missing[256] = {0};
        result = resolve_object(root, root, path, strlen(path), 1, 0, 0,
            VFS_TRAILING_FOLLOW, owner, missing, &walk);
        if (!result && (*owner)->file.private_data != file->private_data) {
            release_path_pin(owner);
            result = -KERNEL_ESTALE;
        }
    }
    kernel_heap_release(instance->heap, storage);
    return result;
}

int kernel_vfs_decode_handle(struct kernel_vfs_mount *mount, int type,
    const struct kernel_vfs_handle *handle, struct kernel_vfs_path **owner)
{
    if (!mount || !mount->private_data) return -KERNEL_ESTALE;
    struct kernel_vfs_instance *instance = mount->private_data;
    const struct kernel_vfs_export_ops *ops = instance->ops->export;
    if (!ops || !ops->open || ops->type != type || !handle->inode || handle->reserved) return -KERNEL_ESTALE;
    unsigned char identity[sizeof(handle->filesystem)];
    ops->filesystem(instance, identity);
    if (memcmp(identity, handle->filesystem, sizeof(identity))) return -KERNEL_ESTALE;
    KERNEL_SERVICE_SCOPE_IF(service,kernel_vfs_namespace_requires_cpu0(mount));
    /* The cold inode has no caller-visible pathname to qualify. Reuse the
     * instance's mutation barrier until its real reference has been acquired.
     * Name lookups and other instances remain independent. */
    KERNEL_LOCK_SCOPE(mutation);
    kernel_rwlock_write(&instance->reconfiguration, &mutation);
    VFS_NAMESPACE_SCOPE(namespace_guard);
    if (!namespace_is_parallel(instance)) kernel_vfs_namespace_lock(mount, &namespace_guard);
    if (instance->quiescing) return -KERNEL_ESTALE;
    struct kernel_vfs_file file = {0};
    struct kernel_vfs_node *node __attribute__((cleanup(release_node_pin))) =
        kernel_vfs_node_pin(instance, handle->inode);
    int result;
    if (node) {
        if (node->retired || ops->generation(node) != handle->generation) return -KERNEL_ESTALE;
        result = vfs_open_owned_node(mount, node, &file, false, false);
        if (!result) node = NULL;
    } else result = ops->open(mount, handle, &file);
    if (result) return result == -KERNEL_ENOMEM ? result : -KERNEL_ESTALE;
    if ((file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR)
        result = reconnect_handle_directory(mount, &file, owner);
    else {
        char name[22];
        size_t pos = sizeof(name) - 1;
        uint64_t number = handle->inode;
        name[pos] = 0;
        do { name[--pos] = '0' + number % 10; number /= 10; } while (number);
        name[--pos] = '#';
        result = attach_unnamed_path_at(&file, name + pos, NULL);
        if (!result) {
            *owner = file.path;
            file.path = NULL;
        }
    }
    if (kernel_vfs_close(&file)) __builtin_trap();
    return result && result != -KERNEL_ENOMEM ? -KERNEL_ESTALE : result;
}

int kernel_vfs_node_pread(struct kernel_vfs_node *node,
                          uint64_t offset,
                          void *buffer,
                          size_t size,
                          size_t *bytes_read)
{
    if (!node || !node->mount || !node->mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = node->mount->private_data;
    return instance->ops->pread(node, offset, buffer, size, bytes_read);
}

int kernel_vfs_node_pread_batch(struct kernel_vfs_node *node,
    struct file_read_span *spans, size_t count, struct file_read_workspace *workspace,
    const struct file_read_completion *completion, const struct kernel_file_mapping_state *read_loan)
{
    /* 私有调用者固定完整缓存页，允许后端在span容量内读入EOF扇区尾部；
     * 缓存完成层在页面可见前清零EOF。后端负责参数及结果初始化。 */
    struct kernel_vfs_instance *instance = node->mount->private_data;
    if (instance->ops->pread_batch)
        return instance->ops->pread_batch(node,spans,count,workspace,completion,read_loan);
    int result = 0;
    for (size_t i = 0; i < count; i++) {
        spans[i].completed = 0;
        spans[i].error = instance->ops->pread(node, spans[i].offset, spans[i].buffer, spans[i].size, &spans[i].completed);
        if (!result) result = spans[i].error;
        if (completion && i + 1 < count) completion->complete(completion->context, i, &spans[i]);
    }
    return result;
}

size_t kernel_vfs_file_control_prefix(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    return node ? node->control_write_prefix : 0;
}

int kernel_vfs_file_is_control(const struct kernel_vfs_file *file,int write)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    return node && (node->generated_control & (write ? KERNEL_VFS_CONTROL_WRITE : KERNEL_VFS_CONTROL_READ));
}

int kernel_vfs_file_control(const struct kernel_vfs_file *file, void *open_context, int write,
    uint64_t *offset, char *buffer, size_t size, size_t *count)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if (!kernel_vfs_file_is_control(file,write) || !offset || !count || (!buffer && size))
        return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = node->instance;
    KERNEL_LOCK_SCOPE(mutation);
    if (write && !file->write_lease) kernel_vfs_mutation_lock(file->mount,&mutation);
    if (instance->quiescing) return -KERNEL_EIO;
    if (write && kernel_vfs_mount_is_readonly(file->mount)) return -KERNEL_EROFS;
    /* System controls may visit other filesystem instances after the
     * write to the control file itself has been authorized. */
    if (node->generated_control&KERNEL_VFS_CONTROL_SYSTEM)
        kernel_lock_scope_release(&mutation);
    return instance->ops->control(node, open_context, write, offset, buffer, size, count);
}

int kernel_vfs_file_control_open_credentials(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    return node && node->instance->ops->control_open_credentials;
}

int kernel_vfs_file_control_permission(const struct kernel_vfs_file *file, int write)
{
    /* kernfs delegation uses the opener credentials in the write operation. */
    if (kernel_vfs_file_control_open_credentials(file)) return 0;
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    if (!kernel_vfs_file_is_control(file,write)) return -KERNEL_EINVAL;
    const struct kernel_vfs_backend *ops = node->instance->ops;
    if (!ops->permission) return 0;
    int result = ops->permission(node, kernel_credentials_current(), write ? 2U : 4U);
    return result == -KERNEL_EACCES ? -KERNEL_EPERM : result;
}

int kernel_vfs_file_generated(const struct kernel_vfs_file *file)
{
    if (!file || !file->mount || !file->mount->private_data) return 0;
    struct kernel_vfs_instance *instance = file->mount->private_data;
    return instance->ops->snapshot != 0 &&
           (file->mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFREG &&
           (!instance->ops->is_generated || instance->ops->is_generated(file->private_data));
}

int kernel_vfs_file_snapshot(const struct kernel_vfs_file *file,
                             struct kernel_heap *heap,
                             struct kernel_namespace *ipc_namespace,
                             struct kernel_pid_registry *pid_view,
                             char **buffer, size_t *length)
{
    if (!kernel_vfs_file_generated(file) || !heap || !buffer || *buffer ||
        !length) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = file->mount->private_data;
    return instance->ops->snapshot(file->private_data, heap, ipc_namespace, pid_view, buffer, length);
}

int kernel_vfs_node_writeback(struct kernel_vfs_node *node,
    struct file_write_span *spans, size_t count, struct file_writeback_wait *wait)
{
    if (!node || !node->mount || !node->mount->private_data) return -KERNEL_EINVAL;
    struct kernel_vfs_instance *instance = node->mount->private_data;
    int result = instance->ops->writeback(node, spans, count, wait);
    for (size_t i = 0; i < count; i++) {
        if (spans[i].written > spans[i].size) __builtin_trap();
        if (file_writeback_wait_pending(wait) && spans[i].written) __builtin_trap();
        if (!result && spans[i].written != spans[i].size) result = -KERNEL_EIO;
    }
    /* One backend submission publishes one error before its cache completion;
     * foreground, background and mount callers only propagate this result. */
    if (file_writeback_wait_pending(wait)) {
        if (result != -KERNEL_EAGAIN || !instance->ops->wait_writeback) __builtin_trap();
    } else if (result) kernel_vfs_record_writeback_error(node, result);
    return result;
}

/* 后端已准备好私有 handle；同一实例的活 inode 只发布一个通用节点。 */
static int discard_unpublished_node(struct kernel_vfs_node *node)
{
    struct kernel_vfs_instance *instance = node->instance;
    int result = instance->ops->close_node(node);
    if (result) {
        kernel_vfs_cleanup_node(node);
    } else kernel_heap_release(instance->heap, node);
    return result;
}

static void prepare_node(struct kernel_vfs_instance *instance, struct kernel_vfs_node *node,
    unsigned opens)
{
    node->instance = instance;
    node->mount = &instance->backend_mount;
    __atomic_store_n(&node->references,opens,__ATOMIC_RELEASE);
    node->open_files = opens;
    bool layered = instance->ops->data_file != NULL;
    kernel_rwlock_init_zeroed(&node->write_operation.lock, layered ? 11 : 15, (uintptr_t)node);
    kernel_rwlock_init_zeroed(&node->namespace_lock, 21, (uintptr_t)node->inode);
    node->namespace_lock.metadata.rank=KERNEL_RAW_RANK_DIRECTORY_PERMISSION;
    kernel_rwlock_init_zeroed(&node->io_lock, layered ? 15 : 30, (uintptr_t)node);
#if BOAROS_MAX_CPUS > 1
#if CACHE_WRITE_PREFILL && BOAROS_PAGE_SHIFT == 12
    /* A large write takes several page-cache locks. Wake the head of the
     * writer queue on an idle CPU while the current owner publishes. */
    node->write_operation.lock.pipeline_writers =
        (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG && instance->ops->reserve_write;
#endif
    node->namespace_lock.pipeline_writers =
        (node->mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFDIR && instance->ops->owns_dentry_names;
    kernel_raw_rwlock_init(&node->cache_index_lock, KERNEL_RAW_RANK_CACHE_INDEX);
#endif
    kernel_file_mapping_init(node);
    kernel_record_lock_state_init(&node->record_locks);
}

/* Insert or return the live incarnation in one descent. The stat lookup
 * gap and the enumeration list change only for a new index owner. */
static struct kernel_vfs_node *publish_node_locked(struct kernel_vfs_instance *instance,
    struct kernel_vfs_node *node)
{
    struct kernel_vfs_node *existing = NULL;
    instance->node_index = node_index_insert(instance->node_index, node, &existing);
    if (existing) return existing;
    node->next = instance->nodes;
    node->previous = &instance->nodes;
    if (node->next) node->next->previous = &node->next;
    instance->nodes = node;
    if (node->inode>=instance->stat_gap_first && node->inode<instance->stat_gap_end)
        instance->stat_gap_end=instance->stat_gap_first;
    instance->node_count++;
    uint64_t sequence=__atomic_load_n(&instance->node_publications,__ATOMIC_RELAXED)+1U;
    if (!sequence) __builtin_trap();
    __atomic_store_n(&instance->node_publications,sequence,__ATOMIC_RELEASE);
    return NULL;
}

static void bind_open_node(struct kernel_vfs_file *file, struct kernel_vfs_node *node,
    struct kernel_vfs_mount *mount)
{
    file->private_data = node;
    file->mount = mount;
    file->size = node->size;
    file->mode = node->mode;
    file->state = VFS_FILE_STATE_LIVE;
    file->write_lease = 0;
    file->exec_lease = 0;
}

int kernel_vfs_publish_node(struct kernel_vfs_mount *mount,
    struct kernel_vfs_node *node, struct kernel_vfs_file *file, int creating)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    struct kernel_vfs_node *existing = NULL;
    prepare_node(instance, node, 1);
    int error = 0;
    {
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        if (__atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) == UINT32_MAX)
            error = -KERNEL_EOVERFLOW;
        else if ((existing = publish_node_locked(instance, node)))
            error = __atomic_load_n(&existing->references, __ATOMIC_RELAXED) == UINT32_MAX ?
                -KERNEL_EOVERFLOW : kernel_vfs_node_acquire(existing);
        else {
            __atomic_fetch_add(&instance->external_files, 1, __ATOMIC_RELAXED);
            if (!mount->backend_owner && kernel_vfs_mount_view_acquire_locked(mount))
                __builtin_trap();
        }
    }
    if (error) {
        int cleanup = discard_unpublished_node(node);
        return cleanup ? cleanup : error;
    }
    if (!existing) {
        bind_open_node(file, node, mount);
        file->location_owner = !mount->backend_owner;
        return 0;
    }

    {
        struct kernel_vfs_node *pin __attribute__((cleanup(release_node_pin))) = existing;
        KERNEL_LOCK_SCOPE(existing_guard);
        kernel_vfs_node_lock(existing, &existing_guard, 1);
        int busy = creating && existing->exec_users;
        error = discard_unpublished_node(node);
        if (busy) return -KERNEL_ETXTBSY;
        if (error) return error;
        if (__atomic_load_n(&existing->open_files, __ATOMIC_RELAXED) == UINT32_MAX ||
            __atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) == UINT32_MAX)
            return -KERNEL_EOVERFLOW;
        __atomic_fetch_add(&existing->open_files, 1U, __ATOMIC_ACQ_REL);
        pin = NULL;
    }
    bind_open_node(file, existing, mount);
    __atomic_fetch_add(&instance->external_files, 1, __ATOMIC_RELAXED);
    file_location_acquire(file);
    return 0;
}

int kernel_vfs_publish_memfd(struct kernel_vfs_mount *mount, struct kernel_vfs_node *node,
    struct kernel_vfs_file *file, const char *name)
{
    /* The private mount assigns a fresh inode number. Both the open file
     * and its dentry can own their references before anyone sees the node.
     * The path pins the view for the file, as on a resolved open. */
    struct kernel_vfs_instance *instance = mount->private_data;
    struct kernel_vfs_dentry *entry = NULL;
    struct kernel_vfs_path *path;
    prepare_node(instance, node, 2);
    int result = prepare_unnamed_entry(instance, name, &entry, &path);
    if (!result) {
        bind_open_node(&entry->file, node, &instance->backend_mount);
        KERNEL_TASK_LOCK_SCOPE(state, &kernel_vfs_state_lock);
        if (__atomic_load_n(&instance->external_files, __ATOMIC_RELAXED) <= UINT32_MAX-2) {
            struct kernel_vfs_path *existing = NULL;
            if (publish_node_locked(instance, node)) __builtin_trap();
            __atomic_fetch_add(&instance->external_files, 2, __ATOMIC_RELAXED);
            mount->path_index = location_index_insert(mount->path_index, path, &existing);
            if (existing) __builtin_trap();
            bind_indexed_path_locked(path, mount, entry);
            *file = path->file;
            file->path = path;
            return 0;
        }
        result = -KERNEL_EOVERFLOW;
    }
    if (entry) kernel_heap_release(instance->heap, entry);
    int cleanup = discard_unpublished_node(node);
    return cleanup ? cleanup : result;
}

uint64_t *kernel_vfs_node_shared_write_counter(struct kernel_vfs_node *node,int *sealed)
{
    *sealed=!!(node->file_seals&KERNEL_SEAL_WRITES);
    return node->memfd ? &node->shared_write_bytes : NULL;
}

struct kernel_hugetlb_map *kernel_vfs_node_hugetlb(const struct kernel_vfs_node *node)
{ return node ? node->hugetlb : NULL; }

struct kernel_memory_object *kernel_vfs_file_memory(const struct kernel_vfs_file *file)
{ struct kernel_vfs_node *n = kernel_vfs_file_node(file); return n ? n->memory : 0; }

int kernel_vfs_check_io_domain(const struct kernel_vfs_node *node, const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    if (!node || !node->instance || !node->instance->ops->check_domain) return -KERNEL_EINVAL;
    return node->instance->ops->check_domain(node, heap, allocator);
}
int kernel_vfs_check_mapping_domain(const struct kernel_vfs_node *node, const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    int r = kernel_vfs_check_io_domain(node, heap, allocator);
    if (r || (!node->memory && !__atomic_load_n(&node->mapping_state, __ATOMIC_ACQUIRE))) return -KERNEL_EINVAL;
    return 0;
}

#if BOAROS_COST_DIAGNOSTICS
int kernel_vfs_file_is_cost(const struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node = kernel_vfs_file_node(file);
    return node && node->generated_diagnostic;
}
#endif
