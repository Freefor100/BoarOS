#include "vfs_objects.h"
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/namespace.h>
#include <kernel/page.h>

#define NSFS_MAGIC UINT64_C(0x6e736673)
#define NSFS_MODE (KERNEL_VFS_S_IFREG|0444U)

struct namespace_mount {
    struct kernel_vfs_mount view;
    struct kernel_vfs_instance instance;
};

static int nsfs_root(struct kernel_vfs_instance *instance,uint64_t *ino,uint32_t *mode)
{*ino=instance->namespace_file->id;*mode=NSFS_MODE;return 0;}

static int nsfs_open(struct kernel_vfs_mount *mount,const char *path,uint64_t ino,
    uint32_t mode,struct kernel_vfs_file *file)
{
    (void)path;(void)mode;
    struct kernel_vfs_instance *instance=mount->private_data;
    if(ino!=instance->namespace_file->id)return -KERNEL_ENOENT;
    struct kernel_vfs_node *node;
    if(kernel_heap_allocate_zeroed(instance->heap,1,sizeof(*node),(void **)&node))return -KERNEL_ENOMEM;
    node->inode=ino;
    node->mode=NSFS_MODE;
    return kernel_vfs_publish_node(mount,node,file,0);
}

static int nsfs_stat(const struct kernel_vfs_file *file,struct kernel_vfs_stat *stat)
{
    struct kernel_vfs_instance *instance=file->mount->private_data;
    *stat=(struct kernel_vfs_stat){.ino=instance->namespace_file->id,
        .mode=NSFS_MODE,.nlink=1,.blksize=BOAROS_PAGE_SIZE};
    return 0;
}

static int nsfs_statfs(struct kernel_vfs_mount *mount,struct kernel_vfs_statfs *stat)
{
    (void)mount;
    *stat=(struct kernel_vfs_statfs){.type=NSFS_MAGIC,.block_size=BOAROS_PAGE_SIZE,.name_length=255};
    return 0;
}

static int nsfs_read(struct kernel_vfs_node *node,uint64_t offset,void *data,size_t size,size_t *bytes)
{(void)node;(void)offset;(void)data;(void)size;*bytes=0;return -KERNEL_EINVAL;}
static int nsfs_close(struct kernel_vfs_node *node) {(void)node;return 0;}
static void nsfs_release_unlinked(struct kernel_vfs_node *node) {(void)node;}
static int nsfs_flush(struct kernel_vfs_instance *instance) {(void)instance;return 0;}
static int nsfs_unmount(struct kernel_vfs_mount *mount)
{
    struct kernel_vfs_instance *instance=mount->private_data;
    kernel_namespace_put(instance->namespace_file);
    kernel_heap_release(instance->heap,instance->backend_data);
    return 0;
}

static const struct kernel_vfs_backend nsfs_ops={
    .type="nsfs",.root=nsfs_root,.open=nsfs_open,.close_node=nsfs_close,
    .stat=nsfs_stat,.statfs=nsfs_statfs,.pread=nsfs_read,.flush=nsfs_flush,
    .release_unlinked=nsfs_release_unlinked,.unmount=nsfs_unmount,
};

int kernel_namespace_bind_mount(struct kernel_namespace *ns,struct kernel_heap *heap,
    struct kernel_vfs_path *target)
{
    struct namespace_mount *tree;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*tree),(void **)&tree))return -KERNEL_ENOMEM;
    struct kernel_vfs_instance *instance=&tree->instance;
    struct kernel_vfs_mount *mount=&tree->view;
    instance->heap=heap;
    instance->ops=&nsfs_ops;
    instance->backend_data=tree;
    instance->namespace_file=kernel_namespace_get(ns);
    instance->read_only=1;
    kernel_rwlock_init(&instance->reconfiguration,19,(uintptr_t)instance);
    kernel_mutex_init(&instance->namespace_lock,20,(uintptr_t)instance);
    kernel_raw_lock_init(&instance->error_lock,KERNEL_RAW_RANK_OBJECT);
    *mount=(struct kernel_vfs_mount){.private_data=instance,
        .id=kernel_vfs_allocate_mount_id(),.state=VFS_MOUNT_STATE_LIVE};
    kernel_vfs_mount_initialize(mount);
    int error=kernel_vfs_mount_attach(mount,target);
    if(error && kernel_vfs_unmount(mount))__builtin_trap();
    return error;
}
