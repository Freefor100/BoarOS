#ifndef BOAROS_FS_CGROUP_INTERNAL_H
#define BOAROS_FS_CGROUP_INTERNAL_H
#include <kernel/vfs.h>
#include <stdint.h>
struct kernel_heap;
struct kernel_credentials;
struct kernel_open_file_description;
struct kernel_namespace;
struct cgroup_node;
#define KERNEL_CGROUP_FILES 12
/* Topology, attributes, node aliases and membership are synchronized with
 * kernel_wait_domain; get is
 * safe under that lock, final put must run outside it. NULL task membership
 * denotes root and carries no reference. Each child owns its parent. */
struct kernel_cgroup {
    struct kernel_heap *heap;
    struct kernel_cgroup *parent, *children, *next, *all_next;
    struct cgroup_node *nodes;
    uint32_t refs;
    uint64_t members, id;
    uint64_t dying_members;
    uint64_t pids_inode, pids_current, pids_peak, pids_limit, pids_events, pids_events_local;
    unsigned linked, registered, pids_subtree;
    struct kernel_vfs_stat stat[KERNEL_CGROUP_FILES];
    char name[256];
};
struct kernel_cgroup *kernel_cgroup_root(void);
struct kernel_cgroup *kernel_cgroup_get(struct kernel_cgroup *);
void kernel_cgroup_put(struct kernel_cgroup *);
struct kernel_namespace *kernel_cgroup_namespace_initial(void);
struct kernel_namespace *kernel_cgroup_namespace_current(void);
int kernel_cgroup_namespace_create(struct kernel_heap *,struct kernel_namespace *,struct kernel_namespace **);
void kernel_cgroup_namespace_set_root(struct kernel_namespace *,struct kernel_cgroup *);
struct kernel_cgroup *kernel_cgroup_namespace_root(const struct kernel_namespace *);
bool kernel_cgroup_nsdelegate(void);
int kernel_cgroup_parse_options(const char *options,bool *delegate);
void kernel_cgroup_apply_options(bool delegate);
int kernel_cgroup_mount_path(const struct kernel_namespace *ns,char *path,size_t size);
int kernel_cgroup_from_file(struct kernel_open_file_description *,struct kernel_cgroup **);
/* Both permission checks require kernel_wait_domain. */
int kernel_cgroup_permission(struct kernel_cgroup *,struct kernel_cgroup *,const struct kernel_credentials *,
    const struct kernel_namespace *);
int kernel_cgroup_migration_permission(struct kernel_cgroup *,struct kernel_cgroup *,
    const struct kernel_credentials *,const struct kernel_namespace *,struct kernel_cgroup **);
int kernel_cgroup_domain_locked(const struct kernel_cgroup *);
int kernel_cgroup_pids_check_locked(struct kernel_cgroup *);
void kernel_cgroup_task_add_locked(struct kernel_cgroup *);
void kernel_cgroup_task_depart_locked(struct kernel_cgroup *);
void kernel_cgroup_task_release_locked(struct kernel_cgroup *);
void kernel_cgroup_pids_move_locked(struct kernel_cgroup *,struct kernel_cgroup *,
    struct kernel_cgroup *,unsigned);
int kernel_cgroup_file(const struct kernel_vfs_file *);
int kernel_cgroup_shutdown(struct kernel_heap *);
int kernel_cgroup_mount(struct kernel_heap *,uint64_t,struct kernel_vfs_mount **);
/* Scheduler supplies these operations; they do not expose tasks to VFS. */
int kernel_cgroup_move(struct kernel_cgroup *,int32_t,int,const struct kernel_credentials *,const struct kernel_namespace *);
int kernel_cgroup_members_snapshot(struct kernel_cgroup *,int,struct kernel_heap *,char **,size_t *);
int kernel_cgroup_populated(struct kernel_cgroup *);
#endif
