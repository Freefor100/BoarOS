#ifndef BOAROS_KERNEL_SECCOMP_NOTIFY_H
#define BOAROS_KERNEL_SECCOMP_NOTIFY_H
#include <kernel/seccomp.h>

#define SECCOMP_TSYNC 1U
#define SECCOMP_NEW_LISTENER 8U
#define SECCOMP_TSYNC_ESRCH 16U
#define SECCOMP_WAIT_KILLABLE_RECV 32U

struct kernel_files;
struct kernel_open_file_description;
struct seccomp_listener;
struct seccomp_listener_setup {
    struct kernel_files *files;
    struct kernel_open_file_description *file;
    struct seccomp_listener *listener;
    uint32_t fd;
};
int seccomp_listener_prepare(struct kernel_task *,unsigned,struct seccomp_listener_setup *);
int seccomp_listener_finish(struct seccomp_listener_setup *,int64_t install_result);
int seccomp_listener_active(const struct seccomp_listener *);
void seccomp_listener_drop_filter(struct seccomp_listener *);
int seccomp_notify_user(struct seccomp_listener *,struct kernel_task *,
    const struct kernel_seccomp_data *,int64_t *result);
int seccomp_notif_sizes(struct kernel_task *,uint64_t address);
#endif
