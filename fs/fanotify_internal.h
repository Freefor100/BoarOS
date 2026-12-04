#ifndef BOAROS_FS_FANOTIFY_INTERNAL_H
#define BOAROS_FS_FANOTIFY_INTERNAL_H

#include <stdbool.h>
#include <stdint.h>

struct kernel_files;
struct kernel_open_file_description;
struct kernel_vfs_file;
struct kernel_vfs_handle;
struct kernel_vfs_instance;
struct kernel_vfs_mount;
struct kernel_vfs_node;
struct kernel_vfs_path;

#define VFS_NOTIFY_FS_ERROR UINT32_C(0x00008000)

struct kernel_fanotify_ops {
    void (*notify)(const struct kernel_vfs_file *, const struct kernel_vfs_path *,
                   struct kernel_vfs_node *parent, const char *name, uint32_t mask);
    void (*notify_entry)(const struct kernel_vfs_path *parent, const char *name,
                         const struct kernel_vfs_file *, const struct kernel_vfs_handle *,
                         const struct kernel_vfs_path *new_parent, const char *new_name,
                         uint32_t mask);
    int (*permission)(const struct kernel_vfs_file *, const struct kernel_vfs_path *,
                      struct kernel_vfs_node *parent, uint32_t mask, uint8_t *track_access,
                      bool nowait);
    void (*retire_inode)(struct kernel_vfs_node *, bool evicted);
    void (*retire_mount)(struct kernel_vfs_mount *);
    void (*retire_instance)(struct kernel_vfs_instance *);
    void (*filesystem_error)(struct kernel_vfs_instance *, int error,
                             const struct kernel_vfs_handle *, int handle_type);
};

int kernel_vfs_fanotify_encode_handle(const struct kernel_vfs_file *,
                                    struct kernel_vfs_handle *);
int kernel_vfs_fanotify_acquire_path(const struct kernel_vfs_path *,
                                    struct kernel_vfs_path **);
/* With take_path, successful VFS open transfers the queued path to the file. */
int kernel_vfs_fanotify_open(struct kernel_vfs_path **, bool take_path,
                            struct kernel_vfs_file *, uint8_t *vfs_closed);
int kernel_files_open_fanotify_event(struct kernel_files *, struct kernel_vfs_path **,
                                    bool take_path, unsigned flags,
                                    struct kernel_open_file_description **);

#endif
