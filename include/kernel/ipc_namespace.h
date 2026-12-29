#ifndef BOAROS_KERNEL_IPC_NAMESPACE_H
#define BOAROS_KERNEL_IPC_NAMESPACE_H
#include <kernel/namespace.h>
#include <kernel/raw_lock.h>
struct kernel_sem_table;
struct kernel_msg_table;
struct kernel_shm_table;
struct kernel_ipc_limits;
struct kernel_mqueue_tree;
/* Namespace owns discovery, never a task or file. Objects that can outlive
 * discovery retain their original table/tree instead of consulting current. */
struct kernel_ipc_namespace {
    struct kernel_namespace base;
    struct kernel_raw_lock lock;
    struct kernel_raw_lock shm_lock;
    struct kernel_sem_table *sem;
    struct kernel_msg_table *msg;
    struct kernel_shm_table *shm;
    struct kernel_ipc_limits *ipc_limits;
    struct kernel_mqueue_tree *mq;
};
struct kernel_namespace *kernel_ipc_initial(void);
int kernel_ipc_namespace_create(struct kernel_heap *,struct kernel_namespace **);
struct kernel_namespace *kernel_task_ipc_namespace(void);
struct kernel_ipc_namespace *kernel_ipc_namespace_state(struct kernel_namespace *);
int kernel_ipc_namespace_boot(struct kernel_heap *);
/* After task/file/mount teardown; retain the permanent initial identity. */
int kernel_ipc_initial_shutdown(void);

enum kernel_ipc_limit {
    KERNEL_SHM_LIMIT_MAX, KERNEL_SHM_LIMIT_ALL, KERNEL_SHM_LIMIT_MNI,
    KERNEL_MSG_LIMIT_MAX, KERNEL_MSG_LIMIT_MNB, KERNEL_MSG_LIMIT_MNI,
    KERNEL_SEM_LIMIT_MSL, KERNEL_SEM_LIMIT_MNS, KERNEL_SEM_LIMIT_OPM, KERNEL_SEM_LIMIT_MNI,
    KERNEL_MQ_LIMIT_QUEUES, KERNEL_MQ_LIMIT_MSG, KERNEL_MQ_LIMIT_MSGSIZE,
    KERNEL_MQ_DEFAULT_MSG, KERNEL_MQ_DEFAULT_MSGSIZE,
    KERNEL_IPC_LIMIT_COUNT,
};
int kernel_ipc_limits_open(struct kernel_namespace *, struct kernel_ipc_limits **);
void kernel_ipc_limits_put(struct kernel_ipc_limits *);
int kernel_ipc_limits_permission(const struct kernel_ipc_limits *, int write, uint32_t euid);
int kernel_ipc_limit_read(const struct kernel_ipc_limits *, enum kernel_ipc_limit, uint64_t *);
/* Admission rechecks the live limits at object publication. */
int kernel_ipc_limit_set(struct kernel_ipc_limits *, enum kernel_ipc_limit, uint64_t);
uint64_t kernel_ipc_limit(const struct kernel_ipc_namespace *, enum kernel_ipc_limit);

void kernel_sem_namespace_destroy(struct kernel_sem_table *);
void kernel_msg_namespace_destroy(struct kernel_msg_table *);
void kernel_shm_namespace_destroy(struct kernel_shm_table *);
void kernel_mqueue_namespace_destroy(struct kernel_mqueue_tree *);
#endif
