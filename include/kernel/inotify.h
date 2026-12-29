#ifndef BOAROS_KERNEL_INOTIFY_H
#define BOAROS_KERNEL_INOTIFY_H
#include <kernel/files.h>

struct kernel_fs_context;
struct kernel_open_file_description;
enum kernel_inotify_limit {
    KERNEL_INOTIFY_MAX_INSTANCES,
    KERNEL_INOTIFY_MAX_WATCHES,
    KERNEL_INOTIFY_MAX_EVENTS,
    KERNEL_INOTIFY_LIMIT_COUNT
};
unsigned kernel_inotify_limit_get(enum kernel_inotify_limit);
void kernel_inotify_limit_set(enum kernel_inotify_limit, unsigned);
int kernel_inotify_fdinfo(const struct kernel_open_file_description *, struct kernel_heap *,
                         char **buffer, size_t *length);
enum kernel_files_status kernel_files_inotify(struct kernel_files *,
    const struct kernel_fs_context *, struct kernel_mm *, unsigned syscall,
    int fd_or_flags, uint64_t path_or_watch, uint32_t mask, int64_t *);
#endif
