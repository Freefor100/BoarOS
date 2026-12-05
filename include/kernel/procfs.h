#ifndef BOAROS_KERNEL_PROCFS_H
#define BOAROS_KERNEL_PROCFS_H

#include <stdint.h>
#include <stddef.h>

struct kernel_heap;
struct kernel_vfs_mount;
struct kernel_vfs_file;
struct kernel_pid;
struct kernel_namespace;
struct kernel_vfs_path;

/* The caller owns an unattached mount until attach succeeds. */
struct kernel_pid_registry;
#define KERNEL_PROC_MOUNT_DEFAULT UINT64_C(0xffffffff)
#define KERNEL_PROC_MOUNT_PIDONLY (UINT64_C(1)<<40)
int kernel_procfs_create_in(struct kernel_heap *, uint64_t,
    struct kernel_pid_registry *, const char *, struct kernel_vfs_mount **);
int kernel_procfs_option(uint64_t *, const char *, size_t, const char *, size_t);
int kernel_procfs_parse_options(uint64_t *, const char *);
uint64_t kernel_procfs_mount_policy(const struct kernel_vfs_mount *);
void kernel_procfs_publish_policy(struct kernel_vfs_mount *, uint64_t);
int kernel_procfs_create(struct kernel_heap *heap, uint64_t flags,
                         struct kernel_vfs_mount **owner);
int kernel_procfs_is_mount(const struct kernel_vfs_mount *mount);
/* Only these generated files retain the opener's IPC namespace in their OFD. */
int kernel_procfs_ipc_file(const struct kernel_vfs_file *file);
struct kernel_shm_limits;
int kernel_procfs_shm_limits_open(const struct kernel_vfs_file *, struct kernel_shm_limits **);
int kernel_procfs_user_map_open(const struct kernel_vfs_file *, struct kernel_namespace **);
int kernel_proc_userns_pin(int32_t, uint64_t, struct kernel_namespace **);
int kernel_procfs_kpageflags_file(const struct kernel_vfs_file *file);
struct kernel_mm_pagemap;
int kernel_procfs_pagemap_open(const struct kernel_vfs_file *, struct kernel_heap *,
    struct kernel_mm_pagemap **);
/* Borrowed while the actual opened process-directory file remains owned. */
struct kernel_pid *kernel_procfs_process_identity(const struct kernel_vfs_file *file);
int kernel_procfs_namespace_at(const struct kernel_vfs_path *,struct kernel_namespace **);
/* Called after all users have exited, before the root ext4 unmount. */
int kernel_procfs_unmount_children(struct kernel_vfs_mount *root);

#endif
