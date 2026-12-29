#ifndef BOAROS_KERNEL_PROC_TASK_H
#define BOAROS_KERNEL_PROC_TASK_H

#include <kernel/namespace.h>
#include <kernel/pid.h>
#include <stdint.h>
#include <stddef.h>

struct kernel_vfs_path;
struct kernel_task;
struct kernel_open_file_description;
struct kernel_heap;
struct kernel_vfs_stat;
struct kernel_credentials;
struct kernel_mm_proc_map;
struct kernel_mm_proc_smap;
struct kernel_namespace;

struct kernel_proc_io_counters {
    uint64_t rchar, wchar, syscr, syscw, read_bytes, write_bytes, cancelled_write_bytes;
};

int kernel_proc_io_snapshot(kernel_pid_t, uint64_t identity,
    struct kernel_proc_io_counters *);

enum kernel_proc_path_kind {
    KERNEL_PROC_PATH_EXE = 1,
    KERNEL_PROC_PATH_CWD,
    KERNEL_PROC_PATH_ROOT,
    KERNEL_PROC_PATH_FD,
};

struct kernel_proc_process_snapshot {
    kernel_pid_t pid, tgid;
    kernel_pid_t ppid;
    kernel_pid_t tracer_pid;
    kernel_pid_t process_group;
    kernel_pid_t session_id;
    uint64_t tty_nr;
    int32_t tty_pgrp;
    uint32_t namespace_count;
    kernel_pid_t namespace_ids[KERNEL_PID_NAMESPACE_MAX_DEPTH + 1U][KERNEL_PID_ROLES];
    uint64_t identity;
    uint64_t start_ticks;
    uint64_t user_ticks;
    uint64_t kernel_ticks;
    uint64_t child_user_ticks;
    uint64_t child_kernel_ticks;
    uint64_t minor_faults;
    uint64_t major_faults;
    uint64_t child_minor_faults;
    uint64_t child_major_faults;
    uint64_t virtual_bytes, locked_bytes;
    uint64_t resident_pages;
    uint64_t rss_limit;
    uint64_t start_code, end_code, start_stack;
    uint64_t signal_pending, signal_shared_pending, signal_blocked, signal_ignored, signal_caught;
    uint64_t signal_queued, signal_queue_limit;
    uint32_t threads;
    uint32_t wait_channel_flag;
    uint32_t no_new_privs;
    int32_t scheduling_priority, scheduling_nice;
    uint32_t rt_priority;
    uint32_t scheduling_policy;
    uint32_t processor;
    char state;
    char comm[16];
    const struct kernel_credentials *credentials; /* snapshot caller releases */
};

/* A proc superblock owns this fixed view even when accessed via an inherited
 * mount/FD. Inodes retain canonical root numbers + allocation generations;
 * only names and reported PID values use the mount's namespace. */
struct kernel_pid_registry *kernel_proc_view_acquire(void);
void kernel_proc_view_retain(struct kernel_pid_registry *);
void kernel_proc_view_release(struct kernel_pid_registry *);
int kernel_proc_view_self(struct kernel_pid_registry *, kernel_pid_t *, kernel_pid_t *);
int kernel_proc_view_self_group(struct kernel_pid_registry *, kernel_pid_t *, uint64_t *);
int kernel_proc_view_lookup(struct kernel_pid_registry *, kernel_pid_t number,
    kernel_pid_t group, uint64_t group_generation, int thread,
    kernel_pid_t *canonical, uint64_t *generation);
int kernel_proc_view_next(struct kernel_pid_registry *, kernel_pid_t after,
    kernel_pid_t group, uint64_t group_generation, int thread,
    kernel_pid_t *number, kernel_pid_t *canonical, uint64_t *generation);
int kernel_proc_snapshot_in(struct kernel_pid_registry *, kernel_pid_t,
    uint64_t, int thread, struct kernel_proc_process_snapshot *);

/* Thread execution owns current task storage; proc callers select a retained
 * PID generation and may write names only within their own thread group. */
void kernel_task_comm_get(struct kernel_task *, char name[16]);
void kernel_task_comm_set(struct kernel_task *, const char name[16]);
void kernel_task_comm_exec(struct kernel_task *, const char name[16]);
int kernel_proc_cgroup(int32_t,uint64_t,int,struct kernel_heap *,char **,size_t *);
/* 1: live MM, 0: read EOF (no MM), negative: Linux errno. */
int kernel_proc_timerslack(kernel_pid_t pid, uint64_t identity, uint64_t *value, int writing);
int kernel_proc_oom_adjust(kernel_pid_t,uint64_t,int,int *,int);
int kernel_proc_coredump_filter(kernel_pid_t, uint64_t, int, unsigned *, int);
int kernel_proc_comm(kernel_pid_t, uint64_t identity, int thread,
                     char name[16], int writing);

int kernel_proc_same_group(kernel_pid_t,uint64_t,int thread);
int kernel_proc_inode_owner(kernel_pid_t,uint64_t,int thread,uint32_t mode,uint32_t *uid,uint32_t *gid);
int kernel_proc_may_inspect(kernel_pid_t, uint64_t, int thread);

/* Resource queries may address a thread rather than its group leader. */
#define KERNEL_PROC_THREAD_TARGET (UINT64_C(1) << 63U)

/* Identity changes on PID reuse; zero asks for the current allocation. */
int kernel_proc_process_identity(kernel_pid_t pid, uint64_t *identity);
struct kernel_fs_mounts;
int kernel_proc_mounts_snapshot(kernel_pid_t,uint64_t,struct kernel_fs_mounts *);
#define KERNEL_PROC_PID_FOR_CHILDREN UINT32_C(0x80000000)
int kernel_proc_namespace_handle(kernel_pid_t,uint64_t,uint32_t,struct kernel_namespace **);
/* Requested entries are returned with real references, in MNT/UTS/IPC order. */
/* Caller retains the identity (e.g. a pidfd); no local-number reinterpretation. */
int kernel_proc_namespaces_identity_handle(struct kernel_pid *,uint32_t,
    struct kernel_namespace *owners[KERNEL_NS_SLOT_COUNT]);
int kernel_proc_namespaces_handle(kernel_pid_t,uint64_t,uint32_t,int fscreds,
    struct kernel_namespace *owners[KERNEL_NS_SLOT_COUNT]);
/* Retain the already resolved proc process inode's identity, not a later
 * numeric lookup. The node releases this owner after its final reference. */
int kernel_proc_process_identity_acquire(kernel_pid_t pid,uint64_t identity,
    struct kernel_pid **owner);
/* Exclusive upper bound of the live PID/TID allocator. */
uint32_t kernel_proc_pid_max(void);
int kernel_proc_next_process(kernel_pid_t after, kernel_pid_t *pid,
                             uint64_t *identity);
/* A zero tgid skips membership filtering; nonzero also checks its generation. */
int kernel_proc_thread_identity(kernel_pid_t tgid, uint64_t group_identity,
    kernel_pid_t tid, uint64_t *identity);
/* The identity may outlive the thread's usable resource ownership. */
int kernel_proc_thread_resources_live(kernel_pid_t tid, uint64_t identity);
int kernel_proc_thread_group(kernel_pid_t tid, uint64_t identity,
    kernel_pid_t *tgid, uint64_t *group_identity);
int kernel_proc_next_thread(kernel_pid_t tgid, uint64_t group_identity,
    kernel_pid_t after, kernel_pid_t *tid, uint64_t *identity);
int kernel_proc_thread_snapshot(kernel_pid_t tid, uint64_t identity,
    struct kernel_proc_process_snapshot *result);
int kernel_proc_process_snapshot(kernel_pid_t pid, uint64_t identity,
                                 struct kernel_proc_process_snapshot *result);
int kernel_proc_process_path_acquire(kernel_pid_t pid, uint64_t identity,
                                     enum kernel_proc_path_kind kind, int fd,
                                     struct kernel_vfs_path **owner);
/* Rows own real backing OFD references; caller releases them and heap storage. */
int kernel_proc_maps_snapshot(kernel_pid_t pid, uint64_t identity,
    struct kernel_heap *heap, struct kernel_mm_proc_map **rows, uint32_t *count,
    struct kernel_mm_proc_smap **details);
struct kernel_mm_pagemap;
int kernel_proc_pagemap_open(kernel_pid_t pid, uint64_t identity,
    struct kernel_mm_pagemap *view);
int kernel_proc_next_fd(kernel_pid_t pid, uint64_t identity,
                         int after, int *fd);
int kernel_proc_fd_access_snapshot(kernel_pid_t pid, uint64_t identity,
                                   int fd, int *readable, int *writable);
struct kernel_proc_fd_pseudo {
    uint64_t object_identity;
    uint8_t kind;
    char name[267]; /* Object display name, or mqueue path with deleted suffix. */
};
/* Resolve one pinned description to an owned path or a pathless snapshot. */
int kernel_proc_fd_link_snapshot(kernel_pid_t pid, uint64_t identity, int fd,
    struct kernel_vfs_path **owner, struct kernel_proc_fd_pseudo *pseudo);
struct kernel_proc_fdinfo {
    uint64_t position, flags, mount_id, inode;
    int32_t pid;
    uint8_t pidfd;
    uint32_t namespace_count;
    kernel_pid_t namespace_ids[KERNEL_PID_NAMESPACE_MAX_DEPTH + 1U];
    size_t extra_length;
    char extra[512];
    struct kernel_open_file_description *notification; /* Owned on success. */
};
int kernel_proc_fdinfo_snapshot_in(struct kernel_pid_registry *,kernel_pid_t,uint64_t,int,struct kernel_proc_fdinfo *);
int kernel_proc_fdinfo_snapshot(kernel_pid_t,uint64_t,int,struct kernel_proc_fdinfo *);
int kernel_proc_fdinfo_access(kernel_pid_t,uint64_t);
int kernel_proc_fd_reopen_link(kernel_pid_t pid, uint64_t identity,
                               int fd, struct kernel_heap *heap,
                               uint32_t flags,
                               struct kernel_open_file_description **owner);
int kernel_proc_fd_pseudo_stat(kernel_pid_t pid, uint64_t identity,
                               int fd, struct kernel_vfs_stat *stat);

#endif
