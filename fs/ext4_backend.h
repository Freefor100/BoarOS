#ifndef BOAROS_FS_EXT4_BACKEND_H
#define BOAROS_FS_EXT4_BACKEND_H

#include "vfs_objects.h"
#include "lwext4_port.h"
#include <ext4.h>
#include <ext4_blockdev.h>

struct lwext4_orphan {
    struct lwext4_orphan *next;
    uint32_t inode;
    uint8_t orphan_freed;
};
struct lwext4_mount_adapter {
    struct kernel_vfs_instance instance;
    struct kernel_vfs_mount *mount;
    struct kernel_block_device *block;
    struct boaros_lwext4_domain backend_lock;
#if BOAROS_MAX_CPUS > 1
    struct kernel_raw_lock timestamp_lock;
#endif
    struct ext4_lock locks;
    struct kernel_thread_join journal_worker, checkpoint_worker;
    struct kernel_wait_queue journal_work, checkpoint_work, journal_progress;
    struct kernel_vfs_sync_request *sync_waiters;
    uint8_t journal_started, checkpoint_started;
    uint8_t journal_requested, checkpoint_requested, journal_force, journal_stopping;
    char device_name[24];
    char mount_point[28];
    char root_source[48];
    struct lwext4_mount_adapter *next_adapter;
    struct ext4_blockdev_iface interface;
    struct ext4_blockdev device;
    unsigned char *physical_buffer;
    struct ext4_sblock *superblock;
    struct ext4_name_cache *name_cache;
    struct lwext4_orphan *orphans;
    struct lwext4_node *dirty_times, **dirty_times_tail;
    uint64_t times_deadline;
    size_t dirty_times_count;

    uint8_t block_claimed;
    uint8_t registered;
    uint8_t mounted;
    uint8_t heap_bound;
    uint8_t recovery_pending;
    uint8_t unmount_prepared;
    bool forced_read_only; /* Instance reconfiguration protects forced remount state. */
    int mount_error;
    struct kernel_raw_lock journal_control;
    struct kernel_rwlock journal_service; /* Pause live workers only after draining durable work. */
    uint64_t published_sealed, published_durable, published_checkpoint;
    uint64_t published_ordered_release;
    int published_error;
    unsigned syncing_file_data;
};
struct lwext4_directory_mapping {
    uint64_t epoch;
    struct ext4_inode inode;
    struct {
        char name[40];
        uint8_t length;
    } misses[2];
    uint8_t next_miss;
    uint32_t recent_misses;
    uint32_t lookup_block;
};
struct lwext4_user_attribute {
    uint64_t epoch;
    uint8_t name_size, value_size;
    char bytes[54];
};
struct lwext4_node {
    struct kernel_vfs_node node;
    ext4_file file;
    struct ext4_read_extent_cache read_extents;
#if BOAROS_MAX_CPUS == 1
    struct ext4_open_inode_snapshot open_snapshot;
#endif
    struct ext4_timestamp times[3];
    int64_t relatime_due;
    int64_t last_write_coarse_sec;
    uint32_t last_write_coarse_nsec;
    uint32_t last_write_epoch_gen;
    uint32_t time_queried;
    uint32_t stat_seq;
    uint64_t time_version[3];
    struct lwext4_node *dirty_next, **dirty_previous;
#if BOAROS_MAX_CPUS > 1
    struct boaros_lwext4_resource *inode_resource;
#endif
    unsigned dirty_fields, extra_times;
    uint32_t generation;
    uint8_t noatime;
    uint8_t write_completion;
    bool synchronous;
    bool reclaiming_dirty; /* timestamp_lock protects selection by mount writeback. */

    struct ext4_delalloc delalloc;
    uint8_t capability_absent; /* Inode writer updates this after capability set/remove and killpriv. */
    uint8_t default_acl_absent; /* Inode I/O qualification protects creation against ACL changes. */
    /* Basic attributes belong to this live inode. Completion of every actual
     * metadata mutation invalidates them under the existing timestamp lock. */
    struct kernel_vfs_stat metadata;
    uint64_t metadata_epoch, metadata_seen;
    uint64_t access_acl_absent_epoch;
    struct lwext4_directory_mapping *directory_mapping;
    uint8_t inline_link_length;
    union {
        char inline_link[sizeof(((struct ext4_inode *)0)->blocks)];
        char *external_link;
        struct lwext4_user_attribute user_attr; /* Regular files only. */
    };
};
_Static_assert(offsetof(struct lwext4_mount_adapter, instance) == 0,
               "mount private_data begins with its VFS instance");
_Static_assert(offsetof(struct lwext4_node, node) == 0,
               "VFS owns the backend node allocation");

static inline ext4_file *lwext4_node_file(const struct kernel_vfs_node *node)
{ return (ext4_file *)node->backend_data; }
static inline struct lwext4_mount_adapter *lwext4_instance(const struct kernel_vfs_instance *instance)
{ return instance->backend_data; }
#endif
