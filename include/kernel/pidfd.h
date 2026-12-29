#ifndef BOAROS_KERNEL_PIDFD_H
#define BOAROS_KERNEL_PIDFD_H
#include <stdint.h>
struct kernel_task;
struct kernel_mm;
struct kernel_pid;
struct kernel_files;
struct kernel_open_file_description;
struct kernel_signal_wait_info;
struct kernel_wait_queue;
struct kernel_raw_lock;
struct kernel_flock_identity;
struct kernel_flock_identity *kernel_pidfd_flock_identity(struct kernel_open_file_description *);
struct kernel_pidfd_prepared {
    struct kernel_files *files;
    struct kernel_open_file_description *file;
    uint32_t fd;
};
int kernel_pidfd_prepare_clone(struct kernel_task *, struct kernel_pid *, int,
    struct kernel_pidfd_prepared *);
/* The caller retains the event's identity until delivery or cancellation. */
int kernel_pidfd_prepare_event(struct kernel_files *, struct kernel_pid *,
    struct kernel_pidfd_prepared *);
void kernel_pidfd_cancel_prepared(struct kernel_pidfd_prepared *);
struct kernel_raw_lock *kernel_pidfd_clone_files_lock(struct kernel_pidfd_prepared *);
void kernel_pidfd_install_prepared_locked(struct kernel_pidfd_prepared *);
int64_t kernel_pidfd_open(struct kernel_task *, int32_t, uint32_t);
int64_t kernel_pidfd_getfd(struct kernel_task *, int32_t, int32_t, uint32_t);
int kernel_pidfd_mm_acquire(struct kernel_task *, int32_t, struct kernel_mm *);
int kernel_pidfd_signal_target(struct kernel_task *,int32_t,uint32_t,struct kernel_pid **,unsigned *);
int64_t kernel_pidfd_send(struct kernel_task *, struct kernel_pid *,unsigned,uint32_t,
                          const struct kernel_signal_wait_info *);
int kernel_pidfd_wait_target(struct kernel_files *, int32_t, struct kernel_pid **, int *);
struct kernel_pid *kernel_pidfd_identity_ref(const struct kernel_open_file_description *);
uint32_t kernel_pidfd_poll(struct kernel_open_file_description *, struct kernel_wait_queue **);
int32_t kernel_pidfd_number(const struct kernel_open_file_description *);
uint64_t kernel_pidfd_inode(const struct kernel_open_file_description *);
void kernel_pidfd_close(struct kernel_open_file_description *);
/* Caller owns the stopped task; capture the identity before role changes,
 * then notify outside the scheduler lock before returning from cleanup. */
struct kernel_pid *kernel_pidfd_exit_identity(struct kernel_task *);
/* At final unpublication the caller holds the wait domain. A later
 * poll must see the detached identity even if it missed this wake. */
struct kernel_pid *kernel_pidfd_pin_observed_locked(struct kernel_task *);
void kernel_pidfd_notification_end(struct kernel_pid **);
int64_t kernel_signal_send_identity(struct kernel_pid *, unsigned,
    uint32_t, const struct kernel_signal_wait_info *);
#endif
